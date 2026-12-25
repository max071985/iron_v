/*
 * src/http_server.c
 *
 * Zero-Allocation Local REST/HTTP Engine & Embedded Web Server
 * RFC 2616 (HTTP/1.1) & RFC 7230 / RFC 7231 (HTTP Semantics)
 *
 * Implements deterministic static route tables, zero-copy HTTP/1.1 request
 * parser, JSON REST endpoints, and static HTML asset delivery over bare-metal TCP.
 */

#include "http_server.h"
#include "section.h"
#include "config.h"
#include "arena.h"
#include "string.h"
#include "api_v1.h"
#include "module.h"
#include "mdns.h"
#include "provisioning.h"
#include "systimer.h"

#if defined(__riscv)
#include "console.h"
#include "utils.h"
#endif

/* ========================================================================= */
/* Static Storage & Server State (Zero Dynamic Heap Allocation)              */
/* ========================================================================= */
static http_route_t s_http_routes[HTTP_MAX_ROUTES];
static uint16_t s_http_route_count = 0U;
static http_telemetry_t s_http_telemetry;
static tcp_pcb_t *s_http_listener_pcb = NULL;
static bool s_http_initialized = false;
static http_status_code_t s_http_handler_status = HTTP_STATUS_200_OK;   /* set by the running handler */
static const uint8_t *s_http_gzip_body = NULL;                          /* set by the running handler */
static size_t s_http_gzip_body_len = 0U;
static uint32_t s_http_peer_ip = 0U;                                    /* connection of the running request */
/* One request at a time: a handler or a TCP send can wait inside the Wi-Fi library, which polls RX, and
 * that must not enter the server again (the response body and the connection state are static) */
static bool s_http_body_busy = false;
static bool s_http_recv_busy = false;

/* A response (e.g. a module's gzip page plus headers) goes out from one TCP backlog per connection */
_Static_assert(HTTP_RESPONSE_BUF_SIZE <= TCP_SNDBUF_PCB_MAX_BYTES, "a response must fit one TCP backlog");

uint32_t http_request_peer_ip(void)
{
    return s_http_peer_ip;
}

void http_response_set_status(http_status_code_t code)
{
    s_http_handler_status = code;
}

void http_response_set_gzip_body(const uint8_t *data, size_t len)
{
    s_http_gzip_body = data;
    s_http_gzip_body_len = len;
}

/* ========================================================================= */
/* Internal String Formatting Utilities (Zero C-Library Dependency)          */
/* ========================================================================= */

static size_t http_u32_to_dec(uint32_t val, char *buf, size_t max_len)
{
    if (buf == NULL || max_len < 2U)
    {
        return 0U;
    }

    if (val == 0U)
    {
        buf[0] = '0';
        buf[1] = '\0';
        return 1U;
    }

    char temp[12];
    size_t digits = 0U;
    while (val > 0U && digits < sizeof(temp))
    {
        temp[digits++] = (char)('0' + (val % 10U));
        val /= 10U;
    }

    if (digits >= max_len)
    {
        digits = max_len - 1U;
    }

    for (size_t i = 0U; i < digits; i++)
    {
        buf[i] = temp[digits - 1U - i];
    }
    buf[digits] = '\0';
    return digits;
}

static size_t http_str_append(char *dest, size_t dest_max, const char *src)
{
    if (dest == NULL || src == NULL || dest_max == 0U)
    {
        return 0U;
    }

    size_t dlen = strlen(dest);
    if (dlen >= dest_max - 1U)
    {
        return dlen;
    }

    size_t avail = dest_max - 1U - dlen;
    size_t slen  = strlen(src);
    size_t to_copy = (slen < avail) ? slen : avail;

    memcpy(dest + dlen, src, to_copy);
    dest[dlen + to_copy] = '\0';
    return dlen + to_copy;
}

/* ========================================================================= */
/* Default Built-In REST Handlers                                            */
/* ========================================================================= */

/* GET /favicon.ico -> Returns 200 OK empty response */
static void http_handler_favicon(const char *query_params, char *response_body, size_t max_len)
{
    (void)query_params;
    (void)max_len;
    if (response_body != NULL)
    {
        response_body[0] = '\0';
    }
}

/* Connectivity probes (Android, Apple, Windows): empty body, answered with a 302 to the portal */
static void http_handler_connectivity_probe(const char *query_params, char *response_body, size_t max_len)
{
    (void)query_params;
    (void)max_len;
    if (response_body != NULL)
    {
        response_body[0] = '\0';
    }
}

/* Android, Apple and Windows connectivity-check paths */
static bool http_is_connectivity_probe(const char *path)
{
    return strcmp(path, "/generate_204") == 0 || strcmp(path, "/gen_204") == 0 ||
           strcmp(path, "/hotspot-detect.html") == 0 || strcmp(path, "/canonical.html") == 0 ||
           strcmp(path, "/ncsi.txt") == 0 || strcmp(path, "/connecttest.txt") == 0;
}

/* Appends "Location: http://<board IP>/setup" for the current interface address */
static void http_append_portal_location(char *out, size_t max_len)
{
    net_config_t ncfg;
    net_get_config(&ncfg);
    char octet[4];
    http_str_append(out, max_len, "Location: http://");
    for (uint32_t i = 0U; i < 4U; i++)
    {
        uint32_t shift = 24U - (i * 8U);
        http_u32_to_dec((ncfg.ip >> shift) & 0xFFU, octet, sizeof(octet));
        http_str_append(out, max_len, octet);
        if (i < 3U)
        {
            http_str_append(out, max_len, ".");
        }
    }
    http_str_append(out, max_len, HTTP_CAPTIVE_PORTAL_PATH "\r\n");
}

