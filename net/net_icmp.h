// =====================================================================
//  net_icmp.h - ICMP layer header for NexOS network stack
// ---------------------------------------------------------------------
//  Prototypes for ICMP layer functionality
// =====================================================================

#ifndef NET_ICMP_H
#define NET_ICMP_H

#include <stdint.h>
#include <stddef.h>

// ICMP types
#define ICMP_ECHO_REPLY   0
#define ICMP_ECHO_REQUEST 8
#define ICMP_DEST_UNREACH 3
#define ICMP_SOURCE_QUENCH 4
#define ICMP_REDIRECT     5
#define ICMP_TIMXCEED 11
#define ICMP_PARAMPROB 12

// ICMP codes
#define ICMP_UNREACH_NET    0
#define ICMP_UNREACH_HOST   1
#define ICMP_UNREACH_PROTO  2
#define ICMP_UNREACH_PORT   3
#define ICMP_TIMXCEED_INTRANS 0
#define ICMP_TIMXCEED_REASSEM 1
#define ICMP_PARAMPROB_OPTFAIL 0

// Function prototypes
void icmp_init(void);
void icmp_echo_request(uint32_t dst_ip, uint16_t id, uint16_t seq);
void icmp_handle(const uint8_t* data, int len, uint32_t src_ip);
void icmp_poll(void);

#endif // NET_ICMP_H
