#include "pkgd_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define HTTP_MAX_BODY        (16U * 1024U * 1024U)
#define HTTP_MAX_STREAM_BODY (512ULL * 1024ULL * 1024ULL)
#define HTTP_MAX_REDIRECTS   3
#define HTTP_IO_TIMEOUT_SEC  30
#define HTTP_IO_TIMEOUT_MS   (HTTP_IO_TIMEOUT_SEC * 1000)

typedef struct {
    int fd;
    SSL* ssl;
    int is_https;
    char host[256];
    char port[16];
} HttpKeepAlive;

static SSL_CTX* g_ssl_ctx = NULL;
static time_t g_ca_mtime = 0;
static off_t g_ca_size = 0;
static HttpKeepAlive g_ka = {.fd = -1, .ssl = NULL, .is_https = 0, .host = {0}, .port = {0}};

static void close_transport(int fd, SSL* ssl) {
    if (ssl) {
        (void)SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    if (fd >= 0) {
        close(fd);
    }
}

static void ka_close(void) {
    if (g_ka.fd >= 0 || g_ka.ssl != NULL) {
        close_transport(g_ka.fd, g_ka.ssl);
        g_ka.fd = -1;
        g_ka.ssl = NULL;
        g_ka.is_https = 0;
        g_ka.host[0] = '\0';
        g_ka.port[0] = '\0';
    }
}

static int ka_take(int is_https, const char* host, const char* port, int* out_fd, SSL** out_ssl) {
    if (g_ka.fd < 0) return 0;
    if (g_ka.is_https != is_https || strcmp(g_ka.host, host) != 0 || strcmp(g_ka.port, port) != 0) {
        ka_close();
        return 0;
    }
    struct pollfd pfd = {.fd = g_ka.fd, .events = POLLIN, .revents = 0};
    int prc = poll(&pfd, 1, 0);
    if (prc < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL | POLLIN)) != 0) {
        ka_close();
        return 0;
    }
    *out_fd = g_ka.fd;
    *out_ssl = g_ka.ssl;
    g_ka.fd = -1;
    g_ka.ssl = NULL;
    g_ka.host[0] = '\0';
    g_ka.port[0] = '\0';
    return 1;
}

static void ka_put(int fd, SSL* ssl, int is_https, const char* host, const char* port) {
    ka_close();
    g_ka.fd = fd;
    g_ka.ssl = ssl;
    g_ka.is_https = is_https;
    snprintf(g_ka.host, sizeof(g_ka.host), "%s", host);
    snprintf(g_ka.port, sizeof(g_ka.port), "%s", port);
}

static int parse_http_url(const char* url,
                          int* out_is_https,
                          char* host,
                          size_t host_sz,
                          char* port,
                          size_t port_sz,
                          char* path,
                          size_t path_sz,
                          char* err,
                          size_t err_sz) {
    if (!url || url[0] == '\0') {
        snprintf(err, err_sz, "empty URL");
        return -1;
    }
    /* Reject CR, LF, spaces, and all ASCII control bytes / DEL to prevent header injection */
    for (const unsigned char* c = (const unsigned char*)url; *c; c++) {
        if (*c <= 0x20U || *c == 0x7fU) {
            snprintf(err, err_sz, "invalid control or whitespace character in URL");
            return -1;
        }
    }

    const char* p = NULL;
    if (strncmp(url, "https://", 8) == 0) {
        *out_is_https = 1;
        p = url + 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        *out_is_https = 0;
        p = url + 7;
    } else {
        snprintf(err, err_sz, "unsupported URL scheme: %s", url);
        return -1;
    }

    const char* slash = strchr(p, '/');
    size_t auth_len = slash ? (size_t)(slash - p) : strlen(p);
    if (auth_len == 0 || auth_len >= host_sz) {
        snprintf(err, err_sz, "invalid URL host");
        return -1;
    }
    char auth[256];
    if (auth_len >= sizeof(auth)) {
        snprintf(err, err_sz, "URL host too long");
        return -1;
    }
    memcpy(auth, p, auth_len);
    auth[auth_len] = '\0';

    const char* colon = strrchr(auth, ':');
    if (colon && strchr(auth, ']') == NULL) {
        size_t hlen = (size_t)(colon - auth);
        const char* pstr = colon + 1;
        if (hlen == 0 || hlen >= host_sz || pstr[0] == '\0') {
            snprintf(err, err_sz, "invalid URL host or port");
            return -1;
        }
        unsigned long pnum = 0;
        for (const char* q = pstr; *q; q++) {
            if (!isdigit((unsigned char)*q)) {
                snprintf(err, err_sz, "invalid URL port");
                return -1;
            }
            pnum = pnum * 10UL + (unsigned long)(*q - '0');
            if (pnum > 65535UL) {
                snprintf(err, err_sz, "URL port out of range");
                return -1;
            }
        }
        if (pnum == 0) {
            snprintf(err, err_sz, "URL port out of range");
            return -1;
        }
        memcpy(host, auth, hlen);
        host[hlen] = '\0';
        int pn = snprintf(port, port_sz, "%s", pstr);
        if (pn <= 0 || (size_t)pn >= port_sz) {
            snprintf(err, err_sz, "URL port too long");
            return -1;
        }
    } else {
        int hn = snprintf(host, host_sz, "%s", auth);
        if (hn <= 0 || (size_t)hn >= host_sz) {
            snprintf(err, err_sz, "URL host too long");
            return -1;
        }
        snprintf(port, port_sz, "%s", *out_is_https ? "443" : "80");
    }

    int path_n = slash ? snprintf(path, path_sz, "%s", slash) : snprintf(path, path_sz, "/");
    if (path_n <= 0 || (size_t)path_n >= path_sz) {
        snprintf(err, err_sz, "URL path too long");
        return -1;
    }
    return 0;
}

