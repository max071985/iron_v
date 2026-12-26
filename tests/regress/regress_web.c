/* Regression tests: web */
#include "regress.h"
#include "button.h"
#include "line_edit.h"
#include "shell.h"
#include "http_server.h"
#include "provisioning.h"
#include "nvs.h"
#include "wifi.h"
#include "mqtt.h"
#include "tcp.h"
#include "net.h"
#include "systimer.h"
#include "wpa2_client.h"
#include "wpa_driver.h"
#include "wpa_ie.h"
#include "string.h"
#include "dhcp.h"
#include "wifi_os_adapter.h"

static char s_resp[HTTP_RESPONSE_BUF_SIZE];

/* One request through the public entry point; the reply stays in s_resp */
static bool rw_status(const char *req, const char *status)
{
    size_t len = 0U;
    s_resp[0] = '\0';
    (void)http_process_request(req, strlen(req), s_resp, sizeof(s_resp), &len);
    return strncmp(s_resp, "HTTP/1.1 ", 9U) == 0 && strncmp(&s_resp[9], status, strlen(status)) == 0;
}

static void regress_web_origin(void)
{
    REGRESS_ASSERT(rw_status("GET /api/v1/device HTTP/1.1\r\nHost: 192.168.1.1\r\nOrigin: http://evil.example\r\n\r\n", "200") &&
                   strstr(s_resp, "Access-Control-") == NULL, "no CORS headers");
    REGRESS_ASSERT(!rw_status("OPTIONS /api/v1/light HTTP/1.1\r\nOrigin: http://evil.example\r\n\r\n", "204") &&
                   strstr(s_resp, "Access-Control-") == NULL, "no preflight permission");

    REGRESS_ASSERT(rw_status("POST /api/v1/light HTTP/1.1\r\nHost: 192.168.1.1\r\nOrigin: http://evil.example\r\n\r\n{\"state\":\"OFF\"}", "403") &&
                   strstr(s_resp, "forbidden_origin") != NULL, "cross-origin POST refused");
    REGRESS_ASSERT(rw_status("POST /api/v1/light HTTP/1.1\r\nhOsT: 192.168.1.1\r\nORIGIN: null\r\n\r\n{\"state\":\"OFF\"}", "403"),
                   "Origin null refused");
    REGRESS_ASSERT(rw_status("POST /api/v1/light HTTP/1.1\r\nOrigin: http://192.168.1.1\r\n\r\n{\"state\":\"OFF\"}", "403"),
                   "Origin without Host refused");
    REGRESS_ASSERT(rw_status("POST /api/wifi/scan HTTP/1.1\r\nHost: 192.168.1.1\r\nOrigin: http://evil.example\r\n\r\n", "403"),
                   "cross-origin rescan refused");

    REGRESS_ASSERT(rw_status("GET /api/v1/device HTTP/1.1\r\nHost: evil.example\r\n\r\n", "403") &&
                   strstr(s_resp, "forbidden_host") != NULL, "foreign Host (DNS rebinding) refused");
    REGRESS_ASSERT(rw_status("GET /api/v1/device HTTP/1.1\r\nHost: iron-v.local.evil.example\r\n\r\n", "403"),
                   "host name as a prefix refused");

    REGRESS_ASSERT(rw_status("GET /api/v1/device HTTP/1.1\r\n\r\n", "200"), "no Host: accepted");
    REGRESS_ASSERT(rw_status("GET /api/v1/device HTTP/1.1\r\nHost: IRON-V.LOCAL:80\r\n\r\n", "200") &&
                   rw_status("GET /api/v1/device HTTP/1.1\r\nhost:iron-v \r\n\r\n", "200"), "own host names accepted");
    REGRESS_ASSERT(rw_status("POST /api/v1/light HTTP/1.1\r\nHost: iron-v.local\r\nOrigin: http://Iron-V.local:80\r\n\r\n{\"state\":\"OFF\"}", "200"),
                   "same-origin POST accepted");
    REGRESS_ASSERT(rw_status("POST /api/speedtest HTTP/1.1\r\nHost: 192.168.1.1\r\n\r\nOrigin: null\r\n", "200"),
                   "header names in the body are not headers");

    /* Phones ask for any host name: probes and pages must not care */
    REGRESS_ASSERT(rw_status("GET /generate_204 HTTP/1.1\r\nHost: connectivitycheck.gstatic.com\r\n\r\n", "302"),
                   "captive probe with a foreign Host still redirected");
    REGRESS_ASSERT(rw_status("GET /setup HTTP/1.1\r\nHost: captive.apple.com\r\n\r\n", "200"),
                   "pages served for any Host");
}

#define RW_US_PER_S     1000000ULL
#define RW_CONFIGURE(body) "POST /api/wifi/configure HTTP/1.1\r\nHost: 192.168.1.1\r\n\r\n" body

static bool rw_saved(const char *ssid, const char *pass)
{
    wifi_credentials_t c;
    return provisioning_get_credentials(&c) == PROV_OK && strcmp(c.ssid, ssid) == 0 && strcmp(c.passphrase, pass) == 0;
}

/* Lets the queued portal join start and be refused by the network */
static void rw_join_refused(uint64_t t)
{
    provisioning_tick(t);
    provisioning_tick(t + 2U * RW_US_PER_S);
    wifi_host_post_sta_disconnect(WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT);
    provisioning_tick(t + 3U * RW_US_PER_S);
}

static void rw_fresh(void)
{
    (void)wifi_stop_ap();
    wifi_host_set_sta_connected(false);
    nvs_mock_reset();
    (void)nvs_init();
    provisioning_mock_reset();
    (void)provisioning_init();
}

static void regress_web_takeover(void)
{
    uint64_t t = 5000ULL * RW_US_PER_S;
    rw_fresh();
    (void)provisioning_set_credentials("homenet", "homepass1");

    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid\":\"evil\",\"password\":\"evilpass1\"}"), "403") &&
                   rw_saved("homenet", "homepass1"), "no SoftAP: configure refused");
    (void)wifi_start_ap("IronV-AP", NULL, 1U);
    wifi_host_set_sta_connected(true);
    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid\":\"evil\",\"password\":\"evilpass1\"}"), "403") &&
                   rw_saved("homenet", "homepass1"), "IP stack on the station: configure refused");
    wifi_host_set_sta_connected(false);

    /* A SoftAP opened from the shell (not setup mode) on a provisioned board; two saves, both fail */
    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid\":\"typo1\",\"password\":\"password1\"}"), "200"), "setup network: accepted");
    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid\":\"typo2\",\"password\":\"password2\"}"), "200"), "second save accepted");
    rw_join_refused(t);
    REGRESS_ASSERT(rw_saved("homenet", "homepass1"), "failed portal join restores the last working credentials");

    /* Setup mode closed while the join is still unproven */
    (void)wifi_stop_ap();
    provisioning_on_setup_button(t += 100U * RW_US_PER_S);
    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid\":\"typo3\",\"password\":\"password3\"}"), "200"), "setup mode: accepted");
    provisioning_on_setup_button(t + RW_US_PER_S);
    REGRESS_ASSERT(rw_saved("homenet", "homepass1"), "closing setup mode restores them too");

    /* A queued portal join that gets cancelled */
    (void)wifi_start_ap("IronV-AP", NULL, 1U);
    (void)rw_status(RW_CONFIGURE("{\"ssid\":\"typo4\",\"password\":\"password4\"}"), "200");
    provisioning_cancel_join();
    REGRESS_ASSERT(rw_saved("homenet", "homepass1"), "cancelled portal join restores them");

    /* The shell's join keeps the save unproven; its new credentials are never rolled back */
    (void)rw_status(RW_CONFIGURE("{\"ssid\":\"typo5\",\"password\":\"password5\"}"), "200");
    (void)provisioning_request_join(true);
    rw_join_refused(t += 100U * RW_US_PER_S);
    REGRESS_ASSERT(rw_saved("homenet", "homepass1"), "shell join of an unproven save still restores");
    (void)rw_status(RW_CONFIGURE("{\"ssid\":\"typo6\",\"password\":\"password6\"}"), "200");
    (void)provisioning_set_credentials("shellnet", "shellpass1");
    rw_join_refused(t += 100U * RW_US_PER_S);
    REGRESS_ASSERT(rw_saved("shellnet", "shellpass1"), "credentials set from the shell stay");

    /* First setup: nothing to go back to */
    rw_fresh();
    (void)wifi_start_ap("IronV-AP", NULL, 1U);
    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid\":\"first\",\"password\":\"firstpass1\"}"), "200"), "first setup");
    rw_join_refused(t += 100U * RW_US_PER_S);
    REGRESS_ASSERT(!provisioning_has_credentials(), "failed first setup stores nothing");

    rw_fresh();
}