/* REV-25: header of the gzip page, and the answer when it does not fit the caller's buffer */
static const char s_gzip_hdr[] FLASH_RODATA_ATTR = HTTP_GZIP_HEADER;
static const char s_too_large_resp[] FLASH_RODATA_ATTR =
    HTTP_STATUS_LINE_500
    HTTP_SERVER_HEADER
    HTTP_CONN_CLOSE_HEADER
    "Content-Length: 0\r\n\r\n";

static __attribute__((noinline)) void http_register_default_routes(void)
{
    http_route_register("/favicon.ico", HTTP_METHOD_GET, http_handler_favicon);
    http_route_register("/generate_204", HTTP_METHOD_GET, http_handler_connectivity_probe);
    http_route_register("/gen_204", HTTP_METHOD_GET, http_handler_connectivity_probe);
    http_route_register("/hotspot-detect.html", HTTP_METHOD_GET, http_handler_connectivity_probe);
    http_route_register("/ncsi.txt", HTTP_METHOD_GET, http_handler_connectivity_probe);
    http_route_register("/connecttest.txt", HTTP_METHOD_GET, http_handler_connectivity_probe);
    http_route_register("/canonical.html", HTTP_METHOD_GET, http_handler_connectivity_probe);
    /* Raw GPIO and remote watchdog feeding were removed in REV-23 (property-model-v1.md section 5);
     * /api/status and /api/info (companion app) in REV-33 */
    api_v1_register_routes();
    /* The page at /, REST v1 resources and diagnostics come from the modules in this image (REV-33) */
    modules_routes();
}

/* ========================================================================= */
/* Request Origin (cross-site requests and DNS rebinding)                    */
/* ========================================================================= */

static char http_ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool http_ascii_equal_nocase(const char *a, const char *b, size_t len)
{
    for (size_t i = 0U; i < len; i++)
    {
        if (http_ascii_lower(a[i]) != http_ascii_lower(b[i]))
        {
            return false;
        }
    }
    return true;
}

/* Looks name up in the header block only (after the request line, up to the blank line or req_len).
 * Returns how often it occurs; the first value, without surrounding blanks, goes to value/value_len */
static uint32_t http_header_find(const char *req, size_t req_len, const char *name,
                                 const char **value, size_t *value_len)
{
    size_t name_len = strlen(name);
    uint32_t found = 0U;
    size_t pos = 0U;
    while (pos < req_len && req[pos] != '\0' && req[pos] != '\n')
    {
        pos++;   /* request line */
    }
    while (pos < req_len && req[pos] == '\n')
    {
        size_t start = ++pos;
        while (pos < req_len && req[pos] != '\0' && req[pos] != '\n')
        {
            pos++;
        }
        size_t end = (pos > start && req[pos - 1U] == '\r') ? pos - 1U : pos;
        if (end == start)
        {
            break;   /* blank line: the body follows */
        }
        if (end - start <= name_len || req[start + name_len] != ':' ||
            !http_ascii_equal_nocase(&req[start], name, name_len))
        {
            continue;
        }
        if (found++ == 0U)
        {
            size_t v = start + name_len + 1U;
            while (v < end && (req[v] == ' ' || req[v] == '\t'))
            {
                v++;
            }
            while (end > v && (req[end - 1U] == ' ' || req[end - 1U] == '\t'))
            {
                end--;
            }
            *value = &req[v];
            *value_len = end - v;
        }
    }
    return found;
}

/* Length of host[:port] without a default port */
static size_t http_authority_len(const char *s, size_t len)
{
    size_t port_len = strlen(HTTP_DEFAULT_PORT_SUFFIX);
    if (len > port_len && memcmp(&s[len - port_len], HTTP_DEFAULT_PORT_SUFFIX, port_len) == 0)
    {
        return len - port_len;
    }
    return len;
}

static bool http_host_is(const char *host, size_t len, const char *name)
{
    return strlen(name) == len && http_ascii_equal_nocase(host, name, len);
}

/* <name> or <name>.local */
static bool http_host_is_name(const char *host, size_t len, const char *name)
{
    size_t suffix = strlen(HTTP_MDNS_DOMAIN_SUFFIX);
    if (http_host_is(host, len, name))
    {
        return true;
    }
    return len > suffix && http_host_is(host, len - suffix, name) &&
           http_ascii_equal_nocase(&host[len - suffix], HTTP_MDNS_DOMAIN_SUFFIX, suffix);
}

/* The Host header names this board: its current or SoftAP address, or its host name */
static bool http_host_is_own(const char *host, size_t len)
{
    len = http_authority_len(host, len);
    if (http_host_is_name(host, len, CONFIG_DEVICE_HOSTNAME) || http_host_is_name(host, len, mdns_get_hostname()))
    {
        return true;
    }
    net_config_t ncfg;
    net_get_config(&ncfg);
    char ip[NET_IP_STR_BUF_LEN];
    net_ip_to_str(NET_DEFAULT_IP, ip, sizeof(ip));
    if (http_host_is(host, len, ip))
    {
        return true;
    }
    net_ip_to_str(ncfg.ip, ip, sizeof(ip));
    return ncfg.ip != 0U && http_host_is(host, len, ip);
}

