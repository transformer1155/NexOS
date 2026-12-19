// =====================================================================
//  net_dhcp.cpp - minimal DHCP client for the net/ modular stack
// ---------------------------------------------------------------------
//  Proves the NEW stack's own end-to-end path through the real NIC:
//    TX: dhcp DISCOVER/REQUEST -> udp_send_src(0.0.0.0, broadcast)
//        -> ip_send_src -> ip_output_src -> netmod_send -> NIC
//    RX: NIC -> net.cpp handle_ethernet -> net_stack_observe
//        -> udp_incoming -> port-68 callback -> dhcp_handle
//  It only REPORTS the leased address; it does NOT adopt it via
//  netmod_set_ip, so the old path's static 10.0.2.15 (identical under
//  QEMU SLIRP) stays untouched (bypass-observer contract).
//
//  State lives in ONE kmalloc'd block: the kernel .bss has only ~80 bytes
//  of headroom to HEAP_START (linker64.ld ASSERT), so every net/ module
//  keeps its static footprint at a single pointer.
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include "net_common.h"
#include "net_dhcp.h"

// ---- BOOTP/DHCP wire constants ----------------------------------------
#define DHCP_OP_REQUEST 1
#define DHCP_OP_REPLY   2
#define DHCP_OPT_SUBNET   1
#define DHCP_OPT_ROUTER   3
#define DHCP_OPT_DNS      6
#define DHCP_OPT_REQIP   50
#define DHCP_OPT_LEASE   51
#define DHCP_OPT_MSGTYPE 53
#define DHCP_OPT_SERVERID 54
#define DHCP_OPT_PRL     55
#define DHCP_OPT_END    255

#define DHCPDISCOVER 1
#define DHCPOFFER    2
#define DHCPREQUEST  3
#define DHCPACK      5

#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68

// Retransmission policy (R5:失控保护, generous by design): re-send the
// pending DISCOVER/REQUEST every DHCP_RETRY_TICKS net_stack_poll() calls,
// at most DHCP_MAX_ATTEMPTS times, then give up quietly.
#define DHCP_RETRY_TICKS  50000
#define DHCP_MAX_ATTEMPTS 4

// ---- Client state (kmalloc'd; static footprint = one pointer) ----------
struct DhcpState {
    uint32_t xid;             // transaction id (network order in pkt)
    uint32_t offer_ip;        // yiaddr from OFFER (host order)
    uint32_t server_id;       // option 54 (host order)
    uint32_t router;          // option 3 (host order)
    uint32_t dns;             // option 6 (host order)
    int      phase;           // 0 idle, 1 discovering, 2 requesting, 3 bound
    int      attempts;
    int      ticks_since_send;
};
static DhcpState* ds = 0;

static const uint32_t DHCP_MAGIC = 0x63825363u;  // 99.130.83.99

// ---- BOOTP packet builder ---------------------------------------------
static int dhcp_build(uint8_t* pkt, int msgtype, uint32_t opt50, uint32_t opt54){
    net_memset(pkt, 0, 240 + 32);
    pkt[0] = DHCP_OP_REQUEST;
    pkt[1] = 1;              // htype: ethernet
    pkt[2] = 6;              // hlen
    pkt[3] = 0;              // hops
    // xid: bytes 4..7 network order
    pkt[4]  = (uint8_t)(ds->xid >> 24);
    pkt[5]  = (uint8_t)(ds->xid >> 16);
    pkt[6]  = (uint8_t)(ds->xid >> 8);
    pkt[7]  = (uint8_t)(ds->xid);
    pkt[10] = 0x80; pkt[11] = 0x00;   // flags: broadcast
    uint8_t mac[6]; netmod_mac(mac);
    net_memcpy(pkt + 28, mac, 6);     // chaddr
    // magic cookie at 236
    pkt[236] = (uint8_t)(DHCP_MAGIC >> 24);
    pkt[237] = (uint8_t)(DHCP_MAGIC >> 16);
    pkt[238] = (uint8_t)(DHCP_MAGIC >> 8);
    pkt[239] = (uint8_t)(DHCP_MAGIC);
    // options
    int p = 240;
    pkt[p++] = DHCP_OPT_MSGTYPE; pkt[p++] = 1; pkt[p++] = (uint8_t)msgtype;
    if (msgtype == DHCPREQUEST){
        pkt[p++] = DHCP_OPT_REQIP; pkt[p++] = 4;
        pkt[p++] = (uint8_t)(ds->offer_ip >> 24); pkt[p++] = (uint8_t)(ds->offer_ip >> 16);
        pkt[p++] = (uint8_t)(ds->offer_ip >> 8);  pkt[p++] = (uint8_t)(ds->offer_ip);
        pkt[p++] = DHCP_OPT_SERVERID; pkt[p++] = 4;
        pkt[p++] = (uint8_t)(opt54 >> 24); pkt[p++] = (uint8_t)(opt54 >> 16);
        pkt[p++] = (uint8_t)(opt54 >> 8);  pkt[p++] = (uint8_t)(opt54);
    }
    pkt[p++] = DHCP_OPT_PRL; pkt[p++] = 4;
    pkt[p++] = DHCP_OPT_SUBNET; pkt[p++] = DHCP_OPT_ROUTER;
    pkt[p++] = DHCP_OPT_DNS;    pkt[p++] = DHCP_OPT_LEASE;
    pkt[p++] = DHCP_OPT_END;
    return p;
}

