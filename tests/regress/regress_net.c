/* Regression tests: net */
#include <string.h>
#include "regress.h"
#include "dhcp.h"
#include "mdns.h"
#include "net.h"
#include "speedtest.h"
#include "tcp.h"
#include "wifi.h"

/* One query with qdcount questions in body (which starts at packet offset 12) */
static mdns_status_t rn_mdns(uint16_t qdcount, const uint8_t *body, uint16_t len)
{
    static uint8_t q[1472];
    memset(q, 0, sizeof(q));
    q[5] = (uint8_t)qdcount;
    memcpy(&q[12], body, len);
    return mdns_process_query(q, (uint16_t)(12U + len), 0x0A000032U, MDNS_PORT);
}

static void rn_mdns_compression(void)
{
    mdns_init();

    const uint8_t self[] = { 0xC0, 0x0C, 0, 1, 0, 1 };
    REGRESS_ASSERT(rn_mdns(1U, self, sizeof(self)) == MDNS_ERR_CORRUPT_FRAME, "self-pointer dropped");

    const uint8_t mutual[] = { 0xC0, 0x12, 0, 1, 0, 1, 0xC0, 0x0C, 0, 1, 0, 1 };
    REGRESS_ASSERT(rn_mdns(2U, mutual, sizeof(mutual)) == MDNS_ERR_CORRUPT_FRAME,
                   "two names pointing at each other dropped");

    /* Question "<host>.local" reached through 200 forward pointers */
    static uint8_t b[600];
    const char *host = mdns_get_hostname();
    size_t hlen = strlen(host);
    size_t n = 6U;
    b[0] = 0xC0; b[1] = 18U; b[2] = 0; b[3] = 1; b[4] = 0; b[5] = 1;
    for (uint32_t i = 0U; i < 200U; i++)
    {
        uint32_t next = 12U + (uint32_t)n + 2U;
        b[n++] = (uint8_t)(0xC0U | (next >> 8U));
        b[n++] = (uint8_t)next;
    }
    b[n++] = (uint8_t)hlen;
    memcpy(&b[n], host, hlen);
    n += hlen;
    memcpy(&b[n], "\x05local", 7U);
    n += 7U;
    REGRESS_ASSERT(rn_mdns(1U, b, (uint16_t)n) == MDNS_ERR_CORRUPT_FRAME, "200-hop forward chain dropped");

    const uint8_t fwd[] = { 0xC0, 0x12, 0, 1, 0, 1, 1, 'a', 0 };
    REGRESS_ASSERT(rn_mdns(1U, fwd, sizeof(fwd)) == MDNS_ERR_CORRUPT_FRAME, "forward pointer dropped");

    /* Valid: "x.local" PTR, then "<host>" + pointer to the first question's "local" label */
    n = 0U;
    memcpy(&b[n], "\x01x\x05local\0\0\x0c\0\x01", 13U);
    n += 13U;
    b[n++] = (uint8_t)hlen;
    memcpy(&b[n], host, hlen);
    n += hlen;
    b[n++] = 0xC0; b[n++] = 14U; b[n++] = 0; b[n++] = 1; b[n++] = 0; b[n++] = 1;
    REGRESS_ASSERT(rn_mdns(2U, b, (uint16_t)n) == MDNS_OK, "compressed query still answered");

    mdns_init();
}

static uint8_t s_rn_mdns_dst;      /* first octet of the destination address of the last IPv4 frame */
static uint32_t s_rn_mdns_sent;

static bool rn_mdns_hook(const uint8_t *frame, uint16_t len)
{
    (void)len;
    s_rn_mdns_dst = frame[ETH_HDR_LEN + 16U];
    s_rn_mdns_sent++;
    return true;
}

/* Unicast answers go to hosts of our own subnet only */
static void rn_mdns_sources(void)
{
    static uint8_t q[64];
    const char *host = mdns_get_hostname();
    size_t hlen = strlen(host);
    size_t n = 12U;
    q[5] = 1U;
    q[n++] = (uint8_t)hlen;
    memcpy(&q[n], host, hlen);
    n += hlen;
    memcpy(&q[n], "\x05local\0\0\x01\0\x01", 11U);
    n += 11U;

    mdns_init();
    (void)net_set_ip(NET_IP4_ADDR(10, 0, 0, 41), 0xFFFFFF00U, NET_IP4_ADDR(10, 0, 0, 1));
    wifi_host_set_tx_hook(rn_mdns_hook);
    s_rn_mdns_sent = 0U;
    (void)mdns_process_query(q, (uint16_t)n, NET_IP4_ADDR(10, 0, 0, 50), 40000U);
    REGRESS_ASSERT(s_rn_mdns_sent == 1U && s_rn_mdns_dst == 10U, "one-shot query from our subnet answered");
    (void)mdns_process_query(q, (uint16_t)n, NET_IP4_ADDR(8, 8, 8, 8), 40000U);
    REGRESS_ASSERT(s_rn_mdns_sent == 1U, "one-shot query from elsewhere dropped");

    (void)mdns_process_query(q, (uint16_t)n, NET_IP4_ADDR(10, 0, 0, 50), MDNS_PORT);
    q[n - 2U] = 0x80U;   /* unicast answer requested */
    host_clock_advance_us(2U * MDNS_MULTICAST_MIN_INTERVAL_US);
    (void)mdns_process_query(q, (uint16_t)n, NET_IP4_ADDR(8, 8, 8, 8), MDNS_PORT);
    REGRESS_ASSERT(s_rn_mdns_sent == 3U && s_rn_mdns_dst == 224U, "QU question from elsewhere answered by multicast");
    wifi_host_set_tx_hook(NULL);
    mdns_init();
}

/* ---------------------------------------------------------------- TCP ---- */
#define RN_OUR_IP    NET_IP4_ADDR(192, 168, 1, 77)
#define RN_PEER_IP   NET_IP4_ADDR(192, 168, 1, 50)
#define RN_GW_IP     NET_IP4_ADDR(192, 168, 1, 1)
#define RN_PORT      8080U
#define RN_PEER_ISN  7000U
#define RN_WND       4096U

/* Last segment the stack sent, and counters */
static struct {
    uint32_t frames;
    uint32_t seq;
    uint32_t ack;
    uint16_t dport;
    uint16_t len;          /* payload bytes */
    uint8_t  flags;
} s_rn;
static uint32_t s_rn_now = 1000000U;
static uint32_t s_rn_rx;       /* bytes delivered to the application */
static uint32_t s_rn_errs;     /* err_cb calls */
static bool     s_rn_refuse;   /* the driver has no TX buffer */
static uint16_t s_rn_bad_sum;  /* flips these bits in the checksum of the peer's segments */

static bool rn_tx_hook(const uint8_t *frame, uint16_t len)
{
    const ipv4_header_t *ip = (const ipv4_header_t *)(frame + ETH_HDR_LEN);
    if (len < ETH_HDR_LEN + IPV4_MIN_HDR_LEN + TCP_MIN_HDR_LEN || ip->protocol != IPV4_PROTO_TCP)
    {
        return true;
    }
    if (s_rn_refuse)
    {
        return false;
    }
    const tcp_header_t *t = (const tcp_header_t *)(frame + ETH_HDR_LEN + IPV4_MIN_HDR_LEN);
    uint16_t hlen = (uint16_t)((t->data_offset_reserved >> TCP_DATA_OFFSET_SHIFT) * TCP_HDR_WORD_BYTES);
    s_rn.frames++;
    s_rn.seq = NET_NTOHL(t->seq_num);
    s_rn.ack = NET_NTOHL(t->ack_num);
    s_rn.dport = NET_NTOHS(t->dest_port);
    s_rn.flags = t->flags;
    s_rn.len = (uint16_t)(NET_NTOHS(ip->total_len) - IPV4_MIN_HDR_LEN - hlen);
    return true;
}

static net_status_t rn_recv(void *arg, tcp_pcb_t *pcb, const uint8_t *data, uint16_t len)
{
    (void)arg;
    (void)pcb;
    (void)data;
    s_rn_rx += len;
    return NET_OK;
}

static void rn_err(void *arg, tcp_status_t err)
{
    (void)arg;
    (void)err;
    s_rn_errs++;
}

/* One segment from the peer; opt_len must be a multiple of 4 */
static void rn_seg(uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack, uint8_t flags, uint16_t wnd,
                   const uint8_t *opt, uint16_t opt_len, const char *data)
{
    uint8_t pkt[IPV4_MIN_HDR_LEN + TCP_MIN_HDR_LEN + 40U + 64U];
    memset(pkt, 0, sizeof(pkt));
    ipv4_header_t *ip = (ipv4_header_t *)pkt;
    tcp_header_t *t = (tcp_header_t *)(pkt + IPV4_MIN_HDR_LEN);
    uint8_t *o = pkt + IPV4_MIN_HDR_LEN + TCP_MIN_HDR_LEN;
    uint16_t len = (data != NULL) ? (uint16_t)strlen(data) : 0U;
    uint16_t total = (uint16_t)(IPV4_MIN_HDR_LEN + TCP_MIN_HDR_LEN + opt_len + len);
    if (opt_len > 0U)
    {
        memcpy(o, opt, opt_len);
    }
    if (len > 0U)
    {
        memcpy(o + opt_len, data, len);
    }
    ip->ver_ihl = IPV4_VER_IHL_DEFAULT;
    ip->total_len = NET_HTONS(total);
    ip->protocol = IPV4_PROTO_TCP;
    ip->src_ip = NET_HTONL(RN_PEER_IP);
    ip->dest_ip = NET_HTONL(RN_OUR_IP);
    t->src_port = NET_HTONS(sport);
    t->dest_port = NET_HTONS(dport);
    t->seq_num = NET_HTONL(seq);
    t->ack_num = NET_HTONL(ack);
    t->data_offset_reserved = (uint8_t)(((TCP_MIN_HDR_LEN + opt_len) / TCP_HDR_WORD_BYTES) << TCP_DATA_OFFSET_SHIFT);
    t->flags = flags;
    t->window = NET_HTONS(wnd);
    t->checksum = NET_HTONS(net_tcp_checksum(RN_PEER_IP, RN_OUR_IP, t, (uint16_t)(TCP_MIN_HDR_LEN + opt_len),
                                             o + opt_len, len) ^ s_rn_bad_sum);
    (void)tcp_input(pkt, total);
}

static void rn_advance(uint32_t ms)
{
    s_rn_now += ms;
    tcp_host_set_time_ms(s_rn_now);
    tcp_tick();
}

static tcp_pcb_t *rn_listen(void)
{
    (void)tcp_init();
    (void)net_set_ip(RN_OUR_IP, 0xFFFFFF00U, RN_GW_IP);
    (void)arp_insert(RN_PEER_IP, (const uint8_t *)"\x02\x00\x00\x00\x00\x32");
    tcp_host_set_time_ms(s_rn_now);
    s_rn_rx = 0U;
    s_rn_errs = 0U;
    tcp_pcb_t *l = tcp_new();
    (void)tcp_bind(l, RN_PORT);
    (void)tcp_listen(l, NULL);
    tcp_set_recv_cb(l, rn_recv);
    tcp_set_err_cb(l, rn_err);
    return l;
}

static tcp_pcb_t *rn_find(uint16_t peer_port)
{
    for (uint32_t i = 0U; i < TCP_MAX_PCBS; i++)
    {
        const tcp_pcb_t *p = tcp_get_pcb(i);
        if (p->in_use && p->state != TCP_STATE_LISTEN && p->remote_port == peer_port)
        {
            return (tcp_pcb_t *)p;
        }
    }
    return NULL;
}

