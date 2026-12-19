// =====================================================================
//  net_ip.cpp - IPv4 layer for NexOS network stack
// ---------------------------------------------------------------------
//  Implements:
//    * IPv4 header parsing and construction
//    * Checksum calculation
//    * Fragmentation and reassembly
//    * Routing table lookup
//    * ARP integration
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include "net_ip.h"
#include "net_rtl8139.cpp"  // for NIC access (included at end of net.cpp)
#include "net_virtio.cpp"    // for virtio-net access

// ---- Constants ----

#define IP_VERSION_IHL(v_ihl)    ((v_ihl) >> 4)
#define IP_IHL_LENGTH(ihl)       ((ihl) & 0x0F)
#define IP_IHL_BYTES(ihl)        ((ihl) * 4)

// IPv protocol numbers
#define IP_PROTO_ICMP  1
#define IP_PROTO_TCP   6
#define IP_PROTO_UDP  17

// IP total length field mask
#define IP_TOTAL_LEN_MASK 0xFFFF

// Fragmentation constants
#define IP_DF 0x4000  // Don't Fragment flag
#define IP_MF 0x2000  // More Fragments flag
#define IP_FO_OFFSET_MASK 0x1FFF  // Fragment offset mask (in 8-byte units)

// Our IP configuration (QEMU user-mode networking defaults)
extern uint32_t our_ip;          // defined in net.cpp
extern uint32_t gateway;         // defined in net.cpp

// ---- Forward declarations ----

static void ip_output(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int len);
static bool ip_fragment(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int total_len);
static bool ip_reassemble(uint8_t* fragment, int max_len, int* reassembled_len);
static uint8_t* ip_route(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int len);
static void ip_arp_resolve(uint32_t dst_ip, const uint8_t* payload, int len);

// ---- Static data ----

// Simple routing table entry
struct IpRoute {
    uint32_t dest_ip;     // Destination network (masked)
    uint32_t net_mask;    // Network mask
    uint32_t next_hop;    // Next hop IP
};
#define MAX_ROUTES 8
static IpRoute routes[MAX_ROUTES];
static int route_count = 0;

// ARP cache
#define MAX_ARP_ENTRIES 8
struct ArpCacheEntry {
    uint32_t ip;
    uint8_t  mac[6];
    bool     valid;
    int      ticks;  // timeout counter
};
static ArpCacheEntry arp_cache[MAX_ARP_ENTRIES];

// Fragmentation reassembly cache
#define MAX_FRAG 32
struct IpFragment {
    uint32_t id;           // IP ID for reassembly
    uint16_t offset;       // Fragment offset
    uint8_t  mf;           // More Fragments flag
    uint8_t  ttl;          // TTL at time of fragment
    int      timeout;      // Timeout counter
    uint8_t  data[1500];   // Collected data
    int      data_len;     // Length of collected data
};
static IpFragment frag_cache[MAX_FRAG];
static int frag_count = 0;

// ---- IP Checksum ----

static uint16_t ip_compute_checksum(const uint8_t* data, int len) {
    uint32_t sum = 0;
    const uint16_t* p = (const uint16_t*)data;
    while (len > 1) {
        sum += *p++;
        len -= 2;
    }
    if (len == 1) {
        sum += *(const uint8_t*)p;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)(~sum);
}

// ---- IP Initialization ----

void ip_init(void) {
    // Initialize routing table - default route via gateway
    if (route_count == 0) {
        routes[route_count].dest_ip = 0;
        routes[route_count].net_mask = 0;
        routes[route_count].next_hop = gateway;
        route_count++;
    }
    
    // Initialize ARP cache
    for (int i = 0; i < MAX_ARP_ENTRIES; i++) {
        arp_cache[i].valid = false;
        arp_cache[i].ticks = 0;
    }
    
    // Initialize fragmentation cache
    for (int i = 0; i < MAX_FRAG; i++) {
        frag_cache[i].id = 0;
        frag_cache[i].data_len = 0;
        frag_cache[i].timeout = 0;
    }
}

// ---- IP Output ----