static void dhcp_send_pkt(int msgtype, uint32_t opt50, uint32_t opt54){
    uint8_t pkt[240 + 32];
    int len = dhcp_build(pkt, msgtype, opt50, opt54);
    // DHCP DISCOVER/REQUEST: source 0.0.0.0, destination limited broadcast.
    udp_send_src(0, 0xFFFFFFFFu, DHCP_CLIENT_PORT, DHCP_SERVER_PORT, pkt, len);
    ds->ticks_since_send = 0;
}

// ---- incoming DHCP (UDP payload) ---------------------------------------
void dhcp_handle(uint32_t src_ip, uint16_t src_port, const uint8_t* data, int len){
    if (!ds || len < 240) return;
    (void)src_ip; (void)src_port;
    if (data[0] != DHCP_OP_REPLY) return;
    uint32_t xid = ((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16) |
                   ((uint32_t)data[6] << 8)  |  (uint32_t)data[7];
    if (xid != ds->xid) return;

    // parse options
    int msgtype = -1;
    uint32_t sid = 0, router = 0, dns = 0;
    int p = 240;
    while (p < len){
        int opt = data[p];
        if (opt == 0){ p++; continue; }
        if (opt == DHCP_OPT_END) break;
        if (p + 1 >= len) break;
        int olen = data[p + 1];
        if (p + 2 + olen > len) break;
        const uint8_t* v = data + p + 2;
        if (olen == 4){
            uint32_t val = ((uint32_t)v[0] << 24) | ((uint32_t)v[1] << 16) |
                           ((uint32_t)v[2] << 8)  |  (uint32_t)v[3];
            if (opt == DHCP_OPT_SERVERID) sid = val;
            else if (opt == DHCP_OPT_ROUTER) router = val;
            else if (opt == DHCP_OPT_DNS) dns = val;
        }
        if (opt == DHCP_OPT_MSGTYPE && olen >= 1) msgtype = v[0];
        p += 2 + olen;
    }

    if (msgtype == DHCPOFFER && ds->phase == 1){
        ds->offer_ip = ((uint32_t)data[16] << 24) | ((uint32_t)data[17] << 16) |
                       ((uint32_t)data[18] << 8)  |  (uint32_t)data[19];
        ds->server_id = sid;
        ds->phase = 2;
        net_serial("[NETM] dhcp offer ip=");
        net_serial_ip(ds->offer_ip);
        if (sid){ net_serial(" server="); net_serial_ip(sid); }
        net_serial("\n");
        net_serial("[NETM] dhcp request sent (xid=0x");
        for (int i = 0; i < 8; i++){
            uint8_t nib = (uint8_t)((ds->xid >> (28 - 4 * i)) & 0xF);
            const char* hx = "0123456789ABCDEF";
            char c[2] = {hx[nib], 0};
            net_serial(c);
        }
        net_serial(")\n");
        dhcp_send_pkt(DHCPREQUEST, sid, sid);
        return;
    }

    if (msgtype == DHCPACK && ds->phase == 2){
        uint32_t ack_ip = ((uint32_t)data[16] << 24) | ((uint32_t)data[17] << 16) |
                          ((uint32_t)data[18] << 8)  |  (uint32_t)data[19];
        if (!ack_ip) ack_ip = ds->offer_ip;
        ds->router = router;
        ds->dns = dns;
        ds->phase = 3;  // bound
        net_serial("[NETM] dhcp ack ip=");
        net_serial_ip(ack_ip);
        net_serial("\n");
        net_serial("[NETM] dhcp bound ip=");
        net_serial_ip(ack_ip);
        if (router){ net_serial(" gw="); net_serial_ip(router); }
        if (dns){ net_serial(" dns="); net_serial_ip(dns); }
        net_serial("\n");
        // BYPASS-observer contract: report only, never netmod_set_ip().
        return;
    }
}

// ---- public API ---------------------------------------------------------
int dhcp_phase(void){
    return ds ? ds->phase : 0;   // 0 idle, 1 discovering, 2 requesting, 3 bound
}

void dhcp_start(void){
    if (ds) return;                       // already running / bound
    ds = (DhcpState*)kmalloc(sizeof(DhcpState));
    if (!ds) return;
    net_memset(ds, 0, sizeof(DhcpState));
    ds->xid = 0x4E455853u;               // 'NEXS'
    ds->phase = 1;
    dhcp_send_pkt(DHCPDISCOVER, 0, 0);
    net_serial("[NETM] dhcp discover sent (xid=0x4E455853)\n");
}

void dhcp_poll(void){
    if (!ds || ds->phase == 0 || ds->phase == 3) return;
    ds->ticks_since_send++;
    if (ds->ticks_since_send >= DHCP_RETRY_TICKS){
        ds->ticks_since_send = 0;
        if (++ds->attempts > DHCP_MAX_ATTEMPTS){
            // Give up quietly; the old path's static IP config is unaffected.
            ds->phase = 0;
            net_serial("[NETM] dhcp no answer (giving up; old path unaffected)\n");
            return;
        }
        if (ds->phase == 1){
            dhcp_send_pkt(DHCPDISCOVER, 0, 0);
        } else if (ds->phase == 2){
            dhcp_send_pkt(DHCPREQUEST, ds->server_id, ds->server_id);
        }
    }
}
