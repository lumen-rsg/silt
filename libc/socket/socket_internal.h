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

// socket_core.c
uint32_t silt_tcpip_endpoint(void);
int silt_tcpip_errno(int64_t status);
uint64_t silt_socket_now_ns(void);
int silt_tcpip_wait_state(uint32_t ep, int sock_id, uint32_t want_mask,
                          uint64_t deadline_ns, uint64_t epoch);
void silt_fill_sockaddr_in(struct sockaddr* addr, socklen_t* addrlen,
                           uint32_t host_ip, uint16_t host_port);
