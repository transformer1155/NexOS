// =====================================================================
//  net_ip.h - IPv4 layer header for NexOS network stack
// ---------------------------------------------------------------------
//  Prototypes for IP layer functionality
// =====================================================================

#ifndef NET_IP_H
#define NET_IP_H

#include <stdint.h>
#include <stddef.h>

// IP protocol numbers
#define IP_PROTO_ICMP  1
#define IP_PROTO_TCP   6
#define IP_PROTO_UDP  17

// IP flags
#define IP_DF 0x4000  // Don't Fragment

// Function prototypes
void ip_init(void);
void ip_send(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int len);
void ip_send_icmp(uint32_t dst_ip, uint8_t type, const uint8_t* data, int len);
void ip_fragment_enable(bool enable);
uint32_t ip_get_local_ip(void);
uint32_t ip_get_gateway(void);

#endif // NET_IP_H