/* A portal join that reaches the hand-over */
static void rw_join_accepted(uint64_t t)
{
    provisioning_tick(t);
    provisioning_tick(t + 2U * RW_US_PER_S);
    wifi_host_set_sta_connected(true);
    provisioning_tick(t + 3U * RW_US_PER_S);
}

static void rw_link_drop(uint64_t t)
{
    wifi_host_set_sta_connected(false);
    wifi_host_post_sta_disconnect(WIFI_REASON_BEACON_TIMEOUT);
    provisioning_tick(t);
}

static void rw_first_setup(uint64_t t)
{
    rw_fresh();
    (void)wifi_start_ap("IronV-AP", NULL, 1U);
    (void)rw_status(RW_CONFIGURE("{\"ssid\":\"home\",\"password\":\"password1\"}"), "200");
    rw_join_accepted(t);
}

/* Credentials that joined once are retried, whatever happens to the hand-over */
static void regress_web_handover(void)
{
    uint64_t t = 7000ULL * RW_US_PER_S;
    const uint64_t handover = 3U * RW_US_PER_S + PROV_HANDOVER_DELAY_US;
    prov_join_info_t j;
    prov_setup_info_t su;

    rw_first_setup(t);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_HANDOVER, "scenario reached: hand-over");
    rw_link_drop(t + 5U * RW_US_PER_S);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_HANDOVER && wifi_is_ap_active(), "the portal keeps its time");
    provisioning_tick(t + handover);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_RETRY_WAIT && !wifi_is_ap_active() && rw_saved("home", "password1"),
                   "link lost in the hand-over: SoftAP off, the saved network is retried");
    t = j.next_event_us;
    rw_join_accepted(t);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_ONLINE, "and joined");

    /* The take-over itself fails: the link went without an event */
    rw_first_setup(t += 100U * RW_US_PER_S);
    wifi_host_set_sta_connected(false);
    provisioning_tick(t + handover);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_RETRY_WAIT && !wifi_is_ap_active(), "failed take-over: retried, no SoftAP");

    /* In setup mode: it ends with the SoftAP */
    rw_fresh();
    (void)provisioning_set_credentials("homenet", "homepass1");
    provisioning_on_setup_button(t += 100U * RW_US_PER_S);
    (void)rw_status(RW_CONFIGURE("{\"ssid\":\"home\",\"password\":\"password1\"}"), "200");
    rw_join_accepted(t);
    rw_link_drop(t + 5U * RW_US_PER_S);
    provisioning_tick(t + handover);
    (void)provisioning_get_join(&j);
    (void)provisioning_get_setup(&su);
    REGRESS_ASSERT(j.state == PROV_JOIN_RETRY_WAIT && !su.active && !wifi_is_ap_active(), "setup mode ends");

    /* A second, wrong save during the hand-over of the first setup */
    rw_first_setup(t += 100U * RW_US_PER_S);
    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid\":\"typo\",\"password\":\"password2\"}"), "200"), "accepted");
    rw_join_refused(t += 5U * RW_US_PER_S);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_FAILED && wifi_is_ap_active() && rw_saved("home", "password1"),
                   "portal stays for a correction, the proven credentials are back");
    provisioning_tick(t + PROV_SETUP_MAX_US);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_PENDING && !wifi_is_ap_active(), "but not for ever");

    rw_fresh();
}

static uint32_t rw_scans(void)
{
    provisioning_telemetry_t tl;
    (void)provisioning_get_telemetry(&tl);
    return tl.scans_completed;
}

/* A GET (an <img> on any page) starts no scan, and POSTs cannot keep the loop scanning */
static void regress_web_rescan(void)
{
    const char get[] = "GET /api/wifi/scan?refresh=1 HTTP/1.1\r\nHost: iron-v.local\r\n\r\n";
    const char post[] = "POST /api/wifi/scan HTTP/1.1\r\nHost: 192.168.1.1\r\nOrigin: http://192.168.1.1\r\n\r\n";
    uint64_t t = 3000ULL * RW_US_PER_S;
    rw_fresh();
    uint32_t n = rw_scans();

    REGRESS_ASSERT(rw_status(get, "200") && strstr(s_resp, "\"scanning\":false") != NULL, "GET returns the cached list");
    provisioning_tick(t);
    REGRESS_ASSERT(rw_scans() == n, "and starts no scan");

    REGRESS_ASSERT(rw_status(post, "200") && strstr(s_resp, "\"scanning\":true") != NULL, "POST queues one");
    provisioning_tick(t);
    REGRESS_ASSERT(rw_scans() == n + 1U, "which the next tick runs");
    (void)rw_status(post, "200");
    provisioning_tick(t + PROV_SCAN_MIN_INTERVAL_US - 1U);
    REGRESS_ASSERT(rw_scans() == n + 1U, "none within the minimum interval");
    REGRESS_ASSERT(rw_status(get, "200") && strstr(s_resp, "\"scanning\":false") != NULL, "and the page is not left waiting");
    (void)rw_status(post, "200");
    provisioning_tick(t + PROV_SCAN_MIN_INTERVAL_US);
    REGRESS_ASSERT(rw_scans() == n + 2U, "again after it");
    rw_fresh();
}

/* IPv4 frames no longer overwrite ARP entries: a reconnect asks for the hop again */
static void regress_web_mqtt_rearp(void)
{
    const uint32_t broker = 0xC0A8010AU;
    mqtt_config_t saved;
    mqtt_status_t st;
    net_config_t net;
    uint8_t mac[ETH_ADDR_LEN];
    mqtt_get_config(&saved);
    (void)net_get_config(&net);
    (void)net_init();
    (void)net_set_ip(0xC0A80102U, 0xFFFFFF00U, 0xC0A80101U);
    mqtt_config_t c = {.enabled = true, .host = broker, .port = 1883U};
    (void)mqtt_set_config(&c, 0U);

    uint64_t t = 1000000ULL;
    mqtt_get_status(&st);
    uint32_t before = st.arp_requests;
    for (uint32_t i = 0U; i < 20U; i++)
    {
        mqtt_tick(t, true);
        t += MQTT_ARP_RETRY_US;
        mqtt_get_status(&st);
        if (st.state == MQTT_ST_BACKOFF) break;
    }
    REGRESS_ASSERT(st.state == MQTT_ST_BACKOFF && arp_lookup(broker, mac) != NET_OK, "first attempt: no answer");
    (void)arp_insert(broker, (const uint8_t *)"\x02\x00\x00\x00\x00\x01");
    before = st.arp_requests;
    mqtt_tick(st.next_retry_us, true);
    mqtt_get_status(&st);
    REGRESS_ASSERT(st.state == MQTT_ST_TCP && st.arp_requests == before + 1U,
                   "after a failure the known hop is asked for again");

    c.enabled = false;
    (void)mqtt_set_config(&c, 0U);
    mqtt_tick(st.next_retry_us + MQTT_ARP_RETRY_US, false);
    (void)mqtt_set_config(&saved, 0U);
    (void)net_init();
    (void)net_set_ip(net.ip, net.netmask, net.gateway);
    (void)tcp_init();
}

#define RW_MQTT(body) "POST /api/v1/mqtt HTTP/1.1\r\nHost: 192.168.1.1\r\n\r\n" body

