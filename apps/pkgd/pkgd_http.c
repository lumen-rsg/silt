#include "pkgd_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define HTTP_MAX_BODY (16U * 1024U * 1024U)
#define HTTP_MAX_REDIRECTS 3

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
    if (!url) {
        snprintf(err, err_sz, "empty URL");
        return -1;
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
        if (hlen == 0 || hlen >= host_sz) {
            snprintf(err, err_sz, "invalid URL host");
            return -1;
        }
        memcpy(host, auth, hlen);
        host[hlen] = '\0';
        snprintf(port, port_sz, "%s", colon + 1);
    } else {
        snprintf(host, host_sz, "%s", auth);
        snprintf(port, port_sz, "%s", *out_is_https ? "443" : "80");
    }
    if (slash) {
        snprintf(path, path_sz, "%s", slash);
    } else {
        snprintf(path, path_sz, "/");
    }
    return 0;
}

static int transport_write_all(int fd, SSL* ssl, const char* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = 0;
        if (ssl) {
            int r = SSL_write(ssl, buf + off, (int)(len - off));
            if (r <= 0) {
                int se = SSL_get_error(ssl, r);
                if (se == SSL_ERROR_WANT_READ || se == SSL_ERROR_WANT_WRITE) continue;
                return -1;
            }
            w = (ssize_t)r;
        } else {
            w = write(fd, buf + off, len - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
        }
        off += (size_t)w;
    }
    return 0;
}

static ssize_t transport_read(int fd, SSL* ssl, uint8_t* buf, size_t cap, int* out_err) {
    *out_err = 0;
    if (ssl) {
        for (;;) {
            int r = SSL_read(ssl, buf, (int)cap);
            if (r > 0) return (ssize_t)r;
            int se = SSL_get_error(ssl, r);
            if (se == SSL_ERROR_ZERO_RETURN) return 0;
            if (se == SSL_ERROR_SYSCALL && errno == 0 && ERR_peek_error() == 0) return 0;
            if (se == SSL_ERROR_WANT_READ || se == SSL_ERROR_WANT_WRITE) continue;
            *out_err = 1;
            return -1;
        }
    }
    for (;;) {
        ssize_t n = read(fd, buf, cap);
        if (n < 0) {
            if (errno == EINTR) continue;
            *out_err = 1;
            return -1;
        }
        return n;
    }
}