static bool http_is_page(const char *path)
{
    return strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0 || strcmp(path, "/setup") == 0;
}

/* The captive DNS answers every name, so a browser on the setup network can show a page under any
 * of them. Its /api/ calls would then be refused (forbidden_host): send it to the board's address */
static bool http_page_needs_portal_address(const char *req, size_t req_len, const char *path)
{
    const char *host = NULL;
    size_t host_len = 0U;
    return http_is_page(path) && http_header_find(req, req_len, HTTP_HOST_HEADER, &host, &host_len) > 0U &&
           !http_host_is_own(host, host_len) && provisioning_request_from_setup_ap();
}

/* NULL when the request may be served, else the error code for the 403 reply.
 * A request without Host (old non-browser clients) or without Origin is accepted. */
static const char *http_origin_check(const char *req, size_t req_len, http_method_t method,
                                     const char *path)
{
    const char *host = NULL;
    const char *origin = NULL;
    size_t host_len = 0U;
    size_t origin_len = 0U;
    uint32_t hosts = http_header_find(req, req_len, HTTP_HOST_HEADER, &host, &host_len);
    uint32_t origins = http_header_find(req, req_len, HTTP_ORIGIN_HEADER, &origin, &origin_len);

    /* Portal probes and pages answer any host name; the API only answers for this board */
    if (strncmp(path, HTTP_API_PATH_PREFIX, strlen(HTTP_API_PATH_PREFIX)) == 0 &&
        (hosts > 1U || (hosts == 1U && !http_host_is_own(host, host_len))))
    {
        return "forbidden_host";
    }

    bool changes_state = method != HTTP_METHOD_GET && method != HTTP_METHOD_HEAD;
    if (!changes_state || origins == 0U)
    {
        return NULL;
    }
    size_t scheme_len = strlen(HTTP_ORIGIN_SCHEME);
    if (origins == 1U && hosts == 1U && origin_len > scheme_len &&
        http_ascii_equal_nocase(origin, HTTP_ORIGIN_SCHEME, scheme_len))
    {
        size_t olen = http_authority_len(origin + scheme_len, origin_len - scheme_len);
        if (olen == http_authority_len(host, host_len) && http_ascii_equal_nocase(origin + scheme_len, host, olen))
        {
            return NULL;
        }
    }
    return "forbidden_origin";
}

/* ========================================================================= */
/* Core Lifecycle & Routing Implementations                                  */
/* ========================================================================= */

http_status_t http_server_init(void)
{
    s_http_route_count = 0U;
    memset(s_http_routes, 0, sizeof(s_http_routes));
    memset(&s_http_telemetry, 0, sizeof(s_http_telemetry));
    s_http_listener_pcb = NULL;

    http_register_default_routes();

    s_http_telemetry.active_routes = s_http_route_count;
    s_http_telemetry.server_running = false;
    s_http_initialized = true;

    return HTTP_OK;
}

http_status_t http_route_register(const char *path, http_method_t method, http_route_handler_t handler)
{
    if (path == NULL || handler == NULL)
    {
        return HTTP_ERR_INVALID_ARG;
    }

    /* Re-registering a path/method replaces its handler (re-init must not leak slots) */
    for (uint32_t i = 0U; i < s_http_route_count; i++)
    {
        if (s_http_routes[i].method == method && strcmp(s_http_routes[i].path, path) == 0)
        {
            s_http_routes[i].handler = handler;
            return HTTP_OK;
        }
    }

    if (s_http_route_count >= HTTP_MAX_ROUTES)
    {
        return HTTP_ERR_ROUTE_TABLE_FULL;
    }

    s_http_routes[s_http_route_count].path    = path;
    s_http_routes[s_http_route_count].method  = method;
    s_http_routes[s_http_route_count].handler = handler;
    s_http_route_count++;

    s_http_telemetry.active_routes = s_http_route_count;
    return HTTP_OK;
}

const http_route_t *http_route_find(const char *path, http_method_t method, bool *out_path_matched)
{
    if (out_path_matched != NULL)
    {
        *out_path_matched = false;
    }

    if (path == NULL)
    {
        return NULL;
    }

    for (uint16_t i = 0U; i < s_http_route_count; i++)
    {
        if (strcmp(s_http_routes[i].path, path) == 0)
        {
            if (out_path_matched != NULL)
            {
                *out_path_matched = true;
            }
            /* HEAD is GET without the body (RFC 9110 9.3.2) */
            http_method_t want = (method == HTTP_METHOD_HEAD) ? HTTP_METHOD_GET : method;
            if (s_http_routes[i].method == want)
            {
                return &s_http_routes[i];
            }
        }
    }

    return NULL;
}

/* ========================================================================= */
/* Request & Response Processing Engine                                      */
/* ========================================================================= */

