/*
 * src/provisioning.c
 *
 * SoftAP Captive Portal Wi-Fi Provisioning Engine
 * Espressif ESP32-C6 RISC-V SoC Bare-Metal Kernel Runtime
 *
 * Implements interactive 2.4 GHz Wi-Fi network scanning, captive portal
 * web setup (/setup), secure credential configuration (POST /api/wifi/configure),
 * and persistent wear-leveled NVS storage for automated Station (STA) onboarding.
 */

#include "provisioning.h"
#include "http_server.h"
#include "web_assets.h"
#include "nvs.h"
#include "wifi.h"
#include "wifi_vendor_types.h"
#include "wpa2_client.h"
#include "wifi_link.h"
#include "hw_rng.h"
#include "dhcp.h"
#include "net.h"
#include "config.h"
#include "string.h"
#include "json_lite.h"
#include "systimer.h"
#include "wifi_os_adapter.h"

#if defined(__riscv)
#include "console.h"
#include "utils.h"
#else
#include <stdio.h>
#define console_puts(s) printf("%s", (s))
#endif

/* ========================================================================= */
/* Static Storage & Subsystem State (Zero Dynamic Heap Allocation)           */
/* ========================================================================= */
static provisioning_state_t    s_prov_state = PROV_STATE_UNPROVISIONED;
static wifi_credentials_t      s_prov_creds;
static wifi_scan_item_t        s_prov_scan_items[PROVISIONING_MAX_SCAN_APS];
static uint16_t                s_prov_scan_count = 0U;
static provisioning_telemetry_t s_prov_telemetry;
static bool                    s_prov_initialized = false;
static prov_join_info_t        s_prov_join;
static uint32_t                s_prov_join_disc_base = 0U;  /* STA disconnect count when the phase began */
static bool                    s_prov_scan_requested = false; /* portal rescan, run from provisioning_tick() */
static uint64_t                s_prov_scan_allowed_us = 0U;   /* earliest time of the next portal rescan */
static prov_setup_info_t       s_prov_setup;                 /* button setup mode (REV-15) */
static wifi_credentials_t      s_prov_prev;                  /* proven credentials before a portal save */
static bool                    s_prov_replaced_joined = false; /* saved during a hand-over */

/* Signs of life on the STA link; the counters are only compared for a change, so they may wrap */
typedef struct {
    uint64_t checked_us;
    uint64_t life_us;          /* last sign of life, or since when we are online */
    uint64_t online_us;        /* last join */
    uint64_t asked_us;
    uint32_t rx_unicast;
    uint32_t rx_group;
    uint32_t gateway_replies;
    uint32_t dhcp_answers;
    uint32_t gateway;          /* gateway that has answered ARP and is missed when it is silent (0: none) */
    uint8_t  asked;            /* questions since its last answer */
    uint8_t  rejoins;          /* in a row, without a sign of life */
    bool     served;           /* DHCP or the gateway has answered on this network since the boot */
    bool     moved;            /* since the first rejoin: broadcasts heard, or the AP went away */
} prov_dead_t;

static prov_dead_t             s_prov_dead;

static void prov_rollback_unproven(void);
static void prov_setup_start(uint64_t now_us);

static inline uint64_t prov_now_us(void)
{
    return systimer_get_us();
}

/* ========================================================================= */
/* Zero-Libc String & Integer Formatting Utilities                           */
/* ========================================================================= */
static size_t prov_u32_to_dec(uint32_t val, char *buf, size_t max_len)
{
    if (buf == NULL || max_len < 2U) return 0U;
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
    if (digits >= max_len) digits = max_len - 1U;
    for (size_t i = 0U; i < digits; i++)
    {
        buf[i] = temp[digits - 1U - i];
    }
    buf[digits] = '\0';
    return digits;
}

static size_t prov_i32_to_dec(int32_t val, char *buf, size_t max_len)
{
    if (buf == NULL || max_len < 3U) return 0U;
    if (val == 0)
    {
        buf[0] = '0';
        buf[1] = '\0';
        return 1U;
    }
    size_t offset = 0U;
    uint32_t uval;
    if (val < 0)
    {
        buf[offset++] = '-';
        uval = (uint32_t)(-val);
    }
    else
    {
        uval = (uint32_t)val;
    }
    char temp[12];
    size_t digits = 0U;
    while (uval > 0U && digits < sizeof(temp))
    {
        temp[digits++] = (char)('0' + (uval % 10U));
        uval /= 10U;
    }
    if (offset + digits >= max_len) digits = max_len - offset - 1U;
    for (size_t i = 0U; i < digits; i++)
    {
        buf[offset + i] = temp[digits - 1U - i];
    }
    buf[offset + digits] = '\0';
    return offset + digits;
}

static size_t prov_str_append(char *dest, size_t dest_max, const char *src)
{
    if (dest == NULL || src == NULL || dest_max == 0U) return 0U;
    size_t dlen = strlen(dest);
    if (dlen >= dest_max - 1U) return dlen;
    size_t avail = dest_max - 1U - dlen;
    size_t slen = strlen(src);
    size_t to_copy = (slen < avail) ? slen : avail;
    memcpy(dest + dlen, src, to_copy);
    dest[dlen + to_copy] = '\0';
    return dlen + to_copy;
}

static inline void prov_safe_copy(char *dest, size_t dest_size, const char *src)
{
    if (dest == NULL || dest_size == 0U)
    {
        return;
    }
    if (src == NULL)
    {
        dest[0] = '\0';
        return;
    }
    size_t slen = strlen(src);
    if (slen >= dest_size)
    {
        slen = dest_size - 1U;
    }
    memcpy(dest, src, slen);
    dest[slen] = '\0';
}

/* ========================================================================= */
/* Payload Parameter Extraction (JSON & URL-Encoded Form Parser)             */
/* ========================================================================= */
typedef enum {
    PROV_PARAM_ABSENT = 0,
    PROV_PARAM_OK,
    PROV_PARAM_BAD          /* unterminated string, or longer than the field */
} prov_param_t;

static prov_param_t prov_extract_param(const char *input, const char *key, char *out_val, size_t max_len)
{
    if (input == NULL || key == NULL || out_val == NULL || max_len == 0U)
    {
        return PROV_PARAM_ABSENT;
    }
    out_val[0] = '\0';
    size_t klen = strlen(key);

    /* 1. Try JSON format: "key" : "value" or "key":"value" */
    const char *p = input;
    while ((p = strstr(p, key)) != NULL)
    {
        /* Verify key boundary (either preceded by " or at start) */
        bool key_match = false;
        if (p > input && *(p - 1) == '"')
        {
            if (*(p + klen) == '"')
            {
                key_match = true;
                p += klen + 1; /* Skip key and closing quote */
            }
        }
        else if (p == input || *(p - 1) == '&' || *(p - 1) == '?' || *(p - 1) == ' ' || *(p - 1) == '{')
        {
            if (*(p + klen) == '=')
            {
                /* Form encoded: key=value */
                p += klen + 1;
                size_t idx = 0U;
                while (*p != '\0' && *p != '&' && *p != ' ' && *p != '\r' && *p != '\n' && idx < max_len - 1U)
                {
                    if (*p == '%' && *(p + 1) != '\0' && *(p + 2) != '\0')
                    {
                        /* Simple 2-hex-digit URL decode */
                        char h1 = *(p + 1);
                        char h2 = *(p + 2);
                        uint8_t b = 0U;
                        if (h1 >= '0' && h1 <= '9') b = (uint8_t)((h1 - '0') << 4);
                        else if (h1 >= 'a' && h1 <= 'f') b = (uint8_t)((h1 - 'a' + 10) << 4);
                        else if (h1 >= 'A' && h1 <= 'F') b = (uint8_t)((h1 - 'A' + 10) << 4);
                        if (h2 >= '0' && h2 <= '9') b |= (uint8_t)(h2 - '0');
                        else if (h2 >= 'a' && h2 <= 'f') b |= (uint8_t)(h2 - 'a' + 10);
                        else if (h2 >= 'A' && h2 <= 'F') b |= (uint8_t)(h2 - 'A' + 10);
                        out_val[idx++] = (char)b;
                        p += 3;
                    }
                    else if (*p == '+')
                    {
                        out_val[idx++] = ' ';
                        p++;
                    }
                    else
                    {
                        out_val[idx++] = *p++;
                    }
                }
                out_val[idx] = '\0';
                if (*p != '\0' && *p != '&' && *p != ' ' && *p != '\r' && *p != '\n')
                {
                    return PROV_PARAM_BAD;
                }
                return (idx > 0U) ? PROV_PARAM_OK : PROV_PARAM_ABSENT;
            }
        }

        if (key_match)
        {
            /* Skip whitespace and colon */
            while (*p == ' ' || *p == '\t' || *p == ':') p++;
            if (*p == '"')
            {
                p++; /* Skip opening quote */
                size_t idx = 0U;
                const char *end = p + strlen(p);
                while (*p != '\0' && *p != '"')
                {
                    char utf8[JL_UTF8_MAX];
                    size_t len = 1U;
                    utf8[0] = *p++;
                    if (utf8[0] == '\\')
                    {
                        len = jl_unescape(&p, end, utf8);
                    }
                    /* a bad escape, or a character that does not fit whole */
                    if (len == 0U || idx + len >= max_len)
                    {
                        out_val[0] = '\0';
                        return PROV_PARAM_BAD;
                    }
                    memcpy(&out_val[idx], utf8, len);
                    idx += len;
                }
                out_val[idx] = '\0';
                return (*p == '"') ? PROV_PARAM_OK : PROV_PARAM_BAD;
            }
        }
        if (*p == '\0')
        {
            break;   /* the input ends at the key: never step past the NUL */
        }
        p++;
    }

    return PROV_PARAM_ABSENT;
}

