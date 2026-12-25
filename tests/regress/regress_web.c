/* Regression tests: web */
#include "regress.h"
#include "http_server.h"
#include "provisioning.h"
#include "nvs.h"
#include "wifi.h"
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

void regress_web(void)
{
    printf("  [TEST] regressions: web...\n");
    (void)http_server_init();
    (void)provisioning_init();
    regress_web_origin();
}
