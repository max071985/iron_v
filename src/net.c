/*
 * src/net.c
 *
 * Bare-Metal Zero-Copy IPv4, ARP, ICMP, UDP & Lightweight TCP Protocol Stack
 * RFC 791 (IPv4), RFC 792 (ICMP), RFC 793 (TCP), RFC 826 (ARP), RFC 1071 (Checksum)
 *
 * Implements deterministic static ARP cache, internet checksum calculation,
 * packet deserialization/routing, ICMP echo reply generation, and interface telemetry.
 */

#include "net.h"
#include "tcp.h"
#include "dhcp.h"
#include "wifi.h"
#include "string.h"
#include "mdns.h"
#include "hw_rng.h"

#if defined(__riscv)
#include "systimer.h"
#include "console.h"
#include "utils.h"
static inline uint32_t net_time_ms(void)
{
    return (uint32_t)systimer_get_ms();
}
#else
static inline uint32_t net_time_ms(void)
{
    static uint32_t s_mock_net_ms = 0;
    return ++s_mock_net_ms;
}
#endif

/* ========================================================================= */
/* Static Storage & Network Interface State (Zero Dynamic Heap Allocation)   */
/* ========================================================================= */
static net_config_t s_net_config = {
    .ip      = NET_DEFAULT_IP,
    .netmask = NET_DEFAULT_NETMASK,
    .gateway = NET_DEFAULT_GATEWAY,
    .mac     = {0x40U, 0x4CU, 0xCAU, 0x45U, 0x1EU, 0x14U}
};

static arp_entry_t s_arp_table[ARP_TABLE_CAPACITY];
static uint32_t s_gateway_asked_ms = 0U;   /* last who-has for the gateway from net_learn_neighbour */
static bool s_gateway_asked = false;
static uint32_t s_heard_ip = 0U;           /* on-link host last heard by broadcast or multicast on the STA */
/* Sender of the datagram being handled: a reply to it needs no ARP entry (mDNS queries come by multicast) */
static uint32_t s_reply_ip = 0U;
static const uint8_t *s_reply_mac = NULL;
static net_telemetry_t s_net_telemetry;
static bool s_net_initialized = false;
static bool s_net_trace = false;
static uint16_t s_net_ip_id = 0U;
static bool s_net_ip_id_seeded = false;

void net_set_trace(bool on)
{
    s_net_trace = on;
}

bool net_trace_enabled(void)
{
    return s_net_trace;
}

/* UDP ports of the modules (REV-33): not cleared by net_init(), a module registers once at boot */
typedef struct {
    uint16_t          port;
    net_udp_handler_t handler;
} net_udp_listener_t;

static net_udp_listener_t s_udp_listeners[NET_UDP_LISTENERS_MAX];

net_status_t net_udp_listen(uint16_t port, net_udp_handler_t handler)
{
    net_udp_listener_t *free_slot = NULL;
    for (uint32_t i = 0U; i < NET_UDP_LISTENERS_MAX; i++)
    {
        if (s_udp_listeners[i].handler != NULL && s_udp_listeners[i].port == port)
        {
            s_udp_listeners[i].handler = handler;   /* replace, or stop with NULL */
            return NET_OK;
        }
        if (s_udp_listeners[i].handler == NULL && free_slot == NULL)
        {
            free_slot = &s_udp_listeners[i];
        }
    }
    if (handler == NULL)
    {
        return NET_OK;
    }
    if (free_slot == NULL)
    {
        return NET_ERR_QUEUE_FULL;
    }
    free_slot->port = port;
    free_slot->handler = handler;
    return NET_OK;
}

static net_udp_handler_t net_udp_listener(uint16_t port)
{
    for (uint32_t i = 0U; i < NET_UDP_LISTENERS_MAX; i++)
    {
        if (s_udp_listeners[i].handler != NULL && s_udp_listeners[i].port == port)
        {
            return s_udp_listeners[i].handler;
        }
    }
    return NULL;
}

/* ========================================================================= */
/* Subsystem Lifecycle Initialization                                        */
/* ========================================================================= */

static void net_forget_neighbours(void)
{
    memset(s_arp_table, 0, sizeof(s_arp_table));
    s_gateway_asked = false;
    s_heard_ip = 0U;
}

net_status_t net_init(void)
{
    net_forget_neighbours();

    /* Clear telemetry */
    memset(&s_net_telemetry, 0, sizeof(s_net_telemetry));

    /* Initialize default configuration only on first initialization */
    if (!s_net_initialized)
    {
        s_net_config.ip      = NET_DEFAULT_IP;
        s_net_config.netmask = NET_DEFAULT_NETMASK;
        s_net_config.gateway = NET_DEFAULT_GATEWAY;
        s_net_initialized = true;
    }

    /* Extract authentic Station MAC from Wi-Fi subsystem if available */
    uint8_t mac_buf[ETH_ADDR_LEN] = {0};
    if (wifi_get_mac_addr(mac_buf) == WIFI_OK)
    {
        memcpy(s_net_config.mac, mac_buf, ETH_ADDR_LEN);
    }
    else
    {
        s_net_config.mac[0] = 0x40U;
        s_net_config.mac[1] = 0x4CU;
        s_net_config.mac[2] = 0xCAU;
        s_net_config.mac[3] = 0x45U;
        s_net_config.mac[4] = 0x1EU;
        s_net_config.mac[5] = 0x14U;
    }

    return NET_OK;
}

