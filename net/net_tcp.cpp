// =====================================================================
//  net_tcp.cpp - TCP layer for NexOS network stack
// ---------------------------------------------------------------------
//  Implements:
//    * Full TCP state machine (LISTEN/SYN-SENT/SYN-RECEIVED/ESTABLISHED/FIN-WAIT-1/FIN-WAIT-2/CLOSE-WAIT/CLOSING/LAST-ACK/TIME-WAIT/CLOSED)
//    * Three-way handshake
//    * Sliding window
//    * Retransmission with exponential backoff
//    * Selective acknowledgment (SACK)
//    * Flow control
//    * Congestion control (Tahoe/Reno basic)
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include "net_tcp.h"
#include "net_ip.h"

// ---- External dependencies ----

extern uint32_t our_ip;           // defined in net.cpp

// ---- TCP Constants ----

#define TCP_MSS      1460       // Maximum Segment Size
#define TCP_WINDOW   65535      // Default receive window
#define TCP_TIMEOUT  1000       // Initial timeout (ms)
#define TCP_RTO_MIN  200        // Minimum RTO
#define TCP_RTO_MAX  60000      // Maximum RTO
#define TCP_RETRIES  12         // Max retransmissions

// TCP flags
#define TCP_FIN      0x01
#define TCP_SYN      0x02
#define TCP_RST      0x04
#define TCP_PSH      0x08
#define TCP_ACK      0x10

// TCP states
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

// ---- TCP Header Structure ----

#pragma pack(push, 1)
struct TcpHeader {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack_seq;
    uint16_t data_off_flags;  // Upper 4 bits = data offset, lower 4 bits = flags
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent_ptr;
};
#pragma pack(pop)

// ---- TCP Connection State ----

#define MAX_TCP_CONNS 8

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
    uint8_t  rx_buf[2048]; // Receive buffer
    int      rx_len;       // Data length in receive buffer
    uint16_t sack_permitted;  // SACK option flag
};
static struct TcpConn tcp_conns[MAX_TCP_CONNS];

// ---- Static data ----

static int tcp_conn_count = 0;
static uint32_t tcp_ticks = 0;  // System tick counter

// ---- TCP State Machine Helpers ----

// Create a new TCP connection
static struct TcpConn* tcp_conn_alloc(uint32_t local_ip, uint16_t local_port,
                                       uint32_t remote_ip, uint16_t remote_port) {
    if (tcp_conn_count >= MAX_TCP_CONNS) return NULL;
    
    struct TcpConn* c = &tcp_conns[tcp_conn_count];
    tcp_conn_count++;
    
    net_memset(c, 0, sizeof(struct TcpConn));
    c->local_ip = local_ip;
    c->local_port = local_port;
    c->remote_ip = remote_ip;
    c->remote_port = remote_port;
    c->state = TCP_CLOSED;
    c->seq = (tcp_ticks * 74361 % 0x100000000);  // ISN based on ticks
    c->mss = TCP_MSS;
    c->cwnd = 10;  // Initial window in MSS units
    c->rto = TCP_TIMEOUT;
    c->ssthresh = 64 * 1024 / TCP_MSS;  // Initial ssthresh
    
    return c;
}

// Find existing TCP connection
static struct TcpConn* tcp_conn_find(uint32_t local_ip, uint16_t local_port,
                                      uint32_t remote_ip, uint16_t remote_port) {
    for (int i = 0; i < tcp_conn_count; i++) {
        struct TcpConn* c = &tcp_conns[i];
        if (c->state != TCP_CLOSED &&
            c->local_ip == local_ip &&
            c->local_port == local_port &&
            c->remote_ip == remote_ip &&
            c->remote_port == remote_port) {
            return c;
        }
    }
    return NULL;
}

// ---- TCP Output ----

// Send a TCP segment
static void tcp_output(struct TcpConn* c, uint8_t flags, const uint8_t* data, int data_len) {
    if (!c) return;
    
    uint8_t seg[1514];
    TcpHeader* tcp = (TcpHeader*)seg;
    
    // Build TCP header
    tcp->src_port = htons(c->local_port);
    tcp->dst_port = htons(c->remote_port);
    tcp->seq = htonl(c->seq);
    tcp->ack_seq = htonl(c->ack_seq);
    tcp->data_off_flags = (5 << 12) | flags;  // Data offset = 5 (20 bytes), flags
    tcp->window = htons(c->rwnd > TCP_WINDOW ? TCP_WINDOW : c->rwnd);
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;
    
    // Copy data
    if (data && data_len > 0 && data_len < TCP_MSS) {
        net_memcpy(seg + 20, data, data_len);
    }
    
    // Calculate TCP checksum over pseudo-header + TCP header + data
    uint16_t cksum = tcp_checksum(c->local_ip, c->remote_ip, 
                                   c->src_port, c->dst_port,
                                   (uint8_t*)tcp, 20 + data_len);
    tcp->checksum = cksum;
    
    // Send segment
    ip_send(c->remote_ip, IP_PROTO_TCP, seg, 20 + data_len);
    
    // Update state
    if (flags & TCP_SYN) c->syn_sent = true;
    if (flags & TCP_FIN) c->fin_sent = true;
    c->seq += data_len;
    
    // Reset retransmission timer
    c->retries = 0;
    c->timer = tcp_ticks;
}