static void set_socket_timeouts(int fd) {
    struct timeval tv;
    tv.tv_sec = HTTP_IO_TIMEOUT_SEC;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int wait_fd_ready(int fd, short events) {
    for (;;) {
        struct pollfd pfd = {.fd = fd, .events = events, .revents = 0};
        int rc = poll(&pfd, 1, HTTP_IO_TIMEOUT_MS);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (rc == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if ((pfd.revents & POLLNVAL) != 0) {
            errno = EBADF;
            return -1;
        }
        return 0;
    }
}

static SSL_CTX* get_shared_ssl_ctx(char* err, size_t err_sz) {
    struct stat st;
    if (stat(PKGD_CA_BUNDLE_PATH, &st) != 0) {
        snprintf(err, err_sz, "missing or invalid CA bundle at %s", PKGD_CA_BUNDLE_PATH);
        return NULL;
    }
    if (g_ssl_ctx != NULL && st.st_mtime == g_ca_mtime && st.st_size == g_ca_size) {
        return g_ssl_ctx;
    }

    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) {
        snprintf(err, err_sz, "SSL_CTX_new failed");
        return NULL;
    }
    if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1) {
        SSL_CTX_free(ctx);
        snprintf(err, err_sz, "SSL_CTX_set_min_proto_version failed");
        return NULL;
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    (void)SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_CLIENT);
    if (SSL_CTX_load_verify_locations(ctx, PKGD_CA_BUNDLE_PATH, NULL) != 1) {
        SSL_CTX_free(ctx);
        snprintf(err, err_sz, "failed loading CA bundle %s", PKGD_CA_BUNDLE_PATH);
        return NULL;
    }
    if (g_ssl_ctx) {
        ka_close();
        SSL_CTX_free(g_ssl_ctx);
    }
    g_ssl_ctx = ctx;
    g_ca_mtime = st.st_mtime;
    g_ca_size = st.st_size;
    return g_ssl_ctx;
}

static int tls_connect_fd(int fd, const char* host, SSL** out_ssl, char* err, size_t err_sz) {
    *out_ssl = NULL;
    SSL_CTX* ctx = get_shared_ssl_ctx(err, err_sz);
    if (!ctx) return -1;

    SSL* ssl = SSL_new(ctx);
    if (!ssl) {
        snprintf(err, err_sz, "SSL_new failed");
        return -1;
    }
    SSL_set_fd(ssl, fd);

    struct in_addr addr4;
    X509_VERIFY_PARAM* param = SSL_get0_param(ssl);
    if (!param) {
        SSL_free(ssl);
        snprintf(err, err_sz, "TLS verify param unavailable");
        return -1;
    }
    if (inet_pton(AF_INET, host, &addr4) == 1) {
        if (X509_VERIFY_PARAM_set1_ip_asc(param, host) != 1) {
            SSL_free(ssl);
            snprintf(err, err_sz, "TLS IP verification setup failed");
            return -1;
        }
    } else {
        (void)SSL_set_tlsext_host_name(ssl, host);
        X509_VERIFY_PARAM_set_hostflags(param, 0);
        if (X509_VERIFY_PARAM_set1_host(param, host, 0) != 1) {
            SSL_free(ssl);
            snprintf(err, err_sz, "TLS hostname verification setup failed");
            return -1;
        }
    }

    if (SSL_connect(ssl) != 1) {
        long vr = SSL_get_verify_result(ssl);
        if (vr != X509_V_OK) {
            if (vr == X509_V_ERR_CERT_HAS_EXPIRED || vr == X509_V_ERR_CERT_NOT_YET_VALID) {
                time_t now = time(NULL);
                struct tm tm_utc;
                char now_buf[32] = "unknown";
                if (gmtime_r(&now, &tm_utc) != NULL) {
                    strftime(now_buf, sizeof(now_buf), "%Y-%m-%d %H:%M:%S UTC", &tm_utc);
                }
                snprintf(err, err_sz, "TLS certificate verify failed (%s; system clock: %s)",
                         X509_verify_cert_error_string(vr), now_buf);
            } else {
                snprintf(err, err_sz, "TLS certificate verify failed (%s)", X509_verify_cert_error_string(vr));
            }
        } else {
            unsigned long e = ERR_get_error();
            char ebuf[128];
            ERR_error_string_n(e, ebuf, sizeof(ebuf));
            snprintf(err, err_sz, "TLS handshake failed: %s", e ? ebuf : "connection error");
        }
        SSL_free(ssl);
        return -1;
    }

    *out_ssl = ssl;
    return 0;
}