/* Appends src as JSON string content: escapes quote and backslash, drops control characters */
static void prov_json_append_str(char *dest, size_t dest_max, const char *src)
{
    char esc[3] = {'\\', '\0', '\0'};
    char one[2] = {'\0', '\0'};
    for (const char *p = src; p != NULL && *p != '\0'; p++)
    {
        if (*p == '"' || *p == '\\')
        {
            esc[1] = *p;
            prov_str_append(dest, dest_max, esc);
        }
        else if ((unsigned char)*p >= (unsigned char)' ')
        {
            one[0] = *p;
            prov_str_append(dest, dest_max, one);
        }
    }
}

/* Printable UTF-8, which a browser can show and send back unchanged. An SSID is any bytes */
static bool prov_ssid_is_text(const char *ssid)
{
    const uint8_t *p = (const uint8_t *)ssid;
    while (*p != 0U)
    {
        uint8_t c = *p++;
        uint8_t lo = 0x80U;
        uint8_t hi = 0xBFU;
        uint32_t more = 0U;
        if (c >= 0xC2U && c <= 0xDFU)
        {
            more = 1U;
        }
        else if (c >= 0xE0U && c <= 0xEFU)
        {
            more = 2U;
            lo = (c == 0xE0U) ? 0xA0U : lo;
            hi = (c == 0xEDU) ? 0x9FU : hi;
        }
        else if (c >= 0xF0U && c <= 0xF4U)
        {
            more = 3U;
            lo = (c == 0xF0U) ? 0x90U : lo;
            hi = (c == 0xF4U) ? 0x8FU : hi;
        }
        else if (c < 0x20U || c >= 0x80U)
        {
            return false;
        }
        for (; more > 0U; more--, p++)
        {
            if (*p < lo || *p > hi)
            {
                return false;
            }
            lo = 0x80U;
            hi = 0xBFU;
        }
    }
    return true;
}

static int prov_hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* hex to bytes and a NUL; false on an odd length, another character or a zero byte. out holds
 * strlen(hex) / 2 + 1 bytes */
static bool prov_hex_decode(const char *hex, char *out)
{
    for (; hex[0] != '\0'; hex += 2)
    {
        int hi = prov_hex_digit(hex[0]);
        int lo = (hi < 0) ? -1 : prov_hex_digit(hex[1]);
        if (lo < 0 || (hi | lo) == 0)
        {
            return false;
        }
        *out++ = (char)((hi << 4) | lo);
    }
    *out = '\0';
    return true;
}

static uint8_t prov_auth_from_vendor(wifi_auth_mode_t mode)
{
    switch (mode)
    {
        case WIFI_AUTH_OPEN:            return PROV_AUTH_OPEN;
        case WIFI_AUTH_WEP:             return PROV_AUTH_WEP;
        case WIFI_AUTH_WPA_PSK:         return PROV_AUTH_WPA_PSK;
        case WIFI_AUTH_WPA2_PSK:        return PROV_AUTH_WPA2_PSK;
        case WIFI_AUTH_WPA_WPA2_PSK:    return PROV_AUTH_WPA_WPA2_PSK;
        case WIFI_AUTH_WPA2_ENTERPRISE: return PROV_AUTH_WPA2_ENTERPRISE;
        case WIFI_AUTH_WPA3_PSK:        return PROV_AUTH_WPA3_PSK;
        case WIFI_AUTH_WPA2_WPA3_PSK:   return PROV_AUTH_WPA2_WPA3_PSK;
        default:                        return PROV_AUTH_OTHER;
    }
}

/* The station joins WPA2-PSK networks only (wpa2_client.c, review decision 9) */
static bool prov_auth_is_supported(uint8_t auth_mode)
{
    return (auth_mode == PROV_AUTH_WPA2_PSK) || (auth_mode == PROV_AUTH_WPA_WPA2_PSK) ||
           (auth_mode == PROV_AUTH_WPA2_WPA3_PSK);
}

/* Fills the portal list from the last scan: hidden networks dropped, one entry per SSID (strongest) */
static void prov_load_scan_records(void)
{
    uint16_t rec_count = 0U;
    const wifi_ap_record_t *recs = wifi_get_scan_records(&rec_count);
    s_prov_scan_count = 0U;
    for (uint16_t i = 0U; i < rec_count; i++)
    {
        const char *ssid = (const char *)recs[i].ssid;
        if (ssid[0] == '\0')
        {
            continue;
        }
        wifi_scan_item_t *item = NULL;
        for (uint16_t j = 0U; j < s_prov_scan_count; j++)
        {
            if (strcmp(s_prov_scan_items[j].ssid, ssid) == 0)
            {
                item = &s_prov_scan_items[j];
                break;
            }
        }
        if (item != NULL && item->rssi >= recs[i].rssi)
        {
            continue;
        }
        if (item == NULL)
        {
            if (s_prov_scan_count >= PROVISIONING_MAX_SCAN_APS)
            {
                continue;
            }
            item = &s_prov_scan_items[s_prov_scan_count++];
            prov_safe_copy(item->ssid, sizeof(item->ssid), ssid);
        }
        item->rssi = recs[i].rssi;
        item->channel = recs[i].primary;
        item->auth_mode = prov_auth_from_vendor(recs[i].authmode);
        memcpy(item->bssid, recs[i].bssid, sizeof(item->bssid));
    }
    s_prov_telemetry.ap_count = s_prov_scan_count;
}

/* ========================================================================= */
/* Core Subsystem Lifecycle & Configuration Management                       */
/* ========================================================================= */

provisioning_status_t provisioning_init(void)
{
    memset(&s_prov_creds, 0, sizeof(s_prov_creds));
    memset(&s_prov_telemetry, 0, sizeof(s_prov_telemetry));
    memset(s_prov_scan_items, 0, sizeof(s_prov_scan_items));
    s_prov_scan_count = 0U;

    /* Register HTTP provisioning routes */
    http_route_register("/setup", HTTP_METHOD_GET, provisioning_http_handler_setup);
    http_route_register("/api/wifi/scan", HTTP_METHOD_GET, provisioning_http_handler_scan);
    http_route_register("/api/wifi/scan", HTTP_METHOD_POST, provisioning_http_handler_rescan);
    http_route_register("/api/wifi/configure", HTTP_METHOD_POST, provisioning_http_handler_configure);
    http_route_register("/api/wifi/status", HTTP_METHOD_GET, provisioning_http_handler_status);
    http_route_register("/api/wifi/credentials", HTTP_METHOD_GET, provisioning_http_handler_credentials);

    /* A re-init (do-test) must not drop a join in progress */
    if (!s_prov_initialized)
    {
        memset(&s_prov_join, 0, sizeof(s_prov_join));
        s_prov_join.state = PROV_JOIN_IDLE;
        s_prov_join.retry_delay_us = WIFI_LINK_RETRY_MIN_US;
    }

    s_prov_initialized = true;
    return provisioning_reload_credentials();
}

/* Re-reads the saved credentials from NVS into the in-RAM state */
provisioning_status_t provisioning_reload_credentials(void)
{
    memset(&s_prov_creds, 0, sizeof(s_prov_creds));
    char saved_ssid[PROVISIONING_MAX_SSID_LEN + 1U];
    memset(saved_ssid, 0, sizeof(saved_ssid));
    if (nvs_get_str(PROV_NVS_KEY_SSID, saved_ssid, sizeof(saved_ssid)) == NVS_OK && saved_ssid[0] != '\0')
    {
        prov_safe_copy(s_prov_creds.ssid, sizeof(s_prov_creds.ssid), saved_ssid);
        nvs_get_str(PROV_NVS_KEY_PASS, s_prov_creds.passphrase, sizeof(s_prov_creds.passphrase));
        s_prov_creds.provisioned = true;
        s_prov_state = PROV_STATE_PROVISIONED;
        s_prov_telemetry.has_saved_credentials = true;
        prov_safe_copy(s_prov_telemetry.active_ssid, sizeof(s_prov_telemetry.active_ssid), saved_ssid);
    }
    else
    {
        s_prov_creds.provisioned = false;
        s_prov_state = PROV_STATE_UNPROVISIONED;
        s_prov_telemetry.has_saved_credentials = false;
        s_prov_telemetry.active_ssid[0] = '\0';
    }

    s_prov_telemetry.state = s_prov_state;
    return PROV_OK;
}

provisioning_status_t provisioning_start(void)
{
    if (!s_prov_initialized)
    {
        provisioning_init();
    }
    if (s_prov_state == PROV_STATE_ERROR)
    {
        s_prov_state = s_prov_creds.provisioned ? PROV_STATE_PROVISIONED : PROV_STATE_UNPROVISIONED;
    }
    s_prov_telemetry.state = s_prov_state;
    return PROV_OK;
}

provisioning_status_t provisioning_stop(void)
{
    if (!s_prov_initialized)
    {
        return PROV_OK;
    }
    s_prov_state = s_prov_creds.provisioned ? PROV_STATE_PROVISIONED : PROV_STATE_UNPROVISIONED;
    s_prov_telemetry.state = s_prov_state;
    return PROV_OK;
}

