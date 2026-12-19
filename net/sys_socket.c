// =====================================================================
//  sys_socket.c - POSIX socket API for NexOS
// ---------------------------------------------------------------------
//  Implements:
//    * sys_socket, sys_bind, sys_listen, sys_accept
//    * sys_connect, sys_send, sys_recv
//    * sys_close, sys_setsockopt, sys_getsockopt
//    * sys_select/poll
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "sys_socket.h"
#include "net_tcp.h"
#include "net_udp.h"
#include "net_icmp.h"

// ---- Socket Descriptor Table ----

#define MAX_SOCKS 8

struct Socket {
    int fd;              // File descriptor
    int type;            // SOCK_STREAM, SOCK_DGRAM, SOCK_RAW
    int protocol;        // IPPROTO_TCP, IPPROTO_UDP, IPPROTO_ICMP
    void* private;       // Protocol-specific data (TcpConn or UdpSock)
    int state;           // Socket state
};

static struct Socket sockets[MAX_SOCKS];
static int sock_init = 0;

// ---- Socket State Constants ----

#define SS_UNINIT  0
#define SS_CLOSED  1
#define SS_OPEN    2
#define SS_CONNECTING 3
#define SS_LISTEN   4
#define SS_CONNECTED 5
#define SS_CLOSING  6

// ---- External declarations ----

extern uint32_t our_ip;

// ---- socket() ----

int sys_socket(int domain, int type, int protocol) {
    if (!sock_init) {
        // Initialize socket subsystem
        sock_init = 1;
        net_tcp_init();
        net_udp_init();
        net_icmp_init();
    }
    
    // Find free slot
    for (int i = 0; i < MAX_SOCKS; i++) {
        if (sockets[i].state == SS_UNINIT || sockets[i].state == SS_CLOSED) {
            sockets[i].fd = i;
            sockets[i].type = type;
            sockets[i].protocol = protocol;
            sockets[i].state = SS_OPEN;
            sockets[i].private = NULL;
            
            // Protocol-specific initialization
            if (protocol == IPPROTO_TCP) {
                // Allocate TCP connection
                struct TcpConn* c = tcp_conn_alloc(our_ip, 0, 0, 0);
                if (c) {
                    sockets[i].private = c;
                    c->local_ip = our_ip;
                }
            } else if (protocol == IPPROTO_UDP) {
                // Allocate UDP socket
                // Will be bound later
            }
            
            return i;
        }
    }
    
    return -1;  // No free slots
}

// ---- bind() ----

int sys_bind(int fd, const struct sockaddr* addr, int addrlen) {
    if (fd < 0 || fd >= MAX_SOCKS) return -1;
    if (sockets[fd].state != SS_OPEN) return -1;
    
    const struct sockaddr_in* sin = (const struct sockaddr_in*)addr;
    if (addrlen < sizeof(struct sockaddr_in)) return -1;
    
    struct Socket* sock = &sockets[fd];
    
    if (sock->protocol == IPPROTO_TCP) {
        struct TcpConn* c = (struct TcpConn*)sock->private;
        if (!c) return -1;
        
        // Set local port
        c->local_port = ntohs(sin->sin_port);
        return 0;
    }
    
    if (sock->protocol == IPPROTO_UDP) {
        // UDP bind
        // Will be handled by net_udp_bind
        return 0;
    }
    
    return -1;
}

// ---- listen() ----

int sys_listen(int fd, int backlog) {
    if (fd < 0 || fd >= MAX_SOCKS) return -1;
    if (sockets[fd].state != SS_OPEN) return -1;
    
    struct Socket* sock = &sockets[fd];
    
    if (sock->protocol != IPPROTO_TCP) return -1;
    
    struct TcpConn* c = (struct TcpConn*)sock->private;
    if (!c) return -1;
    
    // Set listening state
    c->state = TCP_LISTEN;
    
    return 0;
}

// ---- accept() ----