// Send an IP packet to the destination
static void ip_output(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int len) {
    uint8_t pkt[1514];
    EthHeader* eth = (EthHeader*)pkt;
    IpHeader* ip = (IpHeader*)(pkt + 14);
    
    // Resolve destination MAC via ARP
    uint8_t dst_mac[6];
    uint32_t next_hop = dst_ip;
    
    // Check if destination is on same subnet (10.0.2.0/24)
    if ((dst_ip & 0xFFFFFF00u) != (our_ip & 0xFFFFFF00u)) {
        next_hop = gateway;
    }
    
    // ARP lookup (or request if not cached)
    if (!ip_arp_resolve(next_hop, dst_mac)) {
        // ARP request - will be handled by poll loop
        return;
    }
    
    // Build Ethernet header
    net_memcpy(eth->dst, dst_mac, 6);
    net_memcpy(eth->src, nic_mac, 6);  // nic_mac from net.cpp
    eth->type = htons(ETH_IP);
    
    // Build IP header
    ip->ver_ihl = 0x45;  // IPv4, 20-byte header
    ip->tos = 0;
    ip->total_len = htons((uint16_t)(20 + len));
    ip->id = htons(++ip_id_counter);  // IP identification
    ip->flags_frag = htons(IP_DF);    // Don't Fragment
    ip->ttl = 64;
    ip->proto = proto;
    ip->checksum = 0;  // Will be calculated
    ip->src_ip = htonl(our_ip);
    ip->dst_ip = htonl(dst_ip);
    
    // Calculate IP checksum
    ip->checksum = ip_compute_checksum((const uint8_t*)ip, 20);
    
    // Copy payload
    net_memcpy(pkt + 34, payload, len);
    
    int total = 14 + 20 + len;
    if (total < 60) total = 60;  // minimum Ethernet frame
    
    tx_enqueue(pkt, total);
}

// ---- IP Fragmentation ----

// Fragment a packet if it's too large for the MTU
static bool ip_fragment(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int total_len) {
    if (total_len <= 20) return false;  // Nothing to fragment
    
    int mtu = 1500 - 20;  // MTU minus IP header
    int header_len = 20;
    int max_data = mtu - header_len;
    int fragments = (total_len + max_data - 1) / max_data;
    
    if (fragments <= 1) return false;  // Packet fits in one frame
    
    uint16_t total_id = ntohs(ip_id_counter);  // Use current IP ID
    
    for (int i = 0; i < fragments; i++) {
        int data_len = (i < fragments - 1) ? max_data : (total_len - (fragments - 1) * max_data);
        int frag_offset = i * max_data;
        
        // Build fragment packet
        uint8_t pkt[1514];
        EthHeader* eth = (EthHeader*)pkt;
        IpHeader* ip = (IpHeader*)(pkt + 14);
        
        // Resolve destination MAC
        uint8_t dst_mac[6];
        uint32_t next_hop = dst_ip;
        if ((dst_ip & 0xFFFFFF00u) != (our_ip & 0xFFFFFF00u)) {
            next_hop = gateway;
        }
        // Simple ARP - just use broadcast for now
        net_memcpy(dst_mac, "\xff\xff\xff\xff\xff\xff", 6);
        net_memcpy(eth->src, nic_mac, 6);
        eth->type = htons(ETH_IP);
        
        // Build IP header
        ip->ver_ihl = 0x45;
        ip->tos = 0;
        ip->total_len = htons((uint16_t)(20 + data_len));
        ip->id = htons(total_id);  // Same ID for all fragments
        // Set DF flag and MF flag
        ip->flags_frag = htons(IP_DF);  // Don't Fragment - may need to handle
        if (i < fragments - 1) {
            ip->flags_frag |= htons(IP_MF);  // More fragments follow
        } else {
            ip->flags_frag &= ~htons(IP_MF);  // Last fragment
        }
        ip->flags_frag |= htons((uint16_t)(frag_offset << 3));  // Offset in 8-byte units
        ip->ttl = 64;
        ip->proto = proto;
        ip->checksum = 0;
        ip->src_ip = htonl(our_ip);
        ip->dst_ip = htonl(dst_ip);
        
        // Calculate IP checksum
        ip->checksum = ip_compute_checksum((const uint8_t*)ip, 20);
        
        // Copy fragment data
        net_memcpy(pkt + 34, payload + frag_offset, data_len);
        
        int total = 14 + 20 + data_len;
        if (total < 60) total = 60;
        
        tx_enqueue(pkt, total);
    }
    
    return true;
}

// ---- IP Reassembly ----