static int decode_chunked(const uint8_t* src, size_t src_len, uint8_t** out_buf, size_t* out_len) {
    size_t cap = 4096;
    size_t len = 0;
    uint8_t* out = malloc(cap);
    if (!out) return -1;
    size_t off = 0;
    while (off < src_len) {
        size_t line_start = off;
        while (off + 1 < src_len && !(src[off] == '\r' && src[off + 1] == '\n')) off++;
        if (off + 1 >= src_len) {
            free(out);
            return -1;
        }
        char hexbuf[32];
        size_t hlen = off - line_start;
        if (hlen == 0 || hlen >= sizeof(hexbuf)) {
            free(out);
            return -1;
        }
        memcpy(hexbuf, src + line_start, hlen);
        hexbuf[hlen] = '\0';
        char* semi = strchr(hexbuf, ';');
        if (semi) *semi = '\0';
        unsigned long chunk_sz = strtoul(hexbuf, NULL, 16);
        off += 2;
        if (chunk_sz == 0) {
            *out_buf = out;
            *out_len = len;
            return 0;
        }
        if (off + chunk_sz + 2 > src_len || len + chunk_sz > HTTP_MAX_BODY) {
            free(out);
            return -1;
        }
        if (len + chunk_sz > cap) {
            while (cap < len + chunk_sz) cap *= 2;
            uint8_t* nb = realloc(out, cap);
            if (!nb) {
                free(out);
                return -1;
            }
            out = nb;
        }
        memcpy(out + len, src + off, chunk_sz);
        len += chunk_sz;
        off += chunk_sz + 2;
    }
    free(out);
    return -1;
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
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(err, err_sz, "connect(%s:%s) failed: %s", host, port, strerror(errno));
        return -1;
    }

    SSL_CTX* ctx = NULL;
    SSL* ssl = NULL;
    if (is_https) {
        ctx = SSL_CTX_new(TLS_client_method());
        if (!ctx) {
            close(fd);
            snprintf(err, err_sz, "SSL_CTX_new failed");
            return -1;
        }
        SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
        if (SSL_CTX_load_verify_locations(ctx, PKGD_CA_BUNDLE_PATH, NULL) != 1) {
            SSL_CTX_free(ctx);
            close(fd);
            snprintf(err, err_sz, "failed loading CA bundle %s", PKGD_CA_BUNDLE_PATH);
            return -1;
        }
        ssl = SSL_new(ctx);
        if (!ssl) {
            SSL_CTX_free(ctx);
            close(fd);
            snprintf(err, err_sz, "SSL_new failed");
            return -1;
        }
        SSL_set_fd(ssl, fd);

        struct in_addr addr4;
        X509_VERIFY_PARAM* param = SSL_get0_param(ssl);
        if (inet_pton(AF_INET, host, &addr4) == 1) {
            X509_VERIFY_PARAM_set1_ip_asc(param, host);
        } else {
            SSL_set_tlsext_host_name(ssl, host);
            X509_VERIFY_PARAM_set1_host(param, host, 0);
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
            SSL_CTX_free(ctx);
            close(fd);
            return -1;
        }
    }

    char req[1536];
    int rlen = snprintf(req,
                        sizeof(req),
                        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: silt-pkgd/0.1\r\nAccept: */*\r\nConnection: close\r\n\r\n",
                        path,
                        host);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req) || transport_write_all(fd, ssl, req, (size_t)rlen) != 0) {
        if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
        if (ctx) SSL_CTX_free(ctx);
        close(fd);
        snprintf(err, err_sz, "HTTP request send failed");
        return -1;
    }

    size_t cap = 8192;
    size_t total = 0;
    uint8_t* raw = malloc(cap);
    if (!raw) {
        if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
        if (ctx) SSL_CTX_free(ctx);
        close(fd);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    for (;;) {
        if (total == cap) {
            if (cap >= HTTP_MAX_BODY + 65536U) {
                free(raw);
                if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
                if (ctx) SSL_CTX_free(ctx);
                close(fd);
                snprintf(err, err_sz, "HTTP response too large");
                return -1;
            }
            cap *= 2;
            uint8_t* nb = realloc(raw, cap);
            if (!nb) {
                free(raw);
                if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
                if (ctx) SSL_CTX_free(ctx);
                close(fd);
                snprintf(err, err_sz, "out of memory");
                return -1;
            }
            raw = nb;
        }
        int rerr = 0;
        ssize_t n = transport_read(fd, ssl, raw + total, cap - total, &rerr);
        if (n < 0) {
            free(raw);
            if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
            if (ctx) SSL_CTX_free(ctx);
            close(fd);
            snprintf(err, err_sz, "HTTP read failed: %s", rerr ? strerror(errno) : "TLS error");
            return -1;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    if (ssl) {
        SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    if (ctx) SSL_CTX_free(ctx);
    close(fd);

    uint8_t* sep = NULL;
    for (size_t i = 0; i + 3 < total; i++) {
        if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
            sep = raw + i;
            break;
        }
    }
    if (!sep) {
        free(raw);
        snprintf(err, err_sz, "malformed HTTP response from %s", url);
        return -1;
    }

    size_t hdr_len = (size_t)(sep - raw);
    char* hdrs = malloc(hdr_len + 1);
    if (!hdrs) {
        free(raw);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    memcpy(hdrs, raw, hdr_len);
    hdrs[hdr_len] = '\0';

    int status = 0;
    char* sp = strchr(hdrs, ' ');
    if (sp) status = atoi(sp + 1);

    int chunked = 0;
    long content_len = -1;
    redirect_url[0] = '\0';

    char* line = strstr(hdrs, "\r\n");
    while (line) {
        line += 2;
        char* next = strstr(line, "\r\n");
        if (next) *next = '\0';
        if (strncasecmp(line, "Transfer-Encoding:", 18) == 0 && strcasestr(line + 18, "chunked") != NULL) {
            chunked = 1;
        } else if (strncasecmp(line, "Content-Length:", 15) == 0) {
            content_len = atol(line + 15);
        } else if (strncasecmp(line, "Location:", 9) == 0) {
            const char* v = line + 9;
            while (*v == ' ' || *v == '\t') v++;
            snprintf(redirect_url, redirect_sz, "%s", v);
        }
        line = next;
    }
    free(hdrs);

    if (status == 301 || status == 302 || status == 307 || status == 308) {
        free(raw);
        if (redirect_url[0] == '\0') {
            snprintf(err, err_sz, "HTTP redirect %d without Location", status);
            return -1;
        }
        return 1;
    }
    if (status != 200) {
        free(raw);
        snprintf(err, err_sz, "HTTP %d fetching %s", status, url);
        return -1;
    }

    const uint8_t* body_ptr = sep + 4;
    size_t body_avail = total - (size_t)(body_ptr - raw);

    if (chunked) {
        int rc = decode_chunked(body_ptr, body_avail, out_buf, out_len);
        free(raw);
        if (rc != 0) {
            snprintf(err, err_sz, "invalid chunked HTTP body");
            return -1;
        }
        return 0;
    }

    size_t final_len = (content_len >= 0 && (size_t)content_len <= body_avail) ? (size_t)content_len : body_avail;
    uint8_t* body = malloc(final_len > 0 ? final_len : 1);
    if (!body) {
        free(raw);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    if (final_len > 0) memcpy(body, body_ptr, final_len);
    free(raw);
    *out_buf = body;
    *out_len = final_len;
    return 0;
}

int pkgd_http_get(const char* url, uint8_t** out_buf, size_t* out_len, char* err, size_t err_sz) {
    char cur[1024];
    snprintf(cur, sizeof(cur), "%s", url);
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
        off += (size_t)w;
    }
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

static int stream_chunked_to_fd(HttpFileReader* r, int out_fd, char* err, size_t err_sz) {
    uint8_t* wbuf = malloc(65536);
    if (!wbuf) {
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    size_t wfill = 0;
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
            if (ch != '\r' && slen + 1 < sizeof(sz_line)) {
                sz_line[slen++] = (char)ch;
            }
        }
        sz_line[slen] = '\0';
        size_t chunk_sz = (size_t)strtoul(sz_line, NULL, 16);
        if (chunk_sz == 0) break;

        size_t rem = chunk_sz;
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
            rem -= avail;
        }
        uint8_t crlf[2];
        int rerr = 0;
        if (hf_read_byte(r, &crlf[0], &rerr) <= 0 || hf_read_byte(r, &crlf[1], &rerr) <= 0) {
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

    struct addrinfo hints = {0};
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
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(err, err_sz, "connect(%s:%s) failed: %s", host, port, strerror(errno));
        return -1;
    }

    SSL_CTX* ctx = NULL;
    SSL* ssl = NULL;
    if (is_https) {
        ctx = SSL_CTX_new(TLS_client_method());
        if (!ctx) {
            close(fd);
            snprintf(err, err_sz, "SSL_CTX_new failed");
            return -1;
        }
        if (access(PKGD_CA_BUNDLE_PATH, R_OK) != 0 ||
            SSL_CTX_load_verify_locations(ctx, PKGD_CA_BUNDLE_PATH, NULL) != 1) {
            SSL_CTX_free(ctx);
            close(fd);
            snprintf(err, err_sz, "missing or invalid CA bundle at %s", PKGD_CA_BUNDLE_PATH);
            return -1;
        }
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
        ssl = SSL_new(ctx);
        if (!ssl) {
            SSL_CTX_free(ctx);
            close(fd);
            snprintf(err, err_sz, "SSL_new failed");
            return -1;
        }
        SSL_set_fd(ssl, fd);
        SSL_set_tlsext_host_name(ssl, host);
        X509_VERIFY_PARAM* param = SSL_get0_param(ssl);
        if (param) {
            X509_VERIFY_PARAM_set_hostflags(param, 0);
            X509_VERIFY_PARAM_set1_host(param, host, 0);
        }
        if (SSL_connect(ssl) != 1) {
            snprintf(err, err_sz, "TLS handshake failed");
            SSL_free(ssl);
            SSL_CTX_free(ctx);
            close(fd);
            return -1;
        }
    }

    char req[1536];
    int rlen = snprintf(req,
                        sizeof(req),
                        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: silt-pkgd/0.1\r\nAccept: */*\r\nConnection: close\r\n\r\n",
                        path,
                        host);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req) || transport_write_all(fd, ssl, req, (size_t)rlen) != 0) {
        if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
        if (ctx) SSL_CTX_free(ctx);
        close(fd);
        snprintf(err, err_sz, "HTTP request send failed");
        return -1;
    }

    uint8_t hdr_buf[16384];
    size_t total = 0;
    uint8_t* sep = NULL;
    while (!sep) {
        if (total == sizeof(hdr_buf)) {
            if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
            if (ctx) SSL_CTX_free(ctx);
            close(fd);
            snprintf(err, err_sz, "HTTP response headers too large");
            return -1;
        }
        int rerr = 0;
        ssize_t n = transport_read(fd, ssl, hdr_buf + total, sizeof(hdr_buf) - total, &rerr);
        if (n < 0) {
            if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
            if (ctx) SSL_CTX_free(ctx);
            close(fd);
            snprintf(err, err_sz, "HTTP read failed: %s", rerr ? strerror(errno) : "TLS error");
            return -1;
        }
        if (n == 0) break;
        total += (size_t)n;
        for (size_t i = 0; i + 3 < total; i++) {
            if (hdr_buf[i] == '\r' && hdr_buf[i + 1] == '\n' && hdr_buf[i + 2] == '\r' && hdr_buf[i + 3] == '\n') {
                sep = hdr_buf + i;
                break;
            }
        }
    }
    if (!sep) {
        if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
        if (ctx) SSL_CTX_free(ctx);
        close(fd);
        snprintf(err, err_sz, "malformed HTTP response from %s", url);
        return -1;
    }

    size_t hdr_len = (size_t)(sep - hdr_buf);
    char* hdrs = malloc(hdr_len + 1);
    if (!hdrs) {
        if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
        if (ctx) SSL_CTX_free(ctx);
        close(fd);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    memcpy(hdrs, hdr_buf, hdr_len);
    hdrs[hdr_len] = '\0';

    int status = 0;
    char* sp = strchr(hdrs, ' ');
    if (sp) status = atoi(sp + 1);

    int chunked = 0;
    long content_len = -1;
    redirect_url[0] = '\0';

    char* line = strstr(hdrs, "\r\n");
    while (line) {
        line += 2;
        char* next = strstr(line, "\r\n");
        if (next) *next = '\0';
        if (strncasecmp(line, "Transfer-Encoding:", 18) == 0 && strcasestr(line + 18, "chunked") != NULL) {
            chunked = 1;
        } else if (strncasecmp(line, "Content-Length:", 15) == 0) {
            content_len = atol(line + 15);
        } else if (strncasecmp(line, "Location:", 9) == 0) {
            const char* v = line + 9;
            while (*v == ' ' || *v == '\t') v++;
            snprintf(redirect_url, redirect_sz, "%s", v);
        }
        line = next;
    }
    free(hdrs);

    if (status == 301 || status == 302 || status == 307 || status == 308) {
        if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
        if (ctx) SSL_CTX_free(ctx);
        close(fd);
        if (redirect_url[0] == '\0') {
            snprintf(err, err_sz, "HTTP redirect %d without Location", status);
            return -1;
        }
        return 1;
    }
    if (status != 200) {
        if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
        if (ctx) SSL_CTX_free(ctx);
        close(fd);
        snprintf(err, err_sz, "HTTP %d fetching %s", status, url);
        return -1;
    }

    int out_fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) {
        if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
        if (ctx) SSL_CTX_free(ctx);
        close(fd);
        snprintf(err, err_sz, "cannot open %s for writing", dst_path);
        return -1;
    }

    const uint8_t* body_ptr = sep + 4;
    size_t body_avail = total - (size_t)(body_ptr - hdr_buf);
    int rc = 0;
    if (chunked) {
        HttpFileReader* reader = calloc(1, sizeof(HttpFileReader));
        if (!reader) {
            snprintf(err, err_sz, "out of memory");
            rc = -1;
        } else {
            reader->fd = fd;
            reader->ssl = ssl;
            reader->pre = body_ptr;
            reader->pre_len = body_avail;
            rc = stream_chunked_to_fd(reader, out_fd, err, err_sz);
            free(reader);
        }
    } else {
        size_t written = 0;
        size_t first_take = body_avail;
        if (content_len >= 0 && first_take > (size_t)content_len) {
            first_take = (size_t)content_len;
        }
        uint8_t* io_buf = malloc(65536);
        if (!io_buf) {
            snprintf(err, err_sz, "out of memory");
            rc = -1;
        } else {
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
            while (rc == 0 && (content_len < 0 || written + buf_fill < (size_t)content_len)) {
                size_t want = 65536 - buf_fill;
                if (content_len >= 0) {
                    size_t rem = (size_t)content_len - (written + buf_fill);
                    if (rem < want) want = rem;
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
        if (rc == 0 && content_len >= 0 && written < (size_t)content_len) {
            snprintf(err, err_sz, "truncated HTTP body from %s", url);
            rc = -1;
        }
    }

    close(out_fd);
    if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
    if (ctx) SSL_CTX_free(ctx);
    close(fd);
    if (rc != 0) unlink(dst_path);
    return rc;
}

int pkgd_http_get_to_file(const char* url, const char* dst_path, char* err, size_t err_sz) {
    char cur[1024];
    snprintf(cur, sizeof(cur), "%s", url);
    for (int hop = 0; hop <= HTTP_MAX_REDIRECTS; hop++) {
        char next_url[1024];
        int was_https = 0;
        int rc = http_get_to_file_once(cur, dst_path, &was_https, next_url, sizeof(next_url), err, err_sz);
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
