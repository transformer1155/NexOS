// =====================================================================
//  net_udp.h - UDP layer header for NexOS network stack
// ---------------------------------------------------------------------
//  Prototypes for UDP layer functionality
// =====================================================================

#ifndef NET_UDP_H
#define NET_UDP_H

#include <stdint.h>
#include <stddef.h>

// Function prototypes
void udp_init(void);
void udp_send(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
              const uint8_t* data, int data_len);
void udp_sendto(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
                const uint8_t* data, int data_len);
int udp_bind(uint16_t port, void (*callback)(uint32_t src_ip, uint16_t src_port, const uint8_t* data, int len));
uint32_t udp_get_local_ip(void);

#endif // NET_UDP_H