net_status_t net_reset_defaults(void)
{
    (void)net_set_ip(NET_DEFAULT_IP, NET_DEFAULT_NETMASK, NET_DEFAULT_GATEWAY);

    uint8_t mac_buf[ETH_ADDR_LEN] = {0};
    if (wifi_get_mac_addr(mac_buf) == WIFI_OK)
    {
        memcpy(s_net_config.mac, mac_buf, ETH_ADDR_LEN);
    }
    else
    {
        s_net_config.mac[0] = 0x40U;
        s_net_config.mac[1] = 0x4CU;
        s_net_config.mac[2] = 0xCAU;
        s_net_config.mac[3] = 0x45U;
        s_net_config.mac[4] = 0x1EU;
        s_net_config.mac[5] = 0x14U;
    }

    return NET_OK;
}

net_status_t net_set_ip(uint32_t ip, uint32_t netmask, uint32_t gateway)
{
    if (!s_net_initialized)
    {
        net_init();
    }

    /* Another network, whose hosts may use the same addresses (SoftAP hand-over); a DHCP renewal changes nothing */
    if (ip != s_net_config.ip || netmask != s_net_config.netmask || gateway != s_net_config.gateway)
    {
        net_forget_neighbours();
    }
    s_net_config.ip      = ip;
    s_net_config.netmask = netmask;
    s_net_config.gateway = gateway;
    return NET_OK;
}

net_status_t net_set_mac(const uint8_t *mac)
{
    if (mac == NULL)
    {
        return NET_ERR_INVALID_ARG;
    }

    if (!s_net_initialized)
    {
        net_init();
    }

    memcpy(s_net_config.mac, mac, ETH_ADDR_LEN);
    return NET_OK;
}

net_status_t net_get_config(net_config_t *out_config)
{
    if (out_config == NULL)
    {
        return NET_ERR_INVALID_ARG;
    }

    if (!s_net_initialized)
    {
        net_init();
    }

    *out_config = s_net_config;
    return NET_OK;
}

net_status_t net_get_telemetry(net_telemetry_t *out_telemetry)
{
    if (out_telemetry == NULL)
    {
        return NET_ERR_INVALID_ARG;
    }

    *out_telemetry = s_net_telemetry;
    return NET_OK;
}

net_status_t net_get_arp_entry(uint32_t index, arp_entry_t *out_entry)
{
    if (out_entry == NULL || index >= ARP_TABLE_CAPACITY)
    {
        return NET_ERR_INVALID_ARG;
    }

    *out_entry = s_arp_table[index];
    return NET_OK;
}

void net_notify_tx_packet(uint16_t frame_len, bool is_tcp)
{
    s_net_telemetry.tx_packets++;
    s_net_telemetry.tx_bytes += frame_len;
    if (is_tcp)
    {
        s_net_telemetry.tcp_tx++;
    }
}

/* ========================================================================= */
/* RFC 1071 Internet Checksum Calculations                                   */
/* ========================================================================= */

uint16_t net_checksum(const void *data, size_t len)
{
    if (data == NULL || len == 0U)
    {
        return 0U;
    }

    const uint8_t *ptr = (const uint8_t *)data;
    uint32_t sum = 0U;

    /* Accumulate 16-bit words (big-endian order on wire) */
    while (len > 1U)
    {
        uint16_t word = ((uint16_t)ptr[0] << 8U) | (uint16_t)ptr[1];
        sum += (uint32_t)word;
        ptr += 2U;
        len -= 2U;
    }

    /* Add trailing odd byte padded with zero */
    if (len > 0U)
    {
        uint16_t word = (uint16_t)ptr[0] << 8U;
        sum += (uint32_t)word;
    }

    /* Fold 32-bit carries into 16 bits */
    while ((sum >> 16U) != 0U)
    {
        sum = (sum & 0xFFFFU) + (sum >> 16U);
    }

    /* One's complement inversion */
    return (uint16_t)(~sum & 0xFFFFU);
}

uint16_t net_ip_next_id(void)
{
    /* Seeded on first use: the first datagram goes out over the radio, so the RF noise source is on */
    if (!s_net_ip_id_seeded)
    {
        s_net_ip_id = (uint16_t)hw_rng_u32();
        s_net_ip_id_seeded = true;
    }
    return s_net_ip_id++;
}

uint16_t net_ipv4_checksum(const ipv4_header_t *hdr)
{
    if (hdr == NULL)
    {
        return 0U;
    }

    uint8_t ihl_words = hdr->ver_ihl & 0x0FU;
    if (ihl_words < IPV4_IHL_MIN_WORDS)
    {
        ihl_words = IPV4_IHL_MIN_WORDS;
    }
    size_t hdr_len = (size_t)ihl_words * 4U;

    return net_checksum(hdr, hdr_len);
}