static http_status_t http_serve_request(const char *raw_request, size_t req_len,
                                        char *out_response, size_t max_resp_len,
                                        size_t *out_resp_len)
{
    if (raw_request == NULL || req_len == 0U || out_response == NULL ||
        max_resp_len == 0U || out_resp_len == NULL)
    {
        return HTTP_ERR_INVALID_ARG;
    }

    if (!s_http_initialized)
    {
        http_server_init();
    }

    s_http_telemetry.requests_total++;
    s_http_telemetry.bytes_rx += (uint32_t)req_len;

    /* 1. Parse Request Method */
    http_method_t method = HTTP_METHOD_UNKNOWN;
    size_t pos = 0U;

    if (req_len >= 4U && strncmp(raw_request, "GET ", 4) == 0)
    {
        method = HTTP_METHOD_GET;
        pos = 4U;
        s_http_telemetry.requests_get++;
    }
    else if (req_len >= 5U && strncmp(raw_request, "POST ", 5) == 0)
    {
        method = HTTP_METHOD_POST;
        pos = 5U;
        s_http_telemetry.requests_post++;
    }
    else if (req_len >= 5U && strncmp(raw_request, "HEAD ", 5) == 0)
    {
        method = HTTP_METHOD_HEAD;
        pos = 5U;
    }
    else if (req_len >= 8U && strncmp(raw_request, "OPTIONS ", 8) == 0)
    {
        method = HTTP_METHOD_OPTIONS;
        pos = 8U;
    }
    else
    {
        /* Find space to see if it was an unknown method or malformed line */
        size_t sp = 0U;
        while (sp < req_len && raw_request[sp] != ' ' && raw_request[sp] != '\r' && raw_request[sp] != '\n')
        {
            sp++;
        }
        if (sp < req_len && raw_request[sp] == ' ')
        {
            method = HTTP_METHOD_UNKNOWN;
            pos = sp + 1U;
        }
        else
        {
            /* Totally malformed request line -> 400 Bad Request */
            s_http_telemetry.responses_err++;
            const char bad_resp[] =
                "HTTP/1.1 400 Bad Request\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: 25\r\n"
                "Connection: close\r\n"
                HTTP_SERVER_HEADER
                "\r\n"
                "{\"error\":\"bad_request\"}\r\n";
            size_t blen = strlen(bad_resp);
            if (blen >= max_resp_len)
            {
                blen = max_resp_len - 1U;
            }
            memcpy(out_response, bad_resp, blen);
            out_response[blen] = '\0';
            *out_resp_len = blen;
            s_http_telemetry.bytes_tx += (uint32_t)blen;
            return HTTP_ERR_MALFORMED;
        }
    }

    while (pos < req_len && raw_request[pos] == ' ')
    {
        pos++;
    }

    /* 2. Parse Path and Query Parameters */
    char path_buf[HTTP_MAX_PATH_LEN];
    char query_buf[HTTP_MAX_QUERY_LEN];
    size_t path_len  = 0U;
    size_t query_len = 0U;
    bool in_query    = false;

    while (pos < req_len && raw_request[pos] != ' ' &&
           raw_request[pos] != '\r' && raw_request[pos] != '\n')
    {
        char c = raw_request[pos++];
        if (c == '?' && !in_query)
        {
            in_query = true;
            continue;
        }

        if (!in_query)
        {
            if (path_len < sizeof(path_buf) - 1U)
            {
                path_buf[path_len++] = c;
            }
        }
        else
        {
            if (query_len < sizeof(query_buf) - 1U)
            {
                query_buf[query_len++] = c;
            }
        }
    }

    path_buf[path_len]   = '\0';
    query_buf[query_len] = '\0';

    /* For POST requests without query string in URL, extract payload body */
    bool body_too_large = false;
    if (method == HTTP_METHOD_POST && query_len == 0U)
    {
        const char *body_marker = strstr(raw_request, "\r\n\r\n");
        if (body_marker != NULL)
        {
            body_marker += 4;
        }
        else
        {
            body_marker = strstr(raw_request, "\n\n");
            if (body_marker != NULL)
            {
                body_marker += 2;
            }
        }

        if (body_marker != NULL)
        {
            size_t blen = strlen(body_marker);
            if (blen >= sizeof(query_buf))
            {
                body_too_large = true;   /* never hand a handler a cut body */
                blen = sizeof(query_buf) - 1U;
            }
            memcpy(query_buf, body_marker, blen);
            query_buf[blen] = '\0';
        }
    }

    if (path_len == 0U)
    {
        /* Malformed path */
        s_http_telemetry.responses_err++;
        const char bad_resp[] =
            "HTTP/1.1 400 Bad Request\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: 25\r\n"
            "Connection: close\r\n"
            HTTP_SERVER_HEADER
            "\r\n"
            "{\"error\":\"bad_request\"}\r\n";
        size_t blen = strlen(bad_resp);
        if (blen >= max_resp_len)
        {
            blen = max_resp_len - 1U;
        }
        memcpy(out_response, bad_resp, blen);
        out_response[blen] = '\0';
        *out_resp_len = blen;
        s_http_telemetry.bytes_tx += (uint32_t)blen;
        return HTTP_ERR_MALFORMED;
    }

    /* 4. Match Route */
    bool path_matched = false;
    const http_route_t *route = http_route_find(path_buf, method, &path_matched);

    static char body_buf[HTTP_BODY_MAX_LEN];   /* too large for the 8 KB Wi-Fi task stack */
    body_buf[0] = '\0';
    const char *status_line = "HTTP/1.1 200 OK\r\n";
    bool captive_redirect = false;
    const char *content_type = HTTP_MIME_JSON;
    http_status_t ret_status = HTTP_OK;
    http_response_set_gzip_body(NULL, 0U);

    const char *forbidden = http_origin_check(raw_request, req_len, method, path_buf);
    if (forbidden != NULL)
    {
        status_line = HTTP_STATUS_LINE_403;
        http_str_append(body_buf, sizeof(body_buf), "{\"status\":\"error\",\"error\":\"");
        http_str_append(body_buf, sizeof(body_buf), forbidden);
        http_str_append(body_buf, sizeof(body_buf), "\"}\r\n");
        s_http_telemetry.responses_err++;
        ret_status = HTTP_ERR_FORBIDDEN;
    }
    else if (route != NULL && body_too_large)
    {
        status_line = HTTP_STATUS_LINE_413;
        http_str_append(body_buf, sizeof(body_buf), "{\"status\":\"error\",\"error\":\"payload_too_large\"}\r\n");
        s_http_telemetry.responses_err++;
        ret_status = HTTP_ERR_BUFFER_TOO_SMALL;
    }
    else if (route != NULL && method != HTTP_METHOD_POST &&
             http_page_needs_portal_address(raw_request, req_len, path_buf))
    {
        status_line = HTTP_STATUS_LINE_302;
        captive_redirect = true;
        content_type = HTTP_MIME_TEXT;
    }
    else if (route != NULL)
    {
        /* Matched route and method -> execute handler */
        s_http_handler_status = HTTP_STATUS_200_OK;
        route->handler(query_buf, body_buf, sizeof(body_buf));
        if (s_http_handler_status == HTTP_STATUS_403_FORBIDDEN)
        {
            status_line = HTTP_STATUS_LINE_403;
            s_http_telemetry.responses_err++;
            ret_status = HTTP_ERR_FORBIDDEN;
        }
        else if (s_http_handler_status == HTTP_STATUS_400_BAD_REQUEST)
        {
            status_line = HTTP_STATUS_LINE_400;
            s_http_telemetry.responses_err++;
            ret_status = HTTP_ERR_MALFORMED;
        }
        else
        {
            s_http_telemetry.responses_200++;
        }

        if (http_is_connectivity_probe(path_buf))
        {
            /* The SoftAP has no internet: never answer "connected" */
#if CONFIG_SOFTAP_CAPTIVE_PORTAL
            status_line = HTTP_STATUS_LINE_302;   /* send the OS to the portal */
            captive_redirect = true;
#else
            status_line = HTTP_STATUS_LINE_404;   /* plain "no internet" */
#endif
            content_type = HTTP_MIME_TEXT;
            body_buf[0] = '\0';
        }
        else if (http_is_page(path_buf))
        {
            content_type = HTTP_MIME_HTML;
        }
    }
    else if (path_matched)
    {
        /* Path exists but method is not allowed -> 405 */
        status_line = "HTTP/1.1 405 Method Not Allowed\r\n";
        http_str_append(body_buf, sizeof(body_buf), "{\"error\":\"method_not_allowed\"}\r\n");
        s_http_telemetry.responses_405++;
        ret_status = HTTP_ERR_METHOD_NOT_ALLOWED;
    }
    else
    {
        /* Path not found -> 404 */
        status_line = "HTTP/1.1 404 Not Found\r\n";
        http_str_append(body_buf, sizeof(body_buf), "{\"error\":\"not_found\"}\r\n");
        s_http_telemetry.responses_404++;
        ret_status = HTTP_ERR_NOT_FOUND;
    }

    /* 5. Format HTTP/1.1 Response */
    const uint8_t *gzip_body = s_http_gzip_body;
    size_t body_len = (gzip_body != NULL) ? s_http_gzip_body_len : strlen(body_buf);
    char len_buf[16];
    http_u32_to_dec((uint32_t)body_len, len_buf, sizeof(len_buf));

    out_response[0] = '\0';
    http_str_append(out_response, max_resp_len, status_line);
    if (captive_redirect)
    {
        http_append_portal_location(out_response, max_resp_len);
    }
    http_str_append(out_response, max_resp_len, HTTP_SERVER_HEADER);
    http_str_append(out_response, max_resp_len, HTTP_CONN_CLOSE_HEADER);
    if (gzip_body != NULL)
    {
        http_str_append(out_response, max_resp_len, s_gzip_hdr);
    }
    http_str_append(out_response, max_resp_len, "Content-Type: ");
    http_str_append(out_response, max_resp_len, content_type);
    http_str_append(out_response, max_resp_len, "\r\nContent-Length: ");
    http_str_append(out_response, max_resp_len, len_buf);
    http_str_append(out_response, max_resp_len, "\r\n\r\n");

    size_t resp_total_len = strlen(out_response);
    if (method != HTTP_METHOD_HEAD && gzip_body != NULL)
    {
        if (resp_total_len + body_len < max_resp_len)
        {
            memcpy(&out_response[resp_total_len], gzip_body, body_len);   /* binary: no string appends */
            resp_total_len += body_len;
            out_response[resp_total_len] = '\0';
        }
        else
        {
            /* Never send a cut-off compressed body (only a caller with a small buffer gets here) */
            out_response[0] = '\0';
            http_str_append(out_response, max_resp_len, s_too_large_resp);
            resp_total_len = strlen(out_response);
            s_http_telemetry.responses_err++;
            ret_status = HTTP_ERR_BUFFER_TOO_SMALL;
        }
    }
    else if (method != HTTP_METHOD_HEAD)
    {
        http_str_append(out_response, max_resp_len, body_buf);
        resp_total_len = strlen(out_response);
    }
    *out_resp_len = resp_total_len;
    s_http_telemetry.bytes_tx += (uint32_t)resp_total_len;

    return ret_status;
}

