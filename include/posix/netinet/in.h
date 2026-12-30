#pragma once

#include <stdint.h>
#include <sys/socket.h>

typedef uint16_t in_port_t;
typedef uint32_t in_addr_t;

#define IPPROTO_IP   0
#define IPPROTO_ICMP 1
#define IPPROTO_TCP  6
#define IPPROTO_UDP  17
#define IPPROTO_IPV6 41
#define IPPROTO_RAW  255

#define INADDR_ANY       ((in_addr_t)0x00000000U)
#define INADDR_BROADCAST ((in_addr_t)0xFFFFFFFFU)
#define INADDR_LOOPBACK  ((in_addr_t)0x7F000001U)
#define INADDR_NONE      ((in_addr_t)0xFFFFFFFFU)
#define IN_LOOPBACKNET   127

#define INET_ADDRSTRLEN  16
#define INET6_ADDRSTRLEN 46

#define IP_TOS 1
#define IP_TTL 2
#define IPV6_V6ONLY 26
#define IPV6_TCLASS 67
#define IPPORT_RESERVED 1024

struct in_addr {
    in_addr_t s_addr;
};

struct sockaddr_in {
    sa_family_t sin_family;
    in_port_t sin_port;
    struct in_addr sin_addr;
    uint8_t sin_zero[8];
};

struct in6_addr {
    uint8_t s6_addr[16];
};

#define IN6ADDR_ANY_INIT      { { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } }
#define IN6ADDR_LOOPBACK_INIT { { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 } }

struct sockaddr_in6 {
    sa_family_t sin6_family;
    in_port_t sin6_port;
    uint32_t sin6_flowinfo;
    struct in6_addr sin6_addr;
    uint32_t sin6_scope_id;
};

#define IN6_IS_ADDR_UNSPECIFIED(a) \
    (((const uint32_t*)(a))[0] == 0 && ((const uint32_t*)(a))[1] == 0 \
     && ((const uint32_t*)(a))[2] == 0 && ((const uint32_t*)(a))[3] == 0)

#define IN6_IS_ADDR_LOOPBACK(a) \
    (((const uint32_t*)(a))[0] == 0 && ((const uint32_t*)(a))[1] == 0 \
     && ((const uint32_t*)(a))[2] == 0 \
     && ((const uint8_t*)(a))[12] == 0 && ((const uint8_t*)(a))[13] == 0 \
     && ((const uint8_t*)(a))[14] == 0 && ((const uint8_t*)(a))[15] == 1)

#define IN6_IS_ADDR_LINKLOCAL(a) \
    ((((const uint8_t*)(a))[0] == 0xFE) && ((((const uint8_t*)(a))[1] & 0xC0) == 0x80))

#define IN6_IS_ADDR_V4MAPPED(a) \
    (((const uint32_t*)(a))[0] == 0 && ((const uint32_t*)(a))[1] == 0 \
     && ((const uint16_t*)(a))[4] == 0 && ((const uint16_t*)(a))[5] == 0xFFFFU)

static inline uint16_t htons(uint16_t value) {
    return __builtin_bswap16(value);
}

static inline uint16_t ntohs(uint16_t value) {
    return __builtin_bswap16(value);
}

static inline uint32_t htonl(uint32_t value) {
    return __builtin_bswap32(value);
}

static inline uint32_t ntohl(uint32_t value) {
    return __builtin_bswap32(value);
}