int sys_accept(int fd, struct sockaddr* addr, socklen_t* addrlen) {
    if (fd < 0 || fd >= MAX_SOCKS) return -1;
    if (sockets[fd].state != SS_OPEN) return -1;
    
    struct Socket* sock = &sockets[fd];
    
    if (sock->protocol != IPPROTO_TCP) return -1;
    
    struct TcpConn* c = (struct TcpConn*)sock->private;
    if (!c) return -1;
    
    // Find established connection
    if (c->state == TCP_ESTABLISHED) {
        // Return new socket for this connection
        int new_fd = sys_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (new_fd < 0) return new_fd;
        
        // Copy connection state
        struct Socket* new_sock = &sockets[new_fd];
        struct TcpConn* new_c = tcp_conn_alloc(c->remote_ip, c->remote_port,
                                                  c->local_ip, c->local_port);
        if (new_c) {
            new_sock->private = new_c;
            new_c->state = TCP_ESTABLISHED;
        }
        
        if (addr && addrlen) {
            struct sockaddr_in* sin = (struct sockaddr_in*)addr;
            sin->sin_family = AF_INET;
            sin->sin_port = htons(c->remote_port);
            sin->sin_addr.s_addr = htonl(c->remote_ip);
            *addrlen = sizeof(struct sockaddr_in);
        }
        
        return new_fd;
    }
    
    // Wait for connection (poll-based)
    return -1;  // Not ready yet
}

// ---- connect() ----

int sys_connect(int fd, const struct sockaddr* addr, int addrlen) {
    if (fd < 0 || fd >= MAX_SOCKS) return -1;
    if (sockets[fd].state != SS_OPEN) return -1;
    
    struct Socket* sock = &sockets[fd];
    
    if (sock->protocol != IPPROTO_TCP) return -1;
    
    struct TcpConn* c = (struct TcpConn*)sock->private;
    if (!c) return -1;
    
    const struct sockaddr_in* sin = (const struct sockaddr_in*)addr;
    uint32_t remote_ip = our_ip;  // Default to local
    uint16_t remote_port;
    
    if (addr && addrlen >= sizeof(struct sockaddr_in)) {
        remote_ip = ntohl(sin->sin_addr.s_addr);
        remote_port = ntohs(sin->sin_port);
    } else {
        remote_port = htons(80);  // Default port
    }
    
    // Set remote addresses
    c->remote_ip = remote_ip;
    c->remote_port = remote_port;
    
    // Start connection
    c->state = TCP_SYN_SENT;
    
    // Send SYN
    tcp_output(c, TCP_SYN, NULL, 0);
    
    return 0;
}

// ---- send() ----

int sys_send(int fd, const void* buf, int len, int flags) {
    if (fd < 0 || fd >= MAX_SOCKS) return -1;
    if (sockets[fd].state != SS_OPEN && sockets[fd].state != SS_CONNECTED) return -1;
    
    struct Socket* sock = &sockets[fd];
    
    if (sock->protocol == IPPROTO_TCP) {
        struct TcpConn* c = (struct TcpConn*)sock->private;
        if (!c) return -1;
        
        // Write data to TCP
        return tcp_write(c, (const uint8_t*)buf, len);
    }
    
    if (sock->protocol == IPPROTO_UDP) {
        struct UdpSock* u = (struct UdpSock*)sock->private;
        if (!u) return -1;
        
        // Send UDP datagram
        udp_send(u->remote_ip, /*our_ip*/ 0, u->local_port, (const uint8_t*)buf, len);
        return len;
    }
    
    return -1;
}

// ---- recv() ----

int sys_recv(int fd, void* buf, int len, int flags) {
    if (fd < 0 || fd >= MAX_SOCKS) return -1;
    if (sockets[fd].state != SS_OPEN && sockets[fd].state != SS_CONNECTED) return -1;
    
    struct Socket* sock = &sockets[fd];
    
    if (sock->protocol == IPPROTO_TCP) {
        struct TcpConn* c = (struct TcpConn*)sock->private;
        if (!c) return -1;
        
        // Read from TCP receive buffer
        return tcp_read(c, (uint8_t*)buf, len);
    }
    
    if (sock->protocol == IPPROTO_UDP) {
        struct UdpSock* u = (struct UdpSock*)sock->private;
        if (!u) return -1;
        
        // Receive would need to be implemented with datagram queuing
        // For now return -1 (not implemented)
        return -1;
    }
    
    return -1;
}

