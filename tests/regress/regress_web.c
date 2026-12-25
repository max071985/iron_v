/* Regression tests: web */
#include "regress.h"
#include "http_server.h"
#include "provisioning.h"
#include "nvs.h"
#include "wifi.h"
#include "mqtt.h"
#include "string.h"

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
    REGRESS_ASSERT(rw_status("GET /api/wifi/scan?refresh=1 HTTP/1.1\r\nHost: 192.168.1.1\r\nOrigin: http://evil.example\r\n\r\n", "403"),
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

void regress_web(void)
{
    printf("  [TEST] regressions: web...\n");
    (void)http_server_init();
    (void)provisioning_init();
    regress_web_origin();
    regress_web_takeover();
    regress_web_mqtt();
}