uint16_t net_tcp_checksum(uint32_t src_ip, uint32_t dest_ip,
                          const tcp_header_t *tcp_hdr, uint16_t tcp_len,
                          const void *payload, uint16_t payload_len)
{
    if (tcp_hdr == NULL)
    {
        return 0U;
    }

    ipv4_pseudo_header_t pseudo;
    pseudo.src_ip   = NET_HTONL(src_ip);
    pseudo.dest_ip  = NET_HTONL(dest_ip);
    pseudo.zero     = 0U;
    pseudo.protocol = IPV4_PROTO_TCP;
    pseudo.length   = NET_HTONS(tcp_len + payload_len);

    uint32_t sum = 0U;

    /* 1. Accumulate pseudo-header */
    const uint8_t *p_ptr = (const uint8_t *)&pseudo;
    for (size_t i = 0; i < sizeof(pseudo); i += 2U)
    {
        uint16_t w = ((uint16_t)p_ptr[i] << 8U) | (uint16_t)p_ptr[i + 1U];
        sum += (uint32_t)w;
    }

    /* 2. Accumulate TCP header */
    const uint8_t *t_ptr = (const uint8_t *)tcp_hdr;
    for (size_t i = 0; i < tcp_len; i += 2U)
    {
        uint16_t w = ((uint16_t)t_ptr[i] << 8U) | (uint16_t)t_ptr[i + 1U];
        sum += (uint32_t)w;
    }

    /* 3. Accumulate payload */
    if (payload != NULL && payload_len > 0U)
    {
        const uint8_t *d_ptr = (const uint8_t *)payload;
        size_t rem = payload_len;
        while (rem > 1U)
        {
            uint16_t w = ((uint16_t)d_ptr[0] << 8U) | (uint16_t)d_ptr[1];
            sum += (uint32_t)w;
            d_ptr += 2U;
            rem -= 2U;
        }
        if (rem > 0U)
        {
            uint16_t w = (uint16_t)d_ptr[0] << 8U;
            sum += (uint32_t)w;
        }
    }

    /* Fold and invert */
    while ((sum >> 16U) != 0U)
    {
        sum = (sum & 0xFFFFU) + (sum >> 16U);
    }

    return (uint16_t)(~sum & 0xFFFFU);
}

uint16_t net_udp_checksum(uint32_t src_ip, uint32_t dest_ip,
                          const udp_header_t *udp_hdr,
                          const void *payload, uint16_t payload_len)
{
    if (udp_hdr == NULL)
    {
        return 0U;
    }

    ipv4_pseudo_header_t pseudo;
    pseudo.src_ip   = NET_HTONL(src_ip);
    pseudo.dest_ip  = NET_HTONL(dest_ip);
    pseudo.zero     = 0U;
    pseudo.protocol = IPV4_PROTO_UDP;
    pseudo.length   = NET_HTONS(UDP_HDR_LEN + payload_len);

    uint32_t sum = 0U;

    const uint8_t *p_ptr = (const uint8_t *)&pseudo;
    for (size_t i = 0; i < sizeof(pseudo); i += 2U)
    {
        uint16_t w = ((uint16_t)p_ptr[i] << 8U) | (uint16_t)p_ptr[i + 1U];
        sum += (uint32_t)w;
    }

    const uint8_t *u_ptr = (const uint8_t *)udp_hdr;
    for (size_t i = 0; i < UDP_HDR_LEN; i += 2U)
    {
        uint16_t w = ((uint16_t)u_ptr[i] << 8U) | (uint16_t)u_ptr[i + 1U];
        sum += (uint32_t)w;
    }

    if (payload != NULL && payload_len > 0U)
    {
        const uint8_t *d_ptr = (const uint8_t *)payload;
        size_t rem = payload_len;
        while (rem > 1U)
        {
            uint16_t w = ((uint16_t)d_ptr[0] << 8U) | (uint16_t)d_ptr[1];
            sum += (uint32_t)w;
            d_ptr += 2U;
            rem -= 2U;
        }
        if (rem > 0U)
        {
            uint16_t w = (uint16_t)d_ptr[0] << 8U;
            sum += (uint32_t)w;
        }
    }

    while ((sum >> 16U) != 0U)
    {
        sum = (sum & 0xFFFFU) + (sum >> 16U);
    }

    uint16_t res = (uint16_t)(~sum & 0xFFFFU);
    return (res == 0U) ? 0xFFFFU : res;
}

/* ========================================================================= */
/* ARP Resolution & Static Cache Management                                  */
/* ========================================================================= */

static arp_entry_t *arp_find(uint32_t ip)
{
    for (uint32_t i = 0; i < ARP_TABLE_CAPACITY; i++)
    {
        if (s_arp_table[i].valid && s_arp_table[i].ip == ip)
        {
            return &s_arp_table[i];
        }
    }
    return NULL;
}

net_status_t arp_lookup(uint32_t ip, uint8_t *out_mac)
{
    if (out_mac == NULL)
    {
        return NET_ERR_INVALID_ARG;
    }

    arp_entry_t *entry = arp_find(ip);
    if (entry == NULL)
    {
        return NET_ERR_NOT_FOUND;
    }
    memcpy(out_mac, entry->mac, ETH_ADDR_LEN);
    entry->used_ms = net_time_ms();
    return NET_OK;
}

net_status_t arp_insert(uint32_t ip, const uint8_t *mac)
{
    if (mac == NULL || ip == 0U || ip == 0xFFFFFFFFU)
    {
        return (mac == NULL) ? NET_ERR_INVALID_ARG : NET_OK;
    }
    if ((mac[0] & 0x01U) != 0U)
    {
        return NET_ERR_INVALID_ARG;   /* no host has a group address; a forged one would spread our traffic */
    }

    /* 1. Known: only the MAC changes; a talkative host does not make its entry a used one */
    arp_entry_t *entry = arp_find(ip);
    if (entry != NULL)
    {
        memcpy(entry->mac, mac, ETH_ADDR_LEN);
        return NET_OK;
    }

    /* 2. An empty slot, else the least recently used entry nobody depends on */
    uint32_t now = net_time_ms();
    for (uint32_t i = 0; i < ARP_TABLE_CAPACITY; i++)
    {
        arp_entry_t *e = &s_arp_table[i];
        if (!e->valid)
        {
            entry = e;
            break;
        }
        if (e->ip != s_net_config.gateway && !tcp_uses_neighbour(e->ip) &&
            (entry == NULL || (now - e->used_ms) > (now - entry->used_ms)))
        {
            entry = e;
        }
    }
    if (entry == NULL)
    {
        return NET_ERR_QUEUE_FULL;
    }

    entry->ip = ip;
    memcpy(entry->mac, mac, ETH_ADDR_LEN);
    entry->valid = true;
    entry->used_ms = now;
    return NET_OK;
}

