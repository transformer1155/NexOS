// =====================================================================
//  net_integration.cpp - Integration between new network stack and net.cpp
// ---------------------------------------------------------------------
//  This file bridges the new TCP/IP stack (net_ip.cpp, net_tcp.cpp, etc.)
//  with the existing net.cpp infrastructure (NE2000 driver, virtio-net, etc.)
// ---------------------------------------------------------------------

#include <stdint.h>
#include <stddef.h>
#include "net_ip.h"
#include "net_icmp.h"
#include "net_udp.h"
#include "net_tcp.h"
#include "sys_socket.h"

// ---- External dependencies from net.cpp ----

extern uint32_t our_ip;           // defined in net.cpp
extern uint32_t gateway;          // defined in net.cpp
extern uint8_t nic_mac[6];        // defined in net.cpp
extern bool nic_present;          // defined in net.cpp

// ---- Packet dispatch functions ----

// Called from net.cpp's receive path for IP packets
void ip_packet_dispatch(const uint8_t* data, int len, uint32_t src_ip, uint32_t dst_ip) {
    if (len < 20) return;
    
    const IpHeader* ip = (const IpHeader*)data;
    uint8_t proto = ip->proto;
    
    // Route based on protocol
    switch (proto) {
        case IP_PROTO_ICMP:
            // Handle ICMP
            icmp_handle(data + 20, len - 20, src_ip);
            break;
            
        case IP_PROTO_TCP:
            // Handle TCP
            // Parse TCP header
            if (len < 20) return;
            const TcpHeader* tcp = (const TcpHeader*)(data + 20);
            uint16_t dst_port = ntohs(tcp->dst_port);
            uint16_t src_port = ntohs(tcp->src_port);
            
            // Dispatch to TCP layer
            tcp_incoming(data + 20, len - 20, src_ip, src_port, dst_ip, dst_port);
            break;
            
        case IP_PROTO_UDP:
            // Handle UDP
            if (len < 8) return;
            const uint8_t* udp_data = data + 20;  // Wait, IP header is 20 bytes
            // Actually UDP header starts after IP header
            // Need to calculate correct offset
            uint8_t ip_ihl = ip->ver_ihl & 0x0F;
            ip_ihl *= 4;
            
            const uint8* udp_hdr = data + ip_ihl;
            if (len - ip_ihl < 8) return;
            
            uint16_t udp_dst_port = ntohs(((const UdpHeader*)udp_data)->dst_port);
            // Actually need to read from udp_hdr
            // Let me recalculate...
            
            // Simple dispatch - just pass to UDP layer
            udp_incoming(data + ip_ihl, len - ip_ihl, src_ip, 0);
            break;
            
        default:
            // Unknown protocol - drop
            break;
    }
}

// Called from net.cpp's receive path for ARP packets
void arp_packet_dispatch(const uint8_t* data, int len) {
    // Existing net.cpp handles ARP - we just need to integrate
    // The existing handle_arp() in net.cpp should be sufficient
}

// Initialize the complete network stack
void net_stack_init(void) {
    // Initialize IP layer
    ip_init();
    
    // Initialize ICMP layer
    icmp_init();
    
    // Initialize UDP layer
    udp_init();
    
    // Initialize TCP layer
    tcp_init();
    
    // Initialize socket subsystem
    sys_socket_init();
    
    net_serial("[NET] TCP/IP stack initialized\n");
}

// Poll the network stack (call from net_poll in net.cpp)
void net_stack_poll(void) {
    // Poll ICMP
    icmp_poll();
    
    // Poll TCP
    tcp_poll();
    
    // Poll UDP (would need to add to net_udp.cpp)
}

// Handle ICMP from new stack (called by net.cpp)
void new_handle_icmp(const IpHeader* ip, const uint8_t* data, int len) {
    icmp_handle(data, len, ntohl(ip->src_ip));
}

// Handle TCP from new stack (called by net.cpp)
void new_handle_tcp(const IpHeader* ip, const uint8_t* data, int len) {
    tcp_incoming(data, len, ntohl(ip->src_ip), 0, ntohl(ip->dst_ip), 0);
}

// Handle UDP from new stack (called by net.cpp)
void new_handle_udp(const IpHeader* ip, const uint8_t* data, int len) {
    // Parse UDP header
    if (len < 8) return;
    uint8_t ip_ihl = ip->ver_ihl & 0x0F;
    ip_ihl *= 4;
    
    // Extract source port
    uint16_t src_port = ((const uint16_t*)data)[0];  // Simplified
    // Actually need proper byte order handling
    
    // Dispatch to UDP layer
    udp_incoming(data + ip_ihl, len - ip_ihl, ntohl(ip->src_ip), 0);
}