static void regress_web_mqtt(void)
{
    mqtt_config_t saved;
    mqtt_get_config(&saved);
    mqtt_config_t c = {.enabled = false, .host = 0xC0A8010AU, .port = 1883U, .user = "ha", .pass = "secretpw"};
    (void)mqtt_set_config(&c, 0U);

    REGRESS_ASSERT(rw_status(RW_MQTT("{\"host\":\"192.168.1.66\"}"), "400") &&
                   strstr(s_resp, "password_required") != NULL, "new host without the password refused");
    REGRESS_ASSERT(rw_status(RW_MQTT("{\"port\":1884,\"user\":\"x\"}"), "400"), "new port without the password refused");
    mqtt_config_t now;
    mqtt_get_config(&now);
    REGRESS_ASSERT(now.host == c.host && now.port == c.port && strcmp(now.user, "ha") == 0, "nothing changed");
    REGRESS_ASSERT(rw_status(RW_MQTT("{\"host\":\"192.168.1.10\",\"port\":1883}"), "200"), "same broker: no password needed");
    REGRESS_ASSERT(rw_status(RW_MQTT("{\"host\":\"192.168.1.66\",\"password\":\"\"}"), "200"), "empty password accepted");
    mqtt_get_config(&now);
    REGRESS_ASSERT(now.host == 0xC0A80142U && now.pass[0] == '\0', "and clears the stored one");

    (void)mqtt_set_config(&saved, 0U);
}

/* ------------------------------------------------------------------------- */
/* A simulated client over the real stack: frames in through tcp_input()      */
/* ------------------------------------------------------------------------- */
#define RW_PEER_IP       0xC0A80164U   /* 192.168.1.100 */
#define RW_HTTP_PORT     80U

typedef struct {
    uint32_t ip;
    uint16_t port;
    uint32_t seq;
    uint32_t ack;       /* next byte expected from the board */
    uint32_t rx;        /* bytes received */
    bool     rst;
    char     data[256]; /* start of the reply */
} rw_peer_t;

static rw_peer_t *s_rw_peers[8];
static uint32_t s_rw_peer_count;

static uint32_t rw_get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void rw_put(uint8_t *p, uint32_t v, uint32_t bytes)
{
    for (uint32_t i = 0U; i < bytes; i++)
    {
        p[i] = (uint8_t)(v >> (8U * (bytes - 1U - i)));
    }
}

static bool rw_tx_hook(const uint8_t *frame, uint16_t len)
{
    const uint8_t *ip = frame + 14;
    const uint8_t *tcp = ip + 20;
    if (len < 54U || frame[12] != 0x08U || frame[13] != 0x00U || ip[9] != 6U)
    {
        return true;
    }
    for (uint32_t i = 0U; i < s_rw_peer_count; i++)
    {
        rw_peer_t *p = s_rw_peers[i];
        if (rw_get32(ip + 16) != p->ip || (((uint32_t)tcp[2] << 8) | tcp[3]) != p->port)
        {
            continue;
        }
        uint32_t hdr = (uint32_t)(tcp[12] >> 4) * 4U;
        uint32_t n = (((uint32_t)ip[2] << 8) | ip[3]) - 20U - hdr;
        uint32_t seq = rw_get32(tcp + 4);
        p->rst = p->rst || (tcp[13] & 0x04U) != 0U;
        if ((tcp[13] & 0x02U) != 0U)
        {
            p->ack = seq + 1U;
        }
        else if (n > 0U && seq == p->ack)
        {
            if (p->rx + n < sizeof(p->data))
            {
                memcpy(p->data + p->rx, tcp + hdr, n);
            }
            else if (p->rx == 0U)
            {
                memcpy(p->data, tcp + hdr, sizeof(p->data) - 1U);
            }
            p->rx += n;
            p->ack += n;
        }
    }
    return true;
}

static void rw_send(rw_peer_t *p, uint8_t flags, const char *data)
{
    static uint8_t f[600];
    net_config_t cfg;
    net_get_config(&cfg);
    size_t n = (data != NULL) ? strlen(data) : 0U;
    uint8_t *ip = f;
    uint8_t *tcp = f + 20;
    memset(f, 0, sizeof(f));
    ip[0] = 0x45U;
    rw_put(ip + 2, (uint32_t)(40U + n), 2U);
    ip[8] = 64U;
    ip[9] = 6U;
    rw_put(ip + 12, p->ip, 4U);
    rw_put(ip + 16, cfg.ip, 4U);
    rw_put(tcp, p->port, 2U);
    rw_put(tcp + 2, RW_HTTP_PORT, 2U);
    rw_put(tcp + 4, p->seq, 4U);
    rw_put(tcp + 8, p->ack, 4U);
    tcp[12] = 0x50U;
    tcp[13] = flags;
    rw_put(tcp + 14, 8000U, 2U);
    if (n > 0U)
    {
        memcpy(tcp + 20, data, n);
    }
    rw_put(tcp + 16, net_tcp_checksum(p->ip, cfg.ip, (const tcp_header_t *)tcp, 20U, tcp + 20, (uint16_t)n), 2U);
    (void)tcp_input(f, (uint16_t)(40U + n));
    p->seq += (uint32_t)n + (((flags & 0x03U) != 0U) ? 1U : 0U);
}

static void rw_connect(rw_peer_t *p, uint32_t ip, uint16_t port)
{
    static const uint8_t mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    memset(p, 0, sizeof(*p));
    p->ip = ip;
    p->port = port;
    p->seq = 1000U;
    arp_insert(ip, mac);
    s_rw_peers[s_rw_peer_count++] = p;
    rw_send(p, 0x02U, NULL);
    rw_send(p, 0x10U, NULL);
}

static net_config_t s_rw_net;

static void rw_net_up(void)
{
    (void)net_get_config(&s_rw_net);
    (void)net_set_ip(NET_IP4_ADDR(192, 168, 1, 1), 0xFFFFFF00U, NET_IP4_ADDR(192, 168, 1, 1));
    (void)tcp_init();
    (void)http_server_init();
    (void)provisioning_init();
    (void)http_server_start(RW_HTTP_PORT);
    wifi_host_set_tx_hook(rw_tx_hook);
    s_rw_peer_count = 0U;
}

static void rw_net_down(void)
{
    wifi_host_set_tx_hook(NULL);
    (void)http_server_stop();
    (void)tcp_init();
    (void)net_set_ip(s_rw_net.ip, s_rw_net.netmask, s_rw_net.gateway);
}

static void regress_web_stalled(void)
{
    static rw_peer_t a, b, c;
    rw_net_up();
    uint64_t t0 = systimer_get_us();

    rw_connect(&a, RW_PEER_IP, 42001U);
    rw_connect(&b, RW_PEER_IP, 42002U);
    rw_send(&a, 0x18U, "GET /api/v1/device HTTP/1.1\r\n");
    rw_send(&b, 0x18U, "G");
    rw_connect(&c, RW_PEER_IP, 42003U);
    rw_send(&c, 0x18U, "GET /api/v1/device HTTP/1.1\r\n\r\n");
    REGRESS_ASSERT(c.rx == 0U, "both request slots busy");

    /* A slow request that makes it within the deadline is served */
    http_server_tick(t0 + HTTP_REQUEST_DEADLINE_US - 1U);
    REGRESS_ASSERT(!a.rst && !b.rst, "no abort before the deadline");
    rw_send(&a, 0x18U, "\r\n");
    REGRESS_ASSERT(a.rx > 0U && strncmp(a.data, "HTTP/1.1 200", 12U) == 0, "slow but complete request served");

    rw_send(&b, 0x18U, "E");   /* still trickling: the deadline runs from the first byte */
    http_server_tick(t0 + HTTP_REQUEST_DEADLINE_US);
    REGRESS_ASSERT(b.rst, "stalled connection aborted at the deadline");

    static rw_peer_t d, e;
    rw_connect(&d, RW_PEER_IP, 42004U);
    rw_connect(&e, RW_PEER_IP, 42005U);
    rw_send(&d, 0x18U, "G");
    rw_send(&e, 0x18U, "GET /api/v1/device HTTP/1.1\r\n\r\n");
    REGRESS_ASSERT(e.rx > 0U, "the slot is free again");

    /* A reset frees the slot; the tick must not abort whoever reuses the PCB */
    rw_send(&d, 0x14U, NULL);
    static rw_peer_t g;
    rw_connect(&g, RW_PEER_IP, 42006U);
    http_server_tick(t0 + 10U * HTTP_REQUEST_DEADLINE_US);
    REGRESS_ASSERT(!g.rst, "a new connection is not mistaken for the lost one");

    rw_net_down();
}

