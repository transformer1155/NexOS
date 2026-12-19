// =====================================================================
//  net_udp.cpp - UDP layer for NexOS network stack
// ---------------------------------------------------------------------
//  Implements:
//    * UDP datagram send/receive
//    * Port demultiplexing
//    * Checksum calculation (pseudo-header)
//    * Basic UDP socket API
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include "net_udp.h"
#include "net_ip.h"

// ---- External dependencies ----

extern uint32_t our_ip;           // defined in net.cpp

// ---- UDP Constants ----

#define UDP_HEADER_SIZE 8
#define UDP_MIN_PORT 1024
#define UDP_MAX_PORT 65535

// ---- UDP Socket Table ----

#define MAX_UDP_SOCKS 8

struct UdpSock {
    uint16_t local_port;   // Local port we're listening on
    uint16_t remote_port;  // Remote port (0 for wildcard)
    uint32_t remote_ip;    // Remote IP (0 for wildcard)
    bool     connected;    // Whether connection-oriented
    void     (*callback)(uint32_t src_ip, uint16_t src_port, const uint8_t* data, int len);
};

static UdpSock udp_socks[MAX_UDP_SOCKS];
static int udp_sock_count = 0;

// ---- UDP Checksum ----

// Compute UDP checksum over pseudo-header + UDP header + data
static uint16_t udp_compute_checksum(uint32_t src_ip, uint32_t dst_ip,
                                      uint16_t src_port, uint16_t dst_port,
                                      const uint8_t* udp_data, int udp_len) {
    // Pseudo-header
    uint8_t pseudo_buf[12];
    
    // Source IP (4 bytes) - in network order already
    pseudo_buf[0] = (uint8_t)((src_ip >> 24) & 0xFF);
    pseudo_buf[1] = (uint8_t)((src_ip >> 16) & 0xFF);
    pseudo_buf[2] = (uint8_t)((src_ip >> 8) & 0xFF);
    pseudo_buf[3] = (uint8_t)(src_ip & 0xFF);
    
    // Dest IP (4 bytes)
    pseudo_buf[4] = (uint8_t)((dst_ip >> 24) & 0xFF);
    pseudo_buf[5] = (uint8_t)((dst_ip >> 16) & 0xFF);
    pseudo_buf[6] = (uint8_t)((dst_ip >> 8) & 0xFF);
    pseudo_buf[7] = (uint8_t)(dst_ip & 0xFF);
    
    // Zero padding (1 byte) + Protocol (1 byte) + UDP length (2 bytes)
    pseudo_buf[8] = 0;          // Zero
    pseudo_buf[9] = IP_PROTO_UDP;  // Protocol
    pseudo_buf[10] = (uint8_t)((udp_len >> 8) & 0xFF);
    pseudo_buf[11] = (uint8_t)(udp_len & 0xFF);
    
    // Now compute checksum over pseudo-header + UDP header + data
    int total_len = 12 + 8 + udp_len;  // pseudo-header(12) + UDP header(8) + data
    uint8_t* total_buf = (uint8_t*)kmalloc(total_len);
    if (!total_buf) return 0;
    
    net_memcpy(total_buf, pseudo_buf, 12);
    
    // UDP header
    uint16_t len_net = htons((uint16_t)(8 + udp_len));
    total_buf[12] = (uint8_t)(len_net >> 8);
    total_buf[13] = (uint8_t)(len_net & 0xFF);
    total_buf[14] = (uint8_t)(src_port >> 8);
    total_buf[15] = (uint8_t)(src_port & 0xFF);
    total_buf[16] = (uint8_t)(dst_port >> 8);
    total_buf[17] = (uint8_t)(dst_port & 0xFF);
    
    // Copy data
    net_memcpy(total_buf + 18, udp_data, udp_len);
    
    uint16_t cksum = ip_compute_checksum(total_buf, total_len);
    kfree(total_buf);
    return cksum;
}

// ---- UDP Output ----

// Send a UDP datagram
void udp_send(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
              const uint8_t* data, int data_len) {
    if (data_len <= 0 || data_len > 1472) return;  // Max UDP payload
    
    uint8_t pkt[1514];
    UdpHeader* udp = (UdpHeader*)pkt;
    
    // Build UDP header
    udp->src_port = htons(src_port);
    udp->dst_port = htons(dst_port);
    int total_len = 8 + data_len;
    udp->length = htons((uint16_t)total_len);
    udp->checksum = 0;  // Optional for IPv4
    
    // Compute checksum if we have a destination
    if (dst_ip != 0) {
        uint16_t cksum = udp_compute_checksum(our_ip, dst_ip, src_port, dst_port, data, data_len);
        if (cksum != 0) {
            udp->checksum = cksum;
        }
    }
    
    // Copy data
    net_memcpy(pkt + 8, data, data_len);
    
    // Send IP packet
    ip_send(dst_ip, IP_PROTO_UDP, pkt, total_len);
}

// ---- UDP Input Processing ----

// Process incoming UDP packet - called from IP layer
void udp_incoming(const uint8_t* data, int len, uint32_t src_ip, uint16_t src_port) {
    if (len < UDP_HEADER_SIZE) return;
    
    UdpHeader* udp = (UdpHeader*)data;
    uint16_t dst_port = ntohs(udp->dst_port);
    uint16_t src_port_ntoh = ntohs(udp->src_port);
    uint16_t length = ntohs(udp->length);
    
    // Verify length
    if (length < UDP_HEADER_SIZE || length > len) return;
    
    // Find matching socket
    for (int i = 0; i < udp_sock_count; i++) {
        UdpSock* sock = &udp_socks[i];
        
        // Check if port matches
        if (sock->local_port == dst_port || sock->local_port == 0) {
            // Deliver to callback
            if (sock->callback) {
                sock->callback(src_ip, src_port_ntoh, data + UDP_HEADER_SIZE, length - UDP_HEADER_SIZE);
            }
        }
    }
}

// ---- UDP Socket API ----

// Bind a UDP port
int udp_bind(uint16_t port, void (*callback)(uint32_t src_ip, uint16_t src_port, const uint8_t* data, int len)) {
    if (port == 0) return -1;
    
    // Check if port already bound
    for (int i = 0; i < udp_sock_count; i++) {
        if (udp_socks[i].local_port == port) {
            // Replace callback
            udp_socks[i].callback = callback;
            return 0;
        }
    }
    
    // Find free slot
    if (udp_sock_count >= MAX_UDP_SOCKS) return -1;
    
    udp_socks[udp_sock_count].local_port = port;
    udp_socks[udp_sock_count].callback = callback;
    udp_sock_count++;
    
    return 0;
}

// Send a UDP datagram
void udp_sendto(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
                const uint8_t* data, int data_len) {
    udp_send(dst_ip, src_port, dst_port, data, data_len);
}

// Get local IP
uint32_t udp_get_local_ip(void) {
    return our_ip;
}

// Initialize UDP layer
void udp_init(void) {
    // Clear socket table
    for (int i = 0; i < MAX_UDP_SOCKS; i++) {
        udp_socks[i].local_port = 0;
        udp_socks[i].callback = NULL;
    }
    udp_sock_count = 0;
}