// ---- close() ----

int sys_close(int fd) {
    if (fd < 0 || fd >= MAX_SOCKS) return -1;
    
    struct Socket* sock = &sockets[fd];
    
    if (sock->state == SS_UNINIT || sock->state == SS_CLOSED) return 0;
    
    if (sock->protocol == IPPROTO_TCP) {
        struct TcpConn* c = (struct TcpConn*)sock->private;
        if (c) {
            tcp_close(c);
        }
    }
    
    sock->state = SS_CLOSED;
    sock->private = NULL;
    
    return 0;
}

// ---- setsockopt() ----

int sys_setsockopt(int fd, int level, int optname, const void* optval, int optlen) {
    if (fd < 0 || fd >= MAX_SOCKS) return -1;
    
    struct Socket* sock = &sockets[fd];
    if (!sock || sock->state != SS_OPEN) return -1;
    
    if (sock->protocol == IPPROTO_TCP) {
        struct TcpConn* c = (struct TcpConn*)sock->private;
        if (!c) return -1;
        
        return tcp_setsockopt(c, level, optname, optval, optlen);
    }
    
    return -1;
}

// ---- getsockopt() ----

int sys_getsockopt(int fd, int level, int optname, void* optval, int* optlen) {
    if (fd < 0 || fd >= MAX_SOCKS) return -1;
    
    struct Socket* sock = &sockets[fd];
    if (!sock || sock->state != SS_OPEN) return -1;
    
    if (sock->protocol == IPPROTO_TCP) {
        struct TcpConn* c = (struct TcpConn*)sock->private;
        if (!c) return -1;
        
        return tcp_getsockopt(c, level, optname, optval, optlen);
    }
    
    return -1;
}

// ---- select() ----

int sys_select(int nfds, fd_set* readfds, fd_set* writefds,
                fd_set* exceptfds, struct timeval* timeout) {
    // Simple select implementation - check socket readability
    if (nfds <= 0) return 0;
    
    int max_fd = -1;
    int ready = 0;
    
    for (int i = 0; i < nfds; i++) {
        if (i >= MAX_SOCKS) break;
        
        struct Socket* sock = &sockets[i];
        if (sock->state == SS_OPEN || sock->state == SS_CONNECTED) {
            // Check if readable
            if (sock->protocol == IPPROTO_TCP) {
                struct TcpConn* c = (struct TcpConn*)sock->private;
                if (c && c->rx_len > 0) {
                    FD_SET(i, readfds);
                    if (i > max_fd) max_fd = i;
                    ready++;
                }
            } else if (sock->protocol == IPPROTO_UDP) {
                // UDP always has data available (datagram-oriented)
                FD_SET(i, readfds);
                if (i > max_fd) max_fd = i;
                ready++;
            }
        }
    }
    
    if (ready > 0 && timeout) {
        // Simulate timeout - just return ready count
        if (timeout->tv_sec > 0 || timeout->tv_usec > 0) {
            // Would need real timeout handling
        }
    }
    
    return ready;
}

// ---- get_local_ip() ----

uint32_t sys_get_local_ip(void) {
    return our_ip;
}

// Initialize socket subsystem
void sys_socket_init(void) {
    net_memset(sockets, 0, MAX_SOCKS * sizeof(struct Socket));
    for (int i = 0; i < MAX_SOCKS; i++) {
        sockets[i].state = SS_UNINIT;
    }
}

// Tick handler - call from kernel
void sys_socket_tick(void) {
    // Update TCP timers
    tcp_poll();
    
    // Update UDP
    udp_poll();  // Would need to add to net_udp.cpp
    
    // Increment tick counter
    tcp_ticks++;
}