#define RW_GET_DEVICE "GET /api/v1/device HTTP/1.1\r\n\r\n"

/* Stalled connections cannot hold both slots against a new client */
static void regress_web_evict(void)
{
    static rw_peer_t a, b, c, d, e;
    rw_net_up();

    /* The oldest of the same source goes first, although another is older */
    rw_connect(&a, RW_PEER_IP + 1U, 44001U);
    rw_send(&a, 0x18U, "G");
    host_clock_advance_us(1000U);
    rw_connect(&b, RW_PEER_IP, 44002U);
    rw_send(&b, 0x18U, "G");
    rw_connect(&c, RW_PEER_IP, 44003U);
    host_clock_advance_us(HTTP_REQUEST_EVICT_AGE_US - 1001U);
    rw_send(&c, 0x18U, RW_GET_DEVICE);
    REGRESS_ASSERT(c.rx == 0U && !a.rst && !b.rst, "fresh incomplete requests keep their slots");
    host_clock_advance_us(1001U);
    c.seq -= (uint32_t)strlen(RW_GET_DEVICE);   /* the client resends */
    rw_send(&c, 0x18U, RW_GET_DEVICE);
    REGRESS_ASSERT(b.rst && !a.rst && c.rx > 0U, "stalled request of the same source gives way");

    /* None of the same source: the oldest */
    rw_connect(&d, RW_PEER_IP, 44004U);
    rw_send(&d, 0x18U, "G");
    host_clock_advance_us(HTTP_REQUEST_EVICT_AGE_US);
    rw_connect(&e, RW_PEER_IP + 2U, 44005U);
    rw_send(&e, 0x18U, RW_GET_DEVICE);
    REGRESS_ASSERT(a.rst && !d.rst && e.rx > 0U, "else the oldest one");

    rw_net_down();
}

static void regress_web_body(void)
{
    static char body[HTTP_MAX_QUERY_LEN + 1U];
    static char req[HTTP_MAX_QUERY_LEN + 128U];
    static char out[HTTP_RESPONSE_BUF_SIZE];
    rw_fresh();
    (void)wifi_start_ap("IronV-AP", NULL, 1U);

    /* The buffer ends in a quoted key: the parser must stop at the NUL. What follows the NUL is what an
     * over-reading parser would find */
    memset(body, 'x', sizeof(body));
    memcpy(&body[0], "{\"a\":\"", 6U);
    memcpy(&body[20], "\"ssid\"", 7U);
    memcpy(&body[27], "\"ssid\":\"overread\"}", sizeof("\"ssid\":\"overread\"}"));
    provisioning_http_handler_configure(body, out, sizeof(out));
    REGRESS_ASSERT(!provisioning_has_credentials(), "parser stops at the end of the body");

    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid\":\"unterminated"), "400") && !provisioning_has_credentials(),
                   "unterminated string is an error");
    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid\":\"123456789012345678901234567890123\"}"), "400") &&
                   !provisioning_has_credentials(), "33 character SSID is refused, not cut");

    memset(req, 0, sizeof(req));
    strcpy(req, RW_CONFIGURE("{\"ssid\":\"big\",\"x\":\""));
    size_t n = strlen(req);
    memset(req + n, 'y', HTTP_MAX_QUERY_LEN);
    strcpy(req + n + HTTP_MAX_QUERY_LEN, "\"}");
    REGRESS_ASSERT(rw_status(req, "413") && !provisioning_has_credentials(), "long body: 413, nothing applied");

    rw_fresh();
}

#define RW_PASS63 "012345678901234567890123456789012345678901234567890123456789012"

static void regress_web_credentials(void)
{
    rw_fresh();
    (void)provisioning_set_credentials("homenet", "homepass1");
    (void)wifi_start_ap("IronV-AP", NULL, 1U);
    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid\":\"other\",\"password\":\"" RW_PASS63 "3\"}"), "200") &&
                   strstr(s_resp, "at most 63") != NULL, "64 characters refused with a reason");
    char ssid[PROVISIONING_MAX_SSID_LEN + 1U] = {0};
    (void)nvs_get_str(PROV_NVS_KEY_SSID, ssid, sizeof(ssid));
    REGRESS_ASSERT(rw_saved("homenet", "homepass1") && strcmp(ssid, "homenet") == 0, "nothing was written");
    REGRESS_ASSERT(provisioning_set_credentials("other", RW_PASS63) == PROV_OK, "63 characters stored");

    /* NVS full: the SSID can be rewritten, a new passphrase key cannot be added */
    rw_fresh();
    (void)provisioning_set_credentials("opennet", "");
    char key[4] = "k00";
    for (uint32_t i = 0U; i < NVS_MAX_ENTRIES; i++)
    {
        key[1] = (char)('0' + i / 10U);
        key[2] = (char)('0' + i % 10U);
        if (nvs_set_u32(key, i) != NVS_OK)
        {
            break;
        }
    }
    REGRESS_ASSERT(provisioning_set_credentials("newnet", "password1") == PROV_ERR_NVS_FAIL, "second write fails");
    memset(ssid, 0, sizeof(ssid));
    (void)nvs_get_str(PROV_NVS_KEY_SSID, ssid, sizeof(ssid));
    REGRESS_ASSERT(strcmp(ssid, "opennet") == 0, "no new SSID with an old passphrase: rolled back");

    rw_fresh();
}

/* Authenticator side of the handshake (tests/test_freestanding.c) */
uint16_t ap_key_frame(uint8_t *buf, uint16_t key_info, uint8_t replay, const uint8_t *nonce,
                      const uint8_t *key_data, uint16_t key_data_len, const uint8_t *kck);
uint16_t ap_key_data(uint8_t *out, const uint8_t *kek, const uint8_t *rsn_ie, size_t rsn_len,
                     const uint8_t *gtk, uint8_t keyidx);

/* The blob reports how the station's last EAPOL frame went */
static void rw_txdone(bool failed)
{
    static uint8_t m[256];
    uint16_t n = (uint16_t)(g_wpa_drv_host.last_tx_len - sizeof(eapol_eth_hdr_t));
    memcpy(m, g_wpa_drv_host.last_tx + sizeof(eapol_eth_hdr_t), n);
    wpa2_client_eapol_txdone(m, n, failed);
}

static void regress_web_m4(void)
{
    static const uint8_t ap[6] = {0x10, 2, 3, 4, 5, 6};
    static uint8_t anonce[32], snonce[32], pmk[32], ie[64], kd[128], f[256], gtk[16];
    wpa2_telemetry_t w;
    wpa2_ptk_t ptk;
    prov_join_info_t j;
    uint64_t t = 90000ULL * RW_US_PER_S;

    rw_fresh();
    wpa_drv_host_reset();
    g_wpa_drv_host.random_fill = 0x5AU;
    strcpy(g_wpa_drv_host.profile.ssid, "IEEE");
    (void)wpa2_client_init();
    (void)wifi_start_ap("IronV-AP", NULL, 1U);
    (void)rw_status(RW_CONFIGURE("{\"ssid\":\"IEEE\",\"password\":\"password\"}"), "200");
    provisioning_tick(t);
    provisioning_tick(t + 2U * RW_US_PER_S);

    memset(anonce, 0x33, sizeof(anonce));
    memset(snonce, 0x5A, sizeof(snonce));
    memset(gtk, 0x11, sizeof(gtk));
    (void)wpa2_crypto_pbkdf2_sha1("password", "IEEE", 4096U, pmk);
    (void)wpa2_client_get_telemetry(&w);
    (void)wpa2_crypto_prf512(pmk, ap, w.local_mac, anonce, snonce, &ptk);
    size_t il = wpa_ie_build_rsn(ie, sizeof(ie), WPA_CIPHER_CCMP, WPA_CIPHER_CCMP, WPA_KEY_MGMT_PSK, 0U);
    g_wpa_drv_host.ap_rsn_ie = ie;
    (void)wpa2_client_sta_connect(ap);
    uint16_t n = ap_key_frame(f, WPA2_MSG1_KEY_INFO_NOMINAL, 1U, anonce, NULL, 0U, NULL);
    (void)wpa2_client_rx_eapol(ap, f, n);
    uint16_t k = ap_key_data(kd, ptk.kek, ie, il, gtk, 1U);
    n = ap_key_frame(f, WPA2_MSG3_KEY_INFO_NOMINAL, 2U, anonce, kd, k, ptk.kck);
    (void)wpa2_client_rx_eapol(ap, f, n);

    rw_txdone(true);
    (void)wpa2_client_get_telemetry(&w);
    REGRESS_ASSERT(w.last_fail == WPA2_FAIL_M4_TX, "scenario reached: M4 not transmitted");
    provisioning_tick(t + 3U * RW_US_PER_S);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_JOINING && rw_saved("IEEE", "password"),
                   "one failed M4 neither fails the join nor erases the credentials");
    provisioning_tick(t + 2U * RW_US_PER_S + PROV_JOIN_TIMEOUT_US);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_FAILED, "the join timeout still ends it");

    wpa_drv_host_reset();
    (void)wpa2_client_init();
    rw_fresh();
}