/* SYN; returns the sequence number that acknowledges the SYN-ACK */
static uint32_t rn_syn(uint16_t port)
{
    rn_seg(port, RN_PORT, RN_PEER_ISN, 0U, TCP_FLAG_SYN, RN_WND, NULL, 0U, NULL);
    return s_rn.seq + 1U;
}

static void rn_ack(uint16_t port, uint32_t ack)
{
    rn_seg(port, RN_PORT, RN_PEER_ISN + 1U, ack, TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
}

static void rn_syn_flood(void)
{
    (void)rn_listen();

    /* Six parallel connections of one browser: all SYNs before the first ACK */
    uint32_t ack[6];
    for (uint16_t i = 0U; i < 6U; i++)
    {
        rn_advance(1U);
        ack[i] = rn_syn((uint16_t)(2000U + i));
    }
    uint32_t up = 0U;
    for (uint16_t i = 0U; i < 6U; i++)
    {
        rn_ack((uint16_t)(2000U + i), ack[i]);
        tcp_pcb_t *c = rn_find((uint16_t)(2000U + i));
        up += (c != NULL && c->state == TCP_STATE_ESTABLISHED) ? 1U : 0U;
    }
    REGRESS_ASSERT(up == 6U, "six parallel handshakes complete");

    /* Flood of SYNs that are never completed */
    (void)rn_listen();
    for (uint16_t i = 0U; i < 40U; i++)
    {
        rn_advance(10U);
        (void)rn_syn((uint16_t)(3000U + i));
    }
    REGRESS_ASSERT(rn_find(3000U) == NULL && rn_find(3039U) != NULL, "the oldest half-open connection is recycled");
    rn_advance(10U);
    uint32_t a = rn_syn(4000U);
    rn_ack(4000U, a);
    tcp_pcb_t *c = rn_find(4000U);
    REGRESS_ASSERT(c != NULL && c->state == TCP_STATE_ESTABLISHED, "a real client still connects during the flood");
    tcp_pcb_t *out = tcp_new();
    REGRESS_ASSERT(out != NULL, "a slot is left for an outbound connection");
    REGRESS_ASSERT(out != NULL && tcp_connect(out, RN_PEER_IP, 1883U) == TCP_OK, "outbound connect works");
    for (uint16_t i = 0U; i < 40U; i++)
    {
        (void)rn_syn((uint16_t)(5000U + i));
    }
    REGRESS_ASSERT(out != NULL && out->in_use && out->remote_port == 1883U, "the flood does not take it");
    REGRESS_ASSERT(s_rn_errs == 0U, "recycled half-open connections are not reported to the application");
}

/* Listener up and one established connection from port; returns the server's next sequence number */
static tcp_pcb_t *rn_open(uint16_t port, uint32_t *s1)
{
    (void)rn_listen();
    *s1 = rn_syn(port);
    rn_ack(port, *s1);
    return rn_find(port);
}

static void rn_rst(void)
{
    uint32_t s1;
    tcp_pcb_t *c = rn_open(2100U, &s1);
    const uint32_t rcv = RN_PEER_ISN + 1U;

    rn_advance(200U);
    s_rn.frames = 0U;
    rn_seg(2100U, RN_PORT, rcv + 100000U, 0U, TCP_FLAG_RST, 0U, NULL, 0U, NULL);
    REGRESS_ASSERT(c->in_use && s_rn.frames == 0U, "RST outside the window dropped");
    rn_seg(2100U, RN_PORT, rcv - 1U, 0U, TCP_FLAG_RST, 0U, NULL, 0U, NULL);
    REGRESS_ASSERT(c->in_use && s_rn.frames == 0U, "old RST dropped");
    rn_seg(2100U, RN_PORT, rcv + 5U, 0U, TCP_FLAG_RST, 0U, NULL, 0U, NULL);
    REGRESS_ASSERT(c->in_use && s_rn.frames == 1U && s_rn.flags == TCP_FLAG_ACK && s_rn.ack == rcv,
                   "in-window RST gets a challenge ACK");
    rn_seg(2100U, RN_PORT, rcv + 6U, 0U, TCP_FLAG_RST, 0U, NULL, 0U, NULL);
    REGRESS_ASSERT(c->in_use && s_rn.frames == 1U, "challenge ACKs are rate limited");
    rn_seg(2100U, RN_PORT, rcv, 0U, TCP_FLAG_RST, 0U, NULL, 0U, NULL);
    REGRESS_ASSERT(!c->in_use && s_rn_errs == 1U, "RST at rcv_nxt resets");

    /* SYN_RECEIVED */
    (void)rn_listen();
    (void)rn_syn(2101U);
    rn_seg(2101U, RN_PORT, 0x12345678U, 0U, TCP_FLAG_RST, 0U, NULL, 0U, NULL);
    REGRESS_ASSERT(rn_find(2101U) != NULL, "SYN_RECEIVED: RST with a bad sequence dropped");
    rn_seg(2101U, RN_PORT, RN_PEER_ISN + 1U, 0U, TCP_FLAG_RST, 0U, NULL, 0U, NULL);
    REGRESS_ASSERT(rn_find(2101U) == NULL, "SYN_RECEIVED: valid RST frees the connection");

    /* SYN_SENT: only a RST that acknowledges our SYN (connection refused) */
    tcp_pcb_t *o = tcp_new();
    (void)tcp_connect(o, RN_PEER_IP, 1883U);
    uint16_t lp = o->local_port;
    uint32_t iss = o->snd_una;
    rn_seg(1883U, lp, 0U, 0U, TCP_FLAG_RST, 0U, NULL, 0U, NULL);
    rn_seg(1883U, lp, 0U, iss + 99U, TCP_FLAG_RST | TCP_FLAG_ACK, 0U, NULL, 0U, NULL);
    REGRESS_ASSERT(o->in_use, "SYN_SENT: blind RST dropped");
    rn_seg(1883U, lp, 0U, iss + 1U, TCP_FLAG_RST | TCP_FLAG_ACK, 0U, NULL, 0U, NULL);
    REGRESS_ASSERT(!o->in_use, "SYN_SENT: refusal accepted");
}

/* Data blocked by the peer's zero window; the peer answers every probe while answering is true */
static tcp_pcb_t *rn_stall(uint16_t port, uint32_t *s1)
{
    tcp_pcb_t *c = rn_open(port, s1);
    tcp_set_idle_timeout(c, TCP_IDLE_TIMEOUT_NEVER);
    rn_seg(port, RN_PORT, RN_PEER_ISN + 1U, *s1, TCP_FLAG_ACK, 0U, NULL, 0U, NULL);
    (void)tcp_write(c, "PUBLISH", 7U);
    return c;
}

static void rn_probe_for(tcp_pcb_t *c, uint16_t port, uint32_t s1, uint32_t ms, bool answering)
{
    for (uint32_t t = 0U; t < ms && c->in_use; t += 500U)
    {
        s_rn.frames = 0U;
        rn_advance(500U);
        if (answering && s_rn.frames > 0U && c->in_use)
        {
            rn_seg(port, RN_PORT, RN_PEER_ISN + 1U, s1, TCP_FLAG_ACK, 0U, NULL, 0U, NULL);
        }
    }
}

static void rn_zero_window(void)
{
    uint32_t s1;
    tcp_pcb_t *c = rn_stall(2200U, &s1);
    rn_probe_for(c, 2200U, s1, 300000U, true);
    REGRESS_ASSERT(c->in_use && s_rn_errs == 0U, "peer answering with a zero window is kept");

    s_rn.frames = 0U;
    rn_seg(2200U, RN_PORT, RN_PEER_ISN + 1U, s1, TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    REGRESS_ASSERT(s_rn.frames == 1U && s_rn.seq == s1 && s_rn.len == 7U, "window reopens: the data goes out at once");
    rn_seg(2200U, RN_PORT, RN_PEER_ISN + 1U, s1 + 7U, TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    REGRESS_ASSERT(c->in_use && c->sndbuf_len == 0U, "data acknowledged");

    c = rn_stall(2201U, &s1);
    rn_probe_for(c, 2201U, s1, 30000U, true);
    rn_probe_for(c, 2201U, s1, 600000U, false);
    REGRESS_ASSERT(!c->in_use && s_rn_errs == 1U, "a peer that stops answering still times out");

    c = rn_stall(2202U, &s1);
    rn_probe_for(c, 2202U, s1, TCP_PERSIST_MAX_NO_IDLE_MS + 1000U, true);
    REGRESS_ASSERT(!c->in_use && s_rn_errs == 1U, "a window closed beyond the overall limit drops the connection");

    c = rn_stall(2203U, &s1);
    tcp_set_idle_timeout(c, TCP_IDLE_TIMEOUT_DEFAULT_MS);
    rn_probe_for(c, 2203U, s1, TCP_PERSIST_MAX_MS - 1000U, true);
    REGRESS_ASSERT(c->in_use, "HTTP connection: kept for a while");
    rn_probe_for(c, 2203U, s1, 2000U, true);
    REGRESS_ASSERT(!c->in_use && tcp_sndbuf_free_chunks() == TCP_SNDBUF_CHUNKS, "but not for minutes");

    c = rn_stall(2205U, &s1);
    tcp_set_idle_timeout(c, TCP_IDLE_TIMEOUT_DEFAULT_MS);
    for (uint32_t t = 0U; t < TCP_PERSIST_MAX_MS && c->in_use; t += 5000U)
    {
        rn_advance(5000U);   /* takes each probe byte, but never opens the window */
        rn_seg(2205U, RN_PORT, RN_PEER_ISN + 1U, c->snd_max, TCP_FLAG_ACK, 0U, NULL, 0U, NULL);
    }
    REGRESS_ASSERT(!c->in_use, "nor for longer by taking the probe bytes");

    /* The limit counts from the last acknowledged byte: an idle connection has not used any of it */
    c = rn_open(2204U, &s1);
    tcp_set_idle_timeout(c, TCP_IDLE_TIMEOUT_NEVER);
    rn_seg(2204U, RN_PORT, RN_PEER_ISN + 1U, s1, TCP_FLAG_ACK, 0U, NULL, 0U, NULL);
    rn_advance(TCP_PERSIST_MAX_NO_IDLE_MS + 1000U);
    (void)tcp_write(c, "PUBLISH", 7U);
    rn_probe_for(c, 2204U, s1, 60000U, true);
    REGRESS_ASSERT(c->in_use, "window closed long before there was anything to send");
}

/* Window updates without a new acknowledgement do not extend the limit; slow progress does */
static void rn_window_toggle(uint32_t period_ms)
{
    uint32_t s1;
    tcp_pcb_t *c = rn_stall(2210U, &s1);
    tcp_set_idle_timeout(c, TCP_IDLE_TIMEOUT_DEFAULT_MS);
    for (uint32_t t = 0U; t < TCP_PERSIST_MAX_MS && c->in_use; t += period_ms)
    {
        rn_seg(2210U, RN_PORT, RN_PEER_ISN + 1U, s1, TCP_FLAG_ACK, 1U, NULL, 0U, NULL);
        rn_seg(2210U, RN_PORT, RN_PEER_ISN + 1U, s1, TCP_FLAG_ACK, 0U, NULL, 0U, NULL);
        rn_advance(period_ms);
    }
    REGRESS_ASSERT(!c->in_use, "window going 1, 0, 1, 0 without progress is dropped");
}

static void rn_slow_reader(void)
{
    static const uint8_t page[2000];
    uint32_t s1;
    tcp_pcb_t *c = rn_open(2220U, &s1);
    (void)tcp_write(c, page, sizeof(page));
    uint32_t got = 0U;
    for (uint32_t i = 0U; i < 40U && c->in_use && got < sizeof(page); i++)
    {
        rn_seg(2220U, RN_PORT, RN_PEER_ISN + 1U, s1 + got, TCP_FLAG_ACK, 0U, NULL, 0U, NULL);
        rn_probe_for(c, 2220U, s1 + got, 20000U, true);
        rn_seg(2220U, RN_PORT, RN_PEER_ISN + 1U, s1 + got, TCP_FLAG_ACK, 100U, NULL, 0U, NULL);
        got += 100U;
    }
    rn_seg(2220U, RN_PORT, RN_PEER_ISN + 1U, s1 + got, TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    REGRESS_ASSERT(got == sizeof(page) && c->in_use && c->sndbuf_len == 0U,
                   "a client reading 100 bytes every 20 s gets the whole page");
}

/* Server connections that never read cannot use up the send pool of the outbound (MQTT) connection */
static void rn_pool_reserve(void)
{
    static const uint8_t page[TCP_SNDBUF_PCB_MAX_BYTES];
    (void)rn_listen();
    tcp_pcb_t *m = tcp_new();
    (void)tcp_connect(m, RN_PEER_IP, 1883U);
    rn_seg(1883U, m->local_port, RN_PEER_ISN, m->snd_max, TCP_FLAG_SYN | TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    uint32_t taken = 0U;
    for (uint16_t i = 0U; i < 6U; i++)
    {
        uint32_t s1 = rn_syn((uint16_t)(2230U + i));
        rn_ack((uint16_t)(2230U + i), s1);
        tcp_pcb_t *c = rn_find((uint16_t)(2230U + i));
        uint32_t n = tcp_sndbuf_space(c);
        taken += n;
        (void)tcp_write(c, page, (uint16_t)n);
    }
    REGRESS_ASSERT(taken == TCP_SNDBUF_SHARED_CHUNKS * TCP_SNDBUF_CHUNK_SIZE, "six clients take the shared part");
    REGRESS_ASSERT(tcp_write(m, page, TCP_SNDBUF_OUTBOUND_CHUNKS * TCP_SNDBUF_CHUNK_SIZE) == TCP_OK,
                   "the outbound connection still gets its reserve");
}

/* Bare ACKs are no activity: they neither hold off the idle timeout nor keep a slot from a new client */
static void rn_idle(void)
{
    uint32_t s1;
    tcp_pcb_t *c = rn_open(2240U, &s1);
    for (uint32_t t = 0U; t < TCP_IDLE_TIMEOUT_DEFAULT_MS - 4000U; t += 4000U)
    {
        rn_ack(2240U, s1);
        rn_advance(4000U);
    }
    REGRESS_ASSERT(c->in_use, "idle connection kept within its timeout");
    rn_ack(2240U, s1);
    rn_advance(4000U);
    REGRESS_ASSERT(!c->in_use && s_rn_errs == 1U, "bare ACKs do not extend it");

    c = rn_open(2241U, &s1);
    tcp_pcb_t *m = tcp_new();
    (void)tcp_connect(m, RN_PEER_IP, 1883U);
    rn_seg(1883U, m->local_port, RN_PEER_ISN, m->snd_max, TCP_FLAG_SYN | TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    tcp_set_idle_timeout(m, TCP_IDLE_TIMEOUT_NEVER);
    rn_advance(TCP_IDLE_TIMEOUT_DEFAULT_MS - 1000U);
    rn_seg(2241U, RN_PORT, RN_PEER_ISN + 1U, s1, TCP_FLAG_ACK, RN_WND, NULL, 0U, "GET");
    rn_advance(TCP_IDLE_TIMEOUT_DEFAULT_MS - 1000U);
    REGRESS_ASSERT(c->in_use, "received data does");
    (void)tcp_write(c, "OK", 2U);
    rn_advance(500U);
    rn_seg(2241U, RN_PORT, RN_PEER_ISN + 4U, s1 + 2U, TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    rn_advance(TCP_IDLE_TIMEOUT_DEFAULT_MS - 1U);
    REGRESS_ASSERT(c->in_use, "and acknowledged data");
    rn_advance(1U);
    REGRESS_ASSERT(!c->in_use && m->in_use, "then it expires; a connection without idle timeout does not");

    /* Every slot taken: one client reading slowly, the others only acknowledging */
    static const uint8_t page[100];
    (void)rn_listen();
    uint32_t ack[6];
    for (uint16_t i = 0U; i < 6U; i++)
    {
        ack[i] = rn_syn((uint16_t)(2260U + i));
        rn_ack((uint16_t)(2260U + i), ack[i]);
    }
    (void)tcp_connect(tcp_new(), RN_PEER_IP, 1883U);
    c = rn_find(2260U);
    rn_seg(2260U, RN_PORT, RN_PEER_ISN + 1U, ack[0], TCP_FLAG_ACK, 0U, NULL, 0U, NULL);
    (void)tcp_write(c, page, sizeof(page));
    for (uint32_t t = 0U; t < TCP_STALE_RECYCLE_MS + 1000U; t += 1000U)
    {
        rn_advance(1000U);
        rn_seg(2260U, RN_PORT, RN_PEER_ISN + 1U, ack[0], TCP_FLAG_ACK, 0U, NULL, 0U, NULL);
        for (uint16_t i = 1U; i < 6U; i++)
        {
            rn_ack((uint16_t)(2260U + i), ack[i]);
        }
    }
    uint32_t a = rn_syn(2270U);
    rn_ack(2270U, a);
    REGRESS_ASSERT(rn_find(2270U) != NULL && rn_find(2270U)->state == TCP_STATE_ESTABLISHED, "a new client gets a slot");
    REGRESS_ASSERT(c->in_use && c->remote_port == 2260U, "not that of the slow reader");
}

/* Empty segments outside the window are answered, at most once per TCP_CHALLENGE_ACK_INTERVAL_MS */
static void rn_reack(void)
{
    uint32_t s1;
    const uint32_t rcv = RN_PEER_ISN + 1U;
    (void)rn_open(2280U, &s1);
    rn_advance(200U);
    s_rn.frames = 0U;
    rn_ack(2280U, s1);
    REGRESS_ASSERT(s_rn.frames == 0U, "a plain ACK is not answered");
    rn_seg(2280U, RN_PORT, rcv - 1U, s1, TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    REGRESS_ASSERT(s_rn.frames == 1U && s_rn.flags == TCP_FLAG_ACK && s_rn.ack == rcv, "keepalive probe answered");
    rn_seg(2280U, RN_PORT, rcv - 1U, s1, TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    REGRESS_ASSERT(s_rn.frames == 1U, "rate limited");

    /* Our ACK of the SYN-ACK was lost: the peer repeats it */
    tcp_pcb_t *o = tcp_new();
    (void)tcp_connect(o, RN_PEER_IP, 1883U);
    rn_seg(1883U, o->local_port, RN_PEER_ISN, o->snd_max, TCP_FLAG_SYN | TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    rn_advance(200U);
    s_rn.frames = 0U;
    rn_seg(1883U, o->local_port, RN_PEER_ISN, o->snd_max, TCP_FLAG_SYN | TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    REGRESS_ASSERT(s_rn.frames == 1U && s_rn.ack == rcv && o->state == TCP_STATE_ESTABLISHED,
                   "repeated SYN-ACK acknowledged again");
}

/* A segment the driver refuses is retried after 20 ms, whatever timer or window update comes in between */
static void rn_tx_refused(void)
{
    uint32_t s1;
    tcp_pcb_t *c = rn_stall(2250U, &s1);
    s_rn_refuse = true;
    rn_advance(c->rto_ms);
    REGRESS_ASSERT(c->tx_blocked, "window probe refused by the driver");
    s_rn_refuse = false;
    s_rn.frames = 0U;
    rn_seg(2250U, RN_PORT, RN_PEER_ISN + 1U, s1, TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    REGRESS_ASSERT(s_rn.frames == 1U && s_rn.len == 7U && c->rtx_armed && !c->tx_blocked,
                   "window reopens meanwhile: the data still goes out");

    c = rn_stall(2251U, &s1);
    s_rn_refuse = true;
    rn_advance(c->rto_ms);
    s_rn_refuse = false;
    s_rn.frames = 0U;
    rn_advance(TCP_TX_BLOCKED_RETRY_MS);
    REGRESS_ASSERT(s_rn.frames == 1U && s_rn.len == 1U, "refused probe repeated after the short retry");

    c = rn_open(2252U, &s1);
    (void)tcp_write(c, "LOST", 4U);
    s_rn_refuse = true;
    rn_advance(c->rto_ms);
    s_rn_refuse = false;
    s_rn.frames = 0U;
    rn_advance(TCP_TX_BLOCKED_RETRY_MS);
    REGRESS_ASSERT(s_rn.frames == 1U && s_rn.seq == s1 && s_rn.len == 4U,
                   "refused retransmission repeated after the short retry, not at the next RTO");
}

/* Accepts a SYN carrying opt, then sends 2000 bytes; returns the first segment's payload length */
static uint16_t rn_first_segment(const uint8_t *opt, uint16_t opt_len)
{
    static const uint8_t data[2000];
    (void)rn_listen();
    rn_seg(2300U, RN_PORT, RN_PEER_ISN, 0U, TCP_FLAG_SYN, 65535U, opt, opt_len, NULL);
    uint32_t s1 = s_rn.seq + 1U;
    rn_seg(2300U, RN_PORT, RN_PEER_ISN + 1U, s1, TCP_FLAG_ACK, 65535U, NULL, 0U, NULL);
    tcp_pcb_t *c = rn_find(2300U);
    if (c == NULL)
    {
        return 0U;
    }
    s_rn.len = 0U;
    s_rn.frames = 0U;
    c->cwnd = c->mss;   /* one segment only */
    (void)tcp_write(c, data, sizeof(data));
    return s_rn.len;
}

static uint8_t s_rn_syn_opt[4];
static bool rn_syn_hook(const uint8_t *frame, uint16_t len)
{
    const tcp_header_t *t = (const tcp_header_t *)(frame + ETH_HDR_LEN + IPV4_MIN_HDR_LEN);
    if (len >= ETH_HDR_LEN + IPV4_MIN_HDR_LEN + TCP_MIN_HDR_LEN + 4U && (t->flags & TCP_FLAG_SYN) != 0U &&
        (t->data_offset_reserved >> TCP_DATA_OFFSET_SHIFT) == 6U)
    {
        memcpy(s_rn_syn_opt, frame + ETH_HDR_LEN + IPV4_MIN_HDR_LEN + TCP_MIN_HDR_LEN, 4U);
    }
    return rn_tx_hook(frame, len);
}

static void rn_mss(void)
{
    const uint8_t small[] = { TCP_OPT_MSS, 4, 1380U >> 8U, 1380U & 0xFFU };
    const uint8_t noped[] = { TCP_OPT_NOP, TCP_OPT_NOP, 8, 2, TCP_OPT_MSS, 4, 0x02, 0x58 };
    const uint8_t huge[] = { TCP_OPT_MSS, 4, 0xFF, 0xFF };
    const uint8_t tiny[] = { TCP_OPT_MSS, 4, 0, 1 };
    const uint8_t len0[] = { 3, 0, TCP_OPT_MSS, 4 };
    const uint8_t cut[] = { TCP_OPT_NOP, TCP_OPT_NOP, TCP_OPT_MSS, 4 };

    REGRESS_ASSERT(rn_first_segment(small, sizeof(small)) == 1380U, "peer MSS 1380 honoured");
    REGRESS_ASSERT(rn_first_segment(noped, sizeof(noped)) == 600U, "MSS found behind other options");
    REGRESS_ASSERT(rn_first_segment(huge, sizeof(huge)) == TCP_DEFAULT_SEGMENT_MSS, "never above our MSS");
    REGRESS_ASSERT(rn_first_segment(tiny, sizeof(tiny)) == TCP_PEER_MSS_MIN, "lower bound");
    REGRESS_ASSERT(rn_first_segment(NULL, 0U) == TCP_PEER_MSS_DEFAULT, "no option: 536");
    REGRESS_ASSERT(rn_first_segment(len0, sizeof(len0)) == TCP_PEER_MSS_DEFAULT, "zero-length option ends the walk");
    REGRESS_ASSERT(rn_first_segment(cut, sizeof(cut)) == TCP_PEER_MSS_DEFAULT, "truncated option ignored");

    const uint8_t ours[4] = { TCP_OPT_MSS, 4, TCP_DEFAULT_SEGMENT_MSS >> 8U, TCP_DEFAULT_SEGMENT_MSS & 0xFFU };
    wifi_host_set_tx_hook(rn_syn_hook);
    (void)rn_listen();
    memset(s_rn_syn_opt, 0, sizeof(s_rn_syn_opt));
    (void)rn_syn(2301U);
    REGRESS_ASSERT(memcmp(s_rn_syn_opt, ours, 4U) == 0, "SYN-ACK carries our MSS");
    memset(s_rn_syn_opt, 0, sizeof(s_rn_syn_opt));
    tcp_pcb_t *o = tcp_new();
    (void)tcp_connect(o, RN_PEER_IP, 1883U);
    REGRESS_ASSERT(memcmp(s_rn_syn_opt, ours, 4U) == 0, "SYN carries our MSS");
    /* SYN-ACK with an option sets the client's segment size */
    rn_seg(1883U, o->local_port, RN_PEER_ISN, o->snd_una + 1U, TCP_FLAG_SYN | TCP_FLAG_ACK, RN_WND, small,
           sizeof(small), NULL);
    REGRESS_ASSERT(o->state == TCP_STATE_ESTABLISHED && o->mss == 1380U, "peer MSS from the SYN-ACK");
    wifi_host_set_tx_hook(rn_tx_hook);
}

static void rn_data_needs_ack(void)
{
    uint32_t s1;
    tcp_pcb_t *c = rn_open(2400U, &s1);
    const uint32_t rcv = RN_PEER_ISN + 1U;

    rn_seg(2400U, RN_PORT, rcv, 0U, TCP_FLAG_PSH, RN_WND, NULL, 0U, "EVIL1");
    REGRESS_ASSERT(s_rn_rx == 0U && c->rcv_nxt == rcv, "data without the ACK flag not taken");
    rn_seg(2400U, RN_PORT, rcv, s1 + 0x40000000U, TCP_FLAG_ACK, RN_WND, NULL, 0U, "EVIL2");
    REGRESS_ASSERT(s_rn_rx == 0U && c->rcv_nxt == rcv, "ACK of data never sent: not taken");
    rn_seg(2400U, RN_PORT, rcv, s1 - 0x40000000U, TCP_FLAG_ACK, RN_WND, NULL, 0U, "EVIL3");
    REGRESS_ASSERT(s_rn_rx == 0U && c->rcv_nxt == rcv, "implausibly old ACK: not taken");
    rn_seg(2400U, RN_PORT, rcv, s1, TCP_FLAG_ACK | TCP_FLAG_PSH, RN_WND, NULL, 0U, "GOOD");
    REGRESS_ASSERT(s_rn_rx == 4U, "data with a valid ACK delivered");
}

static void rn_checksum_and_ack_range(void)
{
    uint32_t s1;
    tcp_pcb_t *c = rn_open(2410U, &s1);
    const uint32_t rcv = RN_PEER_ISN + 1U;

    s_rn_bad_sum = 0x0001U;
    rn_seg(2410U, RN_PORT, rcv, s1, TCP_FLAG_ACK, RN_WND, NULL, 0U, "BAD");
    s_rn_bad_sum = 0U;
    REGRESS_ASSERT(s_rn_rx == 0U && c->rcv_nxt == rcv, "wrong TCP checksum: not taken");

    (void)tcp_write(c, "DATA", 4U);
    rn_advance(200U);
    s_rn.frames = 0U;
    rn_seg(2410U, RN_PORT, rcv, s1 + 5U, TCP_FLAG_ACK, 1U, NULL, 0U, "EVIL");
    REGRESS_ASSERT(c->snd_una == s1 && c->sndbuf_len == 4U && c->snd_wnd == RN_WND && s_rn_rx == 0U,
                   "ACK one byte above snd_max: nothing of the segment taken");
    REGRESS_ASSERT(s_rn.frames == 1U && s_rn.flags == TCP_FLAG_ACK && s_rn.ack == rcv, "answered with our own state");
    rn_seg(2410U, RN_PORT, rcv, s1 + 4U, TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    REGRESS_ASSERT(c->snd_una == s1 + 4U && c->sndbuf_len == 0U, "ACK of exactly what was sent taken");
}

/* ---------------------------------------------------------------- IPv4 --- */
static uint8_t s_rn_frame[ETH_HDR_LEN + IPV4_MIN_HDR_LEN + 600U];
static uint32_t s_rn_sent;

static bool rn_count_hook(const uint8_t *frame, uint16_t len)
{
    (void)frame;
    (void)len;
    s_rn_sent++;
    return true;
}

/* One IPv4 frame from the peer with plen bytes of body, through net_input() */
static void rn_ip(uint32_t dest, uint8_t proto, uint16_t frag, const void *body, uint16_t plen, net_if_t rx_if)
{
    memset(s_rn_frame, 0, sizeof(s_rn_frame));
    ethernet_header_t *eth = (ethernet_header_t *)s_rn_frame;
    ipv4_header_t *ip = (ipv4_header_t *)(s_rn_frame + ETH_HDR_LEN);
    eth->src_mac[0] = 2U;
    eth->src_mac[5] = 0x32U;
    eth->ethertype = NET_HTONS(ETHERTYPE_IPV4);
    ip->ver_ihl = IPV4_VER_IHL_DEFAULT;
    ip->total_len = NET_HTONS(IPV4_MIN_HDR_LEN + plen);
    ip->flags_frag_offset = NET_HTONS(frag);
    ip->protocol = proto;
    ip->src_ip = NET_HTONL(RN_PEER_IP);
    ip->dest_ip = NET_HTONL(dest);
    ip->checksum = NET_HTONS(net_ipv4_checksum(ip));
    memcpy(s_rn_frame + ETH_HDR_LEN + IPV4_MIN_HDR_LEN, body, plen);
    (void)net_input(s_rn_frame, (uint16_t)(ETH_HDR_LEN + IPV4_MIN_HDR_LEN + plen), rx_if);
}

static uint32_t rn_echo(uint32_t dest, uint16_t frag, net_if_t rx_if)
{
    static const uint8_t echo[ICMP_MIN_HDR_LEN] = { ICMP_TYPE_ECHO_REQUEST };
    s_rn_sent = 0U;
    rn_ip(dest, IPV4_PROTO_ICMP, frag, echo, sizeof(echo), rx_if);
    return s_rn_sent;
}

/* The driver waits while it sends an answer, and the other task drains the queue meanwhile */
static bool s_rn_rx_nested;

static bool rn_nested_rx_hook(const uint8_t *frame, uint16_t len)
{
    (void)frame;
    (void)len;
    s_rn_sent++;
    if (!s_rn_rx_nested)
    {
        s_rn_rx_nested = true;
        wifi_poll_rx_traffic();
        s_rn_rx_nested = false;
    }
    return true;
}

static uint32_t s_rn_flood;     /* frames that still arrive, one per answer */

static bool rn_flood_hook(const uint8_t *frame, uint16_t len)
{
    (void)frame;
    (void)len;
    s_rn_sent++;
    if (s_rn_flood > 0U)
    {
        s_rn_flood--;
        (void)wifi_host_rx_push(WIFI_TX_IF_STA, s_rn_frame, ETH_HDR_LEN + IPV4_MIN_HDR_LEN + ICMP_MIN_HDR_LEN);
    }
    return true;
}

static void rn_rx_reentry(void)
{
    const uint16_t len = ETH_HDR_LEN + IPV4_MIN_HDR_LEN + ICMP_MIN_HDR_LEN;
    wifi_telemetry_t t;
    (void)net_set_ip(RN_OUR_IP, 0xFFFFFF00U, RN_GW_IP);
    (void)rn_echo(RN_OUR_IP, 0U, NET_IF_STA);       /* leaves the echo request in s_rn_frame */
    wifi_poll_rx_traffic();
    wifi_host_set_tx_hook(rn_nested_rx_hook);
    for (uint32_t round = 0U; round < 2U * PACKET_RING_COUNT; round++)
    {
        s_rn_sent = 0U;
        for (uint32_t i = 0U; i < 3U; i++)
        {
            REGRESS_ASSERT(wifi_host_rx_push(WIFI_TX_IF_STA, s_rn_frame, len), "queue has room");
        }
        wifi_poll_rx_traffic();
        (void)wifi_get_telemetry(&t);
        REGRESS_ASSERT(s_rn_sent == 3U, "each frame handled once, none left behind");
        REGRESS_ASSERT(t.rx_ring_head == t.rx_ring_tail && t.rx_ring_queued == 0U, "queue still in step");
    }

    /* Frames that arrive as fast as they are answered do not keep the caller for ever */
    wifi_host_set_tx_hook(rn_flood_hook);
    s_rn_sent = 0U;
    s_rn_flood = 10U * PACKET_RING_COUNT;
    (void)wifi_host_rx_push(WIFI_TX_IF_STA, s_rn_frame, len);
    wifi_poll_rx_traffic();
    REGRESS_ASSERT(s_rn_sent == PACKET_RING_COUNT, "one queue length per call");
    for (uint32_t i = 0U; i < 10U; i++)
    {
        wifi_poll_rx_traffic();
    }
    REGRESS_ASSERT(s_rn_sent == 10U * PACKET_RING_COUNT + 1U, "the rest on the next passes");
    wifi_host_set_tx_hook(NULL);
}

/* Header checks of net_input(): each frame is an echo request or datagram with one thing wrong */
static net_status_t rn_ip_bad(uint8_t ver_ihl, uint16_t total_len, uint16_t checksum_xor, uint16_t frame_len)
{
    static uint8_t exact[ETH_HDR_LEN + IPV4_MIN_HDR_LEN + ICMP_MIN_HDR_LEN];
    memset(exact, 0, sizeof(exact));
    ipv4_header_t *ip = (ipv4_header_t *)(exact + ETH_HDR_LEN);
    exact[6] = 2U;
    ((ethernet_header_t *)exact)->ethertype = NET_HTONS(ETHERTYPE_IPV4);
    exact[ETH_HDR_LEN + IPV4_MIN_HDR_LEN] = ICMP_TYPE_ECHO_REQUEST;
    ip->ver_ihl = ver_ihl;
    ip->total_len = NET_HTONS(total_len);
    ip->protocol = IPV4_PROTO_ICMP;
    ip->src_ip = NET_HTONL(RN_PEER_IP);
    ip->dest_ip = NET_HTONL(RN_OUR_IP);
    ip->checksum = NET_HTONS(net_checksum(ip, IPV4_MIN_HDR_LEN) ^ checksum_xor);
    s_rn_sent = 0U;
    return net_input(exact, frame_len, NET_IF_STA);
}

static void rn_ip_header(void)
{
    const uint16_t total = IPV4_MIN_HDR_LEN + ICMP_MIN_HDR_LEN;
    const uint16_t flen = ETH_HDR_LEN + total;
    (void)net_set_ip(RN_OUR_IP, 0xFFFFFF00U, RN_GW_IP);
    wifi_host_set_tx_hook(rn_count_hook);
    REGRESS_ASSERT(rn_ip_bad(0x45U, total, 0U, flen) == NET_OK && s_rn_sent == 1U, "correct header");
    REGRESS_ASSERT(rn_ip_bad(0x65U, total, 0U, flen) == NET_ERR_FRAME_CORRUPT && s_rn_sent == 0U, "version 6 refused");
    net_telemetry_t before, after;
    (void)net_get_telemetry(&before);
    REGRESS_ASSERT(rn_ip_bad(0x44U, total, 0U, flen) == NET_ERR_FRAME_CORRUPT && s_rn_sent == 0U, "IHL 4 refused");
    (void)net_get_telemetry(&after);
    REGRESS_ASSERT(after.dropped_packets == before.dropped_packets + 1U && after.ipv4_rx == before.ipv4_rx,
                   "before any protocol sees it");
    REGRESS_ASSERT(rn_ip_bad(0x4FU, total, 0U, flen) == NET_ERR_FRAME_CORRUPT, "IHL 15 in a short frame: not summed");
    REGRESS_ASSERT(rn_ip_bad(0x45U, total, 0x0100U, flen) == NET_ERR_CHECKSUM && s_rn_sent == 0U, "wrong header checksum");
    REGRESS_ASSERT(rn_ip_bad(0x45U, total + 1U, 0U, flen) == NET_ERR_FRAME_CORRUPT && s_rn_sent == 0U,
                   "datagram longer than its frame");
    REGRESS_ASSERT(rn_ip_bad(0x45U, total, 0U, flen - 1U) == NET_ERR_FRAME_CORRUPT && s_rn_sent == 0U, "truncated frame");
    wifi_host_set_tx_hook(NULL);
}

static uint32_t s_rn_udp;

static void rn_udp_handler(const uint8_t *frame, const uint8_t *payload, uint16_t payload_len)
{
    (void)frame;
    (void)payload;
    (void)payload_len;
    s_rn_udp++;
}

static uint32_t rn_udp(uint32_t dest)
{
    static const uint8_t dgram[UDP_HDR_LEN] = { 0x9C, 0x40, 0x13, 0x89, 0, UDP_HDR_LEN, 0, 0 };  /* port 5001 */
    s_rn_udp = 0U;
    rn_ip(dest, IPV4_PROTO_UDP, 0U, dgram, sizeof(dgram), NET_IF_STA);
    return s_rn_udp;
}

static void rn_destination(void)
{
    (void)net_set_ip(RN_OUR_IP, 0xFFFFFF00U, NET_IP4_ADDR(192, 168, 1, 1));
    wifi_host_set_tx_hook(rn_count_hook);
    REGRESS_ASSERT(rn_echo(RN_OUR_IP, 0U, NET_IF_STA) == 1U, "echo to our address answered");
    REGRESS_ASSERT(rn_echo(RN_OUR_IP, IPV4_FLAGS_DF, NET_IF_STA) == 1U, "DF alone is fine");
    REGRESS_ASSERT(rn_echo(NET_IP4_ADDR(8, 8, 8, 8), 0U, NET_IF_STA) == 0U, "echo for another host ignored");
    REGRESS_ASSERT(rn_echo(IPV4_BROADCAST_ADDR, 0U, NET_IF_STA) == 0U, "no echo reply to broadcast");
    REGRESS_ASSERT(rn_echo(NET_IP4_ADDR(192, 168, 1, 255), 0U, NET_IF_STA) == 0U, "nor to the subnet broadcast");
    REGRESS_ASSERT(rn_echo(MDNS_MULTICAST_IPV4, 0U, NET_IF_STA) == 0U, "nor to multicast");
    REGRESS_ASSERT(rn_echo(RN_OUR_IP, IPV4_FLAGS_MF, NET_IF_STA) == 0U, "first fragment dropped");
    REGRESS_ASSERT(rn_echo(RN_OUR_IP, 5U, NET_IF_STA) == 0U, "later fragment dropped");
    REGRESS_ASSERT(rn_echo(NET_IP4_ADDR(192, 168, 1, 1), 0U, NET_IF_AP) == 1U, "SoftAP address on the SoftAP");
    REGRESS_ASSERT(rn_echo(NET_IP4_ADDR(192, 168, 1, 1), 0U, NET_IF_STA) == 0U, "not on the station side");

    (void)net_udp_listen(5001U, rn_udp_handler);
    REGRESS_ASSERT(rn_udp(RN_OUR_IP) == 1U && rn_udp(IPV4_BROADCAST_ADDR) == 1U &&
                   rn_udp(NET_IP4_ADDR(192, 168, 1, 255)) == 1U && rn_udp(MDNS_MULTICAST_IPV4) == 1U,
                   "UDP to our address, broadcasts and mDNS group taken");
    REGRESS_ASSERT(rn_udp(NET_IP4_ADDR(192, 168, 1, 9)) == 0U && rn_udp(NET_IP4_ADDR(239, 1, 2, 3)) == 0U,
                   "UDP for others dropped");

    /* Length field one byte beyond the datagram, or shorter than its own header */
    uint8_t dgram[UDP_HDR_LEN] = { 0x9C, 0x40, 0x13, 0x89, 0, UDP_HDR_LEN + 1U, 0, 0 };
    s_rn_udp = 0U;
    rn_ip(RN_OUR_IP, IPV4_PROTO_UDP, 0U, dgram, sizeof(dgram), NET_IF_STA);
    dgram[5] = UDP_HDR_LEN - 1U;
    rn_ip(RN_OUR_IP, IPV4_PROTO_UDP, 0U, dgram, sizeof(dgram), NET_IF_STA);
    REGRESS_ASSERT(s_rn_udp == 0U, "UDP length checked against the IP length");
    (void)net_udp_listen(5001U, NULL);
    wifi_host_set_tx_hook(NULL);
}

/* The speed-test reflector answered any source address, so a spoofed one aimed it elsewhere */
static uint32_t rn_reflect(uint32_t src_ip)
{
    static uint8_t frame[ETH_HDR_LEN + IPV4_MIN_HDR_LEN + UDP_HDR_LEN + sizeof(speedtest_packet_header_t)];
    ipv4_header_t *ip = (ipv4_header_t *)(frame + ETH_HDR_LEN);
    udp_header_t *udp = (udp_header_t *)(frame + ETH_HDR_LEN + IPV4_MIN_HDR_LEN);
    uint8_t *payload = (uint8_t *)udp + UDP_HDR_LEN;
    speedtest_packet_header_t hdr;

    memset(frame, 0, sizeof(frame));
    memset(&hdr, 0, sizeof(hdr));
    ip->ver_ihl = IPV4_VER_IHL_DEFAULT;
    ip->src_ip = NET_HTONL(src_ip);
    udp->src_port = NET_HTONS(40000U);
    hdr.magic = SPEEDTEST_MAGIC_HEADER;
    hdr.flags = SPEEDTEST_FLAG_ECHO_REQ;
    memcpy(payload, &hdr, sizeof(hdr));

    s_rn_sent = 0U;
    (void)speedtest_process_udp_packet(frame, payload, (uint16_t)sizeof(hdr));
    return s_rn_sent;
}

static void rn_speedtest_sources(void)
{
    (void)net_set_ip(RN_OUR_IP, 0xFFFFFF00U, NET_IP4_ADDR(192, 168, 1, 1));
    wifi_host_set_tx_hook(rn_count_hook);
    REGRESS_ASSERT(rn_reflect(RN_PEER_IP) == 1U, "echo to a host of our subnet");

    const uint32_t refused[] = {
        NET_IP4_ADDR(8, 8, 8, 8), NET_IP4_ADDR(192, 168, 2, 9),           /* other networks */
        IPV4_BROADCAST_ADDR, NET_IP4_ADDR(192, 168, 1, 255),              /* broadcasts */
        MDNS_MULTICAST_IPV4, 0U, NET_IP4_ADDR(192, 168, 1, 0), RN_OUR_IP, /* group, none, network, ourselves */
    };
    for (size_t i = 0U; i < sizeof(refused) / sizeof(refused[0]); i++)
    {
        REGRESS_ASSERT(rn_reflect(refused[i]) == 0U, "no echo outside the unicast hosts of our subnet");
    }
    (void)net_set_ip(0U, 0U, 0U);
    REGRESS_ASSERT(rn_reflect(RN_PEER_IP) == 0U, "no echo without an address of our own");
    wifi_host_set_tx_hook(NULL);
}

/* ---------------------------------------------------------------- ARP ---- */
/* An echo request to dest from src with source MAC 02:..:tag */
static void rn_ip_from(uint32_t src, uint8_t tag, uint32_t dest, net_if_t rx_if)
{
    uint8_t f[ETH_HDR_LEN + IPV4_MIN_HDR_LEN + ICMP_MIN_HDR_LEN];
    memset(f, 0, sizeof(f));
    ethernet_header_t *eth = (ethernet_header_t *)f;
    ipv4_header_t *ip = (ipv4_header_t *)(f + ETH_HDR_LEN);
    eth->src_mac[0] = 2U;
    eth->src_mac[5] = tag;
    eth->ethertype = NET_HTONS(ETHERTYPE_IPV4);
    ip->ver_ihl = IPV4_VER_IHL_DEFAULT;
    ip->total_len = NET_HTONS(IPV4_MIN_HDR_LEN + ICMP_MIN_HDR_LEN);
    ip->protocol = IPV4_PROTO_ICMP;
    ip->src_ip = NET_HTONL(src);
    ip->dest_ip = NET_HTONL(dest);
    ip->checksum = NET_HTONS(net_ipv4_checksum(ip));
    f[ETH_HDR_LEN + IPV4_MIN_HDR_LEN] = ICMP_TYPE_ECHO_REQUEST;
    (void)net_input(f, (uint16_t)sizeof(f), rx_if);
}

/* MAC tag of the entry for ip, 0: none */
static uint8_t rn_mac_of(uint32_t ip)
{
    uint8_t mac[ETH_ADDR_LEN];
    return (arp_lookup(ip, mac) == NET_OK) ? mac[5] : 0U;
}

static uint32_t s_rn_whohas;

static bool rn_whohas_hook(const uint8_t *frame, uint16_t len)
{
    (void)len;
    if (NET_NTOHS(((const ethernet_header_t *)frame)->ethertype) == ETHERTYPE_ARP)
    {
        s_rn_whohas++;
    }
    return true;
}

static void rn_arp_learning(void)
{
    const uint32_t gw = NET_IP4_ADDR(10, 1, 0, 1);
    const uint32_t us = NET_IP4_ADDR(10, 1, 0, 2);
    const uint32_t host = NET_IP4_ADDR(10, 1, 0, 9);
    (void)net_init();
    (void)net_set_ip(us, 0xFFFFFF00U, gw);
    wifi_host_set_tx_hook(rn_whohas_hook);
    s_rn_whohas = 0U;

    /* Off-link source, gateway unknown: asked for, not guessed from the frame */
    rn_ip_from(NET_IP4_ADDR(8, 8, 8, 8), 7U, us, NET_IF_STA);
    REGRESS_ASSERT(rn_mac_of(NET_IP4_ADDR(8, 8, 8, 8)) == 0U && rn_mac_of(gw) == 0U,
                   "off-subnet source adds no entry");
    REGRESS_ASSERT(s_rn_whohas == 1U, "the gateway is asked for by ARP");

    (void)arp_insert(gw, (const uint8_t *)"\x02\x00\x00\x00\x00\x01");
    rn_ip_from(gw, 0x66U, us, NET_IF_STA);
    REGRESS_ASSERT(rn_mac_of(gw) == 1U, "a spoofed IPv4 source does not move the gateway");
    rn_ip_from(host, 3U, us, NET_IF_STA);
    REGRESS_ASSERT(rn_mac_of(host) == 3U, "a new on-link neighbour is added");
    rn_ip_from(host, 4U, us, NET_IF_STA);
    REGRESS_ASSERT(rn_mac_of(host) == 3U, "and not changed by IPv4 afterwards");

    /* The gateway's new MAC arrives by ARP */
    arp_frame_t a;
    memset(&a, 0, sizeof(a));
    a.eth.ethertype = NET_HTONS(ETHERTYPE_ARP);
    a.arp.hw_type = NET_HTONS(ARP_HW_TYPE_ETHERNET);
    a.arp.proto_type = NET_HTONS(ARP_PROTO_IPV4);
    a.arp.hw_size = ETH_ADDR_LEN;
    a.arp.proto_size = IPV4_ADDR_LEN;
    a.arp.opcode = NET_HTONS(ARP_OPCODE_REPLY);
    a.arp.sender_mac[0] = 2U;
    a.arp.sender_mac[5] = 0x22U;
    a.arp.sender_ip = NET_HTONL(gw);
    a.arp.target_ip = NET_HTONL(us);
    (void)net_input((const uint8_t *)&a, (uint16_t)sizeof(a), NET_IF_STA);
    REGRESS_ASSERT(rn_mac_of(gw) == 0x22U, "ARP still refreshes");

    /* SoftAP clients while the station address is another subnet */
    rn_ip_from(NET_IP4_ADDR(192, 168, 1, 77), 5U, NET_IP4_ADDR(192, 168, 1, 1), NET_IF_AP);
    REGRESS_ASSERT(rn_mac_of(NET_IP4_ADDR(192, 168, 1, 77)) == 5U, "SoftAP client learned");
    rn_ip_from(NET_IP4_ADDR(192, 168, 1, 78), 6U, us, NET_IF_STA);
    REGRESS_ASSERT(rn_mac_of(NET_IP4_ADDR(192, 168, 1, 78)) == 0U, "not the SoftAP range on the station");

    wifi_host_set_tx_hook(NULL);
    (void)net_init();
}

/* One ARP frame to us from ip with MAC 02:..:tag */
static void rn_arp_from(uint32_t ip, uint8_t tag, uint32_t us)
{
    arp_frame_t a;
    memset(&a, 0, sizeof(a));
    a.eth.ethertype = NET_HTONS(ETHERTYPE_ARP);
    a.arp.hw_type = NET_HTONS(ARP_HW_TYPE_ETHERNET);
    a.arp.proto_type = NET_HTONS(ARP_PROTO_IPV4);
    a.arp.hw_size = ETH_ADDR_LEN;
    a.arp.proto_size = IPV4_ADDR_LEN;
    a.arp.opcode = NET_HTONS(ARP_OPCODE_REPLY);
    a.arp.sender_mac[0] = 2U;
    a.arp.sender_mac[5] = tag;
    a.arp.sender_ip = NET_HTONL(ip);
    a.arp.target_ip = NET_HTONL(us);
    (void)net_input((const uint8_t *)&a, (uint16_t)sizeof(a), NET_IF_STA);
}

/* Last IPv4 frame sent: destination MAC tag, and how many went to the broadcast MAC */
static uint8_t s_rn_dst;
static uint32_t s_rn_ip_frames;
static uint32_t s_rn_bcast;

static bool rn_dst_hook(const uint8_t *frame, uint16_t len)
{
    if (NET_NTOHS(((const ethernet_header_t *)frame)->ethertype) == ETHERTYPE_IPV4)
    {
        s_rn_ip_frames++;
        s_rn_dst = frame[5];
        s_rn_bcast += (frame[0] == 0xFFU) ? 1U : 0U;
    }
    return rn_whohas_hook(frame, len) && rn_tx_hook(frame, len);
}

static void rn_arp_group_mac(void)
{
    static const uint8_t host[ETH_ADDR_LEN] = { 2U, 0U, 0U, 0U, 0U, 7U };
    static const uint8_t all[ETH_ADDR_LEN] = { 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU };
    uint8_t mac[ETH_ADDR_LEN];
    (void)arp_insert(RN_PEER_IP, host);
    REGRESS_ASSERT(arp_insert(RN_PEER_IP, all) == NET_ERR_INVALID_ARG && arp_lookup(RN_PEER_IP, mac) == NET_OK &&
                   memcmp(mac, host, ETH_ADDR_LEN) == 0, "a group address never becomes a host's MAC");
}

static void rn_arp_table(void)
{
    rn_arp_group_mac();
    const uint32_t lan = NET_IP4_ADDR(10, 1, 0, 0);
    const uint32_t gw = lan + 1U;
    const uint32_t us = lan + 2U;
    const uint32_t broker = lan + 7U;
    (void)net_init();
    (void)tcp_init();
    (void)net_set_ip(us, 0xFFFFFF00U, gw);
    wifi_host_set_tx_hook(rn_dst_hook);

    rn_arp_from(gw, 1U, us);
    rn_arp_from(broker, 7U, us);
    tcp_pcb_t *m = tcp_new();
    (void)tcp_connect(m, broker, 1883U);
    for (uint8_t h = 0U; h < 20U; h++)
    {
        rn_ip_from(lan + 100U + h, (uint8_t)(100U + h), us, NET_IF_STA);
    }
    REGRESS_ASSERT(rn_mac_of(gw) == 1U && rn_mac_of(broker) == 7U,
                   "20 other hosts displace neither the gateway nor the peer of an open connection");
    REGRESS_ASSERT(rn_mac_of(lan + 119U) == 119U && rn_mac_of(lan + 100U) == 0U, "the oldest others go");

    (void)rn_mac_of(lan + 114U);   /* the oldest of the six left, now used */
    rn_arp_from(lan + 115U, 115U, us);   /* talks, but we send nothing to it */
    rn_ip_from(lan + 120U, 120U, us, NET_IF_STA);
    REGRESS_ASSERT(rn_mac_of(lan + 114U) == 114U && rn_mac_of(lan + 115U) == 0U, "the least recently used one goes");

    (void)tcp_abort(m);
    for (uint8_t h = 0U; h < 20U; h++)
    {
        rn_ip_from(lan + 100U + h, (uint8_t)(100U + h), us, NET_IF_STA);
    }
    REGRESS_ASSERT(rn_mac_of(broker) == 0U && rn_mac_of(gw) == 1U, "without a connection the peer goes too");

    /* Multicast chatter: nothing learned, but an answer reaches the querier */
    (void)net_init();
    static const uint8_t dgram[UDP_HDR_LEN] = { 0x14, 0xE9, 0x14, 0xE9, 0, UDP_HDR_LEN, 0, 0 };
    rn_ip(MDNS_MULTICAST_IPV4, IPV4_PROTO_UDP, 0U, dgram, sizeof(dgram), NET_IF_STA);
    REGRESS_ASSERT(rn_mac_of(RN_PEER_IP) == 0U, "no entry from another network");
    (void)net_set_ip(RN_OUR_IP, 0xFFFFFF00U, RN_GW_IP);
    rn_ip(MDNS_MULTICAST_IPV4, IPV4_PROTO_UDP, 0U, dgram, sizeof(dgram), NET_IF_STA);
    REGRESS_ASSERT(rn_mac_of(RN_PEER_IP) == 0U, "multicast adds no entry");

    static uint8_t query[UDP_HDR_LEN + 64U];
    mdns_init();
    const char *host = mdns_get_hostname();
    size_t hlen = strlen(host);
    size_t n = UDP_HDR_LEN + 12U;
    memset(query, 0, sizeof(query));
    query[0] = 0x9CU; query[1] = 0x40U; query[2] = 0x14U; query[3] = 0xE9U;   /* 40000 -> 5353: one-shot */
    query[UDP_HDR_LEN + 5U] = 1U;
    query[n++] = (uint8_t)hlen;
    memcpy(&query[n], host, hlen);
    n += hlen;
    memcpy(&query[n], "\x05local\0\0\x01\0\x01", 11U);
    n += 11U;
    query[5] = (uint8_t)n;
    s_rn_ip_frames = 0U;
    s_rn_dst = 0xEEU;
    s_rn_bcast = 0U;
    rn_ip(MDNS_MULTICAST_IPV4, IPV4_PROTO_UDP, 0U, query, (uint16_t)n, NET_IF_STA);
    REGRESS_ASSERT(s_rn_ip_frames == 1U && s_rn_dst == 0x32U && s_rn_bcast == 0U,
                   "multicast one-shot query answered to the sender's MAC");
    mdns_init();

    /* The setup network and the home network may use the same addresses */
    (void)net_set_ip(RN_GW_IP, 0xFFFFFF00U, RN_GW_IP);
    (void)arp_insert(RN_PEER_IP, (const uint8_t *)"\x02\x00\x00\x00\x00\x09");
    (void)net_set_ip(RN_GW_IP, 0xFFFFFF00U, RN_GW_IP);
    REGRESS_ASSERT(rn_mac_of(RN_PEER_IP) == 9U, "same configuration again (DHCP renewal): entries stay");
    (void)net_set_ip(RN_OUR_IP, 0xFFFFFF00U, RN_GW_IP);
    REGRESS_ASSERT(rn_mac_of(RN_PEER_IP) == 0U, "new address: table empty");

    wifi_host_set_tx_hook(NULL);
    (void)tcp_init();
    (void)net_init();
}

/* TCP never sends to the broadcast MAC: it asks for the hop, repeats that, and sends when the answer comes */
static void rn_arp_unresolved(void)
{
    (void)rn_listen();
    (void)net_init();
    wifi_host_set_tx_hook(rn_dst_hook);
    s_rn_ip_frames = 0U;
    s_rn_bcast = 0U;
    s_rn_whohas = 0U;

    tcp_pcb_t *o = tcp_new();
    REGRESS_ASSERT(tcp_connect(o, RN_PEER_IP, 1883U) == TCP_OK, "connect with an unknown hop is no error");
    REGRESS_ASSERT(s_rn_ip_frames == 0U && s_rn_whohas == 1U, "who-has instead of a SYN");
    for (uint32_t i = 0U; i < 15U; i++)
    {
        rn_advance(100U);
    }
    REGRESS_ASSERT(s_rn_ip_frames == 0U && s_rn_whohas == 2U && o->in_use, "asked again after a second");
    rn_arp_from(RN_PEER_IP, 50U, RN_OUR_IP);
    rn_advance(1U);
    REGRESS_ASSERT(s_rn_ip_frames == 1U && s_rn_dst == 50U && s_rn.flags == TCP_FLAG_SYN && o->rto_ms == TCP_RTO_INITIAL_MS,
                   "the SYN leaves as soon as the hop has answered, without backoff");

    /* An open connection whose neighbour entry is lost */
    rn_seg(1883U, o->local_port, RN_PEER_ISN, o->snd_max, TCP_FLAG_SYN | TCP_FLAG_ACK, RN_WND, NULL, 0U, NULL);
    (void)net_init();
    s_rn_ip_frames = 0U;
    s_rn_whohas = 0U;
    REGRESS_ASSERT(tcp_write(o, "PUBLISH", 7U) == TCP_OK && s_rn_ip_frames == 0U && s_rn_whohas == 1U,
                   "data waits for ARP");
    rn_arp_from(RN_PEER_IP, 51U, RN_OUR_IP);
    rn_advance(1U);
    REGRESS_ASSERT(s_rn_ip_frames == 1U && s_rn_dst == 51U && s_rn.len == 7U && o->retries == 0U, "then goes out");

    /* A received segment is acknowledged late rather than never */
    (void)net_init();
    s_rn_ip_frames = 0U;
    rn_seg(1883U, o->local_port, RN_PEER_ISN + 1U, o->snd_max, TCP_FLAG_ACK, RN_WND, NULL, 0U, "PINGRESP");
    rn_arp_from(RN_PEER_IP, 52U, RN_OUR_IP);
    rn_advance(1U);
    REGRESS_ASSERT(s_rn_ip_frames == 1U && s_rn.ack == RN_PEER_ISN + 9U, "ACK sent after the ARP answer");

    /* A hop that never answers ends like any dead peer */
    (void)net_init();
    s_rn_ip_frames = 0U;
    (void)tcp_write(o, "PUBLISH", 7U);
    for (uint32_t i = 0U; i < 400U && o->in_use; i++)
    {
        rn_advance(1000U);
    }
    REGRESS_ASSERT(!o->in_use && s_rn_ip_frames == 0U && s_rn_bcast == 0U, "no answer: times out, nothing broadcast");

    (void)tcp_init();
    (void)net_init();
    wifi_host_set_tx_hook(NULL);
}

/* --------------------------------------------------------------- DHCP ---- */
static uint32_t s_rn_xid_xor;   /* wrong transaction ID in the server's reply */

/* Server reply with the client's current xid through net_input() */
static void rn_dhcp_reply(uint8_t type, uint32_t yiaddr, uint32_t mask, uint32_t lease, net_if_t rx_if)
{
    static uint8_t dgram[UDP_HDR_LEN + sizeof(dhcp_packet_t)];
    memset(dgram, 0, sizeof(dgram));
    dgram[1] = DHCP_SERVER_PORT;
    dgram[3] = DHCP_CLIENT_PORT;
    dgram[4] = (uint8_t)(sizeof(dgram) >> 8U);
    dgram[5] = (uint8_t)sizeof(dgram);
    dhcp_packet_t *p = (dhcp_packet_t *)(dgram + UDP_HDR_LEN);
    dhcp_client_telemetry_t t;
    (void)dhcp_client_get_telemetry(&t);
    p->op = DHCP_OP_BOOTREPLY;
    p->xid = NET_HTONL(t.xid ^ s_rn_xid_xor);
    p->yiaddr = NET_HTONL(yiaddr);
    p->magic_cookie = NET_HTONL(DHCP_MAGIC_COOKIE);
    uint8_t *o = p->options;
    const uint32_t mask_be = NET_HTONL(mask);
    const uint32_t lease_be = NET_HTONL(lease);
    o[0] = DHCP_OPT_MSG_TYPE; o[1] = 1U; o[2] = type;
    o[3] = DHCP_OPT_SUBNET_MASK; o[4] = 4U; memcpy(&o[5], &mask_be, 4U);
    o[9] = DHCP_OPT_LEASE_TIME; o[10] = 4U; memcpy(&o[11], &lease_be, 4U);
    o[15] = DHCP_OPT_END;
    /* Unicast to the offered address, which we do not have yet */
    rn_ip((yiaddr != 0U) ? yiaddr : IPV4_BROADCAST_ADDR, IPV4_PROTO_UDP, 0U, dgram, sizeof(dgram), rx_if);
}

static void rn_dhcp_client(void)
{
    const uint32_t ip = NET_IP4_ADDR(10, 1, 2, 3);
    const uint32_t mask = 0xFFFFFF00U;
    dhcp_client_telemetry_t t;

    (void)net_set_ip(0U, 0U, 0U);
    (void)dhcp_client_init();
    (void)dhcp_client_start();

    rn_dhcp_reply(DHCP_MSG_OFFER, ip, mask, 600U, NET_IF_AP);
    REGRESS_ASSERT(dhcp_client_get_state() == DHCP_CLIENT_STATE_DISCOVERING, "reply from the SoftAP side ignored");
    rn_dhcp_reply(DHCP_MSG_OFFER, IPV4_BROADCAST_ADDR, mask, 600U, NET_IF_STA);
    rn_dhcp_reply(DHCP_MSG_OFFER, MDNS_MULTICAST_IPV4, mask, 600U, NET_IF_STA);
    rn_dhcp_reply(DHCP_MSG_OFFER, ip, 0xFF00FF00U, 600U, NET_IF_STA);
    REGRESS_ASSERT(dhcp_client_get_state() == DHCP_CLIENT_STATE_DISCOVERING,
                   "broadcast or multicast address and broken mask refused");
    s_rn_xid_xor = 1U;
    rn_dhcp_reply(DHCP_MSG_OFFER, ip, mask, 600U, NET_IF_STA);
    REGRESS_ASSERT(dhcp_client_get_state() == DHCP_CLIENT_STATE_DISCOVERING, "OFFER of another exchange ignored");
    s_rn_xid_xor = 0U;
    rn_dhcp_reply(DHCP_MSG_OFFER, ip, mask, 600U, NET_IF_STA);
    REGRESS_ASSERT(dhcp_client_get_state() == DHCP_CLIENT_STATE_REQUESTING, "unicast OFFER before an address");
    rn_dhcp_reply(DHCP_MSG_ACK, 0U, mask, 600U, NET_IF_STA);
    REGRESS_ASSERT(dhcp_client_get_state() == DHCP_CLIENT_STATE_REQUESTING, "ACK with address 0 refused");
    s_rn_xid_xor = 1U;
    rn_dhcp_reply(DHCP_MSG_ACK, ip, mask, 600U, NET_IF_STA);
    REGRESS_ASSERT(dhcp_client_get_state() == DHCP_CLIENT_STATE_REQUESTING, "ACK of another exchange ignored");
    s_rn_xid_xor = 0U;
    rn_dhcp_reply(DHCP_MSG_ACK, ip, mask, DHCP_LEASE_INFINITE, NET_IF_STA);
    (void)dhcp_client_get_telemetry(&t);
    REGRESS_ASSERT(t.state == DHCP_CLIENT_STATE_BOUND && t.lease_time_sec == DHCP_CLIENT_MAX_LEASE_SEC &&
                   t.t1_sec == DHCP_CLIENT_MAX_LEASE_SEC / 2U, "infinite lease held as a finite one");

    /* The lease runs out while the link is down */
    net_config_t nc;
    for (uint32_t softap = 0U; softap < 2U; softap++)
    {
        (void)dhcp_client_init();
        (void)dhcp_client_start();
        rn_dhcp_reply(DHCP_MSG_OFFER, ip, mask, 1U, NET_IF_STA);
        rn_dhcp_reply(DHCP_MSG_ACK, ip, mask, 1U, NET_IF_STA);
        (void)dhcp_client_stop();
        if (softap != 0U)
        {
            (void)net_set_ip(DHCP_DEFAULT_GATEWAY, mask, DHCP_DEFAULT_GATEWAY);
        }
        host_clock_advance_us(2U * DHCP_US_PER_SEC);
        dhcp_client_tick();
        (void)net_get_config(&nc);
        REGRESS_ASSERT(nc.ip == ((softap != 0U) ? DHCP_DEFAULT_GATEWAY : 0U),
                       "expired while the client is idle: address dropped, the SoftAP's kept");
    }
    (void)dhcp_client_init();
}

static void rn_seconds(uint32_t secs)
{
    for (uint32_t i = 0U; i < secs; i++)
    {
        host_clock_advance_us(DHCP_US_PER_SEC);
        dhcp_client_tick();
    }
}

/* A rejoin on suspicion keeps the address in use, until the server refuses it or the lease ends */
static void rn_dhcp_hold(void)
{
    const uint32_t ip = NET_IP4_ADDR(10, 1, 2, 3);
    net_config_t nc;
    for (uint32_t refused = 0U; refused < 2U; refused++)
    {
        (void)net_set_ip(0U, 0U, 0U);
        (void)dhcp_client_init();
        (void)dhcp_client_start();
        rn_dhcp_reply(DHCP_MSG_OFFER, ip, 0xFFFFFF00U, 3600U, NET_IF_STA);
        rn_dhcp_reply(DHCP_MSG_ACK, ip, 0xFFFFFF00U, 3600U, NET_IF_STA);
        dhcp_client_hold_lease();
        (void)dhcp_client_stop();
        (void)net_set_ip(0U, 0U, 0U);       /* wpa2_client_join() */
        (void)dhcp_client_start();
        (void)net_get_config(&nc);
        REGRESS_ASSERT(dhcp_client_get_state() == DHCP_CLIENT_STATE_REBOOTING && nc.ip == ip, "in use at once");
        if (refused != 0U)
        {
            rn_dhcp_reply(DHCP_MSG_NAK, 0U, 0U, 0U, NET_IF_STA);
            (void)net_get_config(&nc);
            REGRESS_ASSERT(dhcp_client_get_state() == DHCP_CLIENT_STATE_DISCOVERING && nc.ip == 0U, "refused: given up");
            continue;
        }
        rn_seconds(60U);
        (void)net_get_config(&nc);
        REGRESS_ASSERT(dhcp_client_get_state() == DHCP_CLIENT_STATE_BOUND && nc.ip == ip, "no answer: kept");
        rn_seconds(1800U);
        REGRESS_ASSERT(dhcp_client_get_state() == DHCP_CLIENT_STATE_RENEWING, "T1 as before");
        rn_seconds(1800U);
        (void)net_get_config(&nc);
        REGRESS_ASSERT(dhcp_client_get_state() == DHCP_CLIENT_STATE_DISCOVERING && nc.ip == 0U, "and its end");
    }
    (void)dhcp_client_init();
}

static uint8_t s_rn_dhcp_type;   /* the server's last answer, 0: none */
static uint32_t s_rn_dhcp_ip;     /* and the address in it */

static bool rn_dhcp_hook(const uint8_t *frame, uint16_t len)
{
    const dhcp_packet_t *p = (const dhcp_packet_t *)(frame + ETH_HDR_LEN + IPV4_MIN_HDR_LEN + UDP_HDR_LEN);
    s_rn_dhcp_type = p->options[2];
    s_rn_dhcp_ip = NET_NTOHL(p->yiaddr);
    return rn_count_hook(frame, len);
}

/* Message from the station with MAC 02:..:n; ip (option 50) and server: 0 leaves the option out */
static uint8_t rn_dhcp_msg(uint8_t n, uint8_t type, uint32_t ip, uint32_t server, uint32_t ciaddr)
{
    dhcp_packet_t p;
    memset(&p, 0, sizeof(p));
    p.op = DHCP_OP_BOOTREQUEST;
    p.htype = DHCP_HTYPE_ETHERNET;
    p.hlen = DHCP_HLEN_ETHERNET;
    p.ciaddr = NET_HTONL(ciaddr);
    p.magic_cookie = NET_HTONL(DHCP_MAGIC_COOKIE);
    p.chaddr[0] = 2U;
    p.chaddr[5] = n;
    uint8_t *o = p.options;
    *o++ = DHCP_OPT_MSG_TYPE; *o++ = 1U; *o++ = type;
    const uint32_t ip_be = NET_HTONL(ip);
    const uint32_t server_be = NET_HTONL(server);
    if (ip != 0U)
    {
        *o++ = DHCP_OPT_REQUESTED_IP; *o++ = 4U; memcpy(o, &ip_be, 4U); o += 4;
    }
    if (server != 0U)
    {
        *o++ = DHCP_OPT_SERVER_ID; *o++ = 4U; memcpy(o, &server_be, 4U); o += 4;
    }
    *o = DHCP_OPT_END;
    memset(s_rn_frame, 0, sizeof(s_rn_frame));
    memcpy(((ethernet_header_t *)s_rn_frame)->src_mac, p.chaddr, ETH_ADDR_LEN);
    s_rn_dhcp_type = 0U;
    s_rn_dhcp_ip = 0U;
    (void)dhcp_process_packet(s_rn_frame, (const uint8_t *)&p, (uint16_t)sizeof(p));
    return s_rn_dhcp_type;
}

/* DISCOVER or REQUEST from client n to the SoftAP server; returns true if it answered */
static bool rn_dhcp_ask(uint8_t n, uint8_t type)
{
    dhcp_packet_t p;
    memset(&p, 0, sizeof(p));
    p.op = DHCP_OP_BOOTREQUEST;
    p.htype = DHCP_HTYPE_ETHERNET;
    p.hlen = DHCP_HLEN_ETHERNET;
    p.magic_cookie = NET_HTONL(DHCP_MAGIC_COOKIE);
    p.chaddr[0] = 2U;
    p.chaddr[5] = n;
    p.options[0] = DHCP_OPT_MSG_TYPE; p.options[1] = 1U; p.options[2] = type;
    p.options[3] = DHCP_OPT_END;
    memcpy(((ethernet_header_t *)s_rn_frame)->src_mac, p.chaddr, ETH_ADDR_LEN);
    s_rn_sent = 0U;
    (void)dhcp_process_packet(s_rn_frame, (const uint8_t *)&p, (uint16_t)sizeof(p));
    return s_rn_sent != 0U;
}

/* Time passes: every lease gets that much older */
static void rn_dhcp_wait(uint32_t sec)
{
    for (uint32_t i = 0U; i < DHCP_MAX_LEASES; i++)
    {
        ((dhcp_lease_t *)dhcp_get_lease(i))->lease_start_sec -= sec;
    }
}

static void rn_dhcp_server(void)
{
    dhcp_telemetry_t dt;
    wifi_host_set_tx_hook(rn_count_hook);
    (void)dhcp_init();
    for (uint8_t n = 1U; n <= DHCP_MAX_LEASES; n++)
    {
        (void)rn_dhcp_ask(n, DHCP_MSG_DISCOVER);
        (void)rn_dhcp_ask(n, DHCP_MSG_REQUEST);
        rn_dhcp_wait(10U);
    }
    REGRESS_ASSERT(!rn_dhcp_ask(9U, DHCP_MSG_DISCOVER), "pool full of running leases: a fifth client gets no offer");
    REGRESS_ASSERT(dhcp_get_lease(0)->mac[5] == 1U, "the first client keeps its address");

    rn_dhcp_wait(DHCP_DEFAULT_LEASE_TIME_SEC - 35U);   /* only the first lease has run out */
    REGRESS_ASSERT(rn_dhcp_ask(9U, DHCP_MSG_DISCOVER) && dhcp_get_lease(0)->mac[5] == 9U &&
                   dhcp_get_lease(1)->mac[5] == 2U, "the oldest expired lease is recycled");
    (void)dhcp_get_telemetry(&dt);
    REGRESS_ASSERT(dt.active_leases == DHCP_MAX_LEASES, "lease count unchanged");

    /* An offer nobody requests does not hold its slot for long */
    (void)dhcp_init();
    for (uint8_t n = 1U; n <= DHCP_MAX_LEASES; n++)
    {
        (void)rn_dhcp_ask(n, DHCP_MSG_DISCOVER);
    }
    rn_dhcp_wait(DHCP_OFFER_HOLD_SEC);
    REGRESS_ASSERT(rn_dhcp_ask(9U, DHCP_MSG_DISCOVER), "offers never requested are freed");

    /* A stranger's REQUEST takes no address, whatever it names */
    const uint32_t base = DHCP_DEFAULT_BASE_IP;
    wifi_host_set_tx_hook(rn_dhcp_hook);
    (void)dhcp_init();
    for (uint8_t n = 1U; n <= 8U; n++)
    {
        REGRESS_ASSERT(rn_dhcp_msg(n, DHCP_MSG_REQUEST, 0U, 0U, 0U) == DHCP_MSG_NAK &&
                       rn_dhcp_msg(n, DHCP_MSG_REQUEST, base, DHCP_DEFAULT_GATEWAY, 0U) == DHCP_MSG_NAK,
                       "REQUEST without an offer refused");
    }
    (void)dhcp_get_telemetry(&dt);
    REGRESS_ASSERT(dt.active_leases == 0U && !dhcp_get_lease(0)->active, "and no lease taken");

    /* DISCOVERs with changing MACs: a real phone still gets an address, and the offer it lost is refused */
    REGRESS_ASSERT(rn_dhcp_msg(1U, DHCP_MSG_DISCOVER, 0U, 0U, 0U) == DHCP_MSG_OFFER, "offer");
    const uint32_t lost = s_rn_dhcp_ip;
    for (uint8_t n = 20U; n < 60U; n++)
    {
        rn_dhcp_wait(1U);
        (void)rn_dhcp_msg(n, DHCP_MSG_DISCOVER, 0U, 0U, 0U);
    }
    REGRESS_ASSERT(rn_dhcp_msg(1U, DHCP_MSG_REQUEST, lost, DHCP_DEFAULT_GATEWAY, 0U) == DHCP_MSG_NAK,
                   "an offer given to somebody else is not acknowledged");
    REGRESS_ASSERT(rn_dhcp_msg(1U, DHCP_MSG_DISCOVER, 0U, 0U, 0U) == DHCP_MSG_OFFER, "offer during the flood");
    const uint32_t ip = s_rn_dhcp_ip;
    REGRESS_ASSERT(rn_dhcp_msg(1U, DHCP_MSG_REQUEST, ip, DHCP_DEFAULT_GATEWAY, 0U) == DHCP_MSG_ACK && s_rn_dhcp_ip == ip,
                   "and the lease");
    for (uint8_t n = 60U; n < 100U; n++)
    {
        (void)rn_dhcp_msg(n, DHCP_MSG_DISCOVER, 0U, 0U, 0U);
        REGRESS_ASSERT(s_rn_dhcp_ip != ip, "an acknowledged address is never offered to others");
    }

    /* Back with a remembered address */
    (void)dhcp_init();
    REGRESS_ASSERT(rn_dhcp_msg(1U, DHCP_MSG_REQUEST, base + 2U, 0U, 0U) == DHCP_MSG_ACK && s_rn_dhcp_ip == base + 2U,
                   "remembered address still free: ACK");
    REGRESS_ASSERT(rn_dhcp_msg(1U, DHCP_MSG_REQUEST, 0U, 0U, base + 2U) == DHCP_MSG_ACK && s_rn_dhcp_ip == base + 2U,
                   "renewed through ciaddr");
    REGRESS_ASSERT(rn_dhcp_msg(2U, DHCP_MSG_REQUEST, base + 2U, 0U, 0U) == DHCP_MSG_NAK, "somebody else's address: NAK");
    REGRESS_ASSERT(rn_dhcp_msg(2U, DHCP_MSG_REQUEST, NET_IP4_ADDR(10, 0, 0, 7), 0U, 0U) == DHCP_MSG_NAK &&
                   rn_dhcp_msg(2U, DHCP_MSG_REQUEST, base + DHCP_MAX_LEASES, 0U, 0U) == DHCP_MSG_NAK,
                   "address outside the pool: NAK");
    REGRESS_ASSERT(rn_dhcp_msg(2U, DHCP_MSG_DISCOVER, 0U, 0U, 0U) == DHCP_MSG_OFFER && s_rn_dhcp_ip != base + 2U,
                   "then another address is offered");
    const uint8_t left[ETH_ADDR_LEN] = { 2U, 0U, 0U, 0U, 0U, 1U };
    dhcp_release_lease(left);
    REGRESS_ASSERT(rn_dhcp_msg(3U, DHCP_MSG_REQUEST, base + 2U, 0U, 0U) == DHCP_MSG_ACK, "free again once the station left");

    /* The client address must be the station's own */
    (void)dhcp_init();
    dhcp_packet_t p;
    memset(&p, 0, sizeof(p));
    p.op = DHCP_OP_BOOTREQUEST;
    p.htype = DHCP_HTYPE_ETHERNET;
    p.hlen = DHCP_HLEN_ETHERNET;
    p.magic_cookie = NET_HTONL(DHCP_MAGIC_COOKIE);
    p.chaddr[5] = 77U;
    p.options[0] = DHCP_OPT_MSG_TYPE; p.options[1] = 1U; p.options[2] = DHCP_MSG_DISCOVER;
    (void)dhcp_process_packet(s_rn_frame, (const uint8_t *)&p, (uint16_t)sizeof(p));
    REGRESS_ASSERT(!dhcp_get_lease(0)->active, "a made-up client address gets nothing");

    REGRESS_ASSERT(rn_dhcp_msg(4U, DHCP_MSG_DISCOVER, 0U, 0U, 0U) == DHCP_MSG_OFFER &&
                   rn_dhcp_msg(4U, DHCP_MSG_REQUEST, base, NET_IP4_ADDR(192, 168, 1, 254), 0U) == 0U,
                   "REQUEST meant for another server not answered");

    (void)dhcp_init();
    wifi_host_set_tx_hook(NULL);
}

void regress_net(void)
{
    printf("  [TEST] regressions: net...\n");
    rn_mdns_compression();

    net_config_t saved;
    (void)net_get_config(&saved);
    rn_mdns_sources();
    wifi_host_set_tx_hook(rn_tx_hook);
    rn_syn_flood();
    rn_rst();
    rn_zero_window();
    rn_window_toggle(5000U);
    rn_window_toggle(500U);
    rn_slow_reader();
    rn_pool_reserve();
    rn_idle();
    rn_reack();
    rn_tx_refused();
    rn_mss();
    rn_data_needs_ack();
    rn_checksum_and_ack_range();
    wifi_host_set_tx_hook(NULL);
    (void)tcp_init();

    rn_destination();
    rn_ip_header();
    rn_rx_reentry();
    rn_speedtest_sources();
    rn_arp_learning();
    rn_arp_table();
    rn_arp_unresolved();
    rn_dhcp_client();
    rn_dhcp_hold();
    rn_dhcp_server();
    (void)net_set_ip(saved.ip, saved.netmask, saved.gateway);
}