provisioning_state_t provisioning_get_state(void)
{
    return s_prov_state;
}

/* ========================================================================= */
/* Credential Persistence & Validation                                       */
/* ========================================================================= */

provisioning_status_t provisioning_set_credentials(const char *ssid, const char *passphrase)
{
    if (!s_prov_initialized)
    {
        provisioning_init();
    }

    s_prov_telemetry.configs_received++;

    if (ssid == NULL || ssid[0] == '\0')
    {
        s_prov_telemetry.configs_rejected++;
        return PROV_ERR_SSID_EMPTY;
    }

    size_t slen = strlen(ssid);
    if (slen > PROVISIONING_MAX_SSID_LEN)
    {
        s_prov_telemetry.configs_rejected++;
        return PROV_ERR_INVALID_ARG;
    }

    size_t plen = (passphrase != NULL) ? strlen(passphrase) : 0U;
    if (plen > 0U && plen < PROVISIONING_MIN_PASS_LEN)
    {
        s_prov_telemetry.configs_rejected++;
        return PROV_ERR_PASS_TOO_SHORT;
    }
    if (plen > PROVISIONING_MAX_PASSPHRASE_LEN)
    {
        s_prov_telemetry.configs_rejected++;
        return PROV_ERR_INVALID_ARG;
    }

    s_prov_state = PROV_STATE_CONFIGURING;
    s_prov_telemetry.state = s_prov_state;

    /* Write to NVS; the old SSID is put back if the passphrase cannot follow it */
    char old_ssid[PROVISIONING_MAX_SSID_LEN + 1U];
    bool had_ssid = nvs_get_str(PROV_NVS_KEY_SSID, old_ssid, sizeof(old_ssid)) == NVS_OK;
    if (nvs_set_str(PROV_NVS_KEY_SSID, ssid) != NVS_OK)
    {
        s_prov_state = PROV_STATE_ERROR;
        s_prov_telemetry.state = s_prov_state;
        s_prov_telemetry.configs_rejected++;
        return PROV_ERR_NVS_FAIL;
    }

    if (plen > 0U)
    {
        if (nvs_set_str(PROV_NVS_KEY_PASS, passphrase) != NVS_OK)
        {
            if (had_ssid)
            {
                (void)nvs_set_str(PROV_NVS_KEY_SSID, old_ssid);
            }
            else
            {
                (void)nvs_erase_key(PROV_NVS_KEY_SSID);
            }
            s_prov_state = PROV_STATE_ERROR;
            s_prov_telemetry.state = s_prov_state;
            s_prov_telemetry.configs_rejected++;
            return PROV_ERR_NVS_FAIL;
        }
    }
    else
    {
        nvs_erase_key(PROV_NVS_KEY_PASS);
    }

    nvs_set_u32(PROV_NVS_KEY_PROV, 1U);

    /* Update in-memory state */
    memset(&s_prov_creds, 0, sizeof(s_prov_creds));
    prov_safe_copy(s_prov_creds.ssid, sizeof(s_prov_creds.ssid), ssid);
    if (plen > 0U)
    {
        prov_safe_copy(s_prov_creds.passphrase, sizeof(s_prov_creds.passphrase), passphrase);
    }
    s_prov_creds.provisioned = true;
    s_prov_join.unproven = false;

    s_prov_state = PROV_STATE_CONFIGURED;
    s_prov_telemetry.state = s_prov_state;
    s_prov_telemetry.configs_valid++;
    s_prov_telemetry.has_saved_credentials = true;
    prov_safe_copy(s_prov_telemetry.active_ssid, sizeof(s_prov_telemetry.active_ssid), ssid);

    return PROV_OK;
}

provisioning_status_t provisioning_get_credentials(wifi_credentials_t *out_creds)
{
    if (out_creds == NULL)
    {
        return PROV_ERR_INVALID_ARG;
    }
    if (!s_prov_initialized)
    {
        provisioning_init();
    }
    *out_creds = s_prov_creds;
    if (!s_prov_creds.provisioned)
    {
        return PROV_ERR_NOT_FOUND;
    }
    return PROV_OK;
}

provisioning_status_t provisioning_clear_credentials(void)
{
    if (!s_prov_initialized)
    {
        provisioning_init();
    }

    nvs_erase_key(PROV_NVS_KEY_SSID);
    nvs_erase_key(PROV_NVS_KEY_PASS);
    nvs_erase_key(PROV_NVS_KEY_PROV);

    memset(&s_prov_creds, 0, sizeof(s_prov_creds));
    s_prov_creds.provisioned = false;
    s_prov_join.unproven = false;
    wpa2_client_forget_pmk();

    s_prov_state = PROV_STATE_UNPROVISIONED;
    s_prov_telemetry.state = s_prov_state;
    s_prov_telemetry.has_saved_credentials = false;
    s_prov_telemetry.active_ssid[0] = '\0';

    return PROV_OK;
}

bool provisioning_has_credentials(void)
{
    if (!s_prov_initialized)
    {
        provisioning_init();
    }
    return s_prov_creds.provisioned;
}

/* ========================================================================= */
/* Station Join & Portal Hand-Over (REV-29)                                  */
/* ========================================================================= */

/* Queues a join with the current credentials; the link cache and DHCP lease are kept */
static provisioning_status_t prov_join_begin(bool keep_ap)
{
    if (!s_prov_initialized)
    {
        provisioning_init();
    }
    if (!s_prov_creds.provisioned)
    {
        return PROV_ERR_NOT_FOUND;
    }
    s_prov_join.state = PROV_JOIN_PENDING;
    s_prov_join.keep_ap = keep_ap && wifi_is_ap_active();
    s_prov_join.next_event_us = 0U;
    s_prov_join.last_reason = 0U;
    s_prov_join.attempts = 0U;
    s_prov_join.retry_delay_us = WIFI_LINK_RETRY_MIN_US;
    s_prov_join.fast_path = false;
    return PROV_OK;
}

provisioning_status_t provisioning_request_join(bool keep_ap)
{
    provisioning_status_t st = prov_join_begin(keep_ap);
    if (st != PROV_OK)
    {
        return st;
    }
    /* New or re-checked credentials: find the AP by scanning again, and start DHCP with DISCOVER
     * (a lease from another network would only be refused) */
    wifi_link_forget();
    dhcp_client_forget();
    memset(&s_prov_dead, 0, sizeof(s_prov_dead));
    return PROV_OK;
}

void provisioning_restore_join(prov_join_state_t saved_state)
{
    if (saved_state == PROV_JOIN_IDLE || saved_state == PROV_JOIN_FAILED)
    {
        s_prov_join.state = saved_state;
        s_prov_join.keep_ap = false;
        s_prov_join.unproven = false;
    }
    else
    {
        /* The suite tore the link down: rejoin with the restored credentials */
        s_prov_join.unproven = false;
        (void)provisioning_request_join(false);
    }
}

/* NVS commit gate (REV-16): a sector erase keeps interrupts off for ~25 ms, so it waits while a
 * join is requested, associating/handshaking, or handing the IP stack over */
bool provisioning_join_busy(void)
{
    return s_prov_join.state == PROV_JOIN_PENDING || s_prov_join.state == PROV_JOIN_JOINING ||
           s_prov_join.state == PROV_JOIN_HANDOVER;
}

/* Drops a join that has not started yet (pending or waiting to retry) */
void provisioning_cancel_join(void)
{
    if (s_prov_join.state == PROV_JOIN_PENDING || s_prov_join.state == PROV_JOIN_RETRY_WAIT)
    {
        s_prov_join.state = PROV_JOIN_IDLE;
        prov_rollback_unproven();
    }
}

/* Portal credentials that never joined are not kept: the previous ones come back, else none.
 * Otherwise a provisioned board would retry them forever without a setup SoftAP. */
static void prov_rollback_unproven(void)
{
    if (!s_prov_join.unproven)
    {
        return;
    }
    s_prov_join.unproven = false;
    if (s_prov_prev.provisioned)
    {
        (void)provisioning_set_credentials(s_prov_prev.ssid, s_prov_prev.passphrase);
        s_prov_setup.restored++;
    }
    else
    {
        (void)provisioning_clear_credentials();
    }
}

bool provisioning_seed_from_config(const char *ssid, const char *passphrase)
{
    if (ssid == NULL || ssid[0] == '\0' || provisioning_has_credentials())
    {
        return false;
    }
    char seeded[PROVISIONING_MAX_SSID_LEN + 1U];
    memset(seeded, 0, sizeof(seeded));
    if (nvs_get_str(PROV_NVS_KEY_SEED, seeded, sizeof(seeded)) == NVS_OK && strcmp(seeded, ssid) == 0)
    {
        return false;
    }
    if (provisioning_set_credentials(ssid, passphrase) != PROV_OK)
    {
        return false;
    }
    (void)nvs_set_str(PROV_NVS_KEY_SEED, ssid);
    return true;
}

