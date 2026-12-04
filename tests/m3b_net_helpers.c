#include "../libc/inet-helpers.h"
#include "../libc/dns-helpers.h"
#include "../libc/auth-helpers.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_inet_helpers(void) {
    uint32_t ip = 0;
    assert(silt_parse_ipv4("127.0.0.1", &ip) == 1 && ip == 0x7F000001U);
    assert(silt_parse_ipv4("10.0.2.15", &ip) == 1 && ip == 0x0A00020FU);
    assert(silt_parse_ipv4("255.255.255.0", &ip) == 1 && ip == 0xFFFFFF00U);
    assert(silt_parse_ipv4("0.0.0.0", &ip) == 1 && ip == 0U);
    assert(silt_parse_ipv4("256.0.0.1", &ip) == 0);
    assert(silt_parse_ipv4("01.0.0.1", &ip) == 0);
    assert(silt_parse_ipv4("1.2.3", &ip) == 0);
    assert(silt_parse_ipv4("1.2.3.4.5", &ip) == 0);
    assert(silt_parse_ipv4("", &ip) == 0);

    char buf[16];
    assert(strcmp(silt_format_ipv4(0x0A00020FU, buf, sizeof(buf)), "10.0.2.15") == 0);
    assert(silt_format_ipv4(0x0A00020FU, buf, 9) == NULL);
}

static void test_dns_helpers(void) {
    uint8_t q[128];
    size_t qlen = 0;
    assert(silt_dns_build_query("ssh.silt.test", 0x1234U, q, sizeof(q), &qlen) == 0);
    assert(qlen == 12U + 4U + 5U + 5U + 1U + 4U);
    assert(q[0] == 0x12 && q[1] == 0x34);
    assert(q[12] == 3 && memcmp(q + 13, "ssh", 3) == 0);
    assert(q[16] == 4 && memcmp(q + 17, "silt", 4) == 0);
    assert(q[21] == 4 && memcmp(q + 22, "test", 4) == 0);
    assert(q[26] == 0);

    // Compressed DNS response for ssh.silt.test -> 93.184.216.34
    uint8_t resp[128];
    memcpy(resp, q, qlen);
    assert(silt_dns_build_query("bad..host", 1U, q, sizeof(q), &qlen) == -1);
    resp[2] = 0x81; resp[3] = 0x80; // QR=1, RCODE=0
    resp[7] = 1; // ANCOUNT=1
    size_t pos = qlen;
    resp[pos++] = 0xC0; resp[pos++] = 12; // compressed name -> offset 12
    resp[pos++] = 0x00; resp[pos++] = 0x01; // A
    resp[pos++] = 0x00; resp[pos++] = 0x01; // IN
    resp[pos++] = 0x00; resp[pos++] = 0x00; resp[pos++] = 0x00; resp[pos++] = 60;
    resp[pos++] = 0x00; resp[pos++] = 0x04;
    resp[pos++] = 93; resp[pos++] = 184; resp[pos++] = 216; resp[pos++] = 34;

    uint32_t ips[4];
    size_t count = 0;
    assert(silt_dns_parse_response(resp, pos, 0x1234U, ips, 4, &count) == 0);
    assert(count == 1 && ips[0] == ((93U << 24) | (184U << 16) | (216U << 8) | 34U));

    // Wrong txid
    assert(silt_dns_parse_response(resp, pos, 0x9999U, ips, 4, &count) == -1);
    // NXDOMAIN
    resp[3] = 0x83;
    assert(silt_dns_parse_response(resp, pos, 0x1234U, ips, 4, &count) == -1);
    resp[3] = 0x80;
    // Compression pointer loop DoS
    resp[qlen] = 0xC0;
    resp[qlen + 1] = (uint8_t)qlen;
    assert(silt_dns_parse_response(resp, pos, 0x1234U, ips, 4, &count) == -1);
}

static void test_auth_helpers(void) {
    char buf[160];
    size_t len = 0;
    assert(silt_auth_build_request("alice", "s3cr3t", buf, sizeof(buf), &len) == 0);
    assert(len == 13U);
    assert(strcmp(buf, "alice") == 0);
    assert(strcmp(buf + 6, "s3cr3t") == 0);
    silt_auth_secure_wipe(buf, sizeof(buf));
    for (size_t i = 0; i < sizeof(buf); i++) assert(buf[i] == 0);

    assert(silt_auth_build_request("", "pw", buf, sizeof(buf), &len) == -1);
    assert(silt_auth_build_request("this_username_is_far_too_long_32", "pw",
                                   buf, sizeof(buf), &len) == -1);
}

int main(void) {
    test_inet_helpers();
    test_dns_helpers();
    test_auth_helpers();
    puts("m3b_net_helpers: PASS");
    return 0;
}