static int open_connection(int is_https,
                           const char* host,
                           const char* port,
                           int allow_ka,
                           int* out_fd,
                           SSL** out_ssl,
                           int* out_reused,
                           char* err,
                           size_t err_sz) {
    *out_fd = -1;
    *out_ssl = NULL;
    *out_reused = 0;

    if (allow_ka && ka_take(is_https, host, port, out_fd, out_ssl)) {
        *out_reused = 1;
        return 0;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = NULL;
    int grc = getaddrinfo(host, port, &hints, &res);
    if (grc != 0 || !res) {
        snprintf(err, err_sz, "DNS lookup failed for %s: %s", host, gai_strerror(grc));
        return -1;
    }

    int fd = -1;
    for (struct addrinfo* ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        set_socket_timeouts(fd);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(err, err_sz, "connect(%s:%s) failed: %s", host, port, strerror(errno));
        return -1;
    }

    SSL* ssl = NULL;
    if (is_https) {
        if (tls_connect_fd(fd, host, &ssl, err, err_sz) != 0) {
            close(fd);
            return -1;
        }
    }
    *out_fd = fd;
    *out_ssl = ssl;
    return 0;
}

static int transport_write_all(int fd, SSL* ssl, const char* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        if (wait_fd_ready(fd, POLLOUT) != 0) return -1;
        ssize_t w = 0;
        if (ssl) {
            int r = SSL_write(ssl, buf + off, (int)(len - off));
            if (r <= 0) {
                int se = SSL_get_error(ssl, r);
                if (se == SSL_ERROR_WANT_READ) {
                    if (wait_fd_ready(fd, POLLIN) != 0) return -1;
                    continue;
                }
                if (se == SSL_ERROR_WANT_WRITE) continue;
                return -1;
            }
            w = (ssize_t)r;
        } else {
            w = write(fd, buf + off, len - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            if (w == 0) return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

static ssize_t transport_read(int fd, SSL* ssl, uint8_t* buf, size_t cap, int* out_err) {
    *out_err = 0;
    if (ssl) {
        for (;;) {
            if (SSL_pending(ssl) <= 0) {
                if (wait_fd_ready(fd, POLLIN) != 0) {
                    *out_err = 1;
                    return -1;
                }
            }
            int r = SSL_read(ssl, buf, (int)cap);
            if (r > 0) return (ssize_t)r;
            int se = SSL_get_error(ssl, r);
            if (se == SSL_ERROR_ZERO_RETURN) return 0;
            if (se == SSL_ERROR_SYSCALL && errno == 0 && ERR_peek_error() == 0) return 0;
            if (se == SSL_ERROR_WANT_READ) continue;
            if (se == SSL_ERROR_WANT_WRITE) {
                if (wait_fd_ready(fd, POLLOUT) != 0) {
                    *out_err = 1;
                    return -1;
                }
                continue;
            }
            *out_err = 1;
            return -1;
        }
    }
    for (;;) {
        if (wait_fd_ready(fd, POLLIN) != 0) {
            *out_err = 1;
            return -1;
        }
        ssize_t n = read(fd, buf, cap);
        if (n < 0) {
            if (errno == EINTR) continue;
            *out_err = 1;
            return -1;
        }
        return n;
    }
}

typedef struct {
    int status;
    int chunked;
    int has_content_len;
    uint64_t content_len;
    int connection_close;
    size_t hdr_end_off; /* offset of first body byte inside hdr_buf */
} HttpRespMeta;

static int parse_u64_strict(const char* s, uint64_t* out_val) {
    while (*s == ' ' || *s == '\t') s++;
    if (!isdigit((unsigned char)*s)) return -1;
    errno = 0;
    char* endp = NULL;
    unsigned long long v = strtoull(s, &endp, 10);
    if (endp == s || errno == ERANGE) return -1;
    while (*endp == ' ' || *endp == '\t') endp++;
    if (*endp != '\0') return -1;
    *out_val = (uint64_t)v;
    return 0;
}

static int parse_chunk_size_hex(const char* line, uint64_t* out_sz) {
    char hexbuf[32];
    size_t hlen = strlen(line);
    const char* semi = strchr(line, ';');
    if (semi) hlen = (size_t)(semi - line);
    while (hlen > 0 && (line[hlen - 1] == ' ' || line[hlen - 1] == '\t')) hlen--;
    if (hlen == 0 || hlen >= sizeof(hexbuf)) return -1;
    if (!isxdigit((unsigned char)line[0])) return -1;
    memcpy(hexbuf, line, hlen);
    hexbuf[hlen] = '\0';
    errno = 0;
    char* endp = NULL;
    unsigned long long v = strtoull(hexbuf, &endp, 16);
    if (endp == hexbuf || *endp != '\0' || errno == ERANGE) return -1;
    *out_sz = (uint64_t)v;
    return 0;
}

static int read_http_response_headers(int fd,
                                      SSL* ssl,
                                      uint8_t* hdr_buf,
                                      size_t hdr_cap,
                                      size_t* out_total,
                                      HttpRespMeta* meta,
                                      char* redirect_url,
                                      size_t redirect_sz,
                                      char* err,
                                      size_t err_sz) {
    memset(meta, 0, sizeof(*meta));
    redirect_url[0] = '\0';
    size_t total = 0;
    uint8_t* sep = NULL;

    while (!sep) {
        if (total == hdr_cap) {
            snprintf(err, err_sz, "HTTP response headers too large");
            return -1;
        }
        int rerr = 0;
        ssize_t n = transport_read(fd, ssl, hdr_buf + total, hdr_cap - total, &rerr);
        if (n < 0) {
            snprintf(err, err_sz, "HTTP read failed: %s", rerr ? strerror(errno) : "TLS error");
            return -1;
        }
        if (n == 0) break;
        total += (size_t)n;
        for (size_t i = 0; i + 3 < total; i++) {
            if (hdr_buf[i] == '\r' && hdr_buf[i + 1] == '\n' &&
                hdr_buf[i + 2] == '\r' && hdr_buf[i + 3] == '\n') {
                sep = hdr_buf + i;
                break;
            }
        }
    }
    if (!sep) {
        snprintf(err, err_sz, "malformed HTTP response");
        return -1;
    }

    size_t hdr_len = (size_t)(sep - hdr_buf);
    char* hdrs = malloc(hdr_len + 1);
    if (!hdrs) {
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    memcpy(hdrs, hdr_buf, hdr_len);
    hdrs[hdr_len] = '\0';

    int http_minor = 0;
    if (strncmp(hdrs, "HTTP/1.1 ", 9) == 0) {
        http_minor = 1;
        meta->status = atoi(hdrs + 9);
    } else if (strncmp(hdrs, "HTTP/1.0 ", 9) == 0) {
        http_minor = 0;
        meta->status = atoi(hdrs + 9);
    } else {
        free(hdrs);
        snprintf(err, err_sz, "invalid HTTP status line");
        return -1;
    }
    meta->connection_close = (http_minor == 0) ? 1 : 0;

    char* line = strstr(hdrs, "\r\n");
    while (line) {
        line += 2;
        char* next = strstr(line, "\r\n");
        if (next) *next = '\0';
        if (strncasecmp(line, "Transfer-Encoding:", 18) == 0 &&
            strcasestr(line + 18, "chunked") != NULL) {
            meta->chunked = 1;
        } else if (strncasecmp(line, "Content-Length:", 15) == 0) {
            uint64_t cl = 0;
            if (parse_u64_strict(line + 15, &cl) != 0 ||
                (meta->has_content_len && meta->content_len != cl)) {
                free(hdrs);
                snprintf(err, err_sz, "invalid Content-Length header");
                return -1;
            }
            meta->has_content_len = 1;
            meta->content_len = cl;
        } else if (strncasecmp(line, "Connection:", 11) == 0) {
            if (strcasestr(line + 11, "close") != NULL) {
                meta->connection_close = 1;
            } else if (strcasestr(line + 11, "keep-alive") != NULL) {
                meta->connection_close = 0;
            }
        } else if (strncasecmp(line, "Location:", 9) == 0) {
            const char* v = line + 9;
            while (*v == ' ' || *v == '\t') v++;
            snprintf(redirect_url, redirect_sz, "%s", v);
        }
        line = next;
    }
    free(hdrs);

    meta->hdr_end_off = (size_t)(sep - hdr_buf) + 4U;
    *out_total = total;
    return 0;
}

typedef struct {
    int fd;
    SSL* ssl;
    const uint8_t* pre;
    size_t pre_len;
    size_t pre_off;
    uint8_t buf[65536];
    size_t buf_len;
    size_t buf_off;
    int eof;
} HttpFileReader;

static int hf_read_byte(HttpFileReader* r, uint8_t* out, int* out_err) {
    if (r->pre_off < r->pre_len) {
        *out = r->pre[r->pre_off++];
        return 1;
    }
    if (r->buf_off < r->buf_len) {
        *out = r->buf[r->buf_off++];
        return 1;
    }
    if (r->eof) return 0;
    int rerr = 0;
    ssize_t n = transport_read(r->fd, r->ssl, r->buf, sizeof(r->buf), &rerr);
    if (n < 0) {
        *out_err = rerr;
        return -1;
    }
    if (n == 0) {
        r->eof = 1;
        return 0;
    }
    r->buf_len = (size_t)n;
    r->buf_off = 1;
    *out = r->buf[0];
    return 1;
}

static int hf_read_chunk_trailers(HttpFileReader* r) {
    /* Consume optional trailer lines terminated by an empty CRLF line */
    for (;;) {
        size_t line_len = 0;
        for (;;) {
            uint8_t ch = 0;
            int rerr = 0;
            int rc = hf_read_byte(r, &ch, &rerr);
            if (rc <= 0) return -1;
            if (ch == '\n') break;
            if (ch != '\r') line_len++;
            if (line_len > 4096) return -1;
        }
        if (line_len == 0) return 0;
    }
}

static int decode_chunked_stream(HttpFileReader* r,
                                 uint8_t** out_buf,
                                 size_t* out_len,
                                 char* err,
                                 size_t err_sz) {
    size_t cap = 4096;
    size_t len = 0;
    uint8_t* out = malloc(cap);
    if (!out) {
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    for (;;) {
        char sz_line[64];
        size_t slen = 0;
        for (;;) {
            uint8_t ch = 0;
            int rerr = 0;
            int rc = hf_read_byte(r, &ch, &rerr);
            if (rc <= 0) {
                free(out);
                snprintf(err, err_sz, "truncated chunked HTTP header");
                return -1;
            }
            if (ch == '\n') break;
            if (ch != '\r') {
                if (slen + 1 >= sizeof(sz_line)) {
                    free(out);
                    snprintf(err, err_sz, "chunked HTTP header too long");
                    return -1;
                }
                sz_line[slen++] = (char)ch;
            }
        }
        sz_line[slen] = '\0';
        uint64_t chunk_sz = 0;
        if (parse_chunk_size_hex(sz_line, &chunk_sz) != 0) {
            free(out);
            snprintf(err, err_sz, "invalid chunked HTTP size");
            return -1;
        }
        if (chunk_sz == 0) {
            if (hf_read_chunk_trailers(r) != 0) {
                free(out);
                snprintf(err, err_sz, "malformed chunked HTTP trailer");
                return -1;
            }
            *out_buf = out;
            *out_len = len;
            return 0;
        }
        if (chunk_sz > HTTP_MAX_BODY || chunk_sz > (uint64_t)(HTTP_MAX_BODY - len)) {
            free(out);
            snprintf(err, err_sz, "chunked HTTP body exceeds limit");
            return -1;
        }
        size_t need = len + (size_t)chunk_sz;
        if (need > cap) {
            size_t ncap = cap;
            while (ncap < need) {
                if (ncap > HTTP_MAX_BODY / 2) {
                    ncap = HTTP_MAX_BODY;
                    break;
                }
                ncap *= 2;
            }
            uint8_t* nb = realloc(out, ncap);
            if (!nb) {
                free(out);
                snprintf(err, err_sz, "out of memory");
                return -1;
            }
            out = nb;
            cap = ncap;
        }
        size_t rem = (size_t)chunk_sz;
        while (rem > 0) {
            const uint8_t* src = NULL;
            size_t avail = 0;
            if (r->pre_off < r->pre_len) {
                avail = r->pre_len - r->pre_off;
                if (avail > rem) avail = rem;
                src = r->pre + r->pre_off;
                r->pre_off += avail;
            } else if (r->buf_off < r->buf_len) {
                avail = r->buf_len - r->buf_off;
                if (avail > rem) avail = rem;
                src = r->buf + r->buf_off;
                r->buf_off += avail;
            } else {
                int rerr = 0;
                ssize_t n = transport_read(r->fd, r->ssl, r->buf, sizeof(r->buf), &rerr);
                if (n <= 0) {
                    free(out);
                    snprintf(err, err_sz, "truncated chunked HTTP body");
                    return -1;
                }
                r->buf_len = (size_t)n;
                r->buf_off = 0;
                continue;
            }
            memcpy(out + len, src, avail);
            len += avail;
            rem -= avail;
        }
        uint8_t crlf[2];
        int rerr = 0;
        if (hf_read_byte(r, &crlf[0], &rerr) <= 0 ||
            hf_read_byte(r, &crlf[1], &rerr) <= 0 ||
            crlf[0] != '\r' || crlf[1] != '\n') {
            free(out);
            snprintf(err, err_sz, "malformed chunked HTTP delimiter");
            return -1;
        }
    }
}

static int http_get_once(const char* url,
                         uint8_t** out_buf,
                         size_t* out_len,
                         int* out_was_https,
                         char* redirect_url,
                         size_t redirect_sz,
                         char* err,
                         size_t err_sz) {
    int is_https = 0;
    char host[256], port[16], path[1024];
    if (parse_http_url(url, &is_https, host, sizeof(host), port, sizeof(port), path, sizeof(path), err, err_sz) != 0) {
        return -1;
    }
    *out_was_https = is_https;

    char req[1536];
    int rlen = snprintf(req,
                        sizeof(req),
                        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: silt-pkgd/0.1\r\nAccept: */*\r\nConnection: keep-alive\r\n\r\n",
                        path,
                        host);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
        snprintf(err, err_sz, "HTTP request too large");
        return -1;
    }

    int fd = -1;
    SSL* ssl = NULL;
    uint8_t hdr_buf[16384];
    size_t total = 0;
    HttpRespMeta meta;

    for (int attempt = 0; attempt < 2; attempt++) {
        int reused = 0;
        if (open_connection(is_https, host, port, attempt == 0, &fd, &ssl, &reused, err, err_sz) != 0) {
            return -1;
        }
        if (transport_write_all(fd, ssl, req, (size_t)rlen) != 0) {
            close_transport(fd, ssl);
            fd = -1;
            ssl = NULL;
            if (reused) continue;
            snprintf(err, err_sz, "HTTP request send failed");
            return -1;
        }
        if (read_http_response_headers(fd, ssl, hdr_buf, sizeof(hdr_buf), &total, &meta,
                                       redirect_url, redirect_sz, err, err_sz) != 0) {
            close_transport(fd, ssl);
            fd = -1;
            ssl = NULL;
            if (reused) continue;
            return -1;
        }
        break;
    }

    if (meta.status == 301 || meta.status == 302 || meta.status == 307 || meta.status == 308) {
        close_transport(fd, ssl);
        if (redirect_url[0] == '\0') {
            snprintf(err, err_sz, "HTTP redirect %d without Location", meta.status);
            return -1;
        }
        return 1;
    }
    if (meta.status != 200) {
        close_transport(fd, ssl);
        snprintf(err, err_sz, "HTTP %d fetching %s", meta.status, url);
        return -1;
    }

    const uint8_t* body_ptr = hdr_buf + meta.hdr_end_off;
    size_t body_avail = total - meta.hdr_end_off;
    int can_reuse = !meta.connection_close;

    if (meta.chunked) {
        HttpFileReader* reader = calloc(1, sizeof(HttpFileReader));
        if (!reader) {
            close_transport(fd, ssl);
            snprintf(err, err_sz, "out of memory");
            return -1;
        }
        reader->fd = fd;
        reader->ssl = ssl;
        reader->pre = body_ptr;
        reader->pre_len = body_avail;
        int rc = decode_chunked_stream(reader, out_buf, out_len, err, err_sz);
        int extra_buffered = (reader->pre_off < reader->pre_len || reader->buf_off < reader->buf_len);
        free(reader);
        if (rc != 0) {
            close_transport(fd, ssl);
            return -1;
        }
        if (can_reuse && !extra_buffered) ka_put(fd, ssl, is_https, host, port);
        else close_transport(fd, ssl);
        return 0;
    }

    if (meta.has_content_len) {
        if (meta.content_len > HTTP_MAX_BODY) {
            close_transport(fd, ssl);
            snprintf(err, err_sz, "HTTP response too large");
            return -1;
        }
        size_t clen = (size_t)meta.content_len;
        if (body_avail > clen) {
            /* Unexpected extra bytes past Content-Length; do not reuse connection */
            can_reuse = 0;
            body_avail = clen;
        }
        uint8_t* body = malloc(clen > 0 ? clen : 1);
        if (!body) {
            close_transport(fd, ssl);
            snprintf(err, err_sz, "out of memory");
            return -1;
        }
        size_t got = 0;
        if (body_avail > 0) {
            memcpy(body, body_ptr, body_avail);
            got = body_avail;
        }
        while (got < clen) {
            int rerr = 0;
            ssize_t n = transport_read(fd, ssl, body + got, clen - got, &rerr);
            if (n < 0) {
                free(body);
                close_transport(fd, ssl);
                snprintf(err, err_sz, "HTTP read failed: %s", rerr ? strerror(errno) : "TLS error");
                return -1;
            }
            if (n == 0) {
                free(body);
                close_transport(fd, ssl);
                snprintf(err, err_sz, "truncated HTTP body from %s", url);
                return -1;
            }
            got += (size_t)n;
        }
        if (can_reuse) ka_put(fd, ssl, is_https, host, port);
        else close_transport(fd, ssl);
        *out_buf = body;
        *out_len = clen;
        return 0;
    }

    /* Close-delimited body (no Content-Length and not chunked) */
    size_t cap = body_avail > 8192 ? body_avail : 8192;
    if (cap > HTTP_MAX_BODY) {
        close_transport(fd, ssl);
        snprintf(err, err_sz, "HTTP response too large");
        return -1;
    }
    uint8_t* body = malloc(cap);
    if (!body) {
        close_transport(fd, ssl);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    size_t got = body_avail;
    if (body_avail > 0) memcpy(body, body_ptr, body_avail);
    for (;;) {
        if (got == cap) {
            if (cap >= HTTP_MAX_BODY) {
                free(body);
                close_transport(fd, ssl);
                snprintf(err, err_sz, "HTTP response too large");
                return -1;
            }
            size_t ncap = (cap > HTTP_MAX_BODY / 2) ? HTTP_MAX_BODY : (cap * 2);
            uint8_t* nb = realloc(body, ncap);
            if (!nb) {
                free(body);
                close_transport(fd, ssl);
                snprintf(err, err_sz, "out of memory");
                return -1;
            }
            body = nb;
            cap = ncap;
        }
        int rerr = 0;
        ssize_t n = transport_read(fd, ssl, body + got, cap - got, &rerr);
        if (n < 0) {
            free(body);
            close_transport(fd, ssl);
            snprintf(err, err_sz, "HTTP read failed: %s", rerr ? strerror(errno) : "TLS error");
            return -1;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    close_transport(fd, ssl);
    *out_buf = body;
    *out_len = got;
    return 0;
}

int pkgd_http_get(const char* url, uint8_t** out_buf, size_t* out_len, char* err, size_t err_sz) {
    char cur[1024];
    int n = snprintf(cur, sizeof(cur), "%s", url ? url : "");
    if (n <= 0 || (size_t)n >= sizeof(cur)) {
        snprintf(err, err_sz, "URL too long");
        return -1;
    }
    for (int hop = 0; hop <= HTTP_MAX_REDIRECTS; hop++) {
        char next_url[1024];
        int was_https = 0;
        int rc = http_get_once(cur, out_buf, out_len, &was_https, next_url, sizeof(next_url), err, err_sz);
        if (rc <= 0) return rc;
        if (was_https && strncmp(next_url, "http://", 7) == 0) {
            snprintf(err, err_sz, "refusing HTTPS-to-HTTP downgrade redirect");
            return -1;
        }
        snprintf(cur, sizeof(cur), "%s", next_url);
    }
    snprintf(err, err_sz, "too many HTTP redirects");
    return -1;
}

static int write_all_fd(int fd, const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

static int stream_chunked_to_fd(HttpFileReader* r,
                                int out_fd,
                                uint64_t max_bytes,
                                char* err,
                                size_t err_sz) {
    uint8_t* wbuf = malloc(65536);
    if (!wbuf) {
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    size_t wfill = 0;
    uint64_t total_written = 0;
    int rc_out = 0;

    for (;;) {
        char sz_line[64];
        size_t slen = 0;
        for (;;) {
            uint8_t ch = 0;
            int rerr = 0;
            int rc = hf_read_byte(r, &ch, &rerr);
            if (rc <= 0) {
                snprintf(err, err_sz, "truncated chunked HTTP header");
                rc_out = -1;
                goto done;
            }
            if (ch == '\n') break;
            if (ch != '\r') {
                if (slen + 1 >= sizeof(sz_line)) {
                    snprintf(err, err_sz, "chunked HTTP header too long");
                    rc_out = -1;
                    goto done;
                }
                sz_line[slen++] = (char)ch;
            }
        }
        sz_line[slen] = '\0';
        uint64_t chunk_sz = 0;
        if (parse_chunk_size_hex(sz_line, &chunk_sz) != 0) {
            snprintf(err, err_sz, "invalid chunked HTTP size");
            rc_out = -1;
            goto done;
        }
        if (chunk_sz == 0) {
            if (hf_read_chunk_trailers(r) != 0) {
                snprintf(err, err_sz, "malformed chunked HTTP trailer");
                rc_out = -1;
                goto done;
            }
            break;
        }
        if (chunk_sz > max_bytes || total_written > max_bytes - chunk_sz) {
            snprintf(err, err_sz, "HTTP download exceeds maximum allowed size");
            rc_out = -1;
            goto done;
        }

        uint64_t rem = chunk_sz;
        while (rem > 0) {
            const uint8_t* src = NULL;
            size_t avail = 0;
            if (r->pre_off < r->pre_len) {
                avail = r->pre_len - r->pre_off;
                if ((uint64_t)avail > rem) avail = (size_t)rem;
                src = r->pre + r->pre_off;
                r->pre_off += avail;
            } else if (r->buf_off < r->buf_len) {
                avail = r->buf_len - r->buf_off;
                if ((uint64_t)avail > rem) avail = (size_t)rem;
                src = r->buf + r->buf_off;
                r->buf_off += avail;
            } else {
                int rerr = 0;
                ssize_t n = transport_read(r->fd, r->ssl, r->buf, sizeof(r->buf), &rerr);
                if (n <= 0) {
                    snprintf(err, err_sz, "truncated chunked HTTP body");
                    rc_out = -1;
                    goto done;
                }
                r->buf_len = (size_t)n;
                r->buf_off = 0;
                continue;
            }
            size_t off = 0;
            while (off < avail) {
                size_t room = 65536 - wfill;
                size_t take = avail - off;
                if (take > room) take = room;
                memcpy(wbuf + wfill, src + off, take);
                wfill += take;
                off += take;
                if (wfill == 65536) {
                    if (write_all_fd(out_fd, wbuf, wfill) != 0) {
                        snprintf(err, err_sz, "write failed");
                        rc_out = -1;
                        goto done;
                    }
                    wfill = 0;
                }
            }
            total_written += avail;
            rem -= avail;
        }
        uint8_t crlf[2];
        int rerr = 0;
        if (hf_read_byte(r, &crlf[0], &rerr) <= 0 ||
            hf_read_byte(r, &crlf[1], &rerr) <= 0 ||
            crlf[0] != '\r' || crlf[1] != '\n') {
            snprintf(err, err_sz, "malformed chunked HTTP trailer");
            rc_out = -1;
            goto done;
        }
    }
    if (wfill > 0 && write_all_fd(out_fd, wbuf, wfill) != 0) {
        snprintf(err, err_sz, "write failed");
        rc_out = -1;
    }
done:
    free(wbuf);
    return rc_out;
}

static int http_get_to_file_once(const char* url,
                                 const char* dst_path,
                                 uint64_t max_bytes,
                                 int* out_was_https,
                                 char* redirect_url,
                                 size_t redirect_sz,
                                 char* err,
                                 size_t err_sz) {
    int is_https = 0;
    char host[256];
    char port[16];
    char path[1024];
    *out_was_https = 0;
    if (parse_http_url(url, &is_https, host, sizeof(host), port, sizeof(port), path, sizeof(path), err, err_sz) != 0) {
        return -1;
    }
    *out_was_https = is_https;

    char req[1536];
    int rlen = snprintf(req,
                        sizeof(req),
                        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: silt-pkgd/0.1\r\nAccept: */*\r\nConnection: keep-alive\r\n\r\n",
                        path,
                        host);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
        snprintf(err, err_sz, "HTTP request too large");
        return -1;
    }

    int fd = -1;
    SSL* ssl = NULL;
    uint8_t hdr_buf[16384];
    size_t total = 0;
    HttpRespMeta meta;

    for (int attempt = 0; attempt < 2; attempt++) {
        int reused = 0;
        if (open_connection(is_https, host, port, attempt == 0, &fd, &ssl, &reused, err, err_sz) != 0) {
            return -1;
        }
        if (transport_write_all(fd, ssl, req, (size_t)rlen) != 0) {
            close_transport(fd, ssl);
            fd = -1;
            ssl = NULL;
            if (reused) continue;
            snprintf(err, err_sz, "HTTP request send failed");
            return -1;
        }
        if (read_http_response_headers(fd, ssl, hdr_buf, sizeof(hdr_buf), &total, &meta,
                                       redirect_url, redirect_sz, err, err_sz) != 0) {
            close_transport(fd, ssl);
            fd = -1;
            ssl = NULL;
            if (reused) continue;
            return -1;
        }
        break;
    }

    if (meta.status == 301 || meta.status == 302 || meta.status == 307 || meta.status == 308) {
        close_transport(fd, ssl);
        if (redirect_url[0] == '\0') {
            snprintf(err, err_sz, "HTTP redirect %d without Location", meta.status);
            return -1;
        }
        return 1;
    }
    if (meta.status != 200) {
        close_transport(fd, ssl);
        snprintf(err, err_sz, "HTTP %d fetching %s", meta.status, url);
        return -1;
    }
    if (!meta.chunked && meta.has_content_len && meta.content_len > max_bytes) {
        close_transport(fd, ssl);
        snprintf(err, err_sz, "HTTP download exceeds maximum allowed size");
        return -1;
    }

    int out_fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (out_fd < 0) {
        close_transport(fd, ssl);
        snprintf(err, err_sz, "cannot open %s for writing", dst_path);
        return -1;
    }

    const uint8_t* body_ptr = hdr_buf + meta.hdr_end_off;
    size_t body_avail = total - meta.hdr_end_off;
    int can_reuse = !meta.connection_close;
    int rc = 0;

    if (meta.chunked) {
        HttpFileReader* reader = calloc(1, sizeof(HttpFileReader));
        if (!reader) {
            snprintf(err, err_sz, "out of memory");
            rc = -1;
        } else {
            reader->fd = fd;
            reader->ssl = ssl;
            reader->pre = body_ptr;
            reader->pre_len = body_avail;
            rc = stream_chunked_to_fd(reader, out_fd, max_bytes, err, err_sz);
            if (reader->pre_off < reader->pre_len || reader->buf_off < reader->buf_len) {
                can_reuse = 0;
            }
            free(reader);
        }
    } else {
        uint64_t written = 0;
        size_t first_take = body_avail;
        if (meta.has_content_len && (uint64_t)first_take > meta.content_len) {
            first_take = (size_t)meta.content_len;
            can_reuse = 0;
        }
        if ((uint64_t)first_take > max_bytes) {
            snprintf(err, err_sz, "HTTP download exceeds maximum allowed size");
            rc = -1;
        }
        uint8_t* io_buf = (rc == 0) ? malloc(65536) : NULL;
        if (rc == 0 && !io_buf) {
            snprintf(err, err_sz, "out of memory");
            rc = -1;
        }
        if (rc == 0) {
            size_t buf_fill = 0;
            size_t pre_off = 0;
            while (pre_off < first_take) {
                size_t take = first_take - pre_off;
                if (take > 65536 - buf_fill) take = 65536 - buf_fill;
                memcpy(io_buf + buf_fill, body_ptr + pre_off, take);
                buf_fill += take;
                pre_off += take;
                if (buf_fill == 65536) {
                    if (write_all_fd(out_fd, io_buf, buf_fill) != 0) {
                        snprintf(err, err_sz, "write failed");
                        rc = -1;
                        break;
                    }
                    written += buf_fill;
                    buf_fill = 0;
                }
            }
            while (rc == 0 && (!meta.has_content_len || written + buf_fill < meta.content_len)) {
                size_t want = 65536 - buf_fill;
                if (meta.has_content_len) {
                    uint64_t rem = meta.content_len - (written + buf_fill);
                    if (rem < (uint64_t)want) want = (size_t)rem;
                } else {
                    if (written + buf_fill >= max_bytes) {
                        /* Check if server sends any extra byte past max_bytes */
                        uint8_t probe = 0;
                        int rerr = 0;
                        ssize_t pn = transport_read(fd, ssl, &probe, 1, &rerr);
                        if (pn < 0) {
                            snprintf(err, err_sz, "HTTP read failed: %s", rerr ? strerror(errno) : "TLS error");
                            rc = -1;
                        } else if (pn > 0) {
                            snprintf(err, err_sz, "HTTP download exceeds maximum allowed size");
                            rc = -1;
                        }
                        break;
                    }
                    uint64_t rem = max_bytes - (written + buf_fill);
                    if (rem < (uint64_t)want) want = (size_t)rem;
                }
                int rerr = 0;
                ssize_t n = transport_read(fd, ssl, io_buf + buf_fill, want, &rerr);
                if (n < 0) {
                    snprintf(err, err_sz, "HTTP read failed: %s", rerr ? strerror(errno) : "TLS error");
                    rc = -1;
                    break;
                }
                if (n == 0) break;
                buf_fill += (size_t)n;
                if (buf_fill == 65536) {
                    if (write_all_fd(out_fd, io_buf, buf_fill) != 0) {
                        snprintf(err, err_sz, "write failed");
                        rc = -1;
                        break;
                    }
                    written += buf_fill;
                    buf_fill = 0;
                }
            }
            if (rc == 0 && buf_fill > 0) {
                if (write_all_fd(out_fd, io_buf, buf_fill) != 0) {
                    snprintf(err, err_sz, "write failed");
                    rc = -1;
                } else {
                    written += buf_fill;
                }
            }
            free(io_buf);
        }
        if (rc == 0 && meta.has_content_len && written < meta.content_len) {
            snprintf(err, err_sz, "truncated HTTP body from %s", url);
            rc = -1;
        }
        if (!meta.has_content_len) {
            can_reuse = 0;
        }
    }

    close(out_fd);
    if (rc == 0 && can_reuse) {
        ka_put(fd, ssl, is_https, host, port);
    } else {
        close_transport(fd, ssl);
    }
    if (rc != 0) unlink(dst_path);
    return rc;
}

int pkgd_http_get_to_file_capped(const char* url,
                                 const char* dst_path,
                                 uint64_t max_bytes,
                                 char* err,
                                 size_t err_sz) {
    if (max_bytes == 0 || max_bytes > HTTP_MAX_STREAM_BODY) {
        max_bytes = HTTP_MAX_STREAM_BODY;
    }
    char cur[1024];
    int n = snprintf(cur, sizeof(cur), "%s", url ? url : "");
    if (n <= 0 || (size_t)n >= sizeof(cur)) {
        snprintf(err, err_sz, "URL too long");
        return -1;
    }
    for (int hop = 0; hop <= HTTP_MAX_REDIRECTS; hop++) {
        char next_url[1024];
        int was_https = 0;
        int rc = http_get_to_file_once(cur, dst_path, max_bytes, &was_https,
                                       next_url, sizeof(next_url), err, err_sz);
        if (rc <= 0) return rc;
        if (was_https && strncmp(next_url, "http://", 7) == 0) {
            snprintf(err, err_sz, "refusing HTTPS-to-HTTP downgrade redirect");
            return -1;
        }
        snprintf(cur, sizeof(cur), "%s", next_url);
    }
    snprintf(err, err_sz, "too many HTTP redirects");
    return -1;
}

int pkgd_http_get_to_file(const char* url, const char* dst_path, char* err, size_t err_sz) {
    return pkgd_http_get_to_file_capped(url, dst_path, HTTP_MAX_STREAM_BODY, err, err_sz);
}