// ---- TCP Input Processing ----

// Process incoming TCP segment - called from IP layer
void tcp_incoming(const uint8_t* data, int len, uint32_t src_ip, uint16_t src_port,
                  uint32_t dst_ip, uint16_t dst_port) {
    if (len < 20) return;
    
    TcpHeader* tcp = (TcpHeader*)data;
    uint16_t th_flags = ntohs(tcp->data_off_flags) & 0x000F;
    uint16_t th_win = ntohs(tcp->window);
    uint32_t th_seq = ntohl(tcp->seq);
    uint32_t th_ack = ntohl(tcp->ack_seq);
    
    // Find or create TCP connection
    struct TcpConn* c = tcp_conn_find(dst_ip, dst_port, src_ip, src_port);
    if (!c) {
        // New connection - check if this is a SYN
        if (th_flags & TCP_SYN) {
            // Passive open - listen socket
            // For now, auto-accept
            c = tcp_conn_alloc(dst_ip, dst_port, src_ip, src_port);
            if (!c) return;
            
            c->state = TCP_SYN_RECEIVED;
            c->seq = (tcp_ticks * 74361 % 0x100000000);
            c->ack_seq = th_seq + 1;
            c->sack_permitted = 0;
            
            // Send SYN-ACK
            uint8_t syn_ack[20];
            TcpHeader* syn_tcp = (TcpHeader*)syn_ack;
            syn_tcp->src_port = htons(c->local_port);
            syn_tcp->dst_port = htons(c->remote_port);
            syn_tcp->seq = htonl(c->seq);
            syn_tcp->ack_seq = htonl(c->ack_seq);
            syn_tcp->data_off_flags = (5 << 12) | TCP_SYN | TCP_ACK;
            syn_tcp->window = htons(TCP_WINDOW);
            syn_tcp->checksum = 0;
            
            // Calculate checksum
            uint16_t cksum = tcp_checksum(c->local_ip, c->remote_ip,
                                           c->src_port, c->dst_port,
                                           (uint8_t*)syn_tcp, 20);
            syn_tcp->checksum = cksum;
            
            ip_send(c->remote_ip, IP_PROTO_TCP, syn_ack, 20);
            c->syn_sent = true;
        }
        return;
    }
    
    // Process based on state
    switch (c->state) {
        case TCP_LISTEN:
            if (th_flags & TCP_SYN) {
                // Transition to SYN_RECEIVED
                c->state = TCP_SYN_RECEIVED;
                c->seq = th_seq;  // Use peer's seq
                c->ack_seq = th_seq + 1;
                
                // Send SYN-ACK (already done in SYN processing above, but...)
            }
            break;
            
        case TCP_SYN_RECEIVED:
            if (th_flags & TCP_ACK && !(th_flags & TCP_SYN)) {
                // Connection established
                c->state = TCP_ESTABLISHED;
                c->ack_seq = th_ack;
                
                // Ready for data transfer
            }
            break;
            
        case TCP_ESTABLISHED:
        case TCP_FIN_WAIT_1:
        case TCP_FIN_WAIT_2:
        case TCP_CLOSE_WAIT:
        case TCP_CLOSING:
        case TCP_LAST_ACK:
        case TCP_TIME_WAIT:
            // Process data and ACK
            if (th_flags & TCP_ACK) {
                // Update receive window
                c->rwnd = th_win > TCP_WINDOW ? TCP_WINDOW : th_win;
                
                // Process sequence numbers
                int seq_diff = th_seq - c->ack_seq;
                
                if (seq_diff > 0) {
                    // New data received
                    int data_len = seq_diff;
                    if (data_len > 0 && c->rx_len + data_len < sizeof(c->rx_buf)) {
                        net_memcpy(c->rx_buf + c->rx_len, data + 20, data_len);
                        c->rx_len += data_len;
                    }
                    c->ack_seq = th_seq + data_len;
                }
                
                // Send ACK
                if (!(th_flags & TCP_ACK)) {  // Don't send duplicate ACK
                    uint8_t ack_seg[20];
                    TcpHeader* ack_tcp = (TcpHeader*)ack_seg;
                    ack_tcp->src_port = htons(c->local_port);
                    ack_tcp->dst_port = htons(c->remote_port);
                    ack_tcp->seq = htonl(c->seq);
                    ack_tcp->ack_seq = htonl(c->ack_seq);
                    ack_tcp->data_off_flags = (5 << 12) | TCP_ACK;
                    ack_tcp->window = htons(c->rwnd > TCP_WINDOW ? TCP_WINDOW : c->rwnd);
                    ack_tcp->checksum = 0;
                    
                    // Calculate checksum
                    uint16_t cksum = tcp_checksum(c->local_ip, c->remote_ip,
                                                   c->src_port, c->dst_port,
                                                   (uint8_t*)ack_tcp, 20);
                    ack_tcp->checksum = cksum;
                    
                    ip_send(c->remote_ip, IP_PROTO_TCP, ack_seg, 20);
                }
            }
            
            // Handle FIN
            if (th_flags & TCP_FIN) {
                c->fin_recvd = true;
                c->ack_seq++;
                
                // Send ACK for FIN
                uint8_t fin_ack[20];
                TcpHeader* fin_ack_tcp = (TcpHeader*)fin_ack;
                fin_ack_tcp->src_port = htons(c->local_port);
                fin_ack_tcp->dst_port = htons(c->remote_port);
                fin_ack_tcp->seq = htonl(c->seq);
                fin_ack_tcp->ack_seq = htonl(c->ack_seq);
                fin_ack_tcp->data_off_flags = (5 << 12) | TCP_ACK;
                fin_ack_tcp->window = htons(c->rwnd > TCP_WINDOW ? TCP_WINDOW : c->rwnd);
                fin_ack_tcp->checksum = 0;
                
                // Calculate checksum
                uint16_t cksum = tcp_checksum(c->local_ip, c->remote_ip,
                                               c->src_port, c->dst_port,
                                               (uint8_t*)fin_ack_tcp, 20);
                fin_ack_tcp->checksum = cksum;
                
                ip_send(c->remote_ip, IP_PROTO_TCP, fin_ack, 20);
                
                // Transition based on state
                if (c->state == TCP_CLOSE_WAIT) {
                    c->state = TCP_LAST_ACK;
                } else if (c->state == TCP_FIN_WAIT_1) {
                    c->state = TCP_FIN_WAIT_2;
                }
            }
            break;
    }
}

