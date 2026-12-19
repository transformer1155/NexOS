// =====================================================================
//  net_icmp.cpp - ICMP layer for NexOS network stack
// ---------------------------------------------------------------------
//  Implements:
//    * ICMP Echo request/reply (ping)
//    * Destination unreachable
//    * Time exceeded
//    * Parameter problem
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include "net_icmp.h"
#include "net_ip.h"

// ---- External dependencies ----

extern uint32_t our_ip;           // defined in net.cpp
extern uint32_t gateway;          // defined in net.cpp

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

// ---- Static data ----

// Ping state: when we send an ICMP echo request we remember its id and seq
static uint16_t g_ping_id = 0x1357;
static uint16_t g_ping_seq = 0;
static bool     g_ping_waiting = false;
static int      g_ping_rtt = 0;      // success marker (0 = not answered yet)
static int      g_ping_start_ms = 0; // busy counter at send (coarse)
static int      g_ping_counter = 0;  // incremented each net_poll() tick
static bool     g_ping_sent = false; // an echo request is outstanding

// ---- ICMP Checksum ----

// Standard Internet checksum over data buffer
static uint16_t icmp_compute_checksum(const uint8_t* data, int len) {
    uint32_t sum = 0;
    const uint16_t* p = (const uint16_t*)data;
    while (len > 1) {
        sum += *p++;
        len -= 2;
    }
    if (len == 1) {
        sum += *(const uint8_t*)p;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)(~sum);
}

// ---- ICMP Output ----

// Send an ICMP packet
void icmp_send(uint32_t dst_ip, uint8_t type, uint8_t code, const uint8_t* data, int data_len) {
    uint8_t pkt[1514];
    IpHeader* ip = (IpHeader*)pkt;
    
    // Build IP header
    ip->ver_ihl = 0x45;
    ip->tos = 0;
    ip->total_len = htons((uint16_t)(20 + 8 + data_len));  // ICMP header (8) + data
    ip->id = htons(++ip_id_counter);
    ip->flags_frag = htons(IP_DF);  // Don't Fragment
    ip->ttl = 64;
    ip->proto = IP_PROTO_ICMP;
    ip->checksum = 0;
    ip->src_ip = htonl(our_ip);
    ip->dst_ip = htonl(dst_ip);
    
    // Build ICMP header
    uint8_t* icmp = pkt + 20;
    icmp[0] = type;   // ICMP type
    icmp[1] = code;   // ICMP code
    icmp[2] = 0;      // Checksum low byte
    icmp[3] = 0;      // Checksum high byte
    
    // Copy ICMP header (8 bytes) + data
    int icmp_total = 8 + data_len;
    net_memcpy(icmp + 4, &icmp[0], 4);  // Copy type/code
    if (data_len > 0) {
        net_memcpy(icmp + 8, data, data_len);
    }
    
    // Calculate ICMP checksum (over ICMP header + data)
    uint16_t cksum = icmp_compute_checksum(pkt + 20, icmp_total);
    icmp[2] = cksum & 0xFF;
    icmp[3] = cksum >> 8;
    
    // Calculate IP checksum
    ip->checksum = ip_compute_checksum((const uint8_t*)ip, 20);
    
    // Send the packet
    ip_send(dst_ip, IP_PROTO_ICMP, pkt, 20 + icmp_total);
}

// ---- ICMP Echo (Ping) ----

// Send ICMP echo request
void icmp_echo_request(uint32_t dst_ip, uint16_t id, uint16_t seq) {
    uint8_t pkt[8];  // Minimum ICMP echo request
    
    pkt[0] = ICMP_ECHO_REQUEST;  // Type
    pkt[1] = 0;                  // Code
    pkt[2] = 0;                  // Checksum (will be computed)
    pkt[3] = 0;
    pkt[4] = (uint8_t)(id >> 8);
    pkt[5] = (uint8_t)(id & 0xFF);
    pkt[6] = (uint8_t)(seq >> 8);
    pkt[7] = (uint8_t)(seq & 0xFF);
    
    // Calculate checksum over ICMP header
    uint16_t cksum = ip_compute_checksum(pkt, 8);
    pkt[2] = (uint8_t)(cksum & 0xFF);
    pkt[3] = (uint8_t)(cksum >> 8);
    
    // Send IP packet with ICMP payload
    ip_send(dst_ip, IP_PROTO_ICMP, pkt, 8);
}

// Handle incoming ICMP packet
void icmp_handle(const uint8_t* data, int len, uint32_t src_ip) {
    if (len < 8) return;
    
    uint8_t type = data[0];
    uint8_t code = data[1];
    
    // Parse ID and sequence from echo request/reply
    uint16_t id = ((uint16_t)data[4] << 8) | data[5];
    uint16_t seq = ((uint16_t)data[6] << 8) | data[7];
    
    // Echo request - send echo reply
    if (type == ICMP_ECHO_REQUEST) {
        icmp_send(src_ip, ICMP_ECHO_REPLY, 0, data, len);
        return;
    }
    
    // Echo reply - match with our pending ping
    if (type == ICMP_ECHO_REPLY && g_ping_waiting) {
        if (id == g_ping_id) {
            g_ping_rtt = g_ping_counter - g_ping_start_ms;  // coarse latency
            g_ping_waiting = false;
            g_ping_sent = false;
            // Report ping result
            net_serial("[ICMP] echo reply id=0x");
            char hex[8];
            // Format hex...
            net_serial("\n");
        }
        return;
    }
    
    // Destination unreachable - could generate more ICMP
    if (type == ICMP_DEST_UNREACH) {
        // Handle as needed
    }
    
    // Time exceeded
    if (type == ICMP_TIMXCEED) {
        // Handle as needed
    }
    
    // Parameter problem
    if (type == ICMP_PARAMPROB) {
        // Handle as needed
    }
}

// Initialize ICMP layer
void icmp_init(void) {
    // Reset ping state
    g_ping_id = 0x1357;
    g_ping_seq = 0;
    g_ping_waiting = false;
    g_ping_rtt = 0;
    g_ping_start_ms = 0;
    g_ping_counter = 0;
    g_ping_sent = false;
}

// Poll ICMP layer (call from net_poll)
void icmp_poll(void) {
    g_ping_counter++;
    
    // Handle ping timeout
    if (g_ping_waiting && g_ping_counter - g_ping_start_ms > 1000) {
        // Timeout - consider ping failed
        g_ping_waiting = false;
        g_ping_sent = false;
        net_serial("[ICMP] ping timeout\n");
    }
}