net_status_t arp_process_packet(const uint8_t *in_frame, uint16_t in_len,
                                uint8_t *out_reply, uint16_t max_out_len,
                                uint16_t *out_reply_len)
{
    if (in_frame == NULL || in_len < (ETH_HDR_LEN + ARP_HDR_LEN))
    {
        return NET_ERR_INVALID_ARG;
    }

    const arp_frame_t *frame = (const arp_frame_t *)in_frame;
    uint16_t ethertype = NET_NTOHS(frame->eth.ethertype);
    if (ethertype != ETHERTYPE_ARP)
    {
        return NET_ERR_UNKNOWN_PROTO;
    }

    uint16_t hw_type    = NET_NTOHS(frame->arp.hw_type);
    uint16_t proto_type = NET_NTOHS(frame->arp.proto_type);
    uint16_t opcode     = NET_NTOHS(frame->arp.opcode);

    if (hw_type != ARP_HW_TYPE_ETHERNET || proto_type != ARP_PROTO_IPV4)
    {
        return NET_ERR_UNKNOWN_PROTO;
    }

    uint32_t sender_ip = NET_NTOHL(frame->arp.sender_ip);
    uint32_t target_ip = NET_NTOHL(frame->arp.target_ip);

    /* RFC 826 merge rule: refresh an entry we already have from any ARP frame, but add a new one
     * only when the frame is aimed at us: the table is small and a LAN is talkative (REV-23). */
    if (arp_find(sender_ip) != NULL ||
        (target_ip == s_net_config.ip && s_net_config.ip != 0U))
    {
        arp_insert(sender_ip, frame->arp.sender_mac);
    }
    if (opcode == ARP_OPCODE_REPLY && s_net_config.ip != 0U && target_ip == s_net_config.ip &&
        sender_ip == s_net_config.gateway)
    {
        s_net_telemetry.gateway_replies++;
    }

    s_net_telemetry.arp_requests_rx++;

    /* Only generate a reply if this is an ARP Request for our IP */
    if (opcode == ARP_OPCODE_REQUEST && target_ip == s_net_config.ip)
    {
        if (out_reply == NULL || max_out_len < sizeof(arp_frame_t) || out_reply_len == NULL)
        {
            return NET_ERR_BUFFER_TOO_SMALL;
        }

        arp_frame_t *reply = (arp_frame_t *)out_reply;

        /* Ethernet Header */
        memcpy(reply->eth.dest_mac, frame->arp.sender_mac, ETH_ADDR_LEN);
        memcpy(reply->eth.src_mac, s_net_config.mac, ETH_ADDR_LEN);
        reply->eth.ethertype = NET_HTONS(ETHERTYPE_ARP);

        /* ARP Packet Body */
        reply->arp.hw_type    = NET_HTONS(ARP_HW_TYPE_ETHERNET);
        reply->arp.proto_type = NET_HTONS(ARP_PROTO_IPV4);
        reply->arp.hw_size    = ETH_ADDR_LEN;
        reply->arp.proto_size = IPV4_ADDR_LEN;
        reply->arp.opcode     = NET_HTONS(ARP_OPCODE_REPLY);

        memcpy(reply->arp.sender_mac, s_net_config.mac, ETH_ADDR_LEN);
        reply->arp.sender_ip  = NET_HTONL(s_net_config.ip);

        memcpy(reply->arp.target_mac, frame->arp.sender_mac, ETH_ADDR_LEN);
        reply->arp.target_ip  = NET_HTONL(sender_ip);

        *out_reply_len = (uint16_t)sizeof(arp_frame_t);
        s_net_telemetry.arp_replies_tx++;
        return NET_OK;
    }

    return NET_OK;
}

/* ========================================================================= */
/* ICMP Echo Processing                                                      */
/* ========================================================================= */

net_status_t icmp_process_packet(const uint8_t *in_packet, uint16_t in_len,
                                 uint8_t *out_reply, uint16_t max_out_len,
                                 uint16_t *out_reply_len)
{
    size_t min_len = ETH_HDR_LEN + IPV4_MIN_HDR_LEN + ICMP_MIN_HDR_LEN;
    if (in_packet == NULL || in_len < min_len)
    {
        return NET_ERR_INVALID_ARG;
    }

    const ethernet_header_t *eth_in = (const ethernet_header_t *)in_packet;
    const ipv4_header_t *ip_in = (const ipv4_header_t *)(in_packet + ETH_HDR_LEN);

    uint8_t ihl = (ip_in->ver_ihl & 0x0FU) * 4U;
    if (ihl < IPV4_MIN_HDR_LEN || in_len < (ETH_HDR_LEN + ihl + ICMP_MIN_HDR_LEN))
    {
        return NET_ERR_FRAME_CORRUPT;
    }

    const icmp_header_t *icmp_in = (const icmp_header_t *)(in_packet + ETH_HDR_LEN + ihl);

    if (icmp_in->type != ICMP_TYPE_ECHO_REQUEST || icmp_in->code != ICMP_CODE_ECHO)
    {
        return NET_OK;
    }

    s_net_telemetry.icmp_rx++;

    if (out_reply == NULL || max_out_len < in_len || out_reply_len == NULL)
    {
        return NET_ERR_BUFFER_TOO_SMALL;
    }

    /* Build reply by copying incoming frame and mutating headers in-place */
    memcpy(out_reply, in_packet, in_len);

    ethernet_header_t *eth_out = (ethernet_header_t *)out_reply;
    ipv4_header_t *ip_out = (ipv4_header_t *)(out_reply + ETH_HDR_LEN);
    icmp_header_t *icmp_out = (icmp_header_t *)(out_reply + ETH_HDR_LEN + ihl);

    /* Swap Ethernet MAC addresses */
    memcpy(eth_out->dest_mac, eth_in->src_mac, ETH_ADDR_LEN);
    memcpy(eth_out->src_mac, s_net_config.mac, ETH_ADDR_LEN);

    /* Swap IP addresses & reset TTL */
    uint32_t src_ip = ip_in->src_ip;
    ip_out->src_ip  = NET_HTONL(s_net_config.ip);
    ip_out->dest_ip = src_ip;
    ip_out->ttl     = IPV4_TTL_DEFAULT;
    ip_out->checksum = 0U;
    ip_out->checksum = NET_HTONS(net_ipv4_checksum(ip_out));

    /* Convert to ICMP Echo Reply */
    icmp_out->type = ICMP_TYPE_ECHO_REPLY;
    icmp_out->code = ICMP_CODE_ECHO;
    icmp_out->checksum = 0U;

    size_t icmp_len = (size_t)in_len - (ETH_HDR_LEN + ihl);
    icmp_out->checksum = NET_HTONS(net_checksum(icmp_out, icmp_len));

    *out_reply_len = in_len;
    s_net_telemetry.icmp_tx++;
    return NET_OK;
}

