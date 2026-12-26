/*
 * src/provisioning.h
 *
 * SoftAP Captive Portal Wi-Fi Provisioning Engine
 * Espressif ESP32-C6 RISC-V SoC Bare-Metal Kernel Runtime
 *
 * Implements interactive 2.4 GHz Wi-Fi network scanning, captive portal
 * web setup (/setup), secure credential configuration (POST /api/wifi/configure),
 * and persistent wear-leveled NVS storage for automated Station (STA) onboarding.
 */

#ifndef IRON_V_PROVISIONING_H
#define IRON_V_PROVISIONING_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================= */
/* Provisioning Limits & Sizing Constants                                    */
/* ========================================================================= */
#define PROVISIONING_MAX_SCAN_APS        16U
#define PROVISIONING_MAX_SSID_LEN        32U
#define PROVISIONING_MAX_PASS_LEN        64U   /* buffer size for input */
/* WPA2 passphrase, and what NVS holds with its NUL; a 64-digit raw PSK is not supported */
#define PROVISIONING_MAX_PASSPHRASE_LEN  63U
#define PROVISIONING_MIN_PASS_LEN        8U

/* Join and hand-over timing (REV-29) */
#define PROV_JOIN_TIMEOUT_US             30000000ULL   /* one STA join attempt, PBKDF2 included */
#define PROV_HANDOVER_DELAY_US           15000000ULL   /* portal shows the result before the SoftAP goes */
#define PROV_PORTAL_JOIN_DELAY_US        1000000ULL    /* let the save reply out before the radio retunes */
#define PROV_US_PER_SECOND               1000000ULL
#define PROV_SCAN_MIN_INTERVAL_US        10000000ULL   /* between two scans asked for over HTTP */

/* A link that is associated but dead. After PROV_DEAD_IDLE_US without a frame to our address the gateway and
 * the host last heard are asked by ARP every PROV_DEAD_PROBE_US. After PROV_DEAD_MIN_PROBES questions in
 * vain (10 min, longer than a router takes to reboot), or PROV_DEAD_SILENCE_US without an address, the
 * station rejoins; again after twice PROV_DEAD_SILENCE_US and so on up to PROV_DEAD_WAIT_MAX_US. See
 * prov_link_dead() */
#define PROV_DEAD_CHECK_US               1000000ULL
#define PROV_DEAD_IDLE_US                300000000ULL    /* 5 min */
#define PROV_DEAD_PROBE_US               30000000ULL
#define PROV_DEAD_PROVE_US               300000000ULL    /* between questions to a gateway that never answered */
#define PROV_DEAD_MIN_PROBES             20U
#define PROV_DEAD_SILENCE_US             600000000ULL    /* 10 min */
#define PROV_DEAD_WAIT_MAX_US            14400000000ULL  /* 4 h */
/* A gateway silent for this many questions while other hosts reach us is no witness any more */
#define PROV_DEAD_GATEWAY_MISSES         3U
/* Restart: after this many rejoins in vain and this much silence */
#define PROV_DEAD_RESTART_REJOINS        3U
#define PROV_DEAD_RESTART_US             3600000000ULL   /* 1 h */

/* Setup mode (REV-15): setup SoftAP opened by the button on a provisioned board. It closes once
 * it has been unused (no client connected, no portal join) for the idle timeout, at the latest
 * after the maximum, never while a portal join is in flight. */
#define PROV_SETUP_IDLE_TIMEOUT_US       ((uint64_t)CONFIG_SETUP_AP_IDLE_TIMEOUT_S * PROV_US_PER_SECOND)
#define PROV_SETUP_MAX_US                ((uint64_t)CONFIG_SETUP_AP_MAX_S * PROV_US_PER_SECOND)

/* NVS Storage Keys */
#define PROV_NVS_KEY_SSID                "wifi_ssid"
#define PROV_NVS_KEY_PASS                "wifi_pass"
#define PROV_NVS_KEY_PROV                "wifi_prov"
#define PROV_NVS_KEY_SEED                "wifi_seed"   /* SSID last seeded from .config (REV-30) */

/* ========================================================================= */
/* Provisioning Enumerations                                                 */
/* ========================================================================= */
typedef enum {
    PROV_STATE_UNPROVISIONED = 0,
    PROV_STATE_SCANNING,
    PROV_STATE_CONFIGURING,
    PROV_STATE_CONFIGURED,
    PROV_STATE_PROVISIONED,
    PROV_STATE_ERROR
} provisioning_state_t;