/* The four messages of the queued join to "IEEE", M4 transmitted */
static void rw_handshake(void)
{
    static const uint8_t ap[6] = {0x10, 2, 3, 4, 5, 6};
    static uint8_t anonce[32], snonce[32], pmk[32], ie[64], kd[128], f[256], gtk[16];
    wpa2_telemetry_t w;
    wpa2_ptk_t ptk;
    memset(anonce, 0x33, sizeof(anonce));
    memset(snonce, 0x5A, sizeof(snonce));
    memset(gtk, 0x11, sizeof(gtk));
    (void)wpa2_crypto_pbkdf2_sha1("password", "IEEE", 4096U, pmk);
    (void)wpa2_client_get_telemetry(&w);
    (void)wpa2_crypto_prf512(pmk, ap, w.local_mac, anonce, snonce, &ptk);
    size_t il = wpa_ie_build_rsn(ie, sizeof(ie), WPA_CIPHER_CCMP, WPA_CIPHER_CCMP, WPA_KEY_MGMT_PSK, 0U);
    g_wpa_drv_host.ap_rsn_ie = ie;
    (void)wpa2_client_sta_connect(ap);
    uint16_t n = ap_key_frame(f, WPA2_MSG1_KEY_INFO_NOMINAL, 1U, anonce, NULL, 0U, NULL);
    (void)wpa2_client_rx_eapol(ap, f, n);
    uint16_t k = ap_key_data(kd, ptk.kek, ie, il, gtk, 1U);
    n = ap_key_frame(f, WPA2_MSG3_KEY_INFO_NOMINAL, 2U, anonce, kd, k, ptk.kck);
    (void)wpa2_client_rx_eapol(ap, f, n);
    rw_txdone(false);
}

static void rw_driver_fresh(void)
{
    wpa_drv_host_reset();
    g_wpa_drv_host.random_fill = 0x5AU;
    strcpy(g_wpa_drv_host.profile.ssid, "IEEE");
    (void)wpa2_client_init();
}

/* A refused key ends the join attempt at once: retried for saved credentials, reported on the portal */
static void regress_web_key_install(void)
{
    prov_join_info_t j;
    uint64_t t = 95000ULL * RW_US_PER_S;

    rw_fresh();
    rw_driver_fresh();
    (void)provisioning_set_credentials("IEEE", "password");
    (void)provisioning_request_join(false);
    provisioning_tick(t);
    g_wpa_drv_host.fail_set_key_call = 1U;
    rw_handshake();
    wpa2_client_tick();
    provisioning_tick(t + RW_US_PER_S);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_RETRY_WAIT && rw_saved("IEEE", "password"),
                   "saved network: refused key is retried, credentials kept");
    REGRESS_ASSERT(j.wpa2_fail == WPA2_FAIL_KEY_INSTALL, "with the reason");
    g_wpa_drv_host.fail_set_key_call = 0U;
    t = j.next_event_us;
    provisioning_tick(t);
    provisioning_tick(t + 1U);
    rw_handshake();
    wifi_host_set_sta_connected(true);
    provisioning_tick(t + RW_US_PER_S);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_ONLINE && wpa2_client_is_authenticated(), "the retry joins");

    t += 100ULL * RW_US_PER_S;
    rw_fresh();
    rw_driver_fresh();
    (void)provisioning_set_credentials("homenet", "homepass1");
    (void)wifi_start_ap("IronV-AP", NULL, 1U);
    (void)rw_status(RW_CONFIGURE("{\"ssid\":\"IEEE\",\"password\":\"password\"}"), "200");
    provisioning_tick(t);
    provisioning_tick(t + 2U * RW_US_PER_S);
    g_wpa_drv_host.fail_set_key_call = 2U;
    rw_handshake();
    provisioning_tick(t + 3U * RW_US_PER_S);
    (void)provisioning_get_join(&j);
    REGRESS_ASSERT(j.state == PROV_JOIN_FAILED && j.wpa2_fail == WPA2_FAIL_KEY_INSTALL,
                   "portal join: failure reported");
    REGRESS_ASSERT(rw_saved("homenet", "homepass1"), "the proven credentials come back");

    wpa_drv_host_reset();
    (void)wpa2_client_init();
    rw_fresh();
}

/* ------------------------------------------------- associated but dead ---- */
#define LD_IP        NET_IP4_ADDR(10, 0, 0, 41)
#define LD_GATEWAY   NET_IP4_ADDR(10, 0, 0, 1)
#define LD_HOST      NET_IP4_ADDR(10, 0, 0, 50)
#define LD_MINUTE    60U
#define LD_HOUR      3600U
#define LD_DAY       86400U

/* The network behind the AP. The AP itself always accepts the station */
static struct {
    bool     gateway_arp;     /* the gateway answers ARP */
    bool     dhcp;
    bool     host_arp;        /* another host answers ARP */
    bool     host_talks;      /* and sends a broadcast every 20 s */
    uint32_t lease_s;
    uint32_t asked_ip[4];     /* questions waiting for their answer */
    uint32_t asked;
    uint8_t  dhcp_type;
    uint32_t questions;       /* who-has sent since the start */
    uint32_t restarts;
    uint32_t rejoins;
    uint32_t longest_gap_s;   /* longest time without an address since the first one */
    uint32_t left;            /* disconnect calls seen */
} s_ld;

static bool ld_tx_hook(const uint8_t *frame, uint16_t len)
{
    const arp_frame_t *a = (const arp_frame_t *)frame;
    const ipv4_header_t *ip = (const ipv4_header_t *)(frame + ETH_HDR_LEN);
    if (a->eth.ethertype == NET_HTONS(ETHERTYPE_ARP))
    {
        s_ld.questions++;
        if (s_ld.asked < 4U)
        {
            s_ld.asked_ip[s_ld.asked++] = NET_NTOHL(a->arp.target_ip);
        }
    }
    else if (ip->protocol == IPV4_PROTO_UDP && len > 280U)
    {
        const dhcp_packet_t *p = (const dhcp_packet_t *)(frame + ETH_HDR_LEN + IPV4_MIN_HDR_LEN + UDP_HDR_LEN);
        s_ld.dhcp_type = p->options[2];
    }
    return true;
}

static void ld_arp(uint32_t from, uint32_t to, uint16_t opcode)
{
    net_config_t cfg;
    arp_frame_t a;
    (void)net_get_config(&cfg);
    memset(&a, 0, sizeof(a));
    memset(a.eth.dest_mac, 0xFF, ETH_ADDR_LEN);
    if (opcode == ARP_OPCODE_REPLY)
    {
        memcpy(a.eth.dest_mac, cfg.mac, ETH_ADDR_LEN);
    }
    a.eth.src_mac[0] = 0x02U;
    a.eth.src_mac[5] = (uint8_t)from;
    memcpy(a.arp.sender_mac, a.eth.src_mac, ETH_ADDR_LEN);
    a.eth.ethertype = NET_HTONS(ETHERTYPE_ARP);
    a.arp.hw_type = NET_HTONS(ARP_HW_TYPE_ETHERNET);
    a.arp.proto_type = NET_HTONS(ARP_PROTO_IPV4);
    a.arp.opcode = NET_HTONS(opcode);
    a.arp.sender_ip = NET_HTONL(from);
    a.arp.target_ip = NET_HTONL(to);
    (void)net_input((const uint8_t *)&a, (uint16_t)sizeof(a), NET_IF_STA);
}