/* ========================================================================= */
/* Inbound Packet Processing & Protocol Routing                              */
/* ========================================================================= */

/* An address of this host on the receiving interface; the SoftAP also has its fixed gateway address */
static bool net_is_our_unicast(uint32_t dest_ip, net_if_t rx_if)
{
    return (s_net_config.ip != 0U && dest_ip == s_net_config.ip) ||
           (rx_if == NET_IF_AP && dest_ip == DHCP_DEFAULT_GATEWAY);
}

static bool net_is_group_for_us(uint32_t dest_ip)
{
    uint32_t mask = s_net_config.netmask;
    return dest_ip == IPV4_BROADCAST_ADDR || dest_ip == MDNS_MULTICAST_IPV4 ||
           (s_net_config.ip != 0U && mask != 0U && mask != IPV4_BROADCAST_ADDR &&
            dest_ip == (s_net_config.ip | ~mask));
}

/* The DHCP client's replies may come to an address we do not have yet; the client checks them itself */
static bool net_is_dhcp_client_datagram(const ipv4_header_t *ip, uint8_t ihl, uint16_t ip_total_len)
{
    if (ip->protocol != IPV4_PROTO_UDP || ip_total_len < (ihl + UDP_HDR_LEN))
    {
        return false;
    }
    const udp_header_t *udp = (const udp_header_t *)((const uint8_t *)ip + ihl);
    return NET_NTOHS(udp->dest_port) == DHCP_CLIENT_PORT;
}

static bool net_same_subnet(uint32_t a, uint32_t b, uint32_t mask)
{
    return mask != 0U && (a & mask) == (b & mask);
}

/*
 * ARP entries from IPv4 frames sent to our own address; broadcasts and multicasts of hosts we never
 * talk to would only push others out. They are not ARP: a frame may add a missing on-link neighbour but
 * never changes an entry, so one spoofed datagram cannot redirect the gateway or broker. ARP
 * packets refresh entries (arp_process_packet). A router's frame for an off-link source says
 * nothing about that address; if we do not know the gateway yet, ask for it.
 */
static void net_learn_neighbour(uint32_t sender_ip, const uint8_t *mac, net_if_t rx_if)
{
    bool on_link = (s_net_config.ip != 0U && net_same_subnet(sender_ip, s_net_config.ip, s_net_config.netmask)) ||
                   (rx_if == NET_IF_AP && net_same_subnet(sender_ip, DHCP_DEFAULT_GATEWAY, NET_DEFAULT_NETMASK));
    if (on_link)
    {
        if (arp_find(sender_ip) == NULL)
        {
            arp_insert(sender_ip, mac);
        }
    }
    else if (s_net_config.gateway != 0U && s_net_config.gateway != s_net_config.ip &&
             arp_find(s_net_config.gateway) == NULL &&
             (!s_gateway_asked || (uint32_t)(net_time_ms() - s_gateway_asked_ms) >= NET_ARP_REASK_MS))
    {
        s_gateway_asked = true;
        s_gateway_asked_ms = net_time_ms();
        (void)net_arp_request(s_net_config.gateway);
    }
}

/* What the frames on the STA say about the link (provisioning.c looks for a dead one) */
static void net_note_sta_frame(const uint8_t *frame, uint16_t len, uint16_t ethertype)
{
    const ethernet_header_t *eth = (const ethernet_header_t *)frame;
    uint32_t sender_ip = 0U;
    if ((eth->dest_mac[0] & 0x01U) == 0U)
    {
        if (ethertype == ETHERTYPE_ARP || ethertype == ETHERTYPE_IPV4)
        {
            s_net_telemetry.sta_rx_unicast++;
        }
        return;
    }
    if (memcmp(eth->src_mac, s_net_config.mac, ETH_ADDR_LEN) == 0)
    {
        return;   /* our own broadcast, repeated by the AP */
    }
    s_net_telemetry.sta_rx_group++;
    if (ethertype == ETHERTYPE_ARP && len >= sizeof(arp_frame_t))
    {
        sender_ip = NET_NTOHL(((const arp_frame_t *)frame)->arp.sender_ip);
    }
    else if (ethertype == ETHERTYPE_IPV4 && len >= (ETH_HDR_LEN + IPV4_MIN_HDR_LEN))
    {
        sender_ip = NET_NTOHL(((const ipv4_header_t *)(frame + ETH_HDR_LEN))->src_ip);
    }
    if (sender_ip != 0U && sender_ip != s_net_config.ip && sender_ip != s_net_config.gateway &&
        s_net_config.ip != 0U && net_same_subnet(sender_ip, s_net_config.ip, s_net_config.netmask))
    {
        s_heard_ip = sender_ip;
    }
}