typedef enum {
    PROV_OK                      =  0,
    PROV_ERR_INVALID_ARG         = -1,
    PROV_ERR_NVS_FAIL            = -2,
    PROV_ERR_SCAN_BUSY           = -3,
    PROV_ERR_SSID_EMPTY          = -4,
    PROV_ERR_PASS_TOO_SHORT      = -5,
    PROV_ERR_NOT_FOUND           = -6,
    PROV_ERR_BUFFER_TOO_SMALL    = -7,
    PROV_ERR_WIFI                = -8
} provisioning_status_t;

/* Station join driven by provisioning (portal save, boot with saved credentials) */
typedef enum {
    PROV_JOIN_IDLE = 0,      /* nothing requested */
    PROV_JOIN_PENDING,       /* requested; starts on the next provisioning_tick() */
    PROV_JOIN_JOINING,       /* association and 4-way handshake in progress */
    PROV_JOIN_HANDOVER,      /* joined; SoftAP still up so the portal can show the result */
    PROV_JOIN_ONLINE,        /* STA owns the IP stack (DHCP lease follows) */
    PROV_JOIN_RETRY_WAIT,    /* boot join failed or link lost; retry after a backoff */
    PROV_JOIN_FAILED         /* portal join failed; SoftAP stays, user can try again */
} prov_join_state_t;

typedef struct {
    prov_join_state_t state;
    bool     keep_ap;          /* portal join: SoftAP stays up until the hand-over */
    bool     unproven;         /* credentials came from the portal and never joined: forget on failure */
    uint16_t last_reason;      /* last STA disconnect reason (0: timeout or none) */
    uint8_t  wpa2_fail;        /* supplicant verdict at the failure (wpa2_fail_t) */
    bool     fast_path;        /* current STA-only attempt targets the cached BSSID/channel (REV-12) */
    uint32_t attempts;
    uint32_t link_losses;      /* established links lost since boot */
    uint32_t dead_rejoins;     /* of these: associated but dead, left by us */
    uint64_t next_event_us;    /* JOINING timeout, HANDOVER time or RETRY_WAIT end */
    uint64_t retry_delay_us;   /* backoff for the next failure (before jitter, wifi_link.h) */
} prov_join_info_t;

/* Why setup mode last ended */
typedef enum {
    PROV_SETUP_END_NONE = 0,
    PROV_SETUP_END_IDLE,         /* no client for the idle timeout */
    PROV_SETUP_END_MAX,          /* maximum time reached */
    PROV_SETUP_END_REQUEST,      /* second long press or `prov setup off` */
    PROV_SETUP_END_JOINED        /* portal join handed the IP stack to the STA */
} prov_setup_end_t;

typedef struct {
    bool     active;
    uint64_t started_us;
    uint64_t idle_since_us;      /* start, or the last time a client was connected */
    uint32_t opened;             /* times setup mode was opened since boot */
    uint32_t restored;           /* failed portal joins that put the previous credentials back */
    prov_setup_end_t last_end;
} prov_setup_info_t;

typedef enum {
    PROV_AUTH_OPEN               = 0,
    PROV_AUTH_WEP                = 1,
    PROV_AUTH_WPA_PSK            = 2,
    PROV_AUTH_WPA2_PSK           = 3,
    PROV_AUTH_WPA_WPA2_PSK       = 4,
    PROV_AUTH_WPA2_ENTERPRISE    = 5,
    PROV_AUTH_WPA3_PSK           = 6,
    PROV_AUTH_WPA2_WPA3_PSK      = 7,
    PROV_AUTH_OTHER              = 8    /* OWE, WAPI, WPA3-Enterprise, ... */
} provisioning_auth_mode_t;

/* ========================================================================= */
/* Provisioning Data Structures                                              */
/* ========================================================================= */
typedef struct {
    char    ssid[PROVISIONING_MAX_SSID_LEN + 1U];
    int8_t  rssi;
    uint8_t channel;
    uint8_t auth_mode;
    uint8_t bssid[6];
} wifi_scan_item_t;

typedef struct {
    char ssid[PROVISIONING_MAX_SSID_LEN + 1U];
    char passphrase[PROVISIONING_MAX_PASS_LEN + 1U];
    bool provisioned;
} wifi_credentials_t;

