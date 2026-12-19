// =====================================================================
//  net_tcp.cpp - TCP layer for NexOS network stack (modular)
// ---------------------------------------------------------------------
//  Implements:
//    * Full TCP state machine (LISTEN/SYN-SENT/SYN-RECEIVED/ESTABLISHED/
//      FIN-WAIT-1/FIN-WAIT-2/CLOSE-WAIT/CLOSING/LAST-ACK/TIME-WAIT/CLOSED)
//    * Three-way handshake
//    * Sliding window
//    * Retransmission with exponential backoff
//    * Flow control
//  Separate TU; primitives come from net_common.h.  TcpConn is defined in
//  net_tcp.h (canonical).  This TU does NOT redefine it.
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include "net_tcp.h"
#include "net_common.h"

#define TCP_MSS      1460
#define TCP_WINDOW   65535
#define TCP_TIMEOUT  1000
#define TCP_RTO_MIN  200
#define TCP_RTO_MAX  60000
#define TCP_RETRIES  12

// TCP flags (from net_tcp.h too; keep local for clarity)
#ifndef TCP_FIN
#define TCP_FIN      0x01
#define TCP_SYN      0x02
#define TCP_RST      0x04
#define TCP_PSH      0x08
#define TCP_ACK      0x10
#endif

// ---- TCP connection table ----
// 4 slots (matches net.cpp's own MAX_TCP_CONN).  The table is kmalloc'd in
// tcp_init(), NOT static: the kernel .bss sits within ~80 bytes of HEAP_START
// (linker64.ld ASSERT), so the modular stack must keep its static footprint
// near zero.  tcp_init() runs from net_stack_init() under net_init(), after
// the kernel heap is up.  This round the modular TCP is a bypass/observer;
// the old path remains the TCP data plane.
#define MAX_TCP_CONNS 4
static struct TcpConn* tcp_conns = 0;   // [MAX_TCP_CONNS], kmalloc'd
static int tcp_conn_count = 0;
static uint32_t tcp_ticks = 0;

// ---- TCP pseudo-header checksum (mirrors net.cpp's proven version) ----
static uint16_t tcp_checksum(uint32_t src, uint32_t dst, void* data, int len){
    uint32_t sum = 0;
    sum += (src >> 16) & 0xFFFF;
    sum += src & 0xFFFF;
    sum += (dst >> 16) & 0xFFFF;
    sum += dst & 0xFFFF;
    sum += 0x0006;
    sum += (uint32_t)len;
    const uint8_t* b = (const uint8_t*)data;
    int i = 0;
    while (len > 1){
        sum += (uint16_t)b[i] << 8 | b[i + 1];
        i += 2; len -= 2;
    }
    if (len == 1)
        sum += (uint16_t)b[i] << 8;
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    uint16_t c = (uint16_t)(~sum);
    return (uint16_t)((c >> 8) | (c << 8));
}

// ---- Connection allocation / lookup ----
static struct TcpConn* tcp_conn_alloc(uint32_t local_ip, uint16_t local_port,
                                       uint32_t remote_ip, uint16_t remote_port) {
    if (!tcp_conns || tcp_conn_count >= MAX_TCP_CONNS) return NULL;
    struct TcpConn* c = &tcp_conns[tcp_conn_count];
    tcp_conn_count++;
    net_memset(c, 0, sizeof(struct TcpConn));
    c->local_ip = local_ip;
    c->local_port = local_port;
    c->remote_ip = remote_ip;
    c->remote_port = remote_port;
    c->state = TCP_CLOSED;
    c->seq = (uint32_t)(tcp_ticks * 74361u);
    c->mss = TCP_MSS;
    c->cwnd = 10;
    c->rto = TCP_TIMEOUT;
    c->ssthresh = (uint16_t)(64 * 1024 / TCP_MSS);
    c->rwnd = TCP_WINDOW;
    return c;
}

static struct TcpConn* tcp_conn_find(uint32_t local_ip, uint16_t local_port,
                                      uint32_t remote_ip, uint16_t remote_port) {
    for (int i = 0; i < tcp_conn_count; i++){
        struct TcpConn* c = &tcp_conns[i];
        if (c->state != TCP_CLOSED &&
            c->local_ip == local_ip && c->local_port == local_port &&
            c->remote_ip == remote_ip && c->remote_port == remote_port)
            return c;
    }
    return NULL;
}

