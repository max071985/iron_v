/* Regression tests: MQTT client, over the real TCP stack against a scripted broker */
#include "regress.h"
#include <string.h>
#include "mqtt.h"
#include "net.h"
#include "tcp.h"
#include "nvs.h"
#include "wifi.h"

#define BROKER_IP       0xC0A8010AU
#define OUR_IP          0xC0A80102U
#define BROKER_PORT     1883U
#define BROKER_ISN      7000U
#define STREAM_MAX      16384U
#define LONG_PUBLISH    600U

static uint64_t s_now;
static uint16_t s_our_port;
static uint32_t s_our_next;                  /* next byte expected from the board */
static uint32_t s_bk_seq;
static bool     s_rst;
static bool     s_fin;
static uint8_t  s_stream[STREAM_MAX];       /* board -> broker, in order */
static uint32_t s_stream_len;

/* Collects the board's segments as they are sent */
static bool hook(const uint8_t *frame, uint16_t len)
{
    if (len < ETH_HDR_LEN + IPV4_MIN_HDR_LEN + TCP_MIN_HDR_LEN || frame[12] != 0x08U || frame[13] != 0x00U ||
        frame[ETH_HDR_LEN + 9] != IPV4_PROTO_TCP)
    {
        return true;
    }
    const tcp_header_t *t = (const tcp_header_t *)(frame + ETH_HDR_LEN + IPV4_MIN_HDR_LEN);
    uint32_t hlen = (uint32_t)(t->data_offset_reserved >> TCP_DATA_OFFSET_SHIFT) * TCP_HDR_WORD_BYTES;
    uint32_t n = len - ETH_HDR_LEN - IPV4_MIN_HDR_LEN - hlen;
    s_rst = s_rst || (t->flags & TCP_FLAG_RST) != 0U;
    s_fin = s_fin || (t->flags & TCP_FLAG_FIN) != 0U;
    if ((t->flags & TCP_FLAG_SYN) != 0U)
    {
        s_our_port = NET_NTOHS(t->src_port);
        s_our_next = NET_NTOHL(t->seq_num) + 1U;
    }
    else if (n > 0U && NET_NTOHL(t->seq_num) == s_our_next && s_stream_len + n <= STREAM_MAX)
    {
        memcpy(s_stream + s_stream_len, frame + ETH_HDR_LEN + IPV4_MIN_HDR_LEN + hlen, n);
        s_stream_len += n;
        s_our_next += n;
    }
    return true;
}

/* ack: acknowledge everything received; without it the board's send buffer only fills */
static void bk_send(uint8_t flags, const void *data, uint16_t len, bool ack)
{
    static uint8_t pkt[IPV4_MIN_HDR_LEN + TCP_MIN_HDR_LEN + LONG_PUBLISH];
    static uint32_t acked;
    memset(pkt, 0, sizeof(pkt));
    ipv4_header_t *ip = (ipv4_header_t *)pkt;
    tcp_header_t *t = (tcp_header_t *)(pkt + IPV4_MIN_HDR_LEN);
    ip->ver_ihl = IPV4_VER_IHL_DEFAULT;
    ip->total_len = NET_HTONS(IPV4_MIN_HDR_LEN + TCP_MIN_HDR_LEN + len);
    ip->ttl = IPV4_TTL_DEFAULT;
    ip->protocol = IPV4_PROTO_TCP;
    ip->src_ip = NET_HTONL(BROKER_IP);
    ip->dest_ip = NET_HTONL(OUR_IP);
    if (ack || (flags & TCP_FLAG_SYN) != 0U)
    {
        acked = s_our_next;
    }
    t->src_port = NET_HTONS(BROKER_PORT);
    t->dest_port = NET_HTONS(s_our_port);
    t->seq_num = NET_HTONL(s_bk_seq);
    t->ack_num = NET_HTONL(acked);
    t->data_offset_reserved = (uint8_t)((TCP_MIN_HDR_LEN / TCP_HDR_WORD_BYTES) << TCP_DATA_OFFSET_SHIFT);
    t->flags = flags;
    t->window = NET_HTONS(8192U);
    uint8_t *payload = pkt + IPV4_MIN_HDR_LEN + TCP_MIN_HDR_LEN;
    if (len > 0U)
    {
        memcpy(payload, data, len);
    }
    t->checksum = NET_HTONS(net_tcp_checksum(BROKER_IP, OUR_IP, t, TCP_MIN_HDR_LEN, payload, len));
    (void)tcp_input(pkt, (uint16_t)(IPV4_MIN_HDR_LEN + TCP_MIN_HDR_LEN + len));
    s_bk_seq += len + (((flags & TCP_FLAG_SYN) != 0U) ? 1U : 0U);
}

static void advance(uint64_t us)
{
    s_now += us;
    tcp_host_set_time_ms((uint32_t)(s_now / 1000ULL));
    tcp_tick();
    mqtt_tick(s_now, true);
}