void provisioning_boot(void)
{
    /* First boot of an image built with STA_SSID/STA_PASSPHRASE in .config */
    if (provisioning_seed_from_config(CONFIG_WIFI_STA_SSID, CONFIG_WIFI_STA_PASSPHRASE))
    {
#if defined(__riscv)
        console_puts("[PROV] Wi-Fi credentials seeded from the build configuration\r\n");
#endif
    }
    if (provisioning_has_credentials())
    {
        /* Provisioned: never start the SoftAP, also not when the router is away (review 7.2) */
        (void)provisioning_request_join(false);
    }
#if CONFIG_WIFI_AUTO_START_AP
    else
    {
        /* Scan before the SoftAP is up: the portal list is ready and no client is disturbed */
        (void)provisioning_start_scan();
        if (wifi_start_ap(CONFIG_WIFI_AP_SSID, NULL, CONFIG_WIFI_AP_CHANNEL) != WIFI_OK)
        {
#if defined(__riscv)
            console_puts("[PROV] No setup SoftAP: configure over the serial console (prov set)\r\n");
#endif
        }
    }
#endif
}

/* Waits the current backoff (with jitter, HW RNG) before the next STA-only attempt */
static void prov_join_schedule_retry(uint64_t now_us)
{
    uint32_t rand32 = hw_rng_u32();
    s_prov_join.state = PROV_JOIN_RETRY_WAIT;
    s_prov_join.next_event_us = now_us + wifi_link_jitter_us(s_prov_join.retry_delay_us, rand32);
}

/* The STA joined: remember the AP for fast reconnects, reset the backoff */
static void prov_join_succeeded(void)
{
    uint8_t bssid[WIFI_LINK_BSSID_LEN];
    if (wifi_sta_get_bssid(bssid) == WIFI_OK)
    {
        wifi_link_on_connected(bssid, wifi_sta_get_channel());
    }
    s_prov_join.unproven = false;
    s_prov_replaced_joined = false;
    s_prov_join.retry_delay_us = WIFI_LINK_RETRY_MIN_US;
}

/* A link that worked was lost: rejoin after the backoff, cached AP first (REV-12) */
static void prov_join_link_lost(uint64_t now_us)
{
    s_prov_join.last_reason = wifi_get_sta_last_disconnect_reason();
    s_prov_join_disc_base = wifi_get_sta_disconnect_count();
    s_prov_join.wpa2_fail = (uint8_t)WPA2_FAIL_NONE;
    s_prov_join.link_losses++;
    prov_join_schedule_retry(now_us);
    s_prov_join.retry_delay_us = wifi_link_next_backoff_us(s_prov_join.retry_delay_us);
}

/* The station has joined: its link has PROV_DEAD_SILENCE_US to show a sign of life */
static void prov_dead_online(uint64_t now_us)
{
    s_prov_dead.online_us = now_us;
    s_prov_dead.checked_us = now_us;
    s_prov_dead.asked_us = now_us - PROV_DEAD_PROVE_US;   /* ask with the first address */
    net_telemetry_t net;
    (void)net_get_telemetry(&net);
    s_prov_dead.rx_group = net.sta_rx_group;              /* what came before the join does not count */
    if (s_prov_dead.rejoins == 0U)
    {
        s_prov_dead.life_us = now_us;
    }
}

/*
 * True when the AP still holds the association but nothing passes any more, or DHCP gets no answer and
 * we have no address. Silence alone proves nothing (quiet network, a gateway that answers no ARP), so
 * with an address the gateway must have answered before, and every host we can ask must be silent now.
 * An address set by hand would not survive the rejoin: such a link is left alone.
 *
 * Restarts the board only when rejoining does not help either, for an hour, although this network has
 * served us since the boot, and not even a broadcast arrives: then the driver may be stuck. The
 * restart forgets who has answered, so another one needs a network that worked again in between: a
 * router that stays off, or a network without DHCP, costs at most one.
 */
static bool prov_link_dead(uint64_t now_us)
{
    prov_dead_t *d = &s_prov_dead;
    if (now_us - d->checked_us < PROV_DEAD_CHECK_US)
    {
        return false;
    }
    d->checked_us = now_us;

    net_telemetry_t net;
    net_config_t cfg;
    dhcp_client_telemetry_t dhcp;
    (void)net_get_telemetry(&net);
    (void)net_get_config(&cfg);
    (void)dhcp_client_get_telemetry(&dhcp);
    bool leased = cfg.ip != 0U && (dhcp.state == DHCP_CLIENT_STATE_BOUND || dhcp.state == DHCP_CLIENT_STATE_RENEWING ||
                                   dhcp.state == DHCP_CLIENT_STATE_REBINDING);
    bool asking = dhcp.state == DHCP_CLIENT_STATE_REBOOTING ||
                  (cfg.ip == 0U && (dhcp.state == DHCP_CLIENT_STATE_DISCOVERING ||
                                    dhcp.state == DHCP_CLIENT_STATE_REQUESTING));

    uint32_t dhcp_answers = dhcp.offers_received + dhcp.acks_received + dhcp.naks_received;
    bool gateway_answered = net.gateway_replies != d->gateway_replies;
    bool dhcp_answered = dhcp_answers != d->dhcp_answers;
    bool reached = dhcp_answered || net.sta_rx_unicast != d->rx_unicast;
    d->moved = d->moved || net.sta_rx_group != d->rx_group;
    d->served = d->served || gateway_answered || dhcp_answered;
    d->gateway_replies = net.gateway_replies;
    d->dhcp_answers = dhcp_answers;
    d->rx_unicast = net.sta_rx_unicast;
    d->rx_group = net.sta_rx_group;
    if (gateway_answered)
    {
        d->gateway = cfg.gateway;
        d->asked = 0U;
    }
    else if (reached && d->asked >= PROV_DEAD_GATEWAY_MISSES)
    {
        d->gateway = 0U;   /* it is the gateway, not the link */
    }
    if (reached || (!leased && !asking))
    {
        d->life_us = now_us;
        d->rejoins = 0U;
    }

    bool missed = leased && d->gateway != 0U && d->gateway == cfg.gateway;
    uint64_t silent_us = now_us - d->life_us;
    if (leased && (!missed || silent_us >= PROV_DEAD_IDLE_US) &&
        now_us - d->asked_us >= (missed ? PROV_DEAD_PROBE_US : PROV_DEAD_PROVE_US))
    {
        d->asked_us = now_us;
        d->asked = (uint8_t)((d->asked < UINT8_MAX) ? (d->asked + 1U) : UINT8_MAX);
        net_probe_link();
    }
    if (!(asking && cfg.ip == 0U) && !(missed && d->asked >= PROV_DEAD_MIN_PROBES))
    {
        return false;
    }

    if (d->rejoins >= PROV_DEAD_RESTART_REJOINS && d->served && !d->moved &&
        silent_us >= PROV_DEAD_RESTART_US && now_us - d->online_us >= PROV_DEAD_SILENCE_US)
    {
        d->served = false;
        wifi_os_adapter_restart("joined, but nothing arrives");
    }

    uint64_t wait_us = PROV_DEAD_SILENCE_US;
    for (uint32_t i = 0U; i < d->rejoins && wait_us < PROV_DEAD_WAIT_MAX_US; i++)
    {
        wait_us *= 2ULL;
    }
    wait_us = (wait_us < PROV_DEAD_WAIT_MAX_US) ? wait_us : PROV_DEAD_WAIT_MAX_US;
    return now_us - ((d->rejoins == 0U) ? d->life_us : d->online_us) >= wait_us;
}

/* Leaves the dead link and joins again, any AP of the network; the address stays in use */
static void prov_join_leave_dead(uint64_t now_us)
{
    console_puts("[PROV] No sign of life on the Wi-Fi link: joining again\r\n");
    if (s_prov_dead.rejoins == 0U)
    {
        s_prov_dead.moved = false;
    }
    if (s_prov_dead.rejoins < UINT8_MAX)
    {
        s_prov_dead.rejoins++;
    }
    for (uint32_t i = 0U; i < WIFI_LINK_FAST_ATTEMPTS; i++)
    {
        wifi_link_on_attempt_failed(true);
    }
    dhcp_client_hold_lease();
    (void)wifi_sta_end_attempt();
    prov_join_link_lost(now_us);
    s_prov_join.last_reason = 0U;
    s_prov_join.dead_rejoins++;
}

/* Ends a failed attempt: a portal join gives up (SoftAP stays), a STA-only join retries with backoff */
static void prov_join_attempt_failed(uint64_t now_us, uint16_t reason)
{
    wpa2_telemetry_t wtel;
    s_prov_join.last_reason = reason;
    s_prov_join.wpa2_fail = (wpa2_client_get_telemetry(&wtel) == WPA2_OK) ? (uint8_t)wtel.last_fail
                                                                          : (uint8_t)WPA2_FAIL_NONE;
    bool keep_ap = s_prov_join.keep_ap;
    if (keep_ap)
    {
        (void)wifi_sta_abort_keep_ap();
    }
    prov_rollback_unproven();
    if (keep_ap || !s_prov_creds.provisioned)
    {
        s_prov_join.state = PROV_JOIN_FAILED;
        /* The SoftAP must not stay for ever while working credentials go unused: from here on it
         * closes like setup mode, which rejoins them */
        if (s_prov_replaced_joined && !s_prov_setup.active)
        {
            prov_setup_start(now_us);
        }
        s_prov_replaced_joined = false;
        /* Setup mode: the idle time to try again starts now */
        s_prov_setup.idle_since_us = now_us;
        return;
    }
    s_prov_dead.moved = true;
    wifi_link_on_attempt_failed(s_prov_join.fast_path);
    /* We own the retries: stop the blob's own (re)association attempts until the backoff ends (O-31) */
    (void)wifi_sta_end_attempt();
    prov_join_schedule_retry(now_us);
    s_prov_join.retry_delay_us = wifi_link_next_backoff_us(s_prov_join.retry_delay_us);
}