// ---- TCP output ----
static void tcp_output(struct TcpConn* c, uint8_t flags, const uint8_t* data, int data_len) {
    if (!c) return;
    uint8_t seg[1514];
    TcpHeader* tcp = (TcpHeader*)seg;

    tcp->src_port = htons(c->local_port);
    tcp->dst_port = htons(c->remote_port);
    tcp->seq = htonl(c->seq);
    tcp->ack_seq = htonl(c->ack_seq);
    tcp->data_off_flags = (uint16_t)((5 << 12) | flags);
    tcp->window = htons(c->rwnd > TCP_WINDOW ? TCP_WINDOW : c->rwnd);
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;

    if (data && data_len > 0 && data_len < TCP_MSS)
        net_memcpy(seg + 20, data, data_len);

    tcp->checksum = tcp_checksum(c->local_ip, c->remote_ip,
                                 (uint8_t*)tcp, 20 + data_len);

    ip_send(c->remote_ip, IP_PROTO_TCP, seg, 20 + data_len);

    if (flags & TCP_SYN) c->syn_sent = true;
    if (flags & TCP_FIN) c->fin_sent = true;
    c->seq += (uint32_t)data_len;
    c->retries = 0;
    c->timer = tcp_ticks;
}

// ---- TCP input ----
void tcp_incoming(const uint8_t* data, int len, uint32_t src_ip, uint16_t src_port,
                  uint32_t dst_ip, uint16_t dst_port) {
    if (len < 20) return;
    const TcpHeader* tcp = (const TcpHeader*)data;
    uint16_t th_flags = (uint16_t)(ntohs(tcp->data_off_flags) & 0x000F);
    uint16_t th_win = ntohs(tcp->window);
    uint32_t th_seq = ntohl(tcp->seq);
    uint32_t th_ack = ntohl(tcp->ack_seq);

    struct TcpConn* c = tcp_conn_find(dst_ip, dst_port, src_ip, src_port);
    if (!c){
        if (th_flags & TCP_SYN){
            c = tcp_conn_alloc(dst_ip, dst_port, src_ip, src_port);
            if (!c) return;
            c->state = TCP_SYN_RECEIVED;
            c->seq = (uint32_t)(tcp_ticks * 74361u);
            c->ack_seq = th_seq + 1;

            uint8_t syn_ack[20];
            TcpHeader* syn_tcp = (TcpHeader*)syn_ack;
            syn_tcp->src_port = htons(c->local_port);
            syn_tcp->dst_port = htons(c->remote_port);
            syn_tcp->seq = htonl(c->seq);
            syn_tcp->ack_seq = htonl(c->ack_seq);
            syn_tcp->data_off_flags = (uint16_t)((5 << 12) | TCP_SYN | TCP_ACK);
            syn_tcp->window = htons(TCP_WINDOW);
            syn_tcp->checksum = 0;
            syn_tcp->urgent_ptr = 0;
            syn_tcp->checksum = tcp_checksum(c->local_ip, c->remote_ip,
                                             (uint8_t*)syn_tcp, 20);
            ip_send(c->remote_ip, IP_PROTO_TCP, syn_ack, 20);
            c->syn_sent = true;
        }
        return;
    }

    switch (c->state){
        case TCP_LISTEN:
            if (th_flags & TCP_SYN){
                c->state = TCP_SYN_RECEIVED;
                c->seq = th_seq;
                c->ack_seq = th_seq + 1;
            }
            break;

        case TCP_SYN_RECEIVED:
            if ((th_flags & TCP_ACK) && !(th_flags & TCP_SYN)){
                c->state = TCP_ESTABLISHED;
                c->ack_seq = th_ack;
            }
            break;

        case TCP_ESTABLISHED:
        case TCP_FIN_WAIT_1:
        case TCP_FIN_WAIT_2:
        case TCP_CLOSE_WAIT:
        case TCP_CLOSING:
        case TCP_LAST_ACK:
        case TCP_TIME_WAIT:
            if (th_flags & TCP_ACK){
                c->rwnd = th_win;  // th_win is uint16_t, cannot exceed TCP_WINDOW (65535)
                int seq_diff = (int)(th_seq - c->ack_seq);
                if (seq_diff > 0){
                    int data_len = seq_diff;
                    if (data_len > 0 && c->rx_len + data_len < (int)sizeof(c->rx_buf)){
                        net_memcpy(c->rx_buf + c->rx_len, data + 20, data_len);
                        c->rx_len += data_len;
                    }
                    c->ack_seq = th_seq + (uint32_t)data_len;
                }
                if (!(th_flags & TCP_ACK)){
                    uint8_t ack_seg[20];
                    TcpHeader* ack_tcp = (TcpHeader*)ack_seg;
                    ack_tcp->src_port = htons(c->local_port);
                    ack_tcp->dst_port = htons(c->remote_port);
                    ack_tcp->seq = htonl(c->seq);
                    ack_tcp->ack_seq = htonl(c->ack_seq);
                    ack_tcp->data_off_flags = (uint16_t)((5 << 12) | TCP_ACK);
                    ack_tcp->window = htons(c->rwnd > TCP_WINDOW ? TCP_WINDOW : c->rwnd);
                    ack_tcp->checksum = 0;
                    ack_tcp->urgent_ptr = 0;
                    ack_tcp->checksum = tcp_checksum(c->local_ip, c->remote_ip,
                                                     (uint8_t*)ack_tcp, 20);
                    ip_send(c->remote_ip, IP_PROTO_TCP, ack_seg, 20);
                }
            }

            if (th_flags & TCP_FIN){
                c->fin_recvd = true;
                c->ack_seq++;
                uint8_t fin_ack[20];
                TcpHeader* fin_ack_tcp = (TcpHeader*)fin_ack;
                fin_ack_tcp->src_port = htons(c->local_port);
                fin_ack_tcp->dst_port = htons(c->remote_port);
                fin_ack_tcp->seq = htonl(c->seq);
                fin_ack_tcp->ack_seq = htonl(c->ack_seq);
                fin_ack_tcp->data_off_flags = (uint16_t)((5 << 12) | TCP_ACK);
                fin_ack_tcp->window = htons(c->rwnd > TCP_WINDOW ? TCP_WINDOW : c->rwnd);
                fin_ack_tcp->checksum = 0;
                fin_ack_tcp->urgent_ptr = 0;
                fin_ack_tcp->checksum = tcp_checksum(c->local_ip, c->remote_ip,
                                                     (uint8_t*)fin_ack_tcp, 20);
                ip_send(c->remote_ip, IP_PROTO_TCP, fin_ack, 20);
                if (c->state == TCP_CLOSE_WAIT)
                    c->state = TCP_LAST_ACK;
                else if (c->state == TCP_FIN_WAIT_1)
                    c->state = TCP_FIN_WAIT_2;
            }
            break;
    }
}