static void ld_dhcp_answer(uint8_t type)
{
    static uint8_t f[ETH_HDR_LEN + IPV4_MIN_HDR_LEN + UDP_HDR_LEN + sizeof(dhcp_packet_t)];
    dhcp_client_telemetry_t t;
    (void)dhcp_client_get_telemetry(&t);
    memset(f, 0, sizeof(f));
    ethernet_header_t *eth = (ethernet_header_t *)f;
    ipv4_header_t *ip = (ipv4_header_t *)(f + ETH_HDR_LEN);
    udp_header_t *udp = (udp_header_t *)(f + ETH_HDR_LEN + IPV4_MIN_HDR_LEN);
    dhcp_packet_t *p = (dhcp_packet_t *)(f + ETH_HDR_LEN + IPV4_MIN_HDR_LEN + UDP_HDR_LEN);
    memset(eth->dest_mac, 0xFF, ETH_ADDR_LEN);
    eth->src_mac[0] = 0x02U;
    eth->src_mac[5] = 1U;
    eth->ethertype = NET_HTONS(ETHERTYPE_IPV4);
    ip->ver_ihl = IPV4_VER_IHL_DEFAULT;
    ip->total_len = NET_HTONS((uint16_t)(sizeof(f) - ETH_HDR_LEN));
    ip->protocol = IPV4_PROTO_UDP;
    ip->src_ip = NET_HTONL(LD_GATEWAY);
    ip->dest_ip = NET_HTONL(IPV4_BROADCAST_ADDR);
    ip->checksum = NET_HTONS(net_ipv4_checksum(ip));
    udp->src_port = NET_HTONS(DHCP_SERVER_PORT);
    udp->dest_port = NET_HTONS(DHCP_CLIENT_PORT);
    udp->length = NET_HTONS((uint16_t)(UDP_HDR_LEN + sizeof(dhcp_packet_t)));
    p->op = DHCP_OP_BOOTREPLY;
    p->xid = NET_HTONL(t.xid);
    p->yiaddr = NET_HTONL(LD_IP);
    p->magic_cookie = NET_HTONL(DHCP_MAGIC_COOKIE);
    const uint32_t opt[4][2] = {{DHCP_OPT_SUBNET_MASK, NET_HTONL(0xFFFFFF00U)}, {DHCP_OPT_ROUTER, NET_HTONL(LD_GATEWAY)},
                                {DHCP_OPT_SERVER_ID, NET_HTONL(LD_GATEWAY)}, {DHCP_OPT_LEASE_TIME, NET_HTONL(s_ld.lease_s)}};
    uint8_t *o = p->options;
    *o++ = DHCP_OPT_MSG_TYPE; *o++ = 1U; *o++ = type;
    for (uint32_t i = 0U; i < 4U; i++)
    {
        *o++ = (uint8_t)opt[i][0]; *o++ = 4U;
        memcpy(o, &opt[i][1], 4U);
        o += 4;
    }
    *o = DHCP_OPT_END;
    (void)net_input(f, (uint16_t)sizeof(f), NET_IF_STA);
}

/* The main loop, once a second: driver events, answers of the network, DHCP client and join */
static void ld_run(uint32_t secs)
{
    prov_join_info_t j;
    net_config_t cfg;
    uint32_t gap = 0U;
    uint32_t restarts = wifi_os_adapter_host_restarts();
    (void)provisioning_get_join(&j);
    uint32_t rejoins = j.dead_rejoins;
    for (uint32_t s = 0U; s < secs; s++)
    {
        host_clock_advance_us(RW_US_PER_S);
        if (wifi_host_sta_disconnect_calls() != s_ld.left)
        {
            s_ld.left = wifi_host_sta_disconnect_calls();
            wifi_host_post_sta_disconnect(WIFI_REASON_ASSOC_LEAVE);
            (void)dhcp_client_stop();
        }
        (void)provisioning_get_join(&j);
        if (j.state == PROV_JOIN_JOINING && !wifi_is_sta_connected())
        {
            wifi_host_set_sta_connected(true);
            (void)dhcp_client_start();
        }
        uint32_t asked = s_ld.asked;
        s_ld.asked = 0U;
        for (uint32_t i = 0U; i < asked; i++)
        {
            if ((s_ld.asked_ip[i] == LD_GATEWAY && s_ld.gateway_arp) || (s_ld.asked_ip[i] == LD_HOST && s_ld.host_arp))
            {
                ld_arp(s_ld.asked_ip[i], LD_IP, ARP_OPCODE_REPLY);
            }
        }
        uint8_t type = s_ld.dhcp_type;
        s_ld.dhcp_type = 0U;
        if (type != 0U && s_ld.dhcp)
        {
            ld_dhcp_answer((type == DHCP_MSG_DISCOVER) ? DHCP_MSG_OFFER : DHCP_MSG_ACK);
        }
        if (s_ld.host_talks && s % 20U == 0U)
        {
            ld_arp(LD_HOST, NET_IP4_ADDR(10, 0, 0, 99), ARP_OPCODE_REQUEST);
        }
        dhcp_client_tick();
        provisioning_tick(systimer_get_us());
        (void)net_get_config(&cfg);
        gap = (cfg.ip == 0U) ? (gap + 1U) : 0U;
        s_ld.longest_gap_s = (gap > s_ld.longest_gap_s) ? gap : s_ld.longest_gap_s;
    }
    (void)provisioning_get_join(&j);
    s_ld.rejoins = j.dead_rejoins - rejoins;
    s_ld.restarts = wifi_os_adapter_host_restarts() - restarts;
}

/* The board (re)starts and joins; RAM state is new, the credentials are saved */
static void ld_boot(void)
{
    rw_fresh();
    (void)wifi_init();
    (void)dhcp_client_init();
    (void)net_init();
    (void)net_set_ip(0U, 0U, 0U);
    (void)provisioning_set_credentials("homenet", "homepass1");
    s_ld.left = wifi_host_sta_disconnect_calls();
    s_ld.asked = 0U;
    s_ld.dhcp_type = 0U;
    (void)provisioning_request_join(false);
    ld_run(LD_MINUTE);
    s_ld.longest_gap_s = 0U;
    s_ld.questions = 0U;
}

static void ld_network(bool gateway_arp, bool dhcp, bool host_arp, bool host_talks)
{
    s_ld.gateway_arp = gateway_arp;
    s_ld.dhcp = dhcp;
    s_ld.host_arp = host_arp;
    s_ld.host_talks = host_talks;
}

static bool ld_online(uint32_t ip)
{
    prov_join_info_t j;
    net_config_t cfg;
    (void)provisioning_get_join(&j);
    (void)net_get_config(&cfg);
    return j.state == PROV_JOIN_ONLINE && cfg.ip == ip;
}

