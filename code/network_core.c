/*
 * File: network_core.c
 * Description: Implements network interface discovery (excluding Wi-Fi) and 
 * sets up the AF_PACKET raw socket, attempting to negotiate Jumbo Frames.
 */

#include "network_core.h"
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <stdio.h>
#include <netinet/if_ether.h>
// Scans system network interfaces. Excludes wireless interfaces because
// injecting custom L2 frames into Wi-Fi often requires monitor mode.
void discover_interfaces(AppContext *ctx) {
    struct ifaddrs *ifaddr, *ifa;
    ctx->interface_count = 0;

    if (getifaddrs(&ifaddr) != -1) {
        for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr == NULL) continue;
            
            // Look only for physical/packet level interfaces
            if (ifa->ifa_addr->sa_family == AF_PACKET && ctx->interface_count < 10) {
                // Skip loopback: it is not a real transfer medium
                if (strcmp(ifa->ifa_name, "lo") == 0) continue;

                // Check if it's a wireless interface by looking at the sysfs path
                char sysfs_path[256];
                snprintf(sysfs_path, sizeof(sysfs_path), "/sys/class/net/%s/wireless", ifa->ifa_name);
                if (access(sysfs_path, F_OK) == 0) continue; // Skip if it's Wi-Fi
                
                strncpy(ctx->interface_list[ctx->interface_count], ifa->ifa_name, IFNAMSIZ - 1);
                ctx->interface_count++;
            }
        }
        freeifaddrs(ifaddr);
    }
}

// Releases the socket after a failed setup: the rest of the program relies on
// sock_fd == -1 to know that no usable network is available.
static int setup_fail(AppContext *ctx, int code) {
    close(ctx->sock_fd);
    ctx->sock_fd = -1;
    return code;
}

// Binds a raw socket to the selected interface and configures MTU
int setup_network(AppContext *ctx) {
    // Open a RAW socket allowing us to forge the Ethernet Header manually
    ctx->sock_fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
    if (ctx->sock_fd < 0) {
        ctx->sock_fd = -1;
        return -1;
    }
    
    //Directly access the hardware, bupasses the linux queue
    int qdisc_bypass = 1;
    setsockopt(ctx->sock_fd, SOL_PACKET, PACKET_QDISC_BYPASS, &qdisc_bypass, sizeof(qdisc_bypass));

    // A raw AF_PACKET socket also receives a copy of every frame *we* send
    // (PACKET_OUTGOING). Without this option the sender reads back its own
    // DATA bursts from the socket on every tick: pure wasted CPU and memory
    // bandwidth (up to a few MB per tick), and it delays the NACK handling.
    // We never need our own frames, so drop them in the kernel.
#ifndef PACKET_IGNORE_OUTGOING
#define PACKET_IGNORE_OUTGOING 23
#endif
    int ignore_outgoing = 1;
    setsockopt(ctx->sock_fd, SOL_PACKET, PACKET_IGNORE_OUTGOING,
               &ignore_outgoing, sizeof(ignore_outgoing));

    // Increase the socket buffers to handle extreme speeds (32MB). Plain
    // SO_RCVBUF is silently clamped by net.core.rmem_max (often only ~208KB,
    // a few dozen microseconds of buffering at line rate): try the FORCE
    // variants first (allowed because we run privileged) and fall back to
    // the clamped ones. The effective size is verified afterwards.
    ctx->net_warning[0] = '\0';
    int buf_size = 32 * 1024 * 1024;
    if (setsockopt(ctx->sock_fd, SOL_SOCKET, SO_RCVBUFFORCE, &buf_size, sizeof(buf_size)) < 0)
        setsockopt(ctx->sock_fd, SOL_SOCKET, SO_RCVBUF, &buf_size, sizeof(buf_size));
    if (setsockopt(ctx->sock_fd, SOL_SOCKET, SO_SNDBUFFORCE, &buf_size, sizeof(buf_size)) < 0)
        setsockopt(ctx->sock_fd, SOL_SOCKET, SO_SNDBUF, &buf_size, sizeof(buf_size));

    int effective_buf = 0;
    socklen_t optlen = sizeof(effective_buf);
    if (getsockopt(ctx->sock_fd, SOL_SOCKET, SO_RCVBUF, &effective_buf, &optlen) == 0 &&
        effective_buf < 4 * 1024 * 1024) {
        snprintf(ctx->net_warning, sizeof(ctx->net_warning),
                 "RX buffer only %dKB (raise net.core.rmem_max or run with CAP_NET_ADMIN).",
                 effective_buf / 1024);
    }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ctx->active_interface); 
    
    // Get Interface Index
    if (ioctl(ctx->sock_fd, SIOCGIFINDEX, &ifr) < 0) return setup_fail(ctx, -2);
    int ifindex = ifr.ifr_ifindex;

    // Get my MAC Address
    if (ioctl(ctx->sock_fd, SIOCGIFHWADDR, &ifr) < 0) return setup_fail(ctx, -3);
    memcpy(ctx->my_mac, ifr.ifr_hwaddr.sa_data, 6);

    // Get current MTU (to restore it later)
    if (ioctl(ctx->sock_fd, SIOCGIFMTU, &ifr) == 0) ctx->original_mtu = ifr.ifr_mtu;
    else ctx->original_mtu = 1500; 

    // Attempt to set Jumbo Frames (MTU 9000) for better throughput
    ifr.ifr_mtu = 9000;
    if (ioctl(ctx->sock_fd, SIOCSIFMTU, &ifr) == 0) ctx->local_mtu = 9000;
    else ctx->local_mtu = ctx->original_mtu; 

    // Bind socket to the specific interface hardware
    memset(&ctx->sll, 0, sizeof(ctx->sll));
    ctx->sll.sll_family = AF_PACKET;
    ctx->sll.sll_protocol = htons(ETH_P_ALL);
    ctx->sll.sll_ifindex = ifindex;
    if (bind(ctx->sock_fd, (struct sockaddr *)&ctx->sll, sizeof(ctx->sll)) < 0) {
        // The exit cleanup restores the MTU only through an open socket: undo
        // the Jumbo Frame change before closing it.
        if (ctx->local_mtu != ctx->original_mtu) {
            ifr.ifr_mtu = ctx->original_mtu;
            ioctl(ctx->sock_fd, SIOCSIFMTU, &ifr);
        }
        return setup_fail(ctx, -4);
    }
    
    return 0;
}
