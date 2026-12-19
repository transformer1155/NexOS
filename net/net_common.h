// =====================================================================
//  net_common.h - shared freestanding primitives for the net/ modular stack
// ---------------------------------------------------------------------
//  Each net_*.cpp is a separate translation unit linked into the 64-bit
//  kernel.  net.cpp (the self-contained Stage-21 stack) keeps its own
//  private helpers as `static`, so these modules must NOT rely on them.
//  This header gives every net/ module self-contained freestanding
//  primitives: byte-order helpers, memory routines, a COM1 serial logger,
//  the packed packet structures, and the NIC access abstraction that
//  net_integration.cpp implements against net.cpp's raw NIC exports.
//
//  No hosted headers, no libc, no global operator new.  kmalloc/kfree are
//  declared here as extern "C" because the kernel exports them.
// =====================================================================

#ifndef NET_COMMON_H
#define NET_COMMON_H

#include <stdint.h>
#include <stddef.h>

#ifndef NULL
#define NULL 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

// ---- Kernel heap (exported by the 64-bit kernel) ----------------------
void* kmalloc(uint32_t size);
void  kfree(void* ptr);

// ---- Byte-order helpers (little-endian host, big-endian wire) ---------
#define NET_SW16(x)  ((uint16_t)(((x) >> 8) | ((x) << 8)))
#define NET_SW32(x)  ((uint32_t)(((x) >> 24) | ((x) << 24) | \
                                 (((x) >> 8) & 0xFF00) | (((x) << 8) & 0xFF0000)))
#define htons(x) NET_SW16(x)
#define ntohs(x) NET_SW16(x)
#define htonl(x) NET_SW32(x)
#define ntohl(x) NET_SW32(x)

// IPv4 address: readable big-endian-looking integer (see net.cpp).
#define IPV4(a,b,c,d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | \
                       ((uint32_t)(c) <<  8) |  (uint32_t)(d))