net_status_t net_input(const uint8_t *frame, uint16_t len, net_if_t rx_if)
{
    if (frame == NULL || len < ETH_HDR_LEN)
    {
        s_net_telemetry.dropped_packets++;
        return NET_ERR_INVALID_ARG;
    }

    s_net_telemetry.rx_packets++;
    s_net_telemetry.rx_bytes += len;

    const ethernet_header_t *eth = (const ethernet_header_t *)frame;
    uint16_t ethertype = NET_NTOHS(eth->ethertype);

    if (rx_if == NET_IF_STA)
    {
        net_note_sta_frame(frame, len, ethertype);
    }

    if (ethertype == ETHERTYPE_ARP)
    {
        uint8_t reply_buf[64];
        memset(reply_buf, 0, sizeof(reply_buf));
        uint16_t reply_len = 0U;
        net_status_t st = arp_process_packet(frame, len, reply_buf, sizeof(reply_buf), &reply_len);
        if (st == NET_OK && reply_len > 0U)
        {
            if (reply_len < 60U)
            {
                reply_len = 60U;
            }
            wifi_tx_packet(wifi_get_ip_tx_if(), reply_buf, reply_len);
            s_net_telemetry.tx_packets++;
            s_net_telemetry.tx_bytes += reply_len;
        }
        return st;
    }
    else if (ethertype == ETHERTYPE_IPV4)
    {
        if (len < (ETH_HDR_LEN + IPV4_MIN_HDR_LEN))
        {
            s_net_telemetry.dropped_packets++;
            return NET_ERR_FRAME_CORRUPT;
        }

        const ipv4_header_t *ip = (const ipv4_header_t *)(frame + ETH_HDR_LEN);

        /* The checksum reads as many bytes as the header claims to have */
        uint8_t ihl = (ip->ver_ihl & 0x0FU) * 4U;
        if ((ip->ver_ihl >> 4U) != IPV4_VERSION_4 || ihl < IPV4_MIN_HDR_LEN || len < (ETH_HDR_LEN + ihl))
        {
            s_net_telemetry.dropped_packets++;
            return NET_ERR_FRAME_CORRUPT;
        }

        /* Verify IPv4 checksum */
        if (net_ipv4_checksum(ip) != 0U)
        {
            s_net_telemetry.checksum_errors++;
            s_net_telemetry.dropped_packets++;
            return NET_ERR_CHECKSUM;
        }

        s_net_telemetry.ipv4_rx++;

        uint16_t ip_total_len = NET_NTOHS(ip->total_len);
        if (ip_total_len < ihl || (len - ETH_HDR_LEN) < ip_total_len)
        {
            s_net_telemetry.dropped_packets++;
            return NET_ERR_FRAME_CORRUPT;
        }

        /* No reassembly: a fragment is not a whole datagram */
        if ((NET_NTOHS(ip->flags_frag_offset) & (IPV4_FLAGS_MF | IPV4_FRAG_OFFSET_MASK)) != 0U)
        {
            s_net_telemetry.dropped_packets++;
            return NET_OK;
        }

        /* Only datagrams for us; echo and TCP only to our own address */
        uint32_t dest_ip = NET_NTOHL(ip->dest_ip);
        bool unicast = net_is_our_unicast(dest_ip, rx_if);
        bool wanted = unicast ||
                      (ip->protocol == IPV4_PROTO_UDP && net_is_group_for_us(dest_ip)) ||
                      net_is_dhcp_client_datagram(ip, ihl, ip_total_len);
        if (!wanted)
        {
            s_net_telemetry.dropped_packets++;
            return NET_OK;
        }

        uint32_t sender_ip = NET_NTOHL(ip->src_ip);
        bool sender_ok = sender_ip != 0U && sender_ip != 0xFFFFFFFFU && (eth->src_mac[0] & 0x01U) == 0U;
        if (unicast && sender_ok)
        {
            net_learn_neighbour(sender_ip, eth->src_mac, rx_if);
        }

        if (ip->protocol == IPV4_PROTO_ICMP)
        {
            uint8_t icmp_reply[NET_MAX_FRAME_SIZE];
            uint16_t icmp_reply_len = 0U;
            net_status_t st = icmp_process_packet(frame, (uint16_t)(ETH_HDR_LEN + ip_total_len), icmp_reply, sizeof(icmp_reply), &icmp_reply_len);
            if (st == NET_OK && icmp_reply_len > 0U)
            {
                wifi_tx_packet(wifi_get_ip_tx_if(), icmp_reply, icmp_reply_len);
                s_net_telemetry.tx_packets++;
                s_net_telemetry.tx_bytes += icmp_reply_len;
            }
            return st;
        }
        else if (ip->protocol == IPV4_PROTO_TCP)
        {
            s_net_telemetry.tcp_rx++;
            tcp_status_t tst = tcp_input(frame + ETH_HDR_LEN, ip_total_len);
            return (tst == TCP_OK) ? NET_OK : NET_ERR_INVALID_ARG;
        }
        else if (ip->protocol == IPV4_PROTO_UDP)
        {
            s_net_telemetry.udp_rx++;
            if (ip_total_len >= (ihl + UDP_HDR_LEN))
            {
                const udp_header_t *udp = (const udp_header_t *)(frame + ETH_HDR_LEN + ihl);
                uint16_t dest_port = NET_NTOHS(udp->dest_port);
                uint16_t udp_len = NET_NTOHS(udp->length);
                if (udp_len >= UDP_HDR_LEN && (ihl + udp_len) <= ip_total_len)
                {
                    uint16_t payload_len = (uint16_t)(udp_len - UDP_HDR_LEN);
                    const uint8_t *payload = (const uint8_t *)udp + UDP_HDR_LEN;
                    s_reply_ip = sender_ip;
                    s_reply_mac = sender_ok ? eth->src_mac : NULL;

                    bool softap_service = (dest_port == DHCP_SERVER_PORT || dest_port == DNS_SERVER_PORT);
                    if (softap_service && rx_if != NET_IF_AP)
                    {
                        /* The SoftAP's DHCP server and catch-all DNS must not answer LAN clients
                         * that the STA hears (O-47) */
                        s_net_telemetry.softap_only_drops++;
                    }
                    else if (dest_port == DHCP_SERVER_PORT)
                    {
                        dhcp_process_packet(frame, payload, payload_len);
                    }
                    else if (dest_port == DHCP_CLIENT_PORT && rx_if != NET_IF_STA)
                    {
                        /* The client runs on the station: a SoftAP peer is never its server */
                        s_net_telemetry.dropped_packets++;
                    }
                    else if (dest_port == DHCP_CLIENT_PORT)
                    {
                        dhcp_client_process_packet(frame, payload, payload_len);
                    }
                    else if (dest_port == DNS_SERVER_PORT)
                    {
                        dns_process_packet(frame, payload, payload_len);
                    }
                    else if (dest_port == MDNS_PORT)
                    {
                        mdns_process_query(payload, payload_len, NET_NTOHL(ip->src_ip),
                                           NET_NTOHS(udp->src_port));
                    }
                    else
                    {
                        net_udp_handler_t handler = net_udp_listener(dest_port);
                        if (handler != NULL)
                        {
                            handler(frame, payload, payload_len);
                        }
                    }
                    s_reply_mac = NULL;
                }
            }
            return NET_OK;
        }

        return NET_ERR_UNKNOWN_PROTO;
    }

    return NET_OK;
}