http_status_t http_process_request(const char *raw_request, size_t req_len,
                                   char *out_response, size_t max_resp_len,
                                   size_t *out_resp_len)
{
    if (s_http_body_busy)
    {
        if (out_resp_len != NULL)
        {
            *out_resp_len = 0U;
        }
        return HTTP_ERR_BUSY;
    }
    s_http_body_busy = true;
    http_status_t st = http_serve_request(raw_request, req_len, out_response, max_resp_len, out_resp_len);
    s_http_body_busy = false;
    return st;
}

/* ========================================================================= */
/* TCP Socket Integration (RFC 793 Callbacks)                                */
/* ========================================================================= */

/* A request being assembled from TCP segments; one per connection */
typedef struct {
    tcp_pcb_t *pcb;            /* NULL: free */
    uint32_t   remote_ip;      /* with remote_port: a reused PCB is another connection */
    uint16_t   remote_port;
    uint64_t   deadline_us;    /* set by the first byte */
    size_t     len;
    char       buf[HTTP_REQUEST_BUF_SIZE];
} http_req_slot_t;

static http_req_slot_t s_http_req_slots[HTTP_REQUEST_SLOTS];

static bool http_ascii_prefix_nocase(const char *s, const char *prefix)
{
    for (; *prefix != '\0'; s++, prefix++)
    {
        char c = *s;
        if (c >= 'A' && c <= 'Z')
        {
            c = (char)(c - 'A' + 'a');
        }
        if (c != *prefix)
        {
            return false;
        }
    }
    return true;
}