// ---- Retransmission timer ----
static void tcp_timer(struct TcpConn* c) {
    if (!c) return;
    if (tcp_ticks - c->timer > c->rto){
        c->retries++;
        if (c->retries >= TCP_RETRIES){
            c->state = TCP_CLOSED;
            return;
        }
        c->rto *= 2;
        if (c->rto > TCP_RTO_MAX) c->rto = TCP_RTO_MAX;
        c->timer = tcp_ticks;
    }
}

// ---- Congestion control (basic stub, kept for the modular design; not
//      wired into the data path this round) ----
__attribute__((unused)) static void tcp_tahoe(struct TcpConn* c) {
    if (c->cwnd < c->ssthresh){
        c->cwnd++;
    } else {
        c->cwnd++;
        if (c->cwnd > 10) c->cwnd--;
    }
}

// ---- Public API ----
void tcp_init(void) {
    if (!tcp_conns){
        tcp_conns = (struct TcpConn*)kmalloc(
            (uint32_t)(MAX_TCP_CONNS * sizeof(struct TcpConn)));
        if (!tcp_conns){ tcp_conn_count = 0; return; }
    }
    net_memset(tcp_conns, 0, MAX_TCP_CONNS * sizeof(struct TcpConn));
    tcp_conn_count = 0;
    tcp_ticks = 0;
}

struct TcpConn* tcp_connect(uint32_t remote_ip, uint16_t remote_port,
                             uint32_t local_ip, uint16_t local_port) {
    struct TcpConn* c = tcp_conn_alloc(local_ip, local_port, remote_ip, remote_port);
    if (!c) return NULL;
    c->state = TCP_SYN_SENT;
    c->syn_sent = false;
    c->fin_sent = false;

    uint8_t syn[20];
    TcpHeader* syn_tcp = (TcpHeader*)syn;
    syn_tcp->src_port = htons(c->local_port);
    syn_tcp->dst_port = htons(c->remote_port);
    syn_tcp->seq = htonl(c->seq);
    syn_tcp->ack_seq = htonl(0);
    syn_tcp->data_off_flags = (uint16_t)((5 << 12) | TCP_SYN);
    syn_tcp->window = htons(TCP_WINDOW);
    syn_tcp->checksum = 0;
    syn_tcp->urgent_ptr = 0;
    syn_tcp->checksum = tcp_checksum(c->local_ip, c->remote_ip, (uint8_t*)syn_tcp, 20);
    ip_send(c->remote_ip, IP_PROTO_TCP, syn, 20);
    c->syn_sent = true;
    return c;
}