// ---- Freestanding memory / string helpers -----------------------------
static inline void* net_memset(void* d, int v, int n){
    unsigned char* p = (unsigned char*)d;
    while (n--) *p++ = (unsigned char)v;
    return d;
}
static inline void* net_memcpy(void* d, const void* s, int n){
    unsigned char* dp = (unsigned char*)d;
    const unsigned char* sp = (const unsigned char*)s;
    while (n--) *dp++ = *sp++;
    return d;
}
static inline void* net_memmove(void* d, const void* s, int n){
    unsigned char* dp = (unsigned char*)d;
    const unsigned char* sp = (const unsigned char*)s;
    if (dp < sp || dp >= sp + n){
        while (n--) *dp++ = *sp++;
    } else {
        dp += n; sp += n;
        while (n--) *--dp = *--sp;
    }
    return d;
}
static inline int net_strlen(const char* s){ int n = 0; while (s[n]) n++; return n; }
static inline int net_strcmp(const char* a, const char* b){
    while (*a && *a == *b){ a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
static inline int net_strncmp(const char* a, const char* b, int n){
    while (n > 0 && *a && *a == *b){ a++; b++; n--; }
    return n == 0 ? 0 : (unsigned char)*a - (unsigned char)*b;
}

// ---- Serial logging (COM1) --------------------------------------------
static inline void net_serial(const char* s){
    while (*s) __asm__ __volatile__("outb %0,%1" ::
                                    "a"((uint8_t)*s++), "Nd"((uint16_t)0x3F8));
}
static inline void net_serial_dec(int v){
    if (v < 0){ net_serial("-"); v = -v; }
    char buf[12]; int p = 0;
    if (v == 0) buf[p++] = '0';
    while (v > 0){ buf[p++] = (char)('0' + (v % 10)); v /= 10; }
    while (p > 0){ --p; char c[2] = {buf[p], 0}; net_serial(c); }
}
static inline void net_serial_ip(uint32_t ip){
    char buf[20]; int p = 0;
    unsigned oct[4];
    oct[0] = (ip >> 24) & 0xFF; oct[1] = (ip >> 16) & 0xFF;
    oct[2] = (ip >> 8) & 0xFF;  oct[3] = ip & 0xFF;
    for (int i = 0; i < 4; i++){
        unsigned o = oct[i];
        if (o >= 100){ buf[p++] = (char)('0' + o / 100); o %= 100; }
        if (o >= 10){ buf[p++] = (char)('0' + o / 10); o %= 10; }
        buf[p++] = (char)('0' + o);
        if (i < 3) buf[p++] = '.';
    }
    buf[p] = 0;
    net_serial(buf);
}

// ---- Ethernet / protocol type constants --------------------------------
#define ETH_ARP       0x0806
#define ETH_IP        0x0800
#define ETH_BROADCAST "\xFF\xFF\xFF\xFF\xFF\xFF"

#define IP_PROTO_ICMP 1
#define IP_PROTO_TCP  6
#define IP_PROTO_UDP  17

#define IP_DF  0x4000  // Don't Fragment flag
#define IP_MF  0x2000  // More Fragments flag
#define IP_FO_OFFSET_MASK 0x1FFF

// ---- Packed packet structures ------------------------------------------
struct __attribute__((packed)) EthHeader {
    uint8_t  dst[6];
    uint8_t  src[6];
    uint16_t type;
};

struct __attribute__((packed)) ArpPacket {
    uint16_t htype;
    uint16_t ptype;
    uint8_t  hlen;
    uint8_t  plen;
    uint16_t op;
    uint8_t  sender_mac[6];
    uint32_t sender_ip;
    uint8_t  target_mac[6];
    uint32_t target_ip;
};

struct __attribute__((packed)) IpHeader {
    uint8_t  ver_ihl;
    uint8_t  tos;
    uint16_t total_len;
    uint16_t id;
    uint16_t flags_frag;
    uint8_t  ttl;
    uint8_t  proto;
    uint16_t checksum;
    uint32_t src_ip;
    uint32_t dst_ip;
};

struct __attribute__((packed)) TcpHeader {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack_seq;
    uint16_t data_off_flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent_ptr;
};

struct __attribute__((packed)) UdpHeader {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t length;
    uint16_t checksum;
};

// ---- Internet checksum (one's complement) ------------------------------
// Convention MUST match net.cpp's proven ip_checksum(): the data is read as
// explicit BIG-ENDIAN 16-bit wire words, and the returned value is the
// complement of the sum **byte-swapped once** (the LE-read convention).
// Callers then either store it directly into a uint16 header field (memory
// little-endian) or split it low-byte-first (pkt[2]=lo, pkt[3]=hi) -- both
// put the correct big-endian value on the wire.  Returning ~sum WITHOUT the
// swap puts a byte-swapped checksum on the wire and SLIRP silently drops
// the packet (this was the DHCP DISCOVER black hole on first boot).
static inline uint16_t net_checksum(const uint8_t* data, int len){
    uint32_t sum = 0;
    const uint8_t* b = (const uint8_t*)data;
    int i = 0;
    while (len > 1){
        sum += ((uint16_t)b[i] << 8) | b[i + 1];
        i += 2; len -= 2;
    }
    if (len == 1)
        sum += (uint16_t)b[i] << 8;
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    uint16_t c = (uint16_t)(~sum);
    return (uint16_t)((c >> 8) | (c << 8));
}

// ---- NIC access abstraction (implemented in net_integration.cpp) -------
// The modular stack does not reach into net.cpp's private static NIC
// functions; it goes through these.  net_integration.cpp routes them to
// net.cpp's raw NIC exports, and injects the local config on init.
void     netmod_send(const uint8_t* data, int len);   // transmit one frame
int      netmod_recv(uint8_t* buf, int maxlen);       // receive one frame (0 if none)
void     netmod_mac(uint8_t out[6]);                  // NIC MAC address
uint32_t netmod_ip(void);                             // host-order local IPv4
void     netmod_set_ip(uint32_t ip);                  // set local IPv4 (host order)
uint32_t netmod_gateway(void);                        // host-order gateway IPv4

// ---- Modular stack entry points shared across the units ----------------
void ip_init(void);
void ip_send(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int len);
void ip_send_src(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                 const uint8_t* payload, int len);   // source-override variant
uint32_t ip_get_local_ip(void);
uint32_t ip_get_gateway(void);

void icmp_init(void);
void icmp_handle(const uint8_t* data, int len, uint32_t src_ip);
void icmp_poll(void);
void icmp_echo_request(uint32_t dst_ip, uint16_t id, uint16_t seq);

void udp_init(void);
void udp_send(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
              const uint8_t* data, int data_len);
void udp_send_src(uint32_t src_ip, uint32_t dst_ip, uint16_t src_port,
                  uint16_t dst_port, const uint8_t* data, int data_len);
int  udp_bind(uint16_t port,
              void (*callback)(uint32_t src_ip, uint16_t src_port,
                               const uint8_t* data, int len));
void udp_incoming(const uint8_t* data, int len, uint32_t src_ip, uint16_t src_port);

void tcp_init(void);
void tcp_incoming(const uint8_t* data, int len, uint32_t src_ip, uint16_t src_port,
                  uint32_t dst_ip, uint16_t dst_port);
void tcp_poll(void);

// Minimal DHCP client (net_dhcp.cpp) - the new stack's own end-to-end proof:
// DISCOVER/REQUEST go out through net_ip -> net_udp -> netmod_send (the real
// NIC); OFFER/ACK come back through the observer feed -> udp_incoming -> the
// port-68 callback.  It only REPORTS the leased address; it does NOT call
// netmod_set_ip, so the old path's static 10.0.2.15 (identical under SLIRP)
// stays untouched (bypass-observer contract).
void dhcp_start(void);
void dhcp_poll(void);
int  dhcp_phase(void);   // 0 idle, 1 discovering, 2 requesting, 3 bound
void dhcp_handle(uint32_t src_ip, uint16_t src_port, const uint8_t* data, int len);

#ifdef __cplusplus
}
#endif

#endif // NET_COMMON_H