// Reassemble IP fragments - called from interrupt/context
static bool ip_reassemble(uint8_t* fragment, int max_len, int* reassembled_len) {
    // Parse the IP header from the fragment
    if (max_len < 20) return false;
    IpHeader* ip = (IpHeader*)fragment;
    
    uint8_t ip_ihl = IP_IHL_LENGTH(ip->ver_ihl);
    if (ip_ihl < 5) return false;
    
    uint16_t total_len = ntohs(ip->total_len);
    uint16_t frag_offset = ntohs(ip->flags_frag) & IP_FO_OFFSET_MASK;
    uint8_t mf = (ntohs(ip->flags_frag) & IP_MF) ? 1 : 0;
    uint16_t ip_id = ntohs(ip->id);
    
    // Find or create fragment cache entry
    int idx = -1;
    for (int i = 0; i < frag_count; i++) {
        if (frag_cache[i].id == ip_id) {
            idx = i;
            break;
        }
    }
    
    if (idx < 0) {
        // Find empty slot
        for (int i = 0; i < MAX_FRAG; i++) {
            if (frag_cache[i].id == 0) {
                idx = i;
                break;
            }
        }
        if (idx < 0) return false;  // No room
        frag_cache[idx].id = ip_id;
        frag_cache[idx].ttl = ip->ttl;
        frag_cache[idx].data_len = 0;
        frag_cache[idx].offset = 0;
    }
    
    // Copy data to fragment buffer (skip IP header)
    const uint8_t* data = fragment + ip_ihl;
    int data_size = total_len - ip_ihl;
    
    // Check if fragment overlaps or extends existing data
    int new_offset = frag_offset * 8;  // Offset in bytes
    
    // If this is the first fragment, initialize
    if (frag_cache[idx].data_len == 0) {
        frag_cache[idx].offset = new_offset;
    }
    
    // Make sure we have room
    int end_offset = new_offset + data_size;
    if (end_offset > 1500) return false;  // Beyond buffer
    
    // Copy data
    if (new_offset + data_size > frag_cache[idx].data_len) {
        net_memcpy(frag_cache[idx].data + new_offset, data, data_size);
    }
    frag_cache[idx].data_len = end_offset;
    
    // Set MF flag
    frag_cache[idx].mf = mf;
    
    // Check if reassembly is complete
    if (!mf && frag_cache[idx].data_len > 0) {
        *reassembled_len = frag_cache[idx].data_len;
        return true;  // Reassembly complete
    }
    
    // Check timeout
    frag_cache[idx].timeout++;
    if (frag_cache[idx].timeout > 60) {  // 60 poll ticks ~ 3 seconds
        // Reset this fragment entry
        frag_cache[idx].id = 0;
        frag_cache[idx].data_len = 0;
        return false;
    }
    
    return false;  // Waiting for more fragments
}

// ---- IP Routing ----

// Find route to destination
static uint8_t* ip_route(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int len) {
    // Simple routing: check if destination is on same subnet
    if ((dst_ip & 0xFFFFFF00u) == (our_ip & 0xFFFFFF00u)) {
        // On same subnet - direct delivery
        return NULL;  // No next hop, ARP will resolve
    }
    
    // Default route via gateway
    return NULL;  // Will use gateway
}

// ---- ARP Resolution ----

// Resolve IP to MAC address
static void ip_arp_resolve(uint32_t dst_ip, const uint8_t* payload, int len) {
    // Check ARP cache first
    for (int i = 0; i < MAX_ARP_ENTRIES; i++) {
        if (arp_cache[i].valid && arp_cache[i].ip == dst_ip) {
            // Cache hit - can send packet
            return;
        }
    }
    
    // ARP cache miss - send ARP request
    arp_request(dst_ip);
}

// ---- Public API ----

// Send an IP packet
void ip_send(uint32_t dst_ip, uint8_t proto, const uint8_t* payload, int len) {
    // Check if packet needs fragmentation
    if (20 + len > 1500) {
        // Need to fragment
        ip_fragment(dst_ip, proto, payload, len);
    } else {
        ip_output(dst_ip, proto, payload, len);
    }
}

// Send ICMP packet
void ip_send_icmp(uint32_t dst_ip, uint8_t type, const uint8_t* data, int len) {
    uint8_t pkt[1514];
    IpHeader* ip = (IpHeader*)pkt;
    
    // Build IP header
    ip->ver_ihl = 0x45;
    ip->tos = 0;
    ip->total_len = htons((uint16_t)(20 + 8 + len));  // ICMP header + data
    ip->id = htons(++ip_id_counter);
    ip->flags_frag = htons(IP_DF);
    ip->ttl = 64;
    ip->proto = IP_PROTO_ICMP;
    ip->checksum = 0;
    ip->src_ip = htonl(our_ip);
    ip->dst_ip = htonl(dst_ip);
    
    // Build ICMP header
    uint8_t* icmp = pkt + 20;
    icmp[0] = type;  // ICMP type
    icmp[1] = 0;     // Code
    // Checksum will be calculated over ICMP header + data
    // Pseudo-header: source IP + dest IP + zero + protocol + length
    uint16_t cksum = ip_compute_checksum(pkt + 20, 8 + len);  // Simplified
    icmp[2] = cksum & 0xFF;
    icmp[3] = cksum >> 8;
    
    // Copy data
    if (data && len > 0) {
        net_memcpy(icmp + 8, data, len);
    }
    
    // Calculate full IP checksum
    ip->checksum = ip_compute_checksum((const uint8_t*)ip, 20);
    
    // Copy to tx buffer and send
    tx_enqueue(pkt, 14 + 20 + 8 + len);
}

// Fragmentation/reassembly control
void ip_fragment_enable(bool enable) {
    // TODO: Implement fragmentation control
}

// Get local IP address
uint32_t ip_get_local_ip(void) {
    return our_ip;
}

// Get gateway IP address
uint32_t ip_get_gateway(void) {
    return gateway;
}
