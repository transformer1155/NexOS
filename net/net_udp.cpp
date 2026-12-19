// =====================================================================
//  net_udp.cpp - UDP layer for NexOS network stack (modular)
// ---------------------------------------------------------------------
//  Implements:
//    * UDP datagram send/receive
//    * Port demultiplexing
//    * Checksum calculation (pseudo-header)
//    * Basic UDP socket API
//  Separate TU; primitives come from net_common.h.
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include "net_udp.h"
#include "net_common.h"

#define UDP_HEADER_SIZE 8
#define UDP_MAX_PAYLOAD 1472

#define MAX_UDP_SOCKS 8

struct UdpSock {
    uint16_t local_port;
    uint16_t remote_port;
    uint32_t remote_ip;
    bool     connected;
    void     (*callback)(uint32_t src_ip, uint16_t src_port,
                         const uint8_t* data, int len);
};

// The socket table is kmalloc'd in udp_init(), NOT a static array: the
// kernel's .bss sits within a few bytes of HEAP_START (linker64.ld ASSERT),
// so the modular stack must keep its static footprint near zero.  udp_init()
// runs from net_stack_init() under net_init(), after the kernel heap is up.
static UdpSock* udp_socks = 0;   // [MAX_UDP_SOCKS], kmalloc'd
static int udp_sock_count = 0;

// ---- UDP checksum (pseudo-header + UDP header + data) ----
// Combined buffer layout (all fields big-endian):
//   [0..3] src ip, [4..7] dst ip, [8] 0, [9] proto(17),
//   [10..11] UDP length (header+data = 8+udp_len)
//   [12..13] src port, [14..15] dst port, [16..17] UDP length, [18..19] cksum=0
//   [20..]  UDP payload
// The draft's version wrote the length word into the src-port slot (2-byte
// shift), copied the payload at offset 18 (into the checksum slot), and
// never zeroed the kmalloc'd buffer -- SLIRP silently dropped every datagram.
static uint16_t udp_compute_checksum(uint32_t src_ip, uint32_t dst_ip,
                                     uint16_t src_port, uint16_t dst_port,
                                     const uint8_t* udp_data, int udp_len) {
    int udp_total = 8 + udp_len;              // UDP length field value
    int total_len = 12 + udp_total;           // pseudo + UDP header + data
    uint8_t* total_buf = (uint8_t*)kmalloc((uint32_t)total_len);
    if (!total_buf) return 0;
    net_memset(total_buf, 0, total_len);

    total_buf[0] = (uint8_t)((src_ip >> 24) & 0xFF);
    total_buf[1] = (uint8_t)((src_ip >> 16) & 0xFF);
    total_buf[2] = (uint8_t)((src_ip >> 8) & 0xFF);
    total_buf[3] = (uint8_t)(src_ip & 0xFF);
    total_buf[4] = (uint8_t)((dst_ip >> 24) & 0xFF);
    total_buf[5] = (uint8_t)((dst_ip >> 16) & 0xFF);
    total_buf[6] = (uint8_t)((dst_ip >> 8) & 0xFF);
    total_buf[7] = (uint8_t)(dst_ip & 0xFF);
    total_buf[8] = 0;
    total_buf[9] = IP_PROTO_UDP;
    total_buf[10] = (uint8_t)((udp_total >> 8) & 0xFF);
    total_buf[11] = (uint8_t)(udp_total & 0xFF);

    total_buf[12] = (uint8_t)(src_port >> 8);
    total_buf[13] = (uint8_t)(src_port & 0xFF);
    total_buf[14] = (uint8_t)(dst_port >> 8);
    total_buf[15] = (uint8_t)(dst_port & 0xFF);
    total_buf[16] = (uint8_t)((udp_total >> 8) & 0xFF);
    total_buf[17] = (uint8_t)(udp_total & 0xFF);
    // [18..19] checksum placeholder stays 0 (memset above)

    if (udp_data && udp_len > 0)
        net_memcpy(total_buf + 20, udp_data, udp_len);

    uint16_t cksum = net_checksum(total_buf, total_len);
    kfree(total_buf);
    return cksum;
}

// ---- UDP send ----
void udp_send_src(uint32_t src_ip, uint32_t dst_ip, uint16_t src_port,
                  uint16_t dst_port, const uint8_t* data, int data_len) {
    if (data_len <= 0 || data_len > UDP_MAX_PAYLOAD) return;

    uint8_t pkt[1514];
    UdpHeader* udp = (UdpHeader*)pkt;

    udp->src_port = htons(src_port);
    udp->dst_port = htons(dst_port);
    udp->length = htons((uint16_t)(8 + data_len));
    udp->checksum = 0;

    if (dst_ip != 0 && data){
        uint16_t cksum = udp_compute_checksum(src_ip, dst_ip, src_port,
                                              dst_port, data, data_len);
        if (cksum != 0) udp->checksum = cksum;
    }

    if (data && data_len > 0)
        net_memcpy(pkt + 8, data, data_len);

    ip_send_src(src_ip, dst_ip, IP_PROTO_UDP, pkt, 8 + data_len);
}

void udp_send(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
              const uint8_t* data, int data_len) {
    udp_send_src(netmod_ip(), dst_ip, src_port, dst_port, data, data_len);
}

// ---- UDP receive ----
void udp_incoming(const uint8_t* data, int len, uint32_t src_ip, uint16_t src_port) {
    if (len < UDP_HEADER_SIZE) return;

    const UdpHeader* udp = (const UdpHeader*)data;
    uint16_t dst_port = ntohs(udp->dst_port);
    uint16_t length = ntohs(udp->length);
    if (length < UDP_HEADER_SIZE || length > len) return;

    const uint8_t* payload = data + UDP_HEADER_SIZE;
    int payload_len = length - UDP_HEADER_SIZE;

    for (int i = 0; i < udp_sock_count; i++){
        UdpSock* sock = &udp_socks[i];
        if ((sock->local_port == dst_port || sock->local_port == 0) && sock->callback){
            sock->callback(src_ip, src_port, payload, payload_len);
        }
    }
}

// ---- UDP bind ----
int udp_bind(uint16_t port, void (*callback)(uint32_t src_ip, uint16_t src_port,
                                             const uint8_t* data, int len)) {
    if (port == 0) return -1;
    for (int i = 0; i < udp_sock_count; i++){
        if (udp_socks[i].local_port == port){
            udp_socks[i].callback = callback;
            return 0;
        }
    }
    if (udp_sock_count >= MAX_UDP_SOCKS) return -1;
    udp_socks[udp_sock_count].local_port = port;
    udp_socks[udp_sock_count].callback = callback;
    udp_sock_count++;
    return 0;
}

void udp_sendto(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
                const uint8_t* data, int data_len) {
    udp_send(dst_ip, src_port, dst_port, data, data_len);
}

uint32_t udp_get_local_ip(void){ return netmod_ip(); }

void udp_init(void){
    if (!udp_socks){
        udp_socks = (UdpSock*)kmalloc((uint32_t)(MAX_UDP_SOCKS * sizeof(UdpSock)));
        if (!udp_socks){ udp_sock_count = 0; return; }
    }
    net_memset(udp_socks, 0, MAX_UDP_SOCKS * sizeof(UdpSock));
    udp_sock_count = 0;
}
