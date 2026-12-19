// =====================================================================
//  sys_socket.h - POSIX socket API header for NexOS
// ---------------------------------------------------------------------
//  Freestanding subset.  in_addr / sockaddr / socklen_t / fd_set are
//  defined here (no hosted sys/types.h).  Shared primitives come from
//  net_common.h.
// =====================================================================

#ifndef SYS_SOCKET_H
#define SYS_SOCKET_H

#include <stdint.h>
#include <stddef.h>
#include "net_common.h"

// ---- POSIX scalar types (freestanding) -------------------------------
typedef unsigned int socklen_t;

// ---- Address family / socket types / protocols ------------------------
#define AF_INET 2

#define SOCK_STREAM 1  // TCP
#define SOCK_DGRAM  2  // UDP
#define SOCK_RAW    3  // Raw

#define IPPROTO_TCP   6
#define IPPROTO_UDP  17
#define IPPROTO_ICMP  1

// Socket states
#define SS_UNINIT  0
#define SS_CLOSED  1
#define SS_OPEN    2
#define SS_CONNECTING 3
#define SS_LISTEN   4
#define SS_CONNECTED 5
#define SS_CLOSING  6

// Socket options
#define TCP_NODELAY  1
#define TCP_MAXSEG   2

// ---- Sockets address structures --------------------------------------
struct in_addr {
    uint32_t s_addr;
};

struct sockaddr {
    uint16_t sa_family;
    char     sa_data[14];
};

struct sockaddr_in {
    short            sin_family;
    unsigned short   sin_port;
    struct in_addr   sin_addr;
    char             sin_zero[8];
};

// fd_set for select()
struct fd_set {
    uint32_t fds_map[64 / 32];  // 64 file descriptors
};
typedef struct fd_set fd_set;   // C-compatible alias (C++ keeps struct tag too)

// timeval structure
struct timeval {
    long    tv_sec;   // seconds
    long    tv_usec;  // microseconds
};

// fd_set functions
void FD_ZERO(struct fd_set* set);
void FD_SET(int fd, struct fd_set* set);
void FD_CLR(int fd, struct fd_set* set);
int  FD_ISSET(int fd, const struct fd_set* set);

// Socket functions
int sys_socket(int domain, int type, int protocol);
int sys_bind(int fd, const struct sockaddr* addr, int addrlen);
int sys_listen(int fd, int backlog);
int sys_accept(int fd, struct sockaddr* addr, socklen_t* addrlen);
int sys_connect(int fd, const struct sockaddr* addr, int addrlen);
int sys_send(int fd, const void* buf, int len, int flags);
int sys_recv(int fd, void* buf, int len, int flags);
int sys_close(int fd);
int sys_setsockopt(int fd, int level, int optname, const void* optval, int optlen);
int sys_getsockopt(int fd, int level, int optname, void* optval, int* optlen);
int sys_select(int nfds, fd_set* readfds, fd_set* writefds,
                fd_set* exceptfds, struct timeval* timeout);
void sys_socket_init(void);
uint32_t sys_get_local_ip(void);

#endif // SYS_SOCKET_H