static void regress_web_dead_link(void)
{
    net_config_t saved;
    (void)net_get_config(&saved);
    memset(&s_ld, 0, sizeof(s_ld));
    s_ld.lease_s = 7U * LD_DAY;
    wifi_host_set_tx_hook(ld_tx_hook);

    /* A quiet network, also one without internet: the gateway answers */
    ld_network(true, true, false, false);
    ld_boot();
    REGRESS_ASSERT(ld_online(LD_IP), "joined");
    ld_run(LD_DAY);
    REGRESS_ASSERT(s_ld.rejoins == 0U && s_ld.restarts == 0U && s_ld.questions <= LD_DAY / (5U * LD_MINUTE) + 2U,
                   "quiet: left alone, few questions");

    /* The router reboots, at any time since the last question */
    for (uint32_t i = 0U; i < 12U; i++)
    {
        ld_network(false, false, false, false);
        ld_run(9U * LD_MINUTE + 30U);
        REGRESS_ASSERT(s_ld.rejoins == 0U, "router away: left alone");
        ld_network(true, true, false, false);
        ld_run(LD_HOUR + 27U * i);
        REGRESS_ASSERT(s_ld.rejoins == 0U && s_ld.restarts == 0U && s_ld.longest_gap_s == 0U, "and back");
    }

    /* The AP passes nothing any more until the station joins again */
    ld_network(false, false, false, false);
    ld_run(9U * LD_MINUTE);
    REGRESS_ASSERT(s_ld.rejoins == 0U, "not at once");
    ld_run(7U * LD_MINUTE);
    REGRESS_ASSERT(s_ld.rejoins == 1U && s_ld.restarts == 0U, "dead link: joined again");
    ld_network(true, true, false, false);
    ld_run(LD_DAY);
    REGRESS_ASSERT(ld_online(LD_IP) && s_ld.rejoins <= 1U && s_ld.restarts == 0U && s_ld.longest_gap_s < 10U,
                   "then it works, with the same address");

    /* Nothing helps: a few rejoins, one restart after an hour, and none after that */
    ld_network(false, false, false, false);
    ld_run(LD_HOUR);
    REGRESS_ASSERT(s_ld.restarts == 0U && s_ld.rejoins >= 2U, "no restart in the first hour");
    ld_run(LD_HOUR);
    REGRESS_ASSERT(s_ld.restarts == 1U, "then one");
    ld_boot();
    ld_run(3U * LD_DAY);
    REGRESS_ASSERT(s_ld.restarts == 0U && s_ld.rejoins >= 5U && s_ld.rejoins <= 24U,
                   "a network still dead after the restart: rejoins only, ever less often");
    ld_network(true, true, false, false);
    ld_run(5U * LD_MINUTE);
    REGRESS_ASSERT(ld_online(LD_IP), "it comes back by itself");

    /* The driver reports losses meanwhile, as when the router is off: no restart */
    ld_network(false, false, false, false);
    ld_run(LD_HOUR);
    wifi_host_post_sta_disconnect(WIFI_REASON_BEACON_TIMEOUT);
    ld_run(LD_DAY);
    REGRESS_ASSERT(s_ld.restarts == 0U, "an AP that goes away is no stuck driver");

    /* A gateway that never answers ARP */
    ld_network(false, true, false, false);
    ld_boot();
    ld_run(3U * LD_DAY);
    REGRESS_ASSERT(ld_online(LD_IP) && s_ld.rejoins == 0U && s_ld.restarts == 0U, "silent gateway: left alone");

    /* No DHCP server, with and without an address set by hand */
    ld_network(false, false, false, true);
    ld_boot();
    ld_run(3U * LD_DAY);
    REGRESS_ASSERT(s_ld.restarts == 0U && s_ld.rejoins <= 24U, "no DHCP server: rejoins only");
    ld_boot();
    (void)net_set_ip(LD_IP, 0xFFFFFF00U, LD_GATEWAY);
    ld_run(3U * LD_DAY);
    REGRESS_ASSERT(ld_online(LD_IP) && s_ld.rejoins == 0U && s_ld.restarts == 0U, "address set by hand: left alone");

    /* The router is switched off for good, the AP and another host stay */
    ld_network(true, true, true, true);
    ld_boot();
    ld_run(LD_HOUR);
    ld_network(false, false, true, true);
    ld_run(3U * LD_DAY);
    REGRESS_ASSERT(ld_online(LD_IP) && s_ld.rejoins == 0U && s_ld.restarts == 0U, "the LAN still answers: left alone");

    /* The same, but the host cannot be asked: rejoins, never a restart, the address stays in use */
    ld_network(true, true, false, true);
    ld_boot();
    ld_network(false, false, false, true);
    ld_run(3U * LD_DAY);
    REGRESS_ASSERT(ld_online(LD_IP) && s_ld.rejoins >= 3U && s_ld.rejoins <= 24U && s_ld.restarts == 0U &&
                   s_ld.longest_gap_s < 10U, "broadcasts still arrive: no restart, address kept");

    /* DHCP dies: the lease ends, and the station looks for a server that answers */
    s_ld.lease_s = LD_HOUR;
    ld_network(true, true, false, true);
    ld_boot();
    ld_network(true, false, false, true);
    ld_run(LD_HOUR - 2U * LD_MINUTE);
    REGRESS_ASSERT(s_ld.rejoins == 0U, "no rejoin while the lease lasts");
    ld_run(18U * LD_MINUTE);
    REGRESS_ASSERT(ld_online(0U) && s_ld.rejoins == 1U && s_ld.restarts == 0U, "no address: joined again");

    wifi_host_set_tx_hook(NULL);
    rw_fresh();
    (void)dhcp_client_init();
    (void)net_init();
    (void)net_set_ip(saved.ip, saved.netmask, saved.gateway);
}

static http_status_t s_rw_nested_direct;
static uint32_t s_rw_nested_rx;
static rw_peer_t s_rw_outer, s_rw_inner;

/* A handler that waits long enough for more HTTP traffic to arrive */
static void rw_reentering_handler(const char *query, char *body, size_t max_len)
{
    (void)query;
    (void)max_len;
    static char out[HTTP_RESPONSE_BUF_SIZE];
    size_t len = 0U;
    strcpy(body, "outer-body");
    const char req[] = "GET /api/v1/device HTTP/1.1\r\n\r\n";
    s_rw_nested_direct = http_process_request(req, strlen(req), out, sizeof(out), &len);
    rw_send(&s_rw_inner, 0x18U, req);
    s_rw_nested_rx = s_rw_inner.rx;
}

static void regress_web_reentry(void)
{
    rw_net_up();
    (void)http_route_register("/api/rw-wait", HTTP_METHOD_GET, rw_reentering_handler);
    rw_connect(&s_rw_outer, RW_PEER_IP, 43001U);
    rw_connect(&s_rw_inner, RW_PEER_IP, 43002U);
    rw_send(&s_rw_outer, 0x18U, "GET /api/rw-wait HTTP/1.1\r\n\r\n");
    REGRESS_ASSERT(s_rw_nested_direct == HTTP_ERR_BUSY && s_rw_nested_rx == 0U, "nested request is deferred");
    REGRESS_ASSERT(strstr(s_rw_outer.data, "outer-body") != NULL, "outer response body intact");
    s_rw_inner.seq -= (uint32_t)strlen("GET /api/v1/device HTTP/1.1\r\n\r\n");
    rw_send(&s_rw_inner, 0x18U, "GET /api/v1/device HTTP/1.1\r\n\r\n");
    REGRESS_ASSERT(s_rw_inner.rx > 0U, "the client's resend is served");
    rw_net_down();
    (void)http_server_init();
}

static uint32_t s_rw_handled;

static void rw_counting_handler(const char *query, char *body, size_t max_len)
{
    (void)query;
    (void)max_len;
    s_rw_handled++;
    strcpy(body, "{}");
}

/* The server closes after its first answer: a second request on the connection is not carried out */
static void regress_web_pipelined(void)
{
    static rw_peer_t c, next;
    const char req[] = "POST /api/rw-count HTTP/1.1\r\nContent-Length: 0\r\n\r\n";
    rw_net_up();
    (void)http_route_register("/api/rw-count", HTTP_METHOD_POST, rw_counting_handler);
    rw_connect(&c, RW_PEER_IP, 43101U);
    s_rw_handled = 0U;
    rw_send(&c, 0x18U, req);
    REGRESS_ASSERT(s_rw_handled == 1U && c.rx > 0U, "first request answered");
    uint32_t rx = c.rx;
    rw_send(&c, 0x18U, req);                 /* our FIN not acknowledged yet */
    c.ack++;
    rw_send(&c, 0x18U, req);                 /* and after it was */
    REGRESS_ASSERT(s_rw_handled == 1U && c.rx == rx && !c.rst, "later requests neither carried out nor answered");
    rw_send(&c, 0x11U, NULL);

    rw_connect(&next, RW_PEER_IP, 43102U);
    rw_send(&next, 0x18U, req);
    REGRESS_ASSERT(s_rw_handled == 2U && next.rx > 0U, "a new connection is served");
    rw_net_down();
    (void)http_server_init();
}