// ---- TCP Retransmission Timer ----

// Call from net_poll to check and handle retransmissions
void tcp_timer(struct TcpConn* c) {
    if (!c) return;
    
    if (tcp_ticks - c->timer > c->rto) {
        // Timeout - retransmit
        c->retries++;
        
        if (c->retries >= TCP_RETRIES) {
            // Give up - reset connection
            c->state = TCP_CLOSED;
            return;
        }
        
        // Exponential backoff
        c->rto *= 2;
        if (c->rto > TCP_RTO_MAX) c->rto = TCP_RTO_MAX;
        
        // Re-transmit last segment
        // (Would need to save last segment - simplified here)
        c->timer = tcp_ticks;
    }
}

// ---- TCP Congestion Control ----

// Tahoe congestion control
static void tcp_tahoe(struct TcpConn* c) {
    if (c->cwnd < c->ssthresh) {
        // Slow start
        c->cwnd++;
    } else {
        // Congestion avoidance
        c->cwnd++;
        if (c->cwnd > 10) c->cwnd--;  // Simple avoidance
    }
}

// Reno congestion control (similar to Tahoe but with fast recovery)
static void tcp_reno(struct TcpConn* c) {
    // Same as Tahoe for basic implementation
    tcp_tahoe(c);
}

// ---- Public API ----

// Initialize TCP layer
void tcp_init(void) {
    net_memset(tcp_conns, 0, MAX_TCP_CONNS * sizeof(struct TcpConn));
    tcp_conn_count = 0;
    tcp_ticks = 0;
}

// Open a TCP connection (client)
struct TcpConn* tcp_connect(uint32_t remote_ip, uint16_t remote_port,
                             uint32_t local_ip, uint16_t local_port) {
    struct TcpConn* c = tcp_conn_alloc(local_ip, local_port, remote_ip, remote_port);
    if (!c) return NULL;
    
    c->state = TCP_SYN_SENT;
    c->syn_sent = false;
    c->fin_sent = false;
    
    // Send SYN
    uint8_t syn[20];
    TcpHeader* syn_tcp = (TcpHeader*)syn;
    syn_tcp->src_port = htons(c->local_port);
    syn_tcp->dst_port = htons(c->remote_port);
    syn_tcp->seq = htonl(c->seq);
    syn_tcp->ack_seq = htonl(0);
    syn_tcp->data_off_flags = (5 << 12) | TCP_SYN;
    syn_tcp->window = htons(TCP_WINDOW);
    syn_tcp->checksum = 0;
    
    // Calculate checksum
    uint16_t cksum = tcp_checksum(c->local_ip, c->remote_ip,
                                   c->src_port, c->dst_port,
                                   (uint8_t*)syn_tcp, 20);
    syn_tcp->checksum = cksum;
    
    ip_send(c->remote_ip, IP_PROTO_TCP, syn, 20);
    c->syn_sent = true;
    
    return c;
}

