// =====================================================================
//  net_integration.cpp - integration of the net/ modular stack with net.cpp
// ---------------------------------------------------------------------
//  Bridges the modular TCP/IP stack (net_ip.cpp, net_tcp.cpp, net_udp.cpp,
//  net_icmp.cpp) with the existing net.cpp infrastructure.
//
//  Mode: BYPASS OBSERVER (NEX_NET_MOD=1, default off).
//    - net_stack_init()  is called from net.cpp::net_init().
//    - net_stack_observe() is called from net.cpp::handle_ethernet() for
//      every received frame; it parses and counts the same packets the old
//      path decodes, proving "same receive + same decode" without changing
//      old-path behaviour.  Old path stays authoritative.
//    - net_stack_poll()  is called from net.cpp::net_poll() (timers).
//  When NEX_NET_MOD is 0 (default) these are no-ops and net.cpp behaviour
//  is byte-for-byte the Stage-21 self-consistent point.
//
//  NIC access is NOT bridged through net.cpp's bridge-gated raw hooks; it
//  uses the any-mode raw exports net_nic_send_any / net_nic_recv_any /
//  net_nic_mac() that net.cpp's wiring section provides.
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include "net_common.h"
#include "net_ip.h"
#include "net_icmp.h"
#include "net_udp.h"
#include "net_tcp.h"
#include "net_dhcp.h"

// DHCP client port (net_dhcp.cpp listens on it via the new stack's table).
#define DHCP_CLIENT_PORT 68

// ---- net.cpp raw NIC exports (added in the wiring section) ------------
extern "C" void    net_nic_send_any(const uint8_t* data, int len);
extern "C" int     net_nic_recv_any(uint8_t* buf, int maxlen);
extern "C" void    net_nic_mac(uint8_t out[6]);
extern "C" uint32_t net_get_ip(void);
extern "C" void    net_set_ip(uint32_t ip);

// ---- integration entry points called from net.cpp (C linkage) ----------
extern "C" void net_stack_init(void);
extern "C" void net_stack_poll(void);
extern "C" void net_stack_observe(const uint8_t* frame, int len);

// ---- modular gateway (not exported by net.cpp; SLIRP default) ----------
// All mutable integration state lives in ONE kmalloc'd block allocated by
// net_stack_init(): the kernel .bss sits within ~80 bytes of HEAP_START
// (linker64.ld ASSERT), so this file must keep its static footprint at a
// single pointer.  net_stack_init() runs under net_init(), after the kernel
// heap is up.
struct ModState {
    uint32_t gateway;      // host-order gateway IPv4
    uint32_t obs_frames;   // ethernet frames observed
    uint32_t obs_ip;       // IPv4 packets
    uint32_t obs_arp;      // ARP packets
    uint32_t obs_icmp;     // ICMP packets
    uint32_t obs_udp;      // UDP packets
    uint32_t obs_tcp;      // TCP packets
    uint32_t obs_other;    // other ethertypes
    uint32_t last_frames;  // last reported obs_frames (change-driven report)
    int      poll_ticks;   // report cadence counter
};
static ModState* ms = 0;

// ---- enable flags (read from the 0x50xx feature-flag window) -----------
static int mod_enabled(void){
    // NEX_NET_MOD=1: read from a dedicated feature byte.
    return (*(volatile uint8_t*)0x5030u == 1u);
}

// ---- NIC abstraction for the modular stack ----------------------------
void netmod_send(const uint8_t* data, int len){
    net_nic_send_any(data, len);
}
int netmod_recv(uint8_t* buf, int maxlen){
    return net_nic_recv_any(buf, maxlen);
}
void netmod_mac(uint8_t out[6]){
    net_nic_mac(out);
}
uint32_t netmod_ip(void){ return net_get_ip(); }
void netmod_set_ip(uint32_t ip){ net_set_ip(ip); }
uint32_t netmod_gateway(void){ return ms ? ms->gateway : IPV4(10,0,2,2); }