/* Read and acknowledge until the board has nothing more to say */
static void drain(void)
{
    uint32_t before;
    do
    {
        before = s_stream_len;
        bk_send(TCP_FLAG_ACK, NULL, 0U, true);
        advance(1000U);
    } while (s_stream_len != before);
}

static void set_enabled(bool on)
{
    mqtt_config_t c = {.enabled = on, .host = BROKER_IP, .port = BROKER_PORT};
    (void)mqtt_set_config(&c, s_now);
}

static bool go_online(void)
{
    const uint8_t connack[] = {0x20, 0x02, 0x00, 0x00};
    mqtt_status_t st;
    nvs_mock_reset();
    (void)tcp_init();
    (void)net_init();
    (void)net_set_ip(OUR_IP, 0xFFFFFF00U, 0xC0A80101U);
    (void)arp_insert(BROKER_IP, (const uint8_t *)"\x02\x00\x00\x00\x00\x01");
    wifi_host_set_tx_hook(hook);
    mqtt_init();
    s_now = 500000000ULL;
    s_bk_seq = BROKER_ISN;
    set_enabled(true);
    advance(1000U);
    advance(1000U);
    bk_send(TCP_FLAG_SYN | TCP_FLAG_ACK, NULL, 0U, true);
    advance(1000U);
    bk_send(TCP_FLAG_ACK, NULL, 0U, true);
    bk_send(TCP_FLAG_ACK | TCP_FLAG_PSH, connack, sizeof(connack), true);
    drain();
    mqtt_get_status(&st);
    s_stream_len = 0U;
    s_rst = false;
    s_fin = false;
    return st.state == MQTT_ST_ONLINE;
}

/* A QoS 1 PUBLISH of `total` payload bytes on a topic the board ignores */
static void bk_publish(uint16_t id, size_t total, bool ack)
{
    static uint8_t body[LONG_PUBLISH];
    static uint8_t pkt[LONG_PUBLISH];
    memset(body, 'x', sizeof(body));
    size_t n = mqtt_encode_publish(pkt, sizeof(pkt), "t", body, total, MQTT_QOS1, false, id);
    bk_send(TCP_FLAG_ACK | TCP_FLAG_PSH, pkt, (uint16_t)n, ack);
}

/* true if the stream from `from` holds the PUBACKs for first..last, in order */
static bool acked_in_order(uint32_t from, uint16_t first, uint16_t last)
{
    uint16_t want = first;
    for (uint32_t i = from; i + 4U <= s_stream_len && want <= last; i++)
    {
        if (s_stream[i] == MQTT_PKT_PUBACK && s_stream[i + 1U] == 2U &&
            (uint16_t)((s_stream[i + 2U] << 8) | s_stream[i + 3U]) == want)
        {
            want++;
            i += 3U;
        }
    }
    return want > last;
}

/* Fills the send buffer with PUBACKs the broker never acknowledges; returns the last ID sent */
static uint16_t fill_send_buffer(void)
{
    mqtt_status_t st;
    uint16_t id = 0U;
    do
    {
        bk_publish(++id, 1U, false);
        mqtt_get_status(&st);
    } while (st.tx_full == 0U && id < 3000U);
    return id;
}

static void regress_mqtt_oversized(void)
{
    REGRESS_ASSERT(go_online(), "session up");
    bk_publish(0x1234U, 400U, true);
    bk_publish(0x1235U, 1U, true);
    drain();
    REGRESS_ASSERT(acked_in_order(0U, 0x1234U, 0x1235U), "a PUBLISH too long to buffer is acknowledged");
}

static void regress_mqtt_puback_retry(void)
{
    REGRESS_ASSERT(go_online(), "session up");
    uint16_t last = fill_send_buffer();
    for (uint32_t i = 0U; i < 5U; i++)
    {
        bk_publish(++last, 1U, false);
    }
    mqtt_status_t st;
    mqtt_get_status(&st);
    REGRESS_ASSERT(st.tx_full > 0U && st.state == MQTT_ST_ONLINE, "send buffer full");
    drain();
    REGRESS_ASSERT(acked_in_order(0U, 1U, last), "every PUBACK goes out once there is room");
}

static void regress_mqtt_offline_or_will(void)
{
    REGRESS_ASSERT(go_online(), "session up");
    set_enabled(false);
    advance(1000U);
    drain();
    REGRESS_ASSERT(s_fin && !s_rst, "offline sent: DISCONNECT and FIN");

    REGRESS_ASSERT(go_online(), "session up again");
    (void)fill_send_buffer();
    set_enabled(false);
    advance(1000U);
    REGRESS_ASSERT(s_rst && !s_fin, "offline not sent: abort, so that the broker publishes the Will");
}

void regress_mqtt(void)
{
    printf("  [TEST] regressions: mqtt...\n");
    regress_mqtt_oversized();
    regress_mqtt_puback_retry();
    regress_mqtt_offline_or_will();

    set_enabled(false);
    advance(1000U);
    wifi_host_set_tx_hook(NULL);
    (void)tcp_init();
    nvs_mock_reset();
    mqtt_init();
}