/* The supplicant gave up on this attempt (e.g. no message 3: wrong passphrase). The blob keeps
 * retrying by itself (other nodes of a mesh) without a disconnect event, so check it directly. */
static bool prov_supplicant_failed(void)
{
    wpa2_telemetry_t wtel;
    /* A failed M4 transmission is not a verdict: the AP sends M3 again, else the join times out */
    return (wpa2_client_get_telemetry(&wtel) == WPA2_OK) && (wtel.last_fail != WPA2_FAIL_NONE) &&
           (wtel.last_fail != WPA2_FAIL_M4_TX);
}

/* Channel of the SSID in the last scan (0: unknown, the blob scans all channels) */
static uint8_t prov_scan_channel_of(const char *ssid)
{
    for (uint16_t i = 0U; i < s_prov_scan_count; i++)
    {
        if (strcmp(s_prov_scan_items[i].ssid, ssid) == 0)
        {
            return s_prov_scan_items[i].channel;
        }
    }
    return 0U;
}

/* ========================================================================= */
/* Setup Mode: Button-Started SoftAP (REV-15)                                */
/* ========================================================================= */

static bool prov_portal_join_in_flight(void)
{
    return s_prov_join.keep_ap && (s_prov_join.state == PROV_JOIN_PENDING ||
                                   s_prov_join.state == PROV_JOIN_JOINING ||
                                   s_prov_join.state == PROV_JOIN_HANDOVER);
}

static void prov_setup_end(prov_setup_end_t why)
{
    s_prov_setup.active = false;
    s_prov_setup.last_end = why;
}

/* Arms the timeouts that close the SoftAP and rejoin the saved network */
static void prov_setup_start(uint64_t now_us)
{
    s_prov_setup.active = true;
    s_prov_setup.started_us = now_us;
    s_prov_setup.idle_since_us = now_us;
    s_prov_setup.last_end = PROV_SETUP_END_NONE;
}

provisioning_status_t provisioning_setup_open(uint64_t now_us)
{
    if (!s_prov_initialized)
    {
        provisioning_init();
    }
    if (s_prov_setup.active || wifi_is_ap_active())
    {
        return PROV_OK;
    }
    console_puts("[PROV] Setup mode: station paused, setup SoftAP on\r\n");
    prov_rollback_unproven();
    /* No STA retries while the SoftAP is up: their scans would take the radio off its channel.
     * The lease and the cached AP stay for the rejoin afterwards (INIT-REBOOT, fast path). */
    s_prov_join.state = PROV_JOIN_IDLE;
    s_prov_join.keep_ap = false;
    dhcp_client_stop();
    /* Scan before the SoftAP is up, like the unprovisioned boot: the portal list is ready */
    (void)provisioning_start_scan();
    if (wifi_start_ap(CONFIG_WIFI_AP_SSID, NULL, CONFIG_WIFI_AP_CHANNEL) != WIFI_OK)
    {
        console_puts("[PROV] Setup mode not opened: the SoftAP did not start\r\n");
        (void)prov_join_begin(false);   /* back to the saved network */
        return PROV_ERR_WIFI;
    }
    prov_setup_start(now_us);
    s_prov_setup.opened++;
    (void)net_set_ip(NET_DEFAULT_IP, NET_DEFAULT_NETMASK, NET_DEFAULT_GATEWAY);
    return PROV_OK;
}

provisioning_status_t provisioning_setup_close(prov_setup_end_t why)
{
    if (!s_prov_setup.active)
    {
        return PROV_ERR_NOT_FOUND;
    }
    prov_setup_end(why);
    console_puts("[PROV] Setup mode closed (");
    console_puts(provisioning_setup_end_str(why));
    console_puts("): setup SoftAP off\r\n");
    if (wifi_is_ap_active())
    {
        (void)wifi_stop_ap();
        (void)net_set_ip(0U, 0U, 0U);
    }
    /* Back to the saved network; a board without credentials stays off the air (no SoftAP),
     * the next long press opens setup again */
    prov_rollback_unproven();
    (void)prov_join_begin(false);
    return PROV_OK;
}

void provisioning_on_setup_button(uint64_t now_us)
{
    if (s_prov_setup.active)
    {
        (void)provisioning_setup_close(PROV_SETUP_END_REQUEST);
    }
    else if (wifi_is_ap_active())
    {
        console_puts("[PROV] Setup button: the setup SoftAP is already on\r\n");
    }
    else
    {
        (void)provisioning_setup_open(now_us);
    }
}

static void prov_setup_tick(uint64_t now_us)
{
    if (!s_prov_setup.active)
    {
        return;
    }
    if (s_prov_join.state == PROV_JOIN_ONLINE && !wifi_is_ap_active())
    {
        /* Portal join done: the hand-over already took the SoftAP down */
        prov_setup_end(PROV_SETUP_END_JOINED);
        console_puts("[PROV] Setup mode closed (joined)\r\n");
        return;
    }
    /* A connected client or a portal join counts as use: after a failed join the user gets the
     * whole idle time to try again */
    if (wifi_get_ap_station_count() > 0U || prov_portal_join_in_flight())
    {
        s_prov_setup.idle_since_us = now_us;
    }
    if (prov_portal_join_in_flight())
    {
        return;
    }
    if ((now_us - s_prov_setup.started_us) >= PROV_SETUP_MAX_US)
    {
        (void)provisioning_setup_close(PROV_SETUP_END_MAX);
    }
    else if ((now_us - s_prov_setup.idle_since_us) >= PROV_SETUP_IDLE_TIMEOUT_US)
    {
        (void)provisioning_setup_close(PROV_SETUP_END_IDLE);
    }
}

provisioning_status_t provisioning_get_setup(prov_setup_info_t *out_info)
{
    if (out_info == NULL)
    {
        return PROV_ERR_INVALID_ARG;
    }
    *out_info = s_prov_setup;
    return PROV_OK;
}

uint32_t provisioning_setup_secs_left(uint64_t now_us)
{
    if (!s_prov_setup.active)
    {
        return 0U;
    }
    uint64_t idle_end = s_prov_setup.idle_since_us + PROV_SETUP_IDLE_TIMEOUT_US;
    uint64_t max_end = s_prov_setup.started_us + PROV_SETUP_MAX_US;
    uint64_t end = (idle_end < max_end) ? idle_end : max_end;
    return (end > now_us) ? (uint32_t)((end - now_us) / PROV_US_PER_SECOND) : 0U;
}

const char *provisioning_setup_end_str(prov_setup_end_t why)
{
    switch (why)
    {
        case PROV_SETUP_END_IDLE:    return "idle timeout";
        case PROV_SETUP_END_MAX:     return "maximum time";
        case PROV_SETUP_END_REQUEST: return "requested";
        case PROV_SETUP_END_JOINED:  return "joined";
        default:                     return "-";
    }
}

