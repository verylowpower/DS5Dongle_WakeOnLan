#ifndef LWIPOPTS_H
#define LWIPOPTS_H

// Single-threaded raw lwIP API driven by cyw43_arch_poll() in main().
#define NO_SYS                      1
#define LWIP_SOCKET                 0
#define LWIP_NETCONN                0

// Keep static RAM footprint compact (~9 KB BSS) so BTstack + Opus audio
// + .time_critical RAM code have plenty of headroom on RP2350.
#define MEM_LIBC_MALLOC             0
#define MEM_ALIGNMENT               4
#define MEM_SIZE                    4800

#define MEMP_NUM_TCP_SEG            16
#define MEMP_NUM_ARP_QUEUE          4
#define MEMP_NUM_UDP_PCB            4
#define MEMP_NUM_TCP_PCB            6
#define MEMP_NUM_TCP_PCB_LISTEN     1
#define MEMP_NUM_PBUF               8
#define PBUF_POOL_SIZE              8
#define TCP_MSL                     2000

// Must cover DHCP (coarse/fine/T1/T2) + ARP + DNS + TCP + MQTT cyclic timers.
#define MEMP_NUM_SYS_TIMEOUT        16

#define TCP_MSS                     536
#define TCP_WND                     (4 * TCP_MSS)
#define TCP_SND_BUF                 (3 * TCP_MSS)
#define TCP_SND_QUEUELEN            ((4 * (TCP_SND_BUF) + (TCP_MSS - 1)) / (TCP_MSS))
#define TCP_QUEUE_OOSEQ             0
#define LWIP_TCP_KEEPALIVE          1

#define LWIP_ARP                    1
#define LWIP_ETHERNET               1
#define LWIP_ICMP                    1
#define LWIP_RAW                    0
#define LWIP_UDP                    1

#define IP_SOF_BROADCAST            1
#define IP_SOF_BROADCAST_RECV       1

#define LWIP_DHCP                   1
#define LWIP_DNS                    1
#define LWIP_IGMP                   0

#define LWIP_NETIF_STATUS_CALLBACK  1
#define LWIP_NETIF_LINK_CALLBACK    1
#define LWIP_NETIF_HOSTNAME         1

// lwIP MQTT client sizing
#define MQTT_OUTPUT_RINGBUF_SIZE    1024
#define MQTT_VAR_HEADER_BUFFER_LEN  256
#define MQTT_REQ_MAX_IN_FLIGHT      8

#define LWIP_STATS                  0
#define MEM_STATS                   0
#define MEMP_STATS                  0
#define LINK_STATS                  0
#define LWIP_STATS_DISPLAY          0
#define SYS_STATS                   0

#define LWIP_CHKSUM_ALGORITHM       3

#endif /* LWIPOPTS_H */