/* ========================================================================= */
/* Outbound Transport Transmission                                           */
/* ========================================================================= */

net_status_t net_send_udp(uint32_t dest_ip, uint16_t src_port, uint16_t dest_port,
                          const void *data, uint16_t len)
{
    if (data == NULL && len > 0U)
    {
        return NET_ERR_INVALID_ARG;
    }

    uint8_t dest_mac[ETH_ADDR_LEN];
    if (dest_ip == MDNS_MULTICAST_IPV4)
    {
        dest_mac[0] = MDNS_MULTICAST_MAC_0;
        dest_mac[1] = MDNS_MULTICAST_MAC_1;
        dest_mac[2] = MDNS_MULTICAST_MAC_2;
        dest_mac[3] = MDNS_MULTICAST_MAC_3;
        dest_mac[4] = MDNS_MULTICAST_MAC_4;
        dest_mac[5] = MDNS_MULTICAST_MAC_5;
    }
    else
    {
        net_status_t st = arp_lookup(dest_ip, dest_mac);
        if (st != NET_OK && s_reply_mac != NULL && dest_ip == s_reply_ip)
        {
            memcpy(dest_mac, s_reply_mac, ETH_ADDR_LEN);
            st = NET_OK;
        }
        if (st != NET_OK)
        {
            /* If destination IP is on local subnet, fail; else look up gateway */
            st = arp_lookup(s_net_config.gateway, dest_mac);
            if (st != NET_OK)
            {
                /* Broadcast MAC as fallback */
                memset(dest_mac, 0xFF, ETH_ADDR_LEN);
            }
        }
    }


    uint16_t total_frame_len = (uint16_t)(ETH_HDR_LEN + IPV4_MIN_HDR_LEN + UDP_HDR_LEN + len);
    if (total_frame_len > NET_MAX_FRAME_SIZE)
    {
        return NET_ERR_BUFFER_TOO_SMALL;
    }

    uint8_t frame_buf[NET_MAX_FRAME_SIZE];
    ethernet_header_t *eth = (ethernet_header_t *)frame_buf;
    ipv4_header_t *ip = (ipv4_header_t *)(frame_buf + ETH_HDR_LEN);
    udp_header_t *udp = (udp_header_t *)(frame_buf + ETH_HDR_LEN + IPV4_MIN_HDR_LEN);
    uint8_t *payload = frame_buf + ETH_HDR_LEN + IPV4_MIN_HDR_LEN + UDP_HDR_LEN;

    /* Ethernet Header */
    memcpy(eth->dest_mac, dest_mac, ETH_ADDR_LEN);
    memcpy(eth->src_mac, s_net_config.mac, ETH_ADDR_LEN);
    eth->ethertype = NET_HTONS(ETHERTYPE_IPV4);

    /* IPv4 Header */
    ip->ver_ihl           = IPV4_VER_IHL_DEFAULT;
    ip->tos               = IPV4_TOS_DEFAULT;
    ip->total_len         = NET_HTONS(IPV4_MIN_HDR_LEN + UDP_HDR_LEN + len);
    ip->identification    = net_ip_next_id();
    ip->flags_frag_offset = NET_HTONS(IPV4_FLAGS_DF);
    ip->ttl               = IPV4_TTL_DEFAULT;
    ip->protocol          = IPV4_PROTO_UDP;
    ip->src_ip            = NET_HTONL(s_net_config.ip);
    ip->dest_ip           = NET_HTONL(dest_ip);
    ip->checksum          = 0U;
    ip->checksum          = NET_HTONS(net_ipv4_checksum(ip));

    /* UDP Header */
    udp->src_port  = NET_HTONS(src_port);
    udp->dest_port = NET_HTONS(dest_port);
    udp->length    = NET_HTONS(UDP_HDR_LEN + len);
    udp->checksum  = 0U;

    if (data != NULL && len > 0U)
    {
        memcpy(payload, data, len);
    }
    udp->checksum = NET_HTONS(net_udp_checksum(s_net_config.ip, dest_ip, udp, data, len));

    wifi_status_t wst = wifi_tx_packet(wifi_get_ip_tx_if(), frame_buf, total_frame_len);
    if (wst == WIFI_OK)
    {
        s_net_telemetry.tx_packets++;
        s_net_telemetry.tx_bytes += total_frame_len;
        s_net_telemetry.udp_tx++;
        s_net_telemetry.ipv4_tx++;
        return NET_OK;
    }

    return NET_ERR_QUEUE_FULL;
}

