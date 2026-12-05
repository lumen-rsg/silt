#include "net_packet.h"

#include <stdint.h>
#include <stdio.h>

static int expect(int condition, const char* message) {
    if (condition) return 0;
    fprintf(stderr, "test_net_packet: %s\n", message);
    return 1;
}

int main(void) {
    int failures = 0;

    uint8_t frame[42] = {0};
    frame[12] = 0x08;
    frame[13] = 0x00;
    frame[14] = 0x45;
    frame[17] = 28;
    frame[23] = NET_IP_PROTO_UDP;
    frame[35] = 67;
    frame[37] = 68;
    frame[39] = 8;
    NetPacketView packet;
    failures += expect(net_packet_parse(frame, sizeof(frame), &packet) == 0
                       && packet.source_port == 67
                       && packet.destination_port == 68,
                       "valid IPv4/UDP frame rejected");
    failures += expect(net_packet_parse(frame, 14, &packet) < 0,
                       "truncated IPv4 frame accepted");
    frame[39] = 64;
    failures += expect(net_packet_parse(frame, sizeof(frame), &packet) < 0,
                       "out-of-bounds UDP length accepted");

    uint8_t dhcp[244] = {0};
    dhcp[236] = 0x63;
    dhcp[237] = 0x82;
    dhcp[238] = 0x53;
    dhcp[239] = 0x63;
    dhcp[240] = 53;
    dhcp[241] = 1;
    dhcp[242] = 2;
    dhcp[243] = 255;
    uint8_t message_type = 0;
    failures += expect(net_dhcp_message_type(
        dhcp, sizeof(dhcp), &message_type) == 0 && message_type == 2,
        "valid DHCP options rejected");
    dhcp[241] = 8;
    failures += expect(net_dhcp_message_type(
        dhcp, sizeof(dhcp), &message_type) < 0,
        "truncated DHCP option accepted");

    if (failures != 0) return 1;
    puts("test_net_packet: PASS");
    return 0;
}
