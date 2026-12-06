#include "pkgd_internal.h"

#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define HTTP_MAX_BODY (16U * 1024U * 1024U)
#define HTTP_MAX_REDIRECTS 3

static int parse_http_url(const char* url,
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
    if (strncmp(url, "https://", 8) == 0) {
        snprintf(err, err_sz, "HTTPS URLs are not supported yet (use http://): %s", url);
        return -1;
    }
    if (strncmp(url, "http://", 7) != 0) {
        snprintf(err, err_sz, "unsupported URL scheme: %s", url);
        return -1;
    }
    const char* p = url + 7;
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
        snprintf(port, port_sz, "80");
    }
    if (slash) {
        snprintf(path, path_sz, "%s", slash);
    } else {
        snprintf(path, path_sz, "/");
    }
    return 0;
}

static int write_all(int fd, const char* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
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
                         char* redirect_url,
                         size_t redirect_sz,
                         char* err,
                         size_t err_sz) {
    char host[256], port[16], path[1024];
    if (parse_http_url(url, host, sizeof(host), port, sizeof(port), path, sizeof(path), err, err_sz) != 0) {
        return -1;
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
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(err, err_sz, "connect(%s:%s) failed: %s", host, port, strerror(errno));
        return -1;
    }

    char req[1536];
    int rlen = snprintf(req,
                        sizeof(req),
                        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: silt-pkgd/0.1\r\nAccept: */*\r\nConnection: close\r\n\r\n",
                        path,
                        host);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req) || write_all(fd, req, (size_t)rlen) != 0) {
        close(fd);
        snprintf(err, err_sz, "HTTP request send failed");
        return -1;
    }

    size_t cap = 8192;
    size_t total = 0;
    uint8_t* raw = malloc(cap);
    if (!raw) {
        close(fd);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    for (;;) {
        if (total == cap) {
            if (cap >= HTTP_MAX_BODY + 65536U) {
                free(raw);
                close(fd);
                snprintf(err, err_sz, "HTTP response too large");
                return -1;
            }
            cap *= 2;
            uint8_t* nb = realloc(raw, cap);
            if (!nb) {
                free(raw);
                close(fd);
                snprintf(err, err_sz, "out of memory");
                return -1;
            }
            raw = nb;
        }
        ssize_t n = read(fd, raw + total, cap - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(raw);
            close(fd);
            snprintf(err, err_sz, "HTTP read failed: %s", strerror(errno));
            return -1;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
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
        return 1; /* redirect */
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
        int rc = http_get_once(cur, out_buf, out_len, next_url, sizeof(next_url), err, err_sz);
        if (rc <= 0) return rc;
        snprintf(cur, sizeof(cur), "%s", next_url);
    }
    snprintf(err, err_sz, "too many HTTP redirects");
    return -1;
}