/* ========================================================================= */
/* ARP Requests (REV-23: the MQTT client is the first outgoing connection)   */
/* ========================================================================= */

uint32_t net_next_hop(uint32_t dest_ip)
{
    if (s_net_config.netmask != 0U &&
        (dest_ip & s_net_config.netmask) == (s_net_config.ip & s_net_config.netmask))
    {
        return dest_ip;
    }
    return s_net_config.gateway;
}

net_status_t net_arp_request(uint32_t target_ip)
{
    if (target_ip == 0U || s_net_config.ip == 0U)
    {
        return NET_ERR_INVALID_ARG;
    }

    arp_frame_t req;
    memset(&req, 0, sizeof(req));
    memset(req.eth.dest_mac, ARP_BROADCAST_OCTET, ETH_ADDR_LEN);
    memcpy(req.eth.src_mac, s_net_config.mac, ETH_ADDR_LEN);
    req.eth.ethertype = NET_HTONS(ETHERTYPE_ARP);
    req.arp.hw_type    = NET_HTONS(ARP_HW_TYPE_ETHERNET);
    req.arp.proto_type = NET_HTONS(ARP_PROTO_IPV4);
    req.arp.hw_size    = ETH_ADDR_LEN;
    req.arp.proto_size = IPV4_ADDR_LEN;
    req.arp.opcode     = NET_HTONS(ARP_OPCODE_REQUEST);
    memcpy(req.arp.sender_mac, s_net_config.mac, ETH_ADDR_LEN);
    req.arp.sender_ip  = NET_HTONL(s_net_config.ip);
    req.arp.target_ip  = NET_HTONL(target_ip);   /* target MAC stays zero */

    if (wifi_tx_packet(wifi_get_ip_tx_if(), (const uint8_t *)&req, (uint16_t)sizeof(req)) != WIFI_OK)
    {
        return NET_ERR_QUEUE_FULL;
    }
    s_net_telemetry.tx_packets++;
    s_net_telemetry.tx_bytes += (uint32_t)sizeof(req);
    s_net_telemetry.arp_requests_tx++;
    return NET_OK;
}

void net_probe_link(void)
{
    if (s_net_config.gateway != s_net_config.ip)
    {
        (void)net_arp_request(s_net_config.gateway);
    }
    (void)net_arp_request(s_heard_ip);
}

/* ========================================================================= */
/* String Formatting Helpers                                                 */
/* ========================================================================= */

void net_ip_to_str(uint32_t ip, char *buf, size_t buf_len)
{
    if (buf == NULL || buf_len < NET_IP_STR_BUF_LEN)
    {
        return;
    }

    uint8_t octets[4];
    octets[0] = (uint8_t)((ip >> 24U) & 0xFFU);
    octets[1] = (uint8_t)((ip >> 16U) & 0xFFU);
    octets[2] = (uint8_t)((ip >> 8U)  & 0xFFU);
    octets[3] = (uint8_t)(ip & 0xFFU);

    size_t idx = 0U;
    for (int i = 0; i < 4; i++)
    {
        uint8_t val = octets[i];
        if (val >= 100U)
        {
            buf[idx++] = (char)('0' + (val / 100U));
            val %= 100U;
            buf[idx++] = (char)('0' + (val / 10U));
            val %= 10U;
        }
        else if (val >= 10U)
        {
            buf[idx++] = (char)('0' + (val / 10U));
            val %= 10U;
        }
        buf[idx++] = (char)('0' + val);

        if (i < 3)
        {
            buf[idx++] = '.';
        }
    }
    buf[idx] = '\0';
}

uint32_t net_str_to_ip(const char *str)
{
    if (str == NULL)
    {
        return 0U;
    }

    uint32_t ip = 0U;
    uint32_t octet = 0U;
    int octet_count = 0;

    while (*str != '\0')
    {
        if (*str >= '0' && *str <= '9')
        {
            octet = (octet * 10U) + (uint32_t)(*str - '0');
            if (octet > 255U)
            {
                return 0U;
            }
        }
        else if (*str == '.')
        {
            ip = (ip << 8U) | (octet & 0xFFU);
            octet = 0U;
            octet_count++;
            if (octet_count > 3)
            {
                return 0U;
            }
        }
        else
        {
            break;
        }
        str++;
    }

    if (octet_count == 3)
    {
        ip = (ip << 8U) | (octet & 0xFFU);
        return ip;
    }

    return 0U;
}