void provisioning_tick(uint64_t now_us)
{
    bool disconnected = (wifi_get_sta_disconnect_count() != s_prov_join_disc_base);

    /* A portal rescan blocks for a few seconds; never while a join is in flight */
    if (s_prov_scan_requested && s_prov_join.state != PROV_JOIN_PENDING &&
        s_prov_join.state != PROV_JOIN_JOINING && s_prov_join.state != PROV_JOIN_HANDOVER)
    {
        s_prov_scan_requested = false;
        /* Asked for again too soon (each scan blocks the main loop): the last result has to do */
        if (now_us >= s_prov_scan_allowed_us)
        {
            s_prov_scan_allowed_us = now_us + PROV_SCAN_MIN_INTERVAL_US;
            (void)provisioning_start_scan();
        }
    }

    switch (s_prov_join.state)
    {
        case PROV_JOIN_PENDING:
        {
            /* Portal: the save reply is still on its way (TCP has no retransmission yet, REV-13) */
            if (s_prov_join.keep_ap && s_prov_join.next_event_us == 0U)
            {
                s_prov_join.next_event_us = now_us + PROV_PORTAL_JOIN_DELAY_US;
                break;
            }
            if (now_us < s_prov_join.next_event_us)
            {
                break;
            }
            s_prov_join.attempts++;
            s_prov_join.state = PROV_JOIN_JOINING;
            s_prov_join.next_event_us = now_us + PROV_JOIN_TIMEOUT_US;
            /* PBKDF2 runs here on the first join with these credentials (seconds; counts against the
             * join timeout); reconnects reuse the cached PMK */
            /* Portal joins use the channel from the scan: the SoftAP leaves its channel only briefly.
             * STA-only joins try the AP we were last on first, then scan all channels (REV-12) */
            uint8_t channel = 0U;
            uint8_t bssid[WIFI_LINK_BSSID_LEN];
            s_prov_join.fast_path = false;
            if (s_prov_join.keep_ap)
            {
                channel = prov_scan_channel_of(s_prov_creds.ssid);
            }
            else
            {
                s_prov_join.fast_path = wifi_link_next_target(bssid, &channel);
            }
            wpa2_status_t wst = wpa2_client_join(s_prov_creds.ssid, s_prov_creds.passphrase, channel,
                                                 s_prov_join.fast_path ? bssid : NULL, s_prov_join.keep_ap);
            /* Counted after the join call: leaving a previous association posts a disconnect */
            s_prov_join_disc_base = wifi_get_sta_disconnect_count();
            if (wst != WPA2_OK)
            {
                prov_join_attempt_failed(now_us, 0U);
            }
            break;
        }
        case PROV_JOIN_JOINING:
            if (disconnected || prov_supplicant_failed())
            {
                prov_join_attempt_failed(now_us, wifi_get_sta_last_disconnect_reason());
            }
            else if (wifi_is_sta_connected())
            {
                prov_join_succeeded();
                if (s_prov_join.keep_ap)
                {
                    s_prov_join.state = PROV_JOIN_HANDOVER;
                    s_prov_join.next_event_us = now_us + PROV_HANDOVER_DELAY_US;
                }
                else
                {
                    s_prov_join.state = PROV_JOIN_ONLINE;
                    prov_dead_online(now_us);
                }
            }
            else if (now_us >= s_prov_join.next_event_us)
            {
                prov_join_attempt_failed(now_us, 0U);
            }
            break;
        case PROV_JOIN_HANDOVER:
            if (disconnected)
            {
                /* The credentials are proven, so this is no failed join: stop the blob's own attempts
                 * (they take the radio off the SoftAP's channel) and leave the portal its time */
                s_prov_join_disc_base = wifi_get_sta_disconnect_count();
                (void)wifi_sta_abort_keep_ap();
            }
            if (now_us >= s_prov_join.next_event_us)
            {
                s_prov_join.keep_ap = false;
                if (wifi_is_sta_connected() && wifi_sta_take_over() == WIFI_OK)
                {
                    s_prov_join.state = PROV_JOIN_ONLINE;
                    prov_dead_online(now_us);
                    break;
                }
                /* The SoftAP goes all the same, and the saved network is retried as after a boot */
                if (wifi_is_ap_active())
                {
                    (void)wifi_stop_ap();
                    (void)net_set_ip(0U, 0U, 0U);
                }
                if (s_prov_setup.active)
                {
                    prov_setup_end(PROV_SETUP_END_JOINED);
                }
                prov_join_link_lost(now_us);
            }
            break;
        case PROV_JOIN_ONLINE:
            if (disconnected)
            {
                /* Never a reboot and never the SoftAP (review 7.1) */
                s_prov_dead.moved = true;
                prov_join_link_lost(now_us);
            }
            else if (prov_link_dead(now_us))
            {
                prov_join_leave_dead(now_us);
            }
            break;
        case PROV_JOIN_RETRY_WAIT:
            if (now_us >= s_prov_join.next_event_us)
            {
                s_prov_join.state = PROV_JOIN_PENDING;
            }
            break;
        default:
            break;
    }

    prov_setup_tick(now_us);
}

provisioning_status_t provisioning_get_join(prov_join_info_t *out_info)
{
    if (out_info == NULL)
    {
        return PROV_ERR_INVALID_ARG;
    }
    *out_info = s_prov_join;
    return PROV_OK;
}

const char *provisioning_join_state_to_str(prov_join_state_t state)
{
    switch (state)
    {
        case PROV_JOIN_IDLE:       return "idle";
        case PROV_JOIN_PENDING:    return "pending";
        case PROV_JOIN_JOINING:    return "joining";
        case PROV_JOIN_HANDOVER:   return "connected";
        case PROV_JOIN_ONLINE:     return "online";
        case PROV_JOIN_RETRY_WAIT: return "retrying";
        case PROV_JOIN_FAILED:     return "failed";
        default:                   return "unknown";
    }
}

const char *provisioning_join_failure_str(const prov_join_info_t *info)
{
    if (info == NULL)
    {
        return "";
    }
    switch ((wpa2_fail_t)info->wpa2_fail)
    {
        case WPA2_FAIL_NO_M3:
            return "The network rejected the password";
        case WPA2_FAIL_UNSUPPORTED_SECURITY:
            return "Network security not supported (WPA2-PSK needed)";
        case WPA2_FAIL_NONE:
            return provisioning_reason_hint(info->last_reason);
        default:
            return wpa2_fail_to_str((wpa2_fail_t)info->wpa2_fail);
    }
}

const char *provisioning_reason_hint(uint16_t reason)
{
    switch (reason)
    {
        case 0U:
            return "No answer from the network (timed out)";
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_MIC_FAILURE:
            return "The network rejected the password";
        case WIFI_REASON_NO_AP_FOUND:
            return "Network not found (out of range, or 5 GHz only)";
        case WIFI_REASON_NO_AP_FOUND_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_AUTHMODE:
        case WIFI_REASON_AKMP_INVALID:
            return "Network security not supported (WPA2-PSK needed)";
        case WIFI_REASON_BEACON_TIMEOUT:
            return "Signal lost";
        default:
            return wifi_disconnect_reason_str(reason);
    }
}

/* ========================================================================= */
/* Wi-Fi Scan Engine Integration                                             */
/* ========================================================================= */

provisioning_status_t provisioning_start_scan(void)
{
    if (!s_prov_initialized)
    {
        provisioning_init();
    }

    s_prov_telemetry.scans_initiated++;
    s_prov_state = PROV_STATE_SCANNING;
    s_prov_telemetry.state = s_prov_state;

#if defined(__riscv)
    wifi_scan(NULL, 0U, false, 200U);
#endif
    prov_load_scan_records();

    s_prov_telemetry.scans_completed++;
    s_prov_state = s_prov_creds.provisioned ? PROV_STATE_PROVISIONED : PROV_STATE_UNPROVISIONED;
    s_prov_telemetry.state = s_prov_state;

    return PROV_OK;
}

provisioning_status_t provisioning_get_scan_results(wifi_scan_item_t *out_items, uint16_t max_items, uint16_t *out_count)
{
    if (out_items == NULL || out_count == NULL || max_items == 0U)
    {
        return PROV_ERR_INVALID_ARG;
    }
    if (!s_prov_initialized)
    {
        provisioning_init();
    }

    uint16_t count = (s_prov_scan_count < max_items) ? s_prov_scan_count : max_items;
    for (uint16_t i = 0U; i < count; i++)
    {
        out_items[i] = s_prov_scan_items[i];
    }
    *out_count = count;
    return PROV_OK;
}

/* ========================================================================= */
/* Telemetry & Identity Utilities                                            */
/* ========================================================================= */

provisioning_status_t provisioning_get_telemetry(provisioning_telemetry_t *out_telemetry)
{
    if (out_telemetry == NULL)
    {
        return PROV_ERR_INVALID_ARG;
    }
    if (!s_prov_initialized)
    {
        provisioning_init();
    }
    s_prov_telemetry.state = s_prov_state;
    s_prov_telemetry.ap_count = s_prov_scan_count;
    *out_telemetry = s_prov_telemetry;
    return PROV_OK;
}

const char *provisioning_state_to_str(provisioning_state_t state)
{
    switch (state)
    {
        case PROV_STATE_UNPROVISIONED: return "UNPROVISIONED";
        case PROV_STATE_SCANNING:       return "SCANNING";
        case PROV_STATE_CONFIGURING:    return "CONFIGURING";
        case PROV_STATE_CONFIGURED:     return "CONFIGURED";
        case PROV_STATE_PROVISIONED:    return "PROVISIONED";
        case PROV_STATE_ERROR:          return "ERROR";
        default:                        return "UNKNOWN";
    }
}

const char *provisioning_auth_mode_to_str(uint8_t auth_mode)
{
    switch (auth_mode)
    {
        case PROV_AUTH_OPEN:            return "OPEN";
        case PROV_AUTH_WEP:             return "WEP";
        case PROV_AUTH_WPA_PSK:         return "WPA-PSK";
        case PROV_AUTH_WPA2_PSK:        return "WPA2-PSK";
        case PROV_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2-PSK";
        case PROV_AUTH_WPA2_ENTERPRISE: return "WPA2-ENTERPRISE";
        case PROV_AUTH_WPA3_PSK:        return "WPA3-PSK";
        case PROV_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3-PSK";
        default:                        return "UNKNOWN";
    }
}

/* ========================================================================= */
/* Flash XIP Diagnostic Visualizers (.flash.text)                            */
/* ========================================================================= */

