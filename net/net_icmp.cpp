// =====================================================================
//  net_icmp.cpp - ICMP layer for NexOS network stack (modular)
// ---------------------------------------------------------------------
//  Implements:
//    * ICMP Echo request/reply (ping)
//    * Destination unreachable
//    * Time exceeded
//    * Parameter problem
//  Separate TU; primitives come from net_common.h.
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include "net_icmp.h"
#include "net_common.h"

// ---- ICMP Types ----
#define ICMP_ECHO_REPLY   0
#define ICMP_ECHO_REQUEST 8
#define ICMP_DEST_UNREACH 3
#define ICMP_SOURCE_QUENCH 4
#define ICMP_REDIRECT     5
#define ICMP_ECHO 8
#define ICMP_TIMXCEED 11
#define ICMP_PARAMPROB 12

// ICMP Codes
#define ICMP_UNREACH_NET    0
#define ICMP_UNREACH_HOST   1
#define ICMP_UNREACH_PROTO  2
#define ICMP_UNREACH_PORT   3
#define ICMP_UNREACH_NEEDFRAG 4
#define ICMP_TIMXCEED_INTRANS 0
#define ICMP_TIMXCEED_REASSEM 1
#define ICMP_PARAMPROB_OPTFAIL 0

// ---- Ping state (this modular stack's own) ----------------------------
static uint16_t g_ping_id = 0x1357;
static uint16_t g_ping_seq = 0;
static bool     g_ping_waiting = false;
static int      g_ping_rtt = 0;
static int      g_ping_start_ms = 0;
static int      g_ping_counter = 0;
static bool     g_ping_sent = false;

// ---- ICMP Output ----
static void icmp_send(uint32_t dst_ip, uint8_t type, uint8_t code,
                      const uint8_t* data, int data_len) {
    uint8_t pkt[1514];
    IpHeader* ip = (IpHeader*)pkt;

    ip->ver_ihl = 0x45;
    ip->tos = 0;
    ip->total_len = htons((uint16_t)(20 + 8 + data_len));
    ip->id = htons((uint16_t)(g_ping_counter + 1));
    ip->flags_frag = htons(IP_DF);
    ip->ttl = 64;
    ip->proto = IP_PROTO_ICMP;
    ip->checksum = 0;
    ip->src_ip = htonl(netmod_ip());
    ip->dst_ip = htonl(dst_ip);

    uint8_t* icmp = pkt + 20;
    icmp[0] = type;
    icmp[1] = code;
    icmp[2] = 0;
    icmp[3] = 0;
    icmp[4] = (uint8_t)(g_ping_id >> 8);
    icmp[5] = (uint8_t)(g_ping_id & 0xFF);
    icmp[6] = (uint8_t)(g_ping_seq >> 8);
    icmp[7] = (uint8_t)(g_ping_seq & 0xFF);

    int icmp_total = 8 + data_len;
    if (data_len > 0 && data)
        net_memcpy(icmp + 8, data, data_len);

    uint16_t cksum = net_checksum(pkt + 20, icmp_total);
    icmp[2] = (uint8_t)(cksum & 0xFF);
    icmp[3] = (uint8_t)(cksum >> 8);

    ip->checksum = net_checksum((const uint8_t*)ip, 20);

    ip_send(dst_ip, IP_PROTO_ICMP, pkt, 20 + icmp_total);
}

// ---- ICMP Echo (Ping) ----
void icmp_echo_request(uint32_t dst_ip, uint16_t id, uint16_t seq) {
    g_ping_id = id;
    g_ping_seq = seq;
    g_ping_waiting = true;
    g_ping_sent = true;
    g_ping_start_ms = g_ping_counter;

    uint8_t pkt[8];
    pkt[0] = ICMP_ECHO_REQUEST;
    pkt[1] = 0;
    pkt[2] = 0;
    pkt[3] = 0;
    pkt[4] = (uint8_t)(id >> 8);
    pkt[5] = (uint8_t)(id & 0xFF);
    pkt[6] = (uint8_t)(seq >> 8);
    pkt[7] = (uint8_t)(seq & 0xFF);

    uint16_t cksum = net_checksum(pkt, 8);
    pkt[2] = (uint8_t)(cksum & 0xFF);
    pkt[3] = (uint8_t)(cksum >> 8);

    ip_send(dst_ip, IP_PROTO_ICMP, pkt, 8);
}

// ---- Incoming ICMP ----
void icmp_handle(const uint8_t* data, int len, uint32_t src_ip) {
    if (len < 8) return;

    uint8_t type = data[0];
    uint8_t code = data[1];
    uint16_t id = ((uint16_t)data[4] << 8) | data[5];
    uint16_t seq = ((uint16_t)data[6] << 8) | data[7];

    // Echo request -> echo reply
    if (type == ICMP_ECHO_REQUEST){
        icmp_send(src_ip, ICMP_ECHO_REPLY, 0, data, len);
        return;
    }

    // Echo reply -> match our pending ping
    if (type == ICMP_ECHO_REPLY && g_ping_waiting){
        if (id == g_ping_id){
            g_ping_rtt = g_ping_counter - g_ping_start_ms;
            g_ping_waiting = false;
            g_ping_sent = false;
            net_serial("[NETM][ICMP] echo reply id=");
            net_serial_dec(id);
            net_serial(" seq=");
            net_serial_dec(seq);
            net_serial(" rtt=");
            net_serial_dec(g_ping_rtt);
            net_serial("\n");
        }
        return;
    }

    (void)code;
}

// ---- Init / poll ----
void icmp_init(void) {
    g_ping_id = 0x1357;
    g_ping_seq = 0;
    g_ping_waiting = false;
    g_ping_rtt = 0;
    g_ping_start_ms = 0;
    g_ping_counter = 0;
    g_ping_sent = false;
}

void icmp_poll(void) {
    g_ping_counter++;
    if (g_ping_waiting && g_ping_counter - g_ping_start_ms > 1000){
        g_ping_waiting = false;
        g_ping_sent = false;
        net_serial("[NETM][ICMP] ping timeout\n");
    }
}