typedef struct {
    provisioning_state_t state;
    uint32_t scans_initiated;
    uint32_t scans_completed;
    uint32_t configs_received;
    uint32_t configs_valid;
    uint32_t configs_rejected;
    uint16_t ap_count;
    bool     has_saved_credentials;
    char     active_ssid[PROVISIONING_MAX_SSID_LEN + 1U];
} provisioning_telemetry_t;

/* ========================================================================= */
/* Public Provisioning Management APIs                                       */
/* ========================================================================= */

/* Core lifecycle & state control */
provisioning_status_t provisioning_init(void);
provisioning_status_t provisioning_reload_credentials(void);
provisioning_status_t provisioning_start(void);
provisioning_status_t provisioning_stop(void);
provisioning_state_t  provisioning_get_state(void);

/* Credential Configuration & NVS Persistence */
provisioning_status_t provisioning_set_credentials(const char *ssid, const char *passphrase);
provisioning_status_t provisioning_get_credentials(wifi_credentials_t *out_creds);
provisioning_status_t provisioning_clear_credentials(void);
bool                  provisioning_has_credentials(void);

/* Wi-Fi Network Scanning Integration */
provisioning_status_t provisioning_start_scan(void);
provisioning_status_t provisioning_get_scan_results(wifi_scan_item_t *out_items, uint16_t max_items, uint16_t *out_count);

/* Station join (REV-29). keep_ap: portal join with hand-over, else STA only */
provisioning_status_t provisioning_request_join(bool keep_ap);
void                  provisioning_cancel_join(void);
bool                  provisioning_join_busy(void);   /* NVS commit gate (REV-16) */
/* do-test: put the join back as it was before the suite (drop test joins; rejoin if it was active) */
void                  provisioning_restore_join(prov_join_state_t saved_state);
/* Boot: join with saved credentials, else start the setup SoftAP (CONFIG_WIFI_AUTO_START_AP) */
void                  provisioning_boot(void);
/* Seeds NVS from the build-time CONFIG_WIFI_STA_* once: only with no saved credentials and only
 * for an SSID not seeded before (a later `prov clear` is respected). True when it seeded. */
bool                  provisioning_seed_from_config(const char *ssid, const char *passphrase);
void                  provisioning_tick(uint64_t now_us);
/* Setup mode (REV-15). open: STA paused, setup SoftAP up (nothing to do if a SoftAP is already
 * up, e.g. the boot SoftAP of an unprovisioned board). close: SoftAP off, rejoin with the saved
 * credentials. The button toggles it. */
provisioning_status_t provisioning_setup_open(uint64_t now_us);
provisioning_status_t provisioning_setup_close(prov_setup_end_t why);
void                  provisioning_on_setup_button(uint64_t now_us);
provisioning_status_t provisioning_get_setup(prov_setup_info_t *out_info);
/* Seconds until setup mode closes by itself (0: not active or no timeout) */
uint32_t              provisioning_setup_secs_left(uint64_t now_us);
const char           *provisioning_setup_end_str(prov_setup_end_t why);
provisioning_status_t provisioning_get_join(prov_join_info_t *out_info);
const char           *provisioning_join_state_to_str(prov_join_state_t state);
/* Short user-facing explanation of a disconnect reason */
const char           *provisioning_reason_hint(uint16_t reason);
/* Explanation of the last failed join: the supplicant's verdict first, else the reason */
const char           *provisioning_join_failure_str(const prov_join_info_t *info);

/* Telemetry & Identity */
provisioning_status_t provisioning_get_telemetry(provisioning_telemetry_t *out_telemetry);
const char           *provisioning_state_to_str(provisioning_state_t state);
const char           *provisioning_auth_mode_to_str(uint8_t auth_mode);

/* Flash XIP Diagnostic Visualizers */
void provisioning_print_status(void);
void provisioning_print_scan(void);

bool provisioning_request_from_setup_ap(void);

/* Embedded HTTP Route Handlers */
void provisioning_http_handler_setup(const char *query_params, char *response_body, size_t max_len);
void provisioning_http_handler_scan(const char *query_params, char *response_body, size_t max_len);
void provisioning_http_handler_rescan(const char *query_params, char *response_body, size_t max_len);
void provisioning_http_handler_configure(const char *query_params, char *response_body, size_t max_len);
void provisioning_http_handler_status(const char *query_params, char *response_body, size_t max_len);
void provisioning_http_handler_credentials(const char *query_params, char *response_body, size_t max_len);

/* Host Testing / Simulation Interfaces */
#if !defined(__riscv)
void provisioning_mock_reset(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* IRON_V_PROVISIONING_H */