/* A main loop blocked for seconds (a scan) must not turn a tap into a long press */
static void regress_web_button(void)
{
    button_t b;
    button_reset(&b);
    uint64_t t = RW_US_PER_S;
    (void)button_update(&b, true, t);
    (void)button_update(&b, true, t + BUTTON_DEBOUNCE_US);
    t += BUTTON_LONG_PRESS_US + RW_US_PER_S;   /* released while the loop was blocked */
    REGRESS_ASSERT(button_update(&b, false, t) == BUTTON_EVENT_NONE &&
                   button_update(&b, false, t + 1000U) == BUTTON_EVENT_NONE &&
                   button_update(&b, false, t + BUTTON_DEBOUNCE_US) == BUTTON_EVENT_NONE && b.long_presses == 0U,
                   "tap with a blocked loop is no long press");

    button_reset(&b);
    t = RW_US_PER_S;
    (void)button_update(&b, true, t);
    (void)button_update(&b, true, t + BUTTON_DEBOUNCE_US);
    REGRESS_ASSERT(button_update(&b, true, t + BUTTON_LONG_PRESS_US + RW_US_PER_S) == BUTTON_EVENT_LONG_PRESS,
                   "held through a blocked loop: long press");
}

static bool rw_shell(const char *line, const char *ssid, const char *pass)
{
    char buf[LINE_EDIT_MAX_LEN];
    strcpy(buf, line);
    (void)provisioning_set_credentials("homenet", "homepass1");
    shell_execute(buf);
    return rw_saved(ssid, pass);
}

/* Values are taken whole or not at all */
static void regress_web_shell(void)
{
    rw_fresh();
    REGRESS_ASSERT(rw_shell("prov set Home Assistant1 password1", "homenet", "homepass1"),
                   "a name with a space, unquoted: refused");
    REGRESS_ASSERT(rw_shell("prov set \"Home Assistant1\" \"pass word 1\"", "Home Assistant1", "pass word 1"), "quoted");
    REGRESS_ASSERT(rw_shell("prov set \"Bob\"s net\" password1  ", "Bob\"s net", "password1"), "a quote inside a word");
    REGRESS_ASSERT(rw_shell("prov set open", "open", ""), "no passphrase");
    REGRESS_ASSERT(rw_shell("prov set \"Home password1", "homenet", "homepass1"), "unfinished quote");
    REGRESS_ASSERT(rw_shell("prov set 123456789012345678901234567890123 password1", "homenet", "homepass1"),
                   "33 character SSID");
    REGRESS_ASSERT(rw_shell("prov set other " RW_PASS63 "3", "homenet", "homepass1"), "64 character passphrase");
    REGRESS_ASSERT(rw_shell("prov set other " RW_PASS63, "other", RW_PASS63), "63 characters");

    char line[64];
    (void)wifi_stop_ap();
    strcpy(line, "wifi ap start \"My AP\" 6");
    shell_execute(line);
    REGRESS_ASSERT(wifi_is_ap_active() && strcmp(wifi_get_ap_ssid(), "My AP") == 0, "quoted SoftAP name");
    (void)wifi_stop_ap();
    strcpy(line, "wifi ap start My AP");
    shell_execute(line);
    REGRESS_ASSERT(!wifi_is_ap_active(), "extra word: no SoftAP");

    line_edit_t ed;
    char out[LINE_EDIT_MAX_LEN];
    memset(&ed, 0, sizeof(ed));
    line_edit_event_t ev = LINE_EDIT_IGNORED;
    for (const char *p = "prov set caf\xc3\xa9 password1\n"; *p != '\0'; p++)
    {
        ev = line_edit_feed(&ed, *p, out, sizeof(out));
    }
    REGRESS_ASSERT(ev == LINE_EDIT_NOT_ASCII && out[0] == '\0', "non-ASCII: the line is not handed over");
    (void)line_edit_feed(&ed, 'x', out, sizeof(out));
    REGRESS_ASSERT(line_edit_feed(&ed, '\n', out, sizeof(out)) == LINE_EDIT_DONE && strcmp(out, "x") == 0,
                   "the next line runs");
    rw_fresh();
}

/* A network name that is not UTF-8 can still be chosen: listed with its bytes, taken back as them */
static void regress_web_ssid_hex(void)
{
    static wifi_ap_record_t recs[2];
    static const uint8_t latin1[] = "Caf\xe9 net";
    memset(recs, 0, sizeof(recs));
    memcpy(recs[0].ssid, latin1, sizeof(latin1));
    memcpy(recs[1].ssid, "Caf\xc3\xa9", sizeof("Caf\xc3\xa9"));
    recs[0].rssi = -40;
    recs[1].rssi = -50;
    rw_fresh();
    wifi_host_set_scan_records(recs, 2U);
    (void)provisioning_start_scan();
    (void)wifi_start_ap("IronV-AP", NULL, 1U);

    REGRESS_ASSERT(rw_status("GET /api/wifi/scan HTTP/1.1\r\n\r\n", "200") &&
                   strstr(s_resp, "\"hex\":\"436166e9206e6574\",\"rssi\":-40") != NULL, "bytes listed");
    REGRESS_ASSERT(strstr(s_resp, "\"Caf\xc3\xa9\",\"rssi\":-50") != NULL, "not for a UTF-8 name");
    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid_hex\":\"436166e9206e6574\",\"password\":\"password1\"}"), "200") &&
                   rw_saved("Caf\xe9 net", "password1"), "saved as those bytes");
    REGRESS_ASSERT(rw_status(RW_CONFIGURE("{\"ssid_hex\":\"4100\"}"), "400") &&
                   rw_status(RW_CONFIGURE("{\"ssid_hex\":\"414\"}"), "400") &&
                   rw_saved("Caf\xe9 net", "password1"), "bad hex refused");

    wifi_host_set_scan_records(recs, 0U);
    (void)provisioning_start_scan();
    rw_fresh();
}

/* On the setup network a page asked for under another name moves to the board's address */
static void regress_web_portal_host(void)
{
    net_config_t saved;
    net_get_config(&saved);
    rw_fresh();
    (void)wifi_start_ap("IronV-AP", NULL, 1U);
    (void)net_set_ip(NET_DEFAULT_IP, NET_DEFAULT_NETMASK, NET_DEFAULT_GATEWAY);

    REGRESS_ASSERT(rw_status("GET /setup HTTP/1.1\r\nHost: example.com\r\n\r\n", "302") &&
                   strstr(s_resp, "Location: http://192.168.1.1/setup\r\n") != NULL, "foreign Host: redirected");
    REGRESS_ASSERT(rw_status("GET / HTTP/1.1\r\nHost: example.com\r\n\r\n", "302") &&
                   strstr(s_resp, "Content-Encoding") == NULL, "the page at / too");
    REGRESS_ASSERT(rw_status("GET /setup HTTP/1.1\r\nHost: 192.168.1.1\r\n\r\n", "200") &&
                   rw_status("GET /setup HTTP/1.1\r\nHost: iron-v.local\r\n\r\n", "200") &&
                   rw_status("GET /setup HTTP/1.1\r\n\r\n", "200"), "own address, own name, no Host: served");
    REGRESS_ASSERT(rw_status("GET /api/v1/device HTTP/1.1\r\nHost: example.com\r\n\r\n", "403"),
                   "the API still refuses the name");
    REGRESS_ASSERT(rw_status("GET /hotspot-detect.html HTTP/1.1\r\nHost: captive.apple.com\r\n\r\n", "302"),
                   "probes as before");
    (void)wifi_stop_ap();
    REGRESS_ASSERT(rw_status("GET /setup HTTP/1.1\r\nHost: iron-v.lan\r\n\r\n", "200"),
                   "no setup network: a router's name for the board still gets the page");
    (void)net_set_ip(saved.ip, saved.netmask, saved.gateway);
}

void regress_web(void)
{
    printf("  [TEST] regressions: web...\n");
    (void)http_server_init();
    (void)provisioning_init();
    regress_web_origin();
    regress_web_takeover();
    regress_web_rescan();
    regress_web_handover();
    regress_web_mqtt();
    regress_web_mqtt_rearp();
    regress_web_stalled();
    regress_web_evict();
    regress_web_body();
    regress_web_credentials();
    regress_web_m4();
    regress_web_key_install();
    regress_web_dead_link();
    regress_web_reentry();
    regress_web_pipelined();
    regress_web_button();
    regress_web_shell();
    regress_web_ssid_hex();
    regress_web_portal_host();
}
