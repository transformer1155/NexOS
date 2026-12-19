// =====================================================================
//  net_tcp.h - TCP layer header for NexOS network stack
// ---------------------------------------------------------------------
//  Canonical TcpConn definition + TCP constants.  Shared primitives come
//  from net_common.h.  net_tcp.cpp includes this header and does NOT
//  redefine TcpConn (the duplicate in the draft is removed).
// =====================================================================

#ifndef NET_TCP_H
#define NET_TCP_H

#include "net_common.h"

// TCP state constants
#define TCP_CLOSED        0
#define TCP_LISTEN        1
#define TCP_SYN_SENT      2
#define TCP_SYN_RECEIVED  3
#define TCP_ESTABLISHED   4
#define TCP_FIN_WAIT_1    5
#define TCP_FIN_WAIT_2    6
#define TCP_CLOSE_WAIT    7
#define TCP_CLOSING       8
#define TCP_LAST_ACK      9
#define TCP_TIME_WAIT     10

// TCP flags
#define TCP_FIN  0x01
#define TCP_SYN  0x02
#define TCP_RST  0x04
#define TCP_PSH  0x08
#define TCP_ACK  0x10

// TCP options
#define TCP_NODELAY  1  // Disable Nagle's algorithm
#define TCP_MAXSEG  2   // Set MSS

// ---- Canonical TCP connection structure ----
struct TcpConn {
    uint32_t local_ip;
    uint16_t local_port;
    uint32_t remote_ip;
    uint16_t remote_port;
    uint8_t  state;
    uint32_t seq;          // Next sequence number to send
    uint32_t ack_seq;      // Next expected sequence number from peer
    uint16_t ssthresh;     // Slow start threshold
    uint16_t cwnd;         // Congestion window (in MSS units)
    uint16_t rwnd;         // Receive window
    uint16_t mss;          // Maximum segment size
    uint16_t retries;      // Retransmission count
    uint32_t rto;          // Retransmission timeout (ticks)
    uint32_t timer;        // Timer counter
    bool     syn_sent;     // SYN has been sent
    bool     syn_recvd;    // SYN has been received
    bool     fin_sent;     // FIN has been sent
    bool     fin_recvd;    // FIN has been received
    uint8_t  rx_buf[1024]; // Receive buffer (kept small: the modular stack is
                           // bypass/observer this round; net.cpp's old path
                           // stays the TCP data plane.  4 conn slots x 1 KiB
                           // keeps the kernel .bss inside HEAP_START.)
    int      rx_len;       // Data length in receive buffer
    uint16_t sack_permitted;  // SACK option flag
};

#endif // NET_TCP_H
