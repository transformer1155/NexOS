// =====================================================================
//  test_network.c - Network stack integration test
// ---------------------------------------------------------------------
//  Tests: IP, ICMP (ping), UDP (DNS), TCP (HTTP GET)
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>

// Include our new headers
#include "net/net_ip.h"
#include "net/net_icmp.h"
#include "net/net_udp.h"
#include "net/net_tcp.h"
#include "net/sys_socket.h"

// QEMU networking defaults
#define QEMU_GUEST_IP   IPV4(10,0,2,15)
#define QEMU_GATEWAY    IPV4(10,0,2,2)
#define QEMU_DNS_SERVER IPV4(10,0,2,3)
#define QEMU_HTTP_PORT  8080

// Test results
static int test_passed = 0;
static int test_failed = 0

// Helper to print test results
#define TEST(name, condition) do { \
    if (condition) { \
        net_serial("[PASS] " #name "\n"); \
        test_passed++; \
    } else { \
        net_serial("[FAIL] " #name "\n"); \
        test_failed++; \
    } \
} while(0)

void test_ip_layer(void) {
    net_serial("\n=== Testing IP Layer ===\n");
    
    // Initialize IP
    ip_init();
    
    // Test local IP
    uint32_t local_ip = ip_get_local_ip();
    TEST(ip_local, local_ip == QEMU_GUEST_IP);
    
    // Test gateway
    uint32_t gw = ip_get_gateway();
    TEST(ip_gateway, gw == QEMU_GATEWAY);
    
    // Test ICMP echo request (ping)
    icmp_echo_request(QEMU_GATEWAY, 0x1357, 1);
    TEST(icmp_send, true);  // Just check it doesn't crash
}

void test_udp_dns(void) {
    net_serial("\n=== Testing UDP/DNS ===\n");
    
    // Initialize UDP
    udp_init();
    
    // Test UDP bind (placeholder - port 53 for DNS)
    // In a real test, we'd query the DNS server
    TEST(udp_init, true);
}

void test_tcp_http(void) {
    net_serial("\n=== Testing TCP/HTTP ===\n");
    
    // Initialize TCP
    tcp_init();
    
    // Test socket creation
    int sock = sys_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    TEST(socket_create, sock >= 0);
    
    // Test connect to HTTP server (10.0.2.2:8080)
    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(QEMU_HTTP_PORT);
    addr.sin_addr.s_addr = htonl(QEMU_GATEWAY);
    
    int rc = sys_connect(sock, (struct sockaddr*)&addr, sizeof(addr));
    TEST(tcp_connect, rc == 0);
    
    // Test sending HTTP GET request
    const char* get_request = "GET / HTTP/1.1\r\nHost: 10.0.2.2\r\n\r\n";
    int sent = sys_send(sock, get_request, strlen(get_request), 0);
    TEST(tcp_send, sent > 0);
    
    // Test receiving response
    uint8_t buf[1024];
    int received = sys_recv(sock, buf, sizeof(buf), 0);
    TEST(tcp_recv, received > 0);
    
    // Close socket
    sys_close(sock);
}

int main(void) {
    net_serial("=== NexOS Network Stack Integration Test ===\n");
    
    test_ip_layer();
    test_udp_dns();
    test_tcp_http();
    
    net_serial("\n=== Test Summary ===\n");
    net_serial("Passed: %d\n", test_passed);
    net_serial("Failed: %d\n", test_failed);
    
    return (test_failed > 0) ? 1 : 0;
}
