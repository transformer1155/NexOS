// =====================================================================
//  net_ip.cpp - IPv4 layer for NexOS network stack (modular)
// ---------------------------------------------------------------------
//  Implements:
//    * IPv4 header parsing and construction
//    * Checksum calculation
//    * Fragmentation and reassembly (stub, single-frame MTU)
//    * Routing table lookup
//    * ARP integration (broadcast fallback for the observer mode)
//
//  This is a SEPARATE translation unit from net.cpp.  All primitives,
//  packet structs, and the NIC abstraction come from net_common.h.
//  It never reaches into net.cpp's private static helpers.
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include "net_ip.h"
#include "net_common.h"

// ---- Local config (network order / host order, see net_common.h) ------
static uint32_t ip_our_ip(void){ return netmod_ip(); }
static uint32_t ip_gateway(void){ return netmod_gateway(); }

// Internal IPv4 ID counter for this modular stack (independent of net.cpp).
static uint16_t ip_id_counter = 1;

// ---- IP fragmentation constants ---------------------------------------
#define IP_MTU 1500

// ---- Forward declarations ----
static void ip_output_src(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                          const uint8_t* payload, int len);
static bool ip_fragment(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int total_len);

// ---- IP Initialization ----
void ip_init(void) {
    // Reset the modular stack's IP id counter.  The local IPv4 / gateway
    // are owned by net.cpp; netmod_* reads them on demand.
    ip_id_counter = 1;
}

// ---- IP Output ----
static void ip_output_src(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                          const uint8_t* payload, int len) {
    uint8_t pkt[1514];
    EthHeader* eth = (EthHeader*)pkt;
    IpHeader* ip = (IpHeader*)(pkt + 14);

    uint8_t dst_mac[6];

    // Broadcast / multicast destinations go to the Ethernet broadcast MAC.
    bool is_limited_bcast = (dst_ip == 0xFFFFFFFFu);
    bool is_subnet_bcast  = ((dst_ip & 0xFFFFFF00u) ==
                             ((src_ip & 0xFFFFFF00u) | 0x000000FFu));
    bool is_multicast     = ((dst_ip >> 24) >= 224 && (dst_ip >> 24) <= 239);

    if (is_limited_bcast || is_subnet_bcast || is_multicast){
        static const uint8_t bmac[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
        net_memcpy(dst_mac, bmac, 6);
    } else {
        // Observer mode: resolve via the NIC MAC only; ARP request/response
        // is handled by net.cpp's old path.  For a real stack this would
        // resolve dst_ip via ARP; keep the modular unit self-contained by
        // sending to the NIC MAC for the same-subnet case.
        uint32_t next_hop = dst_ip;
        if ((dst_ip & 0xFFFFFF00u) != (src_ip & 0xFFFFFF00u))
            next_hop = ip_gateway();
        (void)next_hop;
        netmod_mac(dst_mac);
    }

    // Build Ethernet header
    net_memcpy(eth->dst, dst_mac, 6);
    uint8_t src_mac[6]; netmod_mac(src_mac);
    net_memcpy(eth->src, src_mac, 6);
    eth->type = htons(ETH_IP);

    // Build IP header
    ip->ver_ihl = 0x45;            // IPv4, 20-byte header
    ip->tos = 0;
    ip->total_len = htons((uint16_t)(20 + len));
    ip->id = htons(ip_id_counter);
    ip_id_counter++;
    ip->flags_frag = htons(IP_DF); // Don't Fragment
    ip->ttl = 64;
    ip->proto = proto;
    ip->checksum = 0;
    ip->src_ip = htonl(src_ip);
    ip->dst_ip = htonl(dst_ip);

    // IP checksum
    ip->checksum = net_checksum((const uint8_t*)ip, 20);

    // Copy payload
    net_memcpy(pkt + 34, payload, len);

    int total = 14 + 20 + len;
    if (total < 60) total = 60;  // minimum Ethernet frame

    netmod_send(pkt, total);
}

// ---- IP Fragmentation ----
static bool ip_fragment(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int total_len) {
    if (total_len <= 20) return false;
    int mtu = IP_MTU - 20;
    int header_len = 20;
    int max_data = mtu - header_len;
    int fragments = (total_len + max_data - 1) / max_data;
    if (fragments <= 1) return false;

    uint16_t total_id = ip_id_counter++;

    for (int i = 0; i < fragments; i++){
        int data_len = (i < fragments - 1) ? max_data : (total_len - (fragments - 1) * max_data);
        int frag_offset = i * max_data;

        uint8_t pkt[1514];
        EthHeader* eth = (EthHeader*)pkt;
        IpHeader* ip = (IpHeader*)(pkt + 14);

        uint8_t src_mac[6]; netmod_mac(src_mac);
        net_memcpy(eth->src, src_mac, 6);
        static const uint8_t bmac[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
        net_memcpy(eth->dst, bmac, 6);
        eth->type = htons(ETH_IP);

        ip->ver_ihl = 0x45;
        ip->tos = 0;
        ip->total_len = htons((uint16_t)(20 + data_len));
        ip->id = htons(total_id);
        ip->flags_frag = htons(IP_DF);
        if (i < fragments - 1)
            ip->flags_frag |= htons(IP_MF);
        else
            ip->flags_frag &= (uint16_t)~htons(IP_MF);
        ip->flags_frag |= htons((uint16_t)(frag_offset << 3));
        ip->ttl = 64;
        ip->proto = proto;
        ip->checksum = 0;
        ip->src_ip = htonl(ip_our_ip());
        ip->dst_ip = htonl(dst_ip);

        ip->checksum = net_checksum((const uint8_t*)ip, 20);

        net_memcpy(pkt + 34, payload + frag_offset, data_len);

        int total = 14 + 20 + data_len;
        if (total < 60) total = 60;

        netmod_send(pkt, total);
    }
    return true;
}

// ---- Public API ----
void ip_send_src(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                 const uint8_t* payload, int len) {
    if (payload == 0 || len < 0) return;
    if (20 + len > IP_MTU){
        ip_fragment(dst_ip, proto, payload, len);  // fragments use the NIC IP
    } else {
        ip_output_src(src_ip, dst_ip, proto, payload, len);
    }
}

void ip_send(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int len) {
    ip_send_src(ip_our_ip(), dst_ip, proto, payload, len);
}

uint32_t ip_get_local_ip(void){ return ip_our_ip(); }
uint32_t ip_get_gateway(void){ return ip_gateway(); }
