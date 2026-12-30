#pragma once

#include "libneva.h"
#include "../inet-helpers.h"
#include "../silt_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define TCPIP_IPC_CHUNK 4000U

#ifndef TCPIP_SOCKET6
#define TCPIP_SOCKET6       26
#define TCPIP_BIND6         27
#define TCPIP_CONNECT6      28
#define TCPIP_ACCEPT6       29
#define TCPIP_SENDTO6       30
#define TCPIP_RECVFROM6     31
#define TCPIP_GETSOCKNAME6  32
#define TCPIP_GETPEERNAME6  33
#define TCPIP_GETADDR6      34
#define TCPIP_GETOPT        35
#define TCPIP_OPT_IPV6_V6ONLY 3U
#endif

typedef struct {
    uint8_t  addr[16];
    uint16_t port;
    uint16_t data_len;
    uint32_t scope_id;
} TcpipAddr6V1;

_Static_assert(sizeof(TcpipAddr6V1) == 24, "TcpipAddr6V1 layout");

// socket_core.c
uint32_t silt_tcpip_endpoint(void);
int silt_tcpip_errno(int64_t status);
uint64_t silt_socket_now_ns(void);
int silt_tcpip_wait_state(uint32_t ep, int sock_id, uint32_t want_mask,
                          uint64_t deadline_ns, uint64_t epoch);
void silt_fill_sockaddr_in(struct sockaddr* addr, socklen_t* addrlen,
                           uint32_t host_ip, uint16_t host_port);
void silt_fill_sockaddr_in6(struct sockaddr* addr, socklen_t* addrlen,
                            const TcpipAddr6V1* a6);