void provisioning_print_status(void)
{
    if (!s_prov_initialized)
    {
        provisioning_init();
    }

    console_puts("========================================\r\n");
    console_puts(" SoftAP Wi-Fi Provisioning Engine\r\n");
    console_puts("========================================\r\n");
    console_puts(" State:        ");
    console_puts(provisioning_state_to_str(s_prov_state));
    console_puts("\r\n");
    console_puts(" Provisioned:  ");
    console_puts(s_prov_creds.provisioned ? "YES" : "NO");
    console_puts("\r\n");
    console_puts(" Active SSID:  ");
    if (s_prov_creds.provisioned && s_prov_creds.ssid[0] != '\0')
    {
        wifi_print_ssid(s_prov_creds.ssid);
    }
    else
    {
        console_puts("(None - Unconfigured)");
    }
    console_puts("\r\n");
    console_puts(" SoftAP SSID:  ");
    wifi_print_ssid(wifi_get_ap_ssid());
    console_puts("\r\n");
    console_puts(" SoftAP State: ");
    console_puts(wifi_is_ap_active() ? "BROADCASTING" : "STANDBY");
    console_puts("\r\n");
    char num[16];
    /* Setup mode (REV-15) */
    console_puts(" Setup Mode:   ");
    if (s_prov_setup.active)
    {
        console_puts("ON, closes in ");
        prov_u32_to_dec(provisioning_setup_secs_left(prov_now_us()), num, sizeof(num));
        console_puts(num);
        console_puts(" s, clients ");
        prov_u32_to_dec(wifi_get_ap_station_count(), num, sizeof(num));
        console_puts(num);
    }
    else
    {
        console_puts("off (last end: ");
        console_puts(provisioning_setup_end_str(s_prov_setup.last_end));
        console_puts(")");
    }
    console_puts(", opened ");
    prov_u32_to_dec(s_prov_setup.opened, num, sizeof(num));
    console_puts(num);
    console_puts(", restored ");
    prov_u32_to_dec(s_prov_setup.restored, num, sizeof(num));
    console_puts(num);
    console_puts("\r\n");
    console_puts(" Dead Links:   ");
    prov_u32_to_dec(s_prov_join.dead_rejoins, num, sizeof(num));
    console_puts(num);
    console_puts(" rejoined, of ");
    prov_u32_to_dec(s_prov_join.link_losses, num, sizeof(num));
    console_puts(num);
    console_puts(" link losses\r\n");
    console_puts(" Scans Run:    ");
    prov_u32_to_dec(s_prov_telemetry.scans_completed, num, sizeof(num));
    console_puts(num);
    console_puts("\r\n");
    console_puts(" Configs Rx:   ");
    prov_u32_to_dec(s_prov_telemetry.configs_received, num, sizeof(num));
    console_puts(num);
    console_puts(" (Valid: ");
    prov_u32_to_dec(s_prov_telemetry.configs_valid, num, sizeof(num));
    console_puts(num);
    console_puts(", Rejected: ");
    prov_u32_to_dec(s_prov_telemetry.configs_rejected, num, sizeof(num));
    console_puts(num);
    console_puts(")\r\n");
    console_puts(" Join:         ");
    console_puts(provisioning_join_state_to_str(s_prov_join.state));
    if (s_prov_join.state == PROV_JOIN_FAILED || s_prov_join.state == PROV_JOIN_RETRY_WAIT)
    {
        console_puts(" (");
        console_puts(provisioning_join_failure_str(&s_prov_join));
        console_puts(")");
    }
    console_puts(", attempts ");
    prov_u32_to_dec(s_prov_join.attempts, num, sizeof(num));
    console_puts(num);
    console_puts("\r\n");
    /* Link manager (REV-12): link losses, cached AP, attempts per path, next backoff */
    const wifi_link_cache_t *link = wifi_link_get_cache();
    console_puts(" Link:         losses ");
    prov_u32_to_dec(s_prov_join.link_losses, num, sizeof(num));
    console_puts(num);
    console_puts(", cached AP ");
    if (link->valid)
    {
        console_puts("ch ");
        prov_u32_to_dec(link->channel, num, sizeof(num));
        console_puts(num);
    }
    else
    {
        console_puts("none");
    }
    console_puts(", fast/full attempts ");
    prov_u32_to_dec(link->fast_attempts, num, sizeof(num));
    console_puts(num);
    console_puts("/");
    prov_u32_to_dec(link->full_attempts, num, sizeof(num));
    console_puts(num);
    console_puts(", backoff ");
    prov_u32_to_dec((uint32_t)(s_prov_join.retry_delay_us / PROV_US_PER_SECOND), num, sizeof(num));
    console_puts(num);
    console_puts(" s\r\n");
    console_puts(" Scan Cache:   ");
    prov_u32_to_dec(s_prov_scan_count, num, sizeof(num));
    console_puts(num);
    console_puts(" APs cached\r\n");
    console_puts("========================================\r\n");
}

void provisioning_print_scan(void)
{
    if (!s_prov_initialized)
    {
        provisioning_init();
    }

    console_puts("========================================\r\n");
    console_puts(" Cached Wi-Fi Scan Results\r\n");
    console_puts("========================================\r\n");
    if (s_prov_scan_count == 0U)
    {
        console_puts("  (No scan results available)\r\n");
    }
    else
    {
        char num[16];
        for (uint16_t i = 0U; i < s_prov_scan_count; i++)
        {
            console_puts("  #");
            prov_u32_to_dec((uint32_t)(i + 1U), num, sizeof(num));
            console_puts(num);
            console_puts(": '");
            wifi_print_ssid(s_prov_scan_items[i].ssid);
            console_puts("' | RSSI: ");
            prov_i32_to_dec((int32_t)s_prov_scan_items[i].rssi, num, sizeof(num));
            console_puts(num);
            console_puts(" dBm | Ch: ");
            prov_u32_to_dec((uint32_t)s_prov_scan_items[i].channel, num, sizeof(num));
            console_puts(num);
            console_puts(" | Auth: ");
            console_puts(provisioning_auth_mode_to_str(s_prov_scan_items[i].auth_mode));
            console_puts("\r\n");
        }
    }
    console_puts("========================================\r\n");
}

/* ========================================================================= */
/* Embedded HTTP Route Handlers                                              */
/* ========================================================================= */

/* GET /setup -> Serves responsive Captive Portal HTML web form */
void provisioning_http_handler_setup(const char *query_params, char *response_body, size_t max_len)
{
    (void)query_params;
    if (response_body == NULL || max_len == 0U) return;

    size_t asset_len = strlen(g_setup_html);
    if (asset_len >= max_len)
    {
        asset_len = max_len - 1U;
    }
    memcpy(response_body, g_setup_html, asset_len);
    response_body[asset_len] = '\0';
}

/* GET /api/wifi/scan -> JSON list of networks from the last scan ("scanning":true while a new
 * one is queued) */
void provisioning_http_handler_scan(const char *query_params, char *response_body, size_t max_len)
{
    if (response_body == NULL || max_len == 0U) return;

    if (!s_prov_initialized)
    {
        provisioning_init();
    }
    (void)query_params;

    response_body[0] = '\0';
    prov_str_append(response_body, max_len, "{\"status\":\"ok\",\"scanning\":");
    prov_str_append(response_body, max_len, s_prov_scan_requested ? "true" : "false");
    prov_str_append(response_body, max_len, ",\"count\":");
    char num[16];
    prov_u32_to_dec((uint32_t)s_prov_scan_count, num, sizeof(num));
    prov_str_append(response_body, max_len, num);
    prov_str_append(response_body, max_len, ",\"aps\":[");

    for (uint16_t i = 0U; i < s_prov_scan_count; i++)
    {
        if (i > 0U) prov_str_append(response_body, max_len, ",");
        prov_str_append(response_body, max_len, "{\"ssid\":\"");
        prov_json_append_str(response_body, max_len, s_prov_scan_items[i].ssid);
        if (!prov_ssid_is_text(s_prov_scan_items[i].ssid))
        {
            /* "ssid" is only good to look at: the page sends these bytes back as ssid_hex */
            static const char digits[] = "0123456789abcdef";
            prov_str_append(response_body, max_len, "\",\"hex\":\"");
            for (const char *p = s_prov_scan_items[i].ssid; *p != '\0'; p++)
            {
                char pair[3] = {digits[(uint8_t)*p >> 4], digits[(uint8_t)*p & 0x0FU], '\0'};
                prov_str_append(response_body, max_len, pair);
            }
        }
        prov_str_append(response_body, max_len, "\",\"rssi\":");
        prov_i32_to_dec((int32_t)s_prov_scan_items[i].rssi, num, sizeof(num));
        prov_str_append(response_body, max_len, num);
        prov_str_append(response_body, max_len, ",\"channel\":");
        prov_u32_to_dec((uint32_t)s_prov_scan_items[i].channel, num, sizeof(num));
        prov_str_append(response_body, max_len, num);
        prov_str_append(response_body, max_len, ",\"auth\":\"");
        prov_str_append(response_body, max_len, provisioning_auth_mode_to_str(s_prov_scan_items[i].auth_mode));
        prov_str_append(response_body, max_len, "\",\"supported\":");
        prov_str_append(response_body, max_len,
                        prov_auth_is_supported(s_prov_scan_items[i].auth_mode) ? "true" : "false");
        prov_str_append(response_body, max_len, "}");
    }

    prov_str_append(response_body, max_len, "]}\r\n");
}

/* POST /api/wifi/scan -> queues a new scan and replies like GET. It runs from provisioning_tick()
 * after this reply; scanning inside the request would block it for seconds and the client would
 * resend it. POST, so that other web pages cannot start scans (Origin check) */
void provisioning_http_handler_rescan(const char *query_params, char *response_body, size_t max_len)
{
    if (!s_prov_initialized)
    {
        provisioning_init();
    }
    s_prov_scan_requested = true;
    provisioning_http_handler_scan(query_params, response_body, max_len);
}

/* The running request is from the setup network: the SoftAP is up, carries the IP stack
 * (replies cannot reach a LAN client) and the peer is in its subnet. New credentials are taken
 * from there only */
bool provisioning_request_from_setup_ap(void)
{
    if (!wifi_is_ap_active() || wifi_get_ip_tx_if() != WIFI_TX_IF_AP)
    {
        return false;
    }
    uint32_t peer = http_request_peer_ip();
    net_config_t ncfg;
    net_get_config(&ncfg);
    return peer == 0U || (peer & ncfg.netmask) == (ncfg.ip & ncfg.netmask);
}

