// =====================================================================
//  sys_socket.h - POSIX socket API header for NexOS
// ---------------------------------------------------------------------
//  Prototypes for socket subsystem
// =====================================================================

#ifndef SYS_SOCKET_H
#define SYS_SOCKET_H

#include <stdint.h>
#include <stddef.h>

// Address family
#define AF_INET 2

// Socket types
#define SOCK_STREAM 1  // TCP
#define SOCK_DGRAM  2  // UDP
#define SOCK_RAW    3  // Raw

// Protocol levels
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

// sockaddr_in structure
struct sockaddr_in {
    short            sin_family;
    unsigned short   sin_port;
    struct in_addr   sin_addr;
    char             sin_zero[8];
};

// in_addr structure
struct in_addr {
    uint32_t s_addr;
};

// fd_set for select()
struct fd_set {
    uint32_t fds_map[64 / 32];  // 64 file descriptors
};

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

#endif // SYS_SOCKET_H