/* Complete once the blank line after the headers and Content-Length body bytes are in */
http_req_state_t http_request_state(const char *buf, size_t len)
{
    if (buf == NULL)
    {
        return HTTP_REQ_INCOMPLETE;
    }
    const char *hdr_end = strstr(buf, HTTP_HEADER_END);
    if (hdr_end == NULL)
    {
        return (len >= HTTP_REQUEST_BUF_SIZE - 1U) ? HTTP_REQ_TOO_LARGE : HTTP_REQ_INCOMPLETE;
    }
    size_t body_start = (size_t)(hdr_end - buf) + strlen(HTTP_HEADER_END);
    size_t content_len = 0U;
    for (const char *line = buf; line != NULL && line < hdr_end; )
    {
        if (http_ascii_prefix_nocase(line, HTTP_CONTENT_LENGTH_HEADER))
        {
            const char *v = line + strlen(HTTP_CONTENT_LENGTH_HEADER);
            while (*v == ' ' || *v == '\t') v++;
            while (*v >= '0' && *v <= '9' && content_len < HTTP_REQUEST_BUF_SIZE)
            {
                content_len = content_len * 10U + (size_t)(*v - '0');
                v++;
            }
        }
        line = strstr(line, "\r\n");
        if (line != NULL)
        {
            line += 2;
        }
    }
    if (body_start + content_len >= HTTP_REQUEST_BUF_SIZE)
    {
        return HTTP_REQ_TOO_LARGE;
    }
    return (len >= body_start + content_len) ? HTTP_REQ_COMPLETE : HTTP_REQ_INCOMPLETE;
}

static net_status_t http_tcp_recv_cb(void *arg, tcp_pcb_t *pcb, const uint8_t *data, uint16_t len);

/* The slot's connection still exists: not closed, and its PCB not taken by a new one */
static bool http_req_slot_alive(const http_req_slot_t *slot)
{
    const tcp_pcb_t *pcb = slot->pcb;
    return pcb->in_use && pcb->state == TCP_STATE_ESTABLISHED && pcb->recv_cb == http_tcp_recv_cb &&
           pcb->remote_ip == slot->remote_ip && pcb->remote_port == slot->remote_port;
}

/* All slots taken: aborts an incomplete request old enough to be stalled, the oldest of the same
 * source if there is one, else the oldest. NULL while all are fresh: the newcomer waits and resends */
static http_req_slot_t *http_req_slot_evict(uint32_t remote_ip)
{
    uint64_t now_us = systimer_get_us();
    http_req_slot_t *victim = NULL;
    for (uint32_t i = 0U; i < HTTP_REQUEST_SLOTS; i++)
    {
        http_req_slot_t *slot = &s_http_req_slots[i];
        if (now_us + HTTP_REQUEST_DEADLINE_US < slot->deadline_us + HTTP_REQUEST_EVICT_AGE_US)
        {
            continue;
        }
        bool same = slot->remote_ip == remote_ip;
        if (victim == NULL || (same && victim->remote_ip != remote_ip) ||
            (same == (victim->remote_ip == remote_ip) && slot->deadline_us < victim->deadline_us))
        {
            victim = slot;
        }
    }
    if (victim != NULL)
    {
        (void)tcp_abort(victim->pcb);
        victim->pcb = NULL;
    }
    return victim;
}

/* Slot of this connection, or a free one (slots of closed connections are reclaimed) */
static http_req_slot_t *http_req_slot_get(tcp_pcb_t *pcb)
{
    http_req_slot_t *free_slot = NULL;
    for (uint32_t i = 0U; i < HTTP_REQUEST_SLOTS; i++)
    {
        http_req_slot_t *slot = &s_http_req_slots[i];
        if (slot->pcb != NULL && !http_req_slot_alive(slot))
        {
            slot->pcb = NULL;
        }
        if (slot->pcb == pcb)
        {
            return slot;
        }
        if (slot->pcb == NULL && free_slot == NULL)
        {
            free_slot = slot;
        }
    }
    if (free_slot == NULL)
    {
        free_slot = http_req_slot_evict(pcb->remote_ip);
    }
    if (free_slot != NULL)
    {
        free_slot->pcb = pcb;
        free_slot->remote_ip = pcb->remote_ip;
        free_slot->remote_port = pcb->remote_port;
        free_slot->deadline_us = systimer_get_us() + HTTP_REQUEST_DEADLINE_US;
        free_slot->len = 0U;
        free_slot->buf[0] = '\0';
    }
    return free_slot;
}