/* POST /api/wifi/configure -> Parses SSID & passphrase, persists to NVS */
void provisioning_http_handler_configure(const char *query_params, char *response_body, size_t max_len)
{
    if (response_body == NULL || max_len == 0U) return;

    char ssid[PROVISIONING_MAX_SSID_LEN + 1U];
    char pass[PROVISIONING_MAX_PASS_LEN + 1U];
    memset(ssid, 0, sizeof(ssid));
    memset(pass, 0, sizeof(pass));

    if (!provisioning_request_from_setup_ap())
    {
        http_response_set_status(HTTP_STATUS_403_FORBIDDEN);
        response_body[0] = '\0';
        prov_str_append(response_body, max_len,
            "{\"status\":\"error\",\"provisioned\":false,\"error\":"
            "\"Only from the setup network (hold the button to open it)\"}\r\n");
        return;
    }

    prov_param_t found_ssid = prov_extract_param(query_params, "ssid", ssid, sizeof(ssid));
    prov_param_t found_pass = prov_extract_param(query_params, "password", pass, sizeof(pass));
    if (found_pass == PROV_PARAM_ABSENT)
    {
        /* Try alt key: pass */
        found_pass = prov_extract_param(query_params, "pass", pass, sizeof(pass));
    }

    char hex[2U * PROVISIONING_MAX_SSID_LEN + 1U];
    prov_param_t found_hex = prov_extract_param(query_params, "ssid_hex", hex, sizeof(hex));
    if (found_hex == PROV_PARAM_OK)
    {
        found_ssid = prov_hex_decode(hex, ssid) ? PROV_PARAM_OK : PROV_PARAM_BAD;
    }

    if (found_hex == PROV_PARAM_BAD || found_ssid == PROV_PARAM_BAD || found_pass == PROV_PARAM_BAD)
    {
        http_response_set_status(HTTP_STATUS_400_BAD_REQUEST);
        response_body[0] = '\0';
        prov_str_append(response_body, max_len,
            "{\"status\":\"error\",\"provisioned\":false,\"error\":\"Unfinished or too long SSID or passphrase\"}\r\n");
        return;
    }
    if (found_ssid == PROV_PARAM_ABSENT || ssid[0] == '\0')
    {
        response_body[0] = '\0';
        prov_str_append(response_body, max_len,
            "{\"status\":\"error\",\"provisioned\":false,\"error\":\"Missing or empty SSID\"}\r\n");
        return;
    }

    /* What to restore if the new ones never join; a second save keeps the last proven ones */
    if (!s_prov_join.unproven)
    {
        s_prov_prev = s_prov_creds;
    }
    if (s_prov_join.state == PROV_JOIN_HANDOVER)
    {
        s_prov_replaced_joined = true;   /* these replace credentials that just worked */
    }
    provisioning_status_t status = provisioning_set_credentials(ssid, (found_pass == PROV_PARAM_OK) ? pass : "");
    if (status == PROV_OK)
    {
        /* Join on the next tick, after this reply went out; from the portal the SoftAP stays up */
        if (provisioning_request_join(true) == PROV_OK)
        {
            s_prov_join.unproven = true;
        }
        response_body[0] = '\0';
        prov_str_append(response_body, max_len,
            "{\"status\":\"ok\",\"provisioned\":true,\"joining\":true,\"ssid\":\"");
        prov_json_append_str(response_body, max_len, ssid);
        prov_str_append(response_body, max_len, "\",\"message\":\"Credentials saved, joining\"}\r\n");
    }
    else
    {
        response_body[0] = '\0';
        prov_str_append(response_body, max_len,
            "{\"status\":\"error\",\"provisioned\":false,\"error\":\"");
        if (status == PROV_ERR_PASS_TOO_SHORT)
        {
            prov_str_append(response_body, max_len, "Passphrase must be at least 8 characters");
        }
        else if (status == PROV_ERR_INVALID_ARG)
        {
            prov_str_append(response_body, max_len, "Passphrase must be at most 63 characters");
        }
        else
        {
            prov_str_append(response_body, max_len, "Failed to persist credentials to NVS");
        }
        prov_str_append(response_body, max_len, "\"}\r\n");
    }
}

/* GET /api/wifi/status -> provisioning, station join and SoftAP status JSON.
 * join.state: idle | pending | joining | connected (hand-over pending) | online | retrying | failed */
void provisioning_http_handler_status(const char *query_params, char *response_body, size_t max_len)
{
    (void)query_params;
    if (response_body == NULL || max_len == 0U) return;

    if (!s_prov_initialized)
    {
        provisioning_init();
    }

    char num[16];
    response_body[0] = '\0';
    prov_str_append(response_body, max_len, "{\"status\":\"ok\",\"state\":\"");
    prov_str_append(response_body, max_len, provisioning_state_to_str(s_prov_state));
    prov_str_append(response_body, max_len, "\",\"provisioned\":");
    prov_str_append(response_body, max_len, s_prov_creds.provisioned ? "true" : "false");
    prov_str_append(response_body, max_len, ",\"ssid\":\"");
    prov_json_append_str(response_body, max_len, s_prov_creds.provisioned ? s_prov_creds.ssid : "");
    prov_str_append(response_body, max_len, "\",\"hostname\":\"" CONFIG_DEVICE_HOSTNAME ".local\"");

    prov_str_append(response_body, max_len, ",\"join\":{\"state\":\"");
    prov_str_append(response_body, max_len, provisioning_join_state_to_str(s_prov_join.state));
    prov_str_append(response_body, max_len, "\",\"attempts\":");
    prov_u32_to_dec(s_prov_join.attempts, num, sizeof(num));
    prov_str_append(response_body, max_len, num);
    prov_str_append(response_body, max_len, ",\"handover_delay_s\":");
    prov_u32_to_dec((uint32_t)(PROV_HANDOVER_DELAY_US / PROV_US_PER_SECOND), num, sizeof(num));
    prov_str_append(response_body, max_len, num);
    if (s_prov_join.state == PROV_JOIN_FAILED || s_prov_join.state == PROV_JOIN_RETRY_WAIT)
    {
        prov_str_append(response_body, max_len, ",\"reason\":");
        prov_u32_to_dec((uint32_t)s_prov_join.last_reason, num, sizeof(num));
        prov_str_append(response_body, max_len, num);
        prov_str_append(response_body, max_len, ",\"message\":\"");
        prov_json_append_str(response_body, max_len, provisioning_join_failure_str(&s_prov_join));
        prov_str_append(response_body, max_len, "\"");
    }
    dhcp_client_telemetry_t dcli;
    if (s_prov_join.state == PROV_JOIN_ONLINE && dhcp_client_get_telemetry(&dcli) == DHCP_OK &&
        dcli.state == DHCP_CLIENT_STATE_BOUND)
    {
        char ip[NET_IP_STR_BUF_LEN];
        net_ip_to_str(dcli.assigned_ip, ip, sizeof(ip));
        prov_str_append(response_body, max_len, ",\"ip\":\"");
        prov_str_append(response_body, max_len, ip);
        prov_str_append(response_body, max_len, "\"");
    }
    prov_str_append(response_body, max_len, "}");

    prov_str_append(response_body, max_len, ",\"softap\":{\"active\":");
    prov_str_append(response_body, max_len, wifi_is_ap_active() ? "true" : "false");
    prov_str_append(response_body, max_len, ",\"ssid\":\"");
    prov_json_append_str(response_body, max_len, wifi_get_ap_ssid());
    prov_str_append(response_body, max_len, "\",\"setup\":");
    prov_str_append(response_body, max_len, s_prov_setup.active ? "true" : "false");
    prov_str_append(response_body, max_len, "}}\r\n");
}

/* GET /api/wifi/credentials -> Returns configured Wi-Fi SSID JSON */
void provisioning_http_handler_credentials(const char *query_params, char *response_body, size_t max_len)
{
    (void)query_params;
    if (response_body == NULL || max_len == 0U) return;

    if (!s_prov_initialized)
    {
        provisioning_init();
    }

    response_body[0] = '\0';
    prov_str_append(response_body, max_len, "{\"status\":\"ok\",\"provisioned\":");
    prov_str_append(response_body, max_len, s_prov_creds.provisioned ? "true" : "false");
    prov_str_append(response_body, max_len, ",\"ssid\":\"");
    prov_json_append_str(response_body, max_len, s_prov_creds.provisioned ? s_prov_creds.ssid : "");
    prov_str_append(response_body, max_len, "\"}\r\n");
}

/* ========================================================================= */
/* Host Testing Mock Interface                                               */
/* ========================================================================= */
#if !defined(__riscv)
void provisioning_mock_reset(void)
{
    s_prov_state = PROV_STATE_UNPROVISIONED;
    memset(&s_prov_creds, 0, sizeof(s_prov_creds));
    memset(&s_prov_telemetry, 0, sizeof(s_prov_telemetry));
    memset(s_prov_scan_items, 0, sizeof(s_prov_scan_items));
    s_prov_scan_count = 0U;
    s_prov_initialized = false;
    memset(&s_prov_join, 0, sizeof(s_prov_join));
    s_prov_join_disc_base = wifi_get_sta_disconnect_count();
    s_prov_scan_requested = false;
    s_prov_scan_allowed_us = 0U;
    memset(&s_prov_setup, 0, sizeof(s_prov_setup));
    memset(&s_prov_prev, 0, sizeof(s_prov_prev));
    s_prov_replaced_joined = false;
    memset(&s_prov_dead, 0, sizeof(s_prov_dead));
}
#endif