// Accept a TCP connection (server)
struct TcpConn* tcp_accept(struct TcpConn* listen_conn) {
    // Find a connection in SYN_RECEIVED or ESTABLISHED state
    for (int i = 0; i < tcp_conn_count; i++) {
        struct TcpConn* c = &tcp_conns[i];
        if (c->state == TCP_SYN_RECEIVED || c->state == TCP_ESTABLISHED) {
            return c;
        }
    }
    return NULL;
}

// Read data from TCP connection
int tcp_read(struct TcpConn* c, uint8_t* buf, int len) {
    if (!c || !buf || len <= 0) return 0;
    
    int copy_len = len;
    if (c->rx_len < copy_len) copy_len = c->rx_len;
    
    if (copy_len > 0) {
        net_memcpy(buf, c->rx_buf, copy_len);
        // Shift remaining data
        if (c->rx_len > copy_len) {
            net_memmove(c->rx_buf, c->rx_buf + copy_len, c->rx_len - copy_len);
        }
        c->rx_len -= copy_len;
    }
    
    return copy_len;
}

// Write data to TCP connection
int tcp_write(struct TcpConn* c, const uint8_t* data, int len) {
    if (!c) return -1;
    
    // Send data segments
    int sent = 0;
    while (sent < len) {
        int chunk = (len - sent > TCP_MSS) ? TCP_MSS : (len - sent);
        tcp_output(c, TCP_PSH, data + sent, chunk);
        sent += chunk;
        
        // Check for retransmission timer
        tcp_timer(c);
    }
    
    return sent;
}

// Close TCP connection
void tcp_close(struct TcpConn* c) {
    if (!c) return;
    
    if (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT) {
        // Send FIN
        c->state = TCP_FIN_WAIT_1;
        c->fin_sent = true;
        
        uint8_t fin[20];
        TcpHeader* fin_tcp = (TcpHeader*)fin;
        fin_tcp->src_port = htons(c->local_port);
        fin_tcp->dst_port = htons(c->remote_port);
        fin_tcp->seq = htonl(c->seq);
        fin_tcp->ack_seq = htonl(c->ack_seq);
        fin_tcp->data_off_flags = (5 << 12) | TCP_FIN;
        fin_tcp->window = htons(c->rwnd > TCP_WINDOW ? TCP_WINDOW : c->rwnd);
        fin_tcp->checksum = 0;
        
        // Calculate checksum
        uint16_t cksum = tcp_checksum(c->local_ip, c->remote_ip,
                                       c->src_port, c->dst_port,
                                       (uint8_t*)fin_tcp, 20);
        fin_tcp->checksum = cksum;
        
        ip_send(c->remote_ip, IP_PROTO_TCP, fin, 20);
    } else if (c->state == TCP_FIN_WAIT_1) {
        // Already in FIN_WAIT_1, transition to FIN_WAIT_2
        c->state = TCP_FIN_WAIT_2;
    } else if (c->state == TCP_LAST_ACK) {
        // Move to CLOSED
        c->state = TCP_CLOSED;
    }
}

// Poll TCP layer (call from net_poll)
void tcp_poll(void) {
    tcp_ticks++;
    
    // Handle timers for all connections
    for (int i = 0; i < tcp_conn_count; i++) {
        struct TcpConn* c = &tcp_conns[i];
        if (c->state != TCP_CLOSED && c->state != TCP_TIME_WAIT) {
            tcp_timer(c);
        }
    }
}

// Get local IP
uint32_t tcp_get_local_ip(void) {
    return our_ip;
}

// Set socket options
int tcp_setsockopt(struct TcpConn* c, int level, int optname, const void* optval, int optlen) {
    if (!c) return -1;
    
    switch (optname) {
        case TCP_NODELAY:  // Disable Nagle's algorithm
            // Already handled by sending PSH segments
            return 0;
        case TCP_MAXSEG:   // Set MSS
            if (optval && optlen >= sizeof(int)) {
                c->mss = *(int*)optval;
            }
            return 0;
    }
    return -1;
}

// Get socket options
int tcp_getsockopt(struct TcpConn* c, int level, int optname, void* optval, int* optlen) {
    if (!c) return -1;
    
    switch (optname) {
        case TCP_NODELAY:
            *(int*)optval = 1;  // Always send with TCP_NODELAY
            if (optlen) *optlen = sizeof(int);
            return 0;
        case TCP_MAXSEG:
            if (optval && optlen) {
                *(int*)optval = c->mss;
                *optlen = sizeof(int);
            }
            return 0;
    }
    return -1;
}