static void http_req_slot_release(tcp_pcb_t *pcb)
{
    for (uint32_t i = 0U; i < HTTP_REQUEST_SLOTS; i++)
    {
        if (s_http_req_slots[i].pcb == pcb)
        {
            s_http_req_slots[i].pcb = NULL;
            s_http_req_slots[i].len = 0U;
        }
    }
}

void http_server_tick(uint64_t now_us)
{
    if (s_http_recv_busy)
    {
        return;   /* a request is being answered; its slot is not waiting */
    }
    for (uint32_t i = 0U; i < HTTP_REQUEST_SLOTS; i++)
    {
        http_req_slot_t *slot = &s_http_req_slots[i];
        tcp_pcb_t *pcb = slot->pcb;
        if (pcb == NULL)
        {
            continue;
        }
        bool alive = http_req_slot_alive(slot);
        if (alive && now_us < slot->deadline_us)
        {
            continue;
        }
        slot->pcb = NULL;
        slot->len = 0U;
        if (alive)
        {
            tcp_abort(pcb);
        }
    }
}

static net_status_t http_tcp_receive(tcp_pcb_t *pcb, const uint8_t *data, uint16_t len)
{
    if (pcb == NULL || data == NULL || len == 0U)
    {
        return NET_ERR_INVALID_ARG;
    }

    /* Collect segments until the request is complete; parse a NUL-terminated copy */
    http_req_slot_t *slot = http_req_slot_get(pcb);
    if (slot == NULL)
    {
        /* Every request slot is busy: leave the segment unacknowledged, the client resends it (REV-37, O-57;
         * closing here answered an accepted request with an empty reply) */
        s_http_telemetry.requests_deferred++;
        return NET_ERR_BUSY;
    }
    size_t room = HTTP_REQUEST_BUF_SIZE - 1U - slot->len;
    size_t take = ((size_t)len < room) ? (size_t)len : room;
    memcpy(&slot->buf[slot->len], data, take);
    slot->len += take;
    slot->buf[slot->len] = '\0';

    http_req_state_t rst = http_request_state(slot->buf, slot->len);
    if (rst == HTTP_REQ_INCOMPLETE && take == (size_t)len)
    {
        return NET_OK;
    }

#if defined(__riscv)
    if (net_trace_enabled())
    {
        console_puts("[HTTP] ");
        for (size_t i = 0U; i < slot->len && slot->buf[i] != '\r' && slot->buf[i] != '\n' && i < 64U; i++)
        {
            console_putc(slot->buf[i]);
        }
        console_puts("\r\n");
    }
#endif

    arena_scratch_mark_t mark = arena_scratch_mark();
    char *tx_buf = (char *)arena_scratch_alloc(HTTP_RESPONSE_BUF_SIZE);
    if (tx_buf == NULL)
    {
        http_req_slot_release(pcb);
        return NET_ERR_BUFFER_TOO_SMALL;
    }

    size_t out_len = 0U;
    if (rst == HTTP_REQ_COMPLETE)
    {
        s_http_peer_ip = pcb->remote_ip;
        http_process_request(slot->buf, slot->len, tx_buf, HTTP_RESPONSE_BUF_SIZE, &out_len);
        s_http_peer_ip = 0U;
    }
    else
    {
        const char too_large[] =
            "HTTP/1.1 413 Payload Too Large\r\n"
            "Content-Length: 0\r\n"
            "Connection: close\r\n"
            HTTP_SERVER_HEADER
            "\r\n";
        out_len = strlen(too_large);
        memcpy(tx_buf, too_large, out_len);
    }

    if (out_len > 0U)
    {
        tcp_status_t wst = tcp_write(pcb, tx_buf, (uint16_t)out_len);
        const char get_prefix[] = "GET ";
        bool idempotent = rst == HTTP_REQ_COMPLETE && slot->len >= (sizeof(get_prefix) - 1U) &&
                          strncmp(slot->buf, get_prefix, sizeof(get_prefix) - 1U) == 0;
        if (wst == TCP_ERR_MEM && idempotent)
        {
            /* TCP send buffer busy with other responses (REV-13): leave this segment unacknowledged;
             * the client resends it once earlier responses are acknowledged */
            slot->len -= take;
            slot->buf[slot->len] = '\0';
            if (slot->len == 0U)
            {
                /* The request began in this segment: free the slot for other connections while this one
                 * waits; the resend fills a slot again (REV-37) */
                http_req_slot_release(pcb);
            }
            s_http_telemetry.requests_deferred++;
            arena_scratch_reset(mark);
            return NET_ERR_BUSY;
        }
        http_req_slot_release(pcb);
        if (wst == TCP_ERR_MEM)
        {
            /* Not repeatable (POST already applied): a short 503 instead of nothing */
            const char busy[] =
                "HTTP/1.1 503 Service Unavailable\r\n"
                "Retry-After: 1\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n"
                HTTP_SERVER_HEADER
                "\r\n";
            s_http_telemetry.responses_err++;
            if (tcp_write(pcb, busy, (uint16_t)strlen(busy)) != TCP_OK)
            {
                arena_scratch_reset(mark);
                tcp_abort(pcb);
                return NET_OK;
            }
        }
#if defined(__riscv)
        console_puts((wst == TCP_OK) ? "[HTTP] Sent response: " : "[HTTP] Send buffer full, 503 for: ");
        put_dec((uint32_t)out_len);
        console_puts(" bytes\r\n");
#endif
    }

    else
    {
        http_req_slot_release(pcb);
    }

    arena_scratch_reset(mark);

    /* HTTP/1.1 Connection: close */
    tcp_close(pcb);
    return NET_OK;
}

