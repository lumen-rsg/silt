#include "libneva.h"
#include "dns-helpers.h"
#include "inet-helpers.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

static int parse_port(const char* service, const struct addrinfo* hints,
                      uint16_t* port_out) {
    if (!service || *service == '\0') {
        *port_out = 0;
        return 0;
    }
    int all_digits = 1;
    uint32_t val = 0;
    for (const char* p = service; *p; p++) {
        if (*p < '0' || *p > '9') {
            all_digits = 0;
            break;
        }
        val = val * 10U + (uint32_t)(*p - '0');
        if (val > 65535U) return EAI_SERVICE;
    }
    if (all_digits) {
        *port_out = (uint16_t)val;
        return 0;
    }
    if (hints && (hints->ai_flags & AI_NUMERICSERV)) return EAI_NONAME;
    if (strcmp(service, "ssh") == 0) { *port_out = 22; return 0; }
    if (strcmp(service, "domain") == 0) { *port_out = 53; return 0; }
    if (strcmp(service, "http") == 0) { *port_out = 80; return 0; }
    if (strcmp(service, "https") == 0) { *port_out = 443; return 0; }
    return EAI_SERVICE;
}

static uint32_t tcpip_dns_ip(void) {
    NevaStartupHandleV1 record;
    if (neva_startup_find("tcpip", &record) != NEVA_STATUS_OK) return 0;
    NevaServiceResult resolved = sys_service_call(
        record.handle, SERVICE_ACTIVATION_RPC_RESOLVE, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    if (resolved.status != NEVA_STATUS_OK || !resolved.handle) return 0;
    uint32_t dns = (uint32_t)sys_ipc_call(resolved.handle, TCPIP_GETDNS, 0, 0, 0);
    (void)sys_handle_close(resolved.handle);
    return dns;
}

static int dns_resolve_ipv4(const char* node, uint32_t* ips, size_t max_ips,
                            size_t* count_out) {
    uint32_t dns_ip = tcpip_dns_ip();
    if (!dns_ip) return EAI_AGAIN;

    uint8_t query[512];
    size_t qlen = 0;
    uint16_t txid = 0;
    if (getentropy(&txid, sizeof(txid)) < 0) {
        return EAI_FAIL;
    }
    if (silt_dns_build_query(node, txid, query, sizeof(query), &qlen) < 0) {
        return EAI_NONAME;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return EAI_SYSTEM;

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    dst.sin_addr.s_addr = htonl(dns_ip);

    int rc = EAI_AGAIN;
    for (int attempt = 0; attempt < 2 && rc != 0; attempt++) {
        if (sendto(fd, query, qlen, 0, (const struct sockaddr*)&dst, sizeof(dst))
            != (ssize_t)qlen) {
            break;
        }
        for (int tries = 0; tries < 4; tries++) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            if (poll(&pfd, 1, 1000) != 1 || !(pfd.revents & POLLIN)) break;
            uint8_t resp[512];
            struct sockaddr_in from;
            memset(&from, 0, sizeof(from));
            socklen_t flen = sizeof(from);
            ssize_t rlen = recvfrom(fd, resp, sizeof(resp), 0,
                                    (struct sockaddr*)&from, &flen);
            if (rlen <= 0 || flen < (socklen_t)sizeof(from)
                || from.sin_family != AF_INET
                || from.sin_addr.s_addr != dst.sin_addr.s_addr
                || from.sin_port != dst.sin_port) {
                continue;
            }
            if (silt_dns_parse_response_checked(
                    resp, (size_t)rlen, txid, query + 12U, qlen - 12U,
                    ips, max_ips, count_out) == 0) {
                rc = 0;
                break;
            }
        }
    }
    close(fd);
    return rc;
}

int getaddrinfo(const char* node, const char* service,
                const struct addrinfo* hints, struct addrinfo** res) {
    if (!res) return EAI_FAIL;
    *res = NULL;
    if (!node && !service) return EAI_NONAME;

    int family = hints ? hints->ai_family : AF_UNSPEC;
    int socktype = hints ? hints->ai_socktype : 0;
    int protocol = hints ? hints->ai_protocol : 0;
    int flags = hints ? hints->ai_flags : 0;

    if (family != AF_UNSPEC && family != AF_INET) return EAI_FAMILY;
    if (socktype != 0 && socktype != SOCK_STREAM && socktype != SOCK_DGRAM) {
        return EAI_SOCKTYPE;
    }
    if (socktype == 0) socktype = SOCK_STREAM;
    if (protocol == 0) {
        protocol = (socktype == SOCK_DGRAM) ? IPPROTO_UDP : IPPROTO_TCP;
    }

    uint16_t port = 0;
    int port_rc = parse_port(service, hints, &port);
    if (port_rc != 0) return port_rc;

    uint32_t ips[4];
    size_t count = 0;
    if (!node) {
        ips[0] = (flags & AI_PASSIVE) ? INADDR_ANY : INADDR_LOOPBACK;
        count = 1;
    } else if (silt_parse_ipv4(node, &ips[0])) {
        count = 1;
    } else if (flags & AI_NUMERICHOST) {
        return EAI_NONAME;
    } else if (strcmp(node, "localhost") == 0) {
        ips[0] = INADDR_LOOPBACK;
        count = 1;
    } else {
        int dns_rc = dns_resolve_ipv4(node, ips, 4, &count);
        if (dns_rc != 0) return dns_rc;
    }

    struct addrinfo* head = NULL;
    struct addrinfo* tail = NULL;
    for (size_t i = 0; i < count; i++) {
        size_t canon_len = (flags & AI_CANONNAME) && node ? strlen(node) + 1U : 0;
        struct addrinfo* ai = malloc(sizeof(struct addrinfo)
                                     + sizeof(struct sockaddr_in) + canon_len);
        if (!ai) {
            freeaddrinfo(head);
            return EAI_MEMORY;
        }
        memset(ai, 0, sizeof(struct addrinfo) + sizeof(struct sockaddr_in) + canon_len);
        struct sockaddr_in* sin = (struct sockaddr_in*)(ai + 1);
        sin->sin_family = AF_INET;
        sin->sin_port = htons(port);
        sin->sin_addr.s_addr = htonl(ips[i]);

        ai->ai_family = AF_INET;
        ai->ai_socktype = socktype;
        ai->ai_protocol = protocol;
        ai->ai_addrlen = sizeof(struct sockaddr_in);
        ai->ai_addr = (struct sockaddr*)sin;
        if (canon_len > 0) {
            char* cname = (char*)(sin + 1);
            memcpy(cname, node, canon_len);
            ai->ai_canonname = cname;
        }
        if (!head) head = ai;
        else tail->ai_next = ai;
        tail = ai;
    }
    *res = head;
    return 0;
}

void freeaddrinfo(struct addrinfo* res) {
    while (res) {
        struct addrinfo* next = res->ai_next;
        free(res);
        res = next;
    }
}

const char* gai_strerror(int errcode) {
    switch (errcode) {
    case 0:            return "Success";
    case EAI_AGAIN:    return "Temporary failure in name resolution";
    case EAI_BADFLAGS: return "Invalid value for ai_flags";
    case EAI_FAIL:     return "Non-recoverable failure in name resolution";
    case EAI_FAMILY:   return "ai_family not supported";
    case EAI_MEMORY:   return "Memory allocation failure";
    case EAI_NONAME:   return "Name or service not known";
    case EAI_SERVICE:  return "Servname not supported for ai_socktype";
    case EAI_SOCKTYPE: return "ai_socktype not supported";
    case EAI_SYSTEM:   return "System error";
    default:           return "Unknown error";
    }
}

int getnameinfo(const struct sockaddr* addr, socklen_t addrlen,
                char* host, socklen_t hostlen,
                char* serv, socklen_t servlen, int flags) {
    (void)flags;
    if (!addr || addrlen < sizeof(struct sockaddr_in)) return EAI_FAMILY;
    const struct sockaddr_in* sin = (const struct sockaddr_in*)addr;
    if (sin->sin_family != AF_INET) return EAI_FAMILY;

    if (host && hostlen > 0) {
        if (!silt_format_ipv4(ntohl(sin->sin_addr.s_addr), host, hostlen)) {
            return EAI_MEMORY;
        }
    }
    if (serv && servlen > 0) {
        uint16_t port = ntohs(sin->sin_port);
        char rev[8];
        size_t digits = 0;
        do {
            rev[digits++] = (char)('0' + (port % 10U));
            port /= 10U;
        } while (port > 0);
        if (digits + 1U > servlen) return EAI_MEMORY;
        for (size_t i = 0; i < digits; i++) serv[i] = rev[digits - 1U - i];
        serv[digits] = '\0';
    }
    return 0;
}

struct servent* getservbyname(const char* name, const char* proto) {
    static struct servent s;
    static char s_name[16];
    static char s_proto[8];
    static char* s_aliases[1] = { NULL };
    if (!name) return NULL;
    uint16_t port = 0;
    if (strcmp(name, "ssh") == 0) port = 22;
    else if (strcmp(name, "domain") == 0) port = 53;
    else if (strcmp(name, "http") == 0) port = 80;
    else if (strcmp(name, "https") == 0) port = 443;
    else return NULL;

    const char* use_proto = proto ? proto : "tcp";
    size_t name_len = strlen(name);
    size_t proto_len = strlen(use_proto);
    if (name_len >= sizeof(s_name) || proto_len >= sizeof(s_proto)) {
        return NULL;
    }
    memcpy(s_name, name, name_len + 1U);
    memcpy(s_proto, use_proto, proto_len + 1U);
    s.s_name = s_name;
    s.s_aliases = s_aliases;
    s.s_port = htons(port);
    s.s_proto = s_proto;
    return &s;
}

struct hostent* gethostbyname(const char* name) {
    static struct hostent h;
    static char h_name[256];
    static struct in_addr addr;
    static char* addr_list[2] = { (char*)&addr, NULL };
    static char* aliases[1] = { NULL };
    if (!name) return NULL;
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    struct addrinfo* res = NULL;
    if (getaddrinfo(name, NULL, &hints, &res) != 0 || !res) return NULL;
    const struct sockaddr_in* sin = (const struct sockaddr_in*)res->ai_addr;
    addr = sin->sin_addr;
    freeaddrinfo(res);
    size_t nlen = strlen(name);
    if (nlen >= sizeof(h_name)) nlen = sizeof(h_name) - 1U;
    memcpy(h_name, name, nlen);
    h_name[nlen] = '\0';
    h.h_name = h_name;
    h.h_aliases = aliases;
    h.h_addrtype = AF_INET;
    h.h_length = (int)sizeof(struct in_addr);
    h.h_addr_list = addr_list;
    return &h;
}
