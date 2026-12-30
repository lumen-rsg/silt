#pragma once

#include <stddef.h>
#include <stdint.h>

static inline int silt_dns_build_query(const char* hostname, uint16_t txid,
                                       uint8_t* out, size_t cap,
                                       size_t* len_out) {
    if (!hostname || !out || !len_out || cap < 18U || *hostname == '\0') return -1;
    // 12-byte DNS header
    out[0] = (uint8_t)(txid >> 8);
    out[1] = (uint8_t)(txid & 0xFFU);
    out[2] = 0x01; // RD=1
    out[3] = 0x00;
    out[4] = 0x00; out[5] = 0x01; // QDCOUNT=1
    out[6] = 0x00; out[7] = 0x00; // ANCOUNT=0
    out[8] = 0x00; out[9] = 0x00; // NSCOUNT=0
    out[10] = 0x00; out[11] = 0x00; // ARCOUNT=0

    size_t pos = 12;
    const char* p = hostname;
    while (*p != '\0') {
        if (*p == '.') {
            if (p[1] == '\0') break; // trailing dot allowed
            return -1;
        }
        const char* label = p;
        size_t llen = 0;
        while (*p != '\0' && *p != '.') {
            llen++;
            p++;
        }
        if (llen == 0 || llen > 63U || pos + 1U + llen + 5U > cap) return -1;
        out[pos++] = (uint8_t)llen;
        for (size_t i = 0; i < llen; i++) out[pos++] = (uint8_t)label[i];
        if (*p == '.') {
            p++;
            if (*p == '\0') break;
        }
    }
    if (pos + 5U > cap) return -1;
    out[pos++] = 0x00; // root label
    out[pos++] = 0x00; out[pos++] = 0x01; // QTYPE = A
    out[pos++] = 0x00; out[pos++] = 0x01; // QCLASS = IN
    *len_out = pos;
    return 0;
}

static inline int silt_dns_skip_name(const uint8_t* pkt, size_t pkt_len,
                                     size_t* offset) {
    size_t pos = *offset;
    size_t jumps = 0;
    int jumped = 0;
    size_t end_pos = 0;

    while (pos < pkt_len) {
        uint8_t len = pkt[pos];
        if (len == 0) {
            if (!jumped) end_pos = pos + 1U;
            *offset = end_pos;
            return 0;
        }
        if ((len & 0xC0U) == 0xC0U) {
            if (pos + 1U >= pkt_len) return -1;
            if (!jumped) end_pos = pos + 2U;
            uint16_t ptr = (uint16_t)(((uint16_t)(len & 0x3FU) << 8) | pkt[pos + 1U]);
            if (ptr >= pkt_len || ++jumps > 16U) return -1;
            pos = ptr;
            jumped = 1;
        } else if ((len & 0xC0U) == 0) {
            pos += 1U + (size_t)len;
            if (pos > pkt_len) return -1;
        } else {
            return -1;
        }
    }
    return -1;
}

static inline int silt_dns_question_matches(const uint8_t* pkt, size_t pkt_len,
                                            size_t* pos_inout,
                                            const uint8_t* expected_q,
                                            size_t expected_q_len) {
    if (!expected_q || expected_q_len < 5U) return 0;
    size_t pos = *pos_inout;
    size_t qpos = 0;
    size_t name_end = expected_q_len - 4U;
    // Compare echoed QNAME labels case-insensitively, supporting uncompressed
    // labels (standard DNS responses echo the question uncompressed at offset 12).
    while (qpos < name_end) {
        if (pos >= pkt_len) return -1;
        uint8_t elen = expected_q[qpos];
        uint8_t plen = pkt[pos];
        if (elen != plen) return -1;
        if (elen == 0) {
            pos++;
            qpos++;
            break;
        }
        if ((elen & 0xC0U) != 0) return -1;
        if (pos + 1U + plen > pkt_len || qpos + 1U + elen > name_end) return -1;
        for (uint8_t i = 0; i < elen; i++) {
            uint8_t a = pkt[pos + 1U + i];
            uint8_t b = expected_q[qpos + 1U + i];
            if (a >= 'A' && a <= 'Z') a = (uint8_t)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (uint8_t)(b - 'A' + 'a');
            if (a != b) return -1;
        }
        pos += 1U + plen;
        qpos += 1U + elen;
    }
    if (qpos != name_end || pos + 4U > pkt_len) return -1;
    for (size_t i = 0; i < 4U; i++) {
        if (pkt[pos + i] != expected_q[name_end + i]) return -1;
    }
    *pos_inout = pos + 4U;
    return 0;
}

static inline int silt_dns_parse_response_checked(const uint8_t* pkt,
                                                  size_t pkt_len,
                                                  uint16_t expected_txid,
                                                  const uint8_t* expected_q,
                                                  size_t expected_q_len,
                                                  uint32_t* ips_out,
                                                  size_t max_ips,
                                                  size_t* count_out) {
    if (!pkt || !ips_out || !count_out || pkt_len < 12U) return -1;
    uint16_t txid = (uint16_t)(((uint16_t)pkt[0] << 8) | pkt[1]);
    if (txid != expected_txid) return -1;
    if ((pkt[2] & 0x80U) == 0) return -1; // not a response
    uint8_t rcode = pkt[3] & 0x0FU;
    if (rcode != 0) return -1;

    uint16_t qdcount = (uint16_t)(((uint16_t)pkt[4] << 8) | pkt[5]);
    uint16_t ancount = (uint16_t)(((uint16_t)pkt[6] << 8) | pkt[7]);

    size_t pos = 12U;
    if (expected_q && expected_q_len > 0) {
        if (qdcount != 1U) return -1;
        if (silt_dns_question_matches(pkt, pkt_len, &pos, expected_q,
                                      expected_q_len) < 0) {
            return -1;
        }
    } else {
        for (uint16_t q = 0; q < qdcount; q++) {
            if (silt_dns_skip_name(pkt, pkt_len, &pos) < 0) return -1;
            if (pos + 4U > pkt_len) return -1;
            pos += 4U;
        }
    }

    size_t found = 0;
    for (uint16_t a = 0; a < ancount; a++) {
        if (silt_dns_skip_name(pkt, pkt_len, &pos) < 0) return -1;
        if (pos + 10U > pkt_len) return -1;
        uint16_t rtype = (uint16_t)(((uint16_t)pkt[pos] << 8) | pkt[pos + 1]);
        uint16_t rclass = (uint16_t)(((uint16_t)pkt[pos + 2] << 8) | pkt[pos + 3]);
        uint16_t rdlen = (uint16_t)(((uint16_t)pkt[pos + 8] << 8) | pkt[pos + 9]);
        pos += 10U;
        if (pos + rdlen > pkt_len) return -1;
        if (rtype == 1U && rclass == 1U && rdlen == 4U && found < max_ips) {
            ips_out[found++] = ((uint32_t)pkt[pos] << 24)
                             | ((uint32_t)pkt[pos + 1] << 16)
                             | ((uint32_t)pkt[pos + 2] << 8)
                             | (uint32_t)pkt[pos + 3];
        }
        pos += rdlen;
    }
    *count_out = found;
    return found > 0 ? 0 : -1;
}

static inline int silt_dns_parse_response(const uint8_t* pkt, size_t pkt_len,
                                          uint16_t expected_txid,
                                          uint32_t* ips_out, size_t max_ips,
                                          size_t* count_out) {
    return silt_dns_parse_response_checked(
        pkt, pkt_len, expected_txid, NULL, 0, ips_out, max_ips, count_out);
}