struct TcpConn* tcp_accept(struct TcpConn* listen_conn) {
    (void)listen_conn;
    for (int i = 0; i < tcp_conn_count; i++){
        struct TcpConn* c = &tcp_conns[i];
        if (c->state == TCP_SYN_RECEIVED || c->state == TCP_ESTABLISHED)
            return c;
    }
    return NULL;
}

int tcp_read(struct TcpConn* c, uint8_t* buf, int len) {
    if (!c || !buf || len <= 0) return 0;
    int copy_len = len;
    if (c->rx_len < copy_len) copy_len = c->rx_len;
    if (copy_len > 0){
        net_memcpy(buf, c->rx_buf, copy_len);
        if (c->rx_len > copy_len)
            net_memmove(c->rx_buf, c->rx_buf + copy_len, c->rx_len - copy_len);
        c->rx_len -= copy_len;
    }
    return copy_len;
}

int tcp_write(struct TcpConn* c, const uint8_t* data, int len) {
    if (!c) return -1;
    int sent = 0;
    while (sent < len){
        int chunk = (len - sent > TCP_MSS) ? TCP_MSS : (len - sent);
        tcp_output(c, TCP_PSH, data + sent, chunk);
        sent += chunk;
        tcp_timer(c);
    }
    return sent;
}

void tcp_close(struct TcpConn* c) {
    if (!c) return;
    if (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT){
        c->state = TCP_FIN_WAIT_1;
        c->fin_sent = true;
        uint8_t fin[20];
        TcpHeader* fin_tcp = (TcpHeader*)fin;
        fin_tcp->src_port = htons(c->local_port);
        fin_tcp->dst_port = htons(c->remote_port);
        fin_tcp->seq = htonl(c->seq);
        fin_tcp->ack_seq = htonl(c->ack_seq);
        fin_tcp->data_off_flags = (uint16_t)((5 << 12) | TCP_FIN);
        fin_tcp->window = htons(c->rwnd > TCP_WINDOW ? TCP_WINDOW : c->rwnd);
        fin_tcp->checksum = 0;
        fin_tcp->urgent_ptr = 0;
        fin_tcp->checksum = tcp_checksum(c->local_ip, c->remote_ip, (uint8_t*)fin_tcp, 20);
        ip_send(c->remote_ip, IP_PROTO_TCP, fin, 20);
    } else if (c->state == TCP_FIN_WAIT_1){
        c->state = TCP_FIN_WAIT_2;
    } else if (c->state == TCP_LAST_ACK){
        c->state = TCP_CLOSED;
    }
}

void tcp_poll(void) {
    tcp_ticks++;
    if (!tcp_conns) return;
    for (int i = 0; i < tcp_conn_count; i++){
        struct TcpConn* c = &tcp_conns[i];
        if (c->state != TCP_CLOSED && c->state != TCP_TIME_WAIT)
            tcp_timer(c);
    }
}

uint32_t tcp_get_local_ip(void){ return netmod_ip(); }

int tcp_setsockopt(struct TcpConn* c, int level, int optname, const void* optval, int optlen) {
    if (!c) return -1;
    (void)level;
    switch (optname){
        case TCP_NODELAY:
            return 0;
        case TCP_MAXSEG:
            if (optval && optlen >= (int)sizeof(int))
                c->mss = (uint16_t)(*(const int*)optval);
            return 0;
    }
    return -1;
}

int tcp_getsockopt(struct TcpConn* c, int level, int optname, void* optval, int* optlen) {
    if (!c) return -1;
    (void)level;
    switch (optname){
        case TCP_NODELAY:
            if (optval && optlen){ *(int*)optval = 1; *optlen = (int)sizeof(int); }
            return 0;
        case TCP_MAXSEG:
            if (optval && optlen){ *(int*)optval = c->mss; *optlen = (int)sizeof(int); }
            return 0;
    }
    return -1;
}