static net_status_t http_tcp_recv_cb(void *arg, tcp_pcb_t *pcb, const uint8_t *data, uint16_t len)
{
    (void)arg;
    if (s_http_recv_busy || s_http_body_busy)
    {
        /* Left unacknowledged: the client resends it */
        s_http_telemetry.requests_deferred++;
        return NET_ERR_BUSY;
    }
    s_http_recv_busy = true;
    net_status_t st = http_tcp_receive(pcb, data, len);
    s_http_recv_busy = false;
    return st;
}

static net_status_t http_tcp_accept_cb(void *arg, tcp_pcb_t *newpcb)
{
    (void)arg;
    if (newpcb == NULL)
    {
        return NET_ERR_INVALID_ARG;
    }

#if defined(__riscv)
    if (net_trace_enabled())
    {
        console_puts("[HTTP] Client connected\r\n");
    }
#endif

    http_req_slot_release(newpcb);   /* pcb reused for a new connection */
    newpcb->recv_cb = http_tcp_recv_cb;
    return NET_OK;
}

http_status_t http_server_start(uint16_t port)
{
    if (!s_http_initialized)
    {
        http_server_init();
    }

    if (s_http_telemetry.server_running)
    {
        return HTTP_OK;
    }

    if (port == 0U)
    {
        port = HTTP_SERVER_DEFAULT_PORT;
    }

    s_http_listener_pcb = tcp_new();
    if (s_http_listener_pcb == NULL)
    {
        return HTTP_ERR_SOCKET;
    }

    tcp_status_t bst = tcp_bind(s_http_listener_pcb, port);
    if (bst != TCP_OK)
    {
        tcp_close(s_http_listener_pcb);
        s_http_listener_pcb = NULL;
        return HTTP_ERR_SOCKET;
    }

    tcp_status_t lst = tcp_listen(s_http_listener_pcb, http_tcp_accept_cb);
    if (lst != TCP_OK)
    {
        tcp_close(s_http_listener_pcb);
        s_http_listener_pcb = NULL;
        return HTTP_ERR_SOCKET;
    }

    /* Attach recv callback so incoming connections inherit it */
    s_http_listener_pcb->recv_cb = http_tcp_recv_cb;
    s_http_telemetry.server_running = true;
    return HTTP_OK;
}

http_status_t http_server_stop(void)
{
    if (!s_http_telemetry.server_running)
    {
        return HTTP_OK;
    }

    if (s_http_listener_pcb != NULL)
    {
        tcp_close(s_http_listener_pcb);
        s_http_listener_pcb = NULL;
    }

    s_http_telemetry.server_running = false;
    return HTTP_OK;
}

bool http_server_is_running(void)
{
    return s_http_telemetry.server_running;
}

/* ========================================================================= */
/* Status & Telemetry Accessors                                              */
/* ========================================================================= */

http_status_t http_server_get_telemetry(http_telemetry_t *out_telemetry)
{
    if (out_telemetry == NULL)
    {
        return HTTP_ERR_INVALID_ARG;
    }

    memcpy(out_telemetry, &s_http_telemetry, sizeof(http_telemetry_t));
    return HTTP_OK;
}

uint16_t http_server_get_route_count(void)
{
    return s_http_route_count;
}

const http_route_t *http_route_at(uint16_t index)
{
    return (index < s_http_route_count) ? &s_http_routes[index] : NULL;
}

const char *http_method_to_str(http_method_t method)
{
    switch (method)
    {
        case HTTP_METHOD_GET:     return "GET";
        case HTTP_METHOD_POST:    return "POST";
        case HTTP_METHOD_HEAD:    return "HEAD";
        case HTTP_METHOD_OPTIONS: return "OPTIONS";
        case HTTP_METHOD_UNKNOWN: return "UNKNOWN";
        default:                  return "INVALID";
    }
}

const char *http_status_to_str(http_status_code_t code)
{
    switch (code)
    {
        case HTTP_STATUS_200_OK:                 return "200 OK";
        case HTTP_STATUS_204_NO_CONTENT:         return "204 No Content";
        case HTTP_STATUS_400_BAD_REQUEST:        return "400 Bad Request";
        case HTTP_STATUS_403_FORBIDDEN:          return "403 Forbidden";
        case HTTP_STATUS_404_NOT_FOUND:          return "404 Not Found";
        case HTTP_STATUS_405_METHOD_NOT_ALLOWED: return "405 Method Not Allowed";
        case HTTP_STATUS_413_PAYLOAD_TOO_LARGE:  return "413 Payload Too Large";
        case HTTP_STATUS_500_INTERNAL_ERROR:     return "500 Internal Server Error";
        default:                                 return "UNKNOWN";
    }
}