// ---- frame dispatch (old-path handle_ip equivalent for the observer) ---
static void mod_handle_ip_frame(const uint8_t* data, int len){
    if (len < 20) return;
    const IpHeader* ip = (const IpHeader*)data;
    int ihl = (ip->ver_ihl & 0x0F) * 4;
    if (ihl < 20) ihl = 20;
    int iplen = ntohs(ip->total_len);
    if (iplen < ihl) iplen = ihl;
    if (iplen > len) iplen = len;
    int payload_len = iplen - ihl;
    const uint8_t* payload = data + ihl;
    uint32_t src_ip = ntohl(ip->src_ip);
    uint32_t dst_ip = ntohl(ip->dst_ip);

    switch (ip->proto){
        case IP_PROTO_ICMP:
            ms->obs_icmp++;
            icmp_handle(payload, payload_len, src_ip);
            break;
        case IP_PROTO_UDP:
            if (payload_len >= 8){
                ms->obs_udp++;
                const UdpHeader* udp = (const UdpHeader*)payload;
                uint16_t src_port = ntohs(udp->src_port);
                udp_incoming(payload, payload_len, src_ip, src_port);
            }
            break;
        case IP_PROTO_TCP:
            if (payload_len >= 20){
                ms->obs_tcp++;
                const TcpHeader* tcp = (const TcpHeader*)payload;
                uint16_t src_port = ntohs(tcp->src_port);
                uint16_t dst_port = ntohs(tcp->dst_port);
                tcp_incoming(payload, payload_len, src_ip, src_port, dst_ip, dst_port);
            }
            break;
        default:
            ms->obs_other++;
            break;
    }
}

// ---- observation entry: called by net.cpp::handle_ethernet -------------
void net_stack_observe(const uint8_t* frame, int len){
    if (!ms || !mod_enabled()) return;
    if (len < 14) return;
    const EthHeader* eth = (const EthHeader*)frame;
    uint16_t type = ntohs(eth->type);
    const uint8_t* payload = frame + 14;
    int payload_len = len - 14;
    ms->obs_frames++;
    switch (type){
        case ETH_IP:
            ms->obs_ip++;
            mod_handle_ip_frame(payload, payload_len);
            break;
        case ETH_ARP:
            ms->obs_arp++;
            break;
        default:
            ms->obs_other++;
            break;
    }
}

// ---- report counters to serial (for the acceptance evidence) -----------
static void mod_report(void){
    if (!ms) return;
    net_serial("[NETM] observer: frames=");  net_serial_dec((int)ms->obs_frames);
    net_serial(" ip=");                      net_serial_dec((int)ms->obs_ip);
    net_serial(" arp=");                     net_serial_dec((int)ms->obs_arp);
    net_serial(" icmp=");                    net_serial_dec((int)ms->obs_icmp);
    net_serial(" udp=");                     net_serial_dec((int)ms->obs_udp);
    net_serial(" tcp=");                     net_serial_dec((int)ms->obs_tcp);
    net_serial(" other=");                   net_serial_dec((int)ms->obs_other);
    net_serial("\n");
}

// ---- init / poll (called by net.cpp) ----------------------------------
// net.cpp's net_poll is the frame pump that feeds the observer (old path
// receives one frame per call, then handle_ethernet -> net_stack_observe).
extern "C" void net_poll(void);

// After dhcp_start() the SLIRP OFFER/ACK need net_poll() pumping to be
// received, and nothing pumps it reliably between net_init() and the first
// shell interaction.  A BOUNDED boot pump (opt-in cost, NEX_NET_MOD=1 only)
// drives the exchange to completion right here.  DHCP_INIT_PUMPS is a
// 失控保护 cap (R5), sized far above the normal ~10 pumps SLIRP needs.
#define DHCP_INIT_PUMPS 200000

void net_stack_init(void){
    if (!mod_enabled()) return;
    if (!ms){
        ms = (ModState*)kmalloc(sizeof(ModState));
        if (!ms) return;
    }
    net_memset(ms, 0, sizeof(ModState));
    ms->gateway = IPV4(10,0,2,2);
    ip_init();
    icmp_init();
    udp_init();
    tcp_init();
    // DHCP: the new stack's own end-to-end proof.  Bind the port-68 callback
    // into the NEW stack's UDP table (net.cpp's old path has no DHCP and no
    // port-68 socket, so nothing old-path changes), then send DISCOVER.
    udp_bind(DHCP_CLIENT_PORT, dhcp_handle);
    dhcp_start();
    net_serial("[NETM] modular TCP/IP stack initialized (observer mode)\n");
    for (int i = 0; i < DHCP_INIT_PUMPS && dhcp_phase() != 3; i++)
        net_poll();
    mod_report();
}

void net_stack_poll(void){
    if (!ms || !mod_enabled()) return;
    icmp_poll();
    tcp_poll();
    dhcp_poll();
    // Report on COUNTER CHANGE: the old-path ping loop only runs a couple of
    // net_poll() iterations after the echo reply latches, so a fixed cadence
    // would never print a post-ping report.  Change-driven does (and stays
    // silent when nothing arrives).
    if (ms->obs_frames != ms->last_frames){
        ms->last_frames = ms->obs_frames;
        mod_report();
    }
}
