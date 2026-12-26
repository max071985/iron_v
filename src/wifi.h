/*
 * src/wifi.h
 *
 * ESP32-C6 802.11ax Wi-Fi 6 MAC Driver & Zero-Copy Circular Packet Ring
 * TRM Chapter 4 (GDMA Controller) & Chapter 8 (Reset and Clock / MODEM_SYSCON)
 *
 * Defines static net_packet_t circular buffer rings, zero-copy packet descriptors,
 * GDMA Channel 1 binding, hardware MAC extraction, and public Wi-Fi driver APIs.
 */

#ifndef IRON_V_WIFI_H
#define IRON_V_WIFI_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "gdma.h"
#include "section.h"
#include "modem.h"
#include "regs/wifi_mac.h"
#include "wifi_vendor_types.h"

/* ========================================================================= */
/* Software RX Queue Sizing                                                   */
/* ========================================================================= */
#define PACKET_BUFFER_SIZE               1536U
#define PACKET_RING_COUNT                28U   /* 32 -> 28 pays for the TCP send buffer (REV-13, O-38) */

#ifndef WIFI_MAC_ADDR_LEN
#define WIFI_MAC_ADDR_LEN                6U
#endif
#define WIFI_FRAME_MIN_LEN               14U
#define WIFI_FRAME_MAX_LEN               1536U
#define WIFI_MAX_SSID_LEN                32U
#define WIFI_SSID_PRINT_MIN              0x20U   /* printable ASCII, see wifi_print_ssid() */
#define WIFI_SSID_PRINT_MAX              0x7EU
#define WIFI_MAX_PASSPHRASE_LEN          64U
#define WIFI_SCAN_DEFAULT_DURATION_MS    20000U
#define WIFI_SCAN_CHANNEL_DWELL_MS       1500U
#define WIFI_SNIFFER_DEFAULT_DURATION_SEC 10U
#define WIFI_SNIFFER_MAX_BEACONS_LOGGED  32U
#define WIFI_STA_START_TIMEOUT_US        5000000ULL
#define WIFI_STA_LEAVE_TIMEOUT_US        5000000ULL   /* disconnect event before joining another AP */
/* A failed driver init is retried by this many software resets at once. Then the board stays up without
 * Wi-Fi (console, button and light work) and resets once more after a wait, which doubles from
 * WIFI_INIT_RETRY_MIN_US to WIFI_INIT_RETRY_MAX_US. The count is kept in LP_AON STORE2 (unused by the
 * ROM and the blob): it survives software resets and is cleared by a power cycle and by a successful init */
#define WIFI_INIT_MAX_RESETS             3U
#define WIFI_INIT_RETRY_MIN_US           900000000ULL     /* 15 min */
#define WIFI_INIT_RETRY_MAX_US           14400000000ULL   /* 4 h */
#define WIFI_INIT_RESET_STORE            2U
#define WIFI_INIT_RESET_MAGIC            0x57494600U     /* "WIF", count in the low byte */
#define WIFI_INIT_RESET_COUNT_MASK       0xFFU
#define WIFI_SCAN_ALL_2G_CHANNELS_MASK   0x3FFEU    /* channels 1-13; the library applies the country's limits */
#define WIFI_SCAN_BYPASS_5G_MASK         0x0001U
#define WIFI_DEFAULT_SCAN_RSSI_THRESHOLD (-127)
#define WIFI_SCAN_CACHE_MAX              16U    /* AP records kept from the last scan */

/* Disconnect reasons (IEEE 802.11 Table 9-49; 200+ are Espressif wifi_err_reason_t) */
#define WIFI_REASON_UNSPECIFIED          1U
#define WIFI_REASON_AUTH_EXPIRE          2U
#define WIFI_REASON_AUTH_LEAVE           3U
#define WIFI_REASON_ASSOC_EXPIRE         4U
#define WIFI_REASON_ASSOC_TOOMANY        5U
#define WIFI_REASON_ASSOC_LEAVE          8U
#define WIFI_REASON_MIC_FAILURE          14U
#define WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT 15U
#define WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT 16U
#define WIFI_REASON_IE_IN_4WAY_DIFFERS   17U
#define WIFI_REASON_AKMP_INVALID         20U
#define WIFI_REASON_BEACON_TIMEOUT       200U
#define WIFI_REASON_NO_AP_FOUND          201U
#define WIFI_REASON_AUTH_FAIL            202U
#define WIFI_REASON_ASSOC_FAIL           203U
#define WIFI_REASON_HANDSHAKE_TIMEOUT    204U
#define WIFI_REASON_CONNECTION_FAIL      205U
#define WIFI_REASON_NO_AP_FOUND_SECURITY 211U
#define WIFI_REASON_NO_AP_FOUND_AUTHMODE 212U

/* SoftAP Geometry & Timing Constants (Task 5.7.2) */
#define WIFI_DEFAULT_AP_SSID            "IronV-C6"
#define WIFI_DEFAULT_AP_CHANNEL         1U
#define WIFI_DEFAULT_AP_MAX_CONN        4U
#define WIFI_DEFAULT_AP_BEACON_INTERVAL_TU 100U
#define WIFI_DEFAULT_AP_DTIM_PERIOD      1U
#define WIFI_DEFAULT_AP_CSA_COUNT        3U
#define WIFI_DEFAULT_COUNTRY_MAX_TX_PWR  20
#define WIFI_DEFAULT_MAX_TX_POWER_INDEX  80
#define WIFI_TX_POWER_DBM_SCALE          4
#define WIFI_AP_MIN_PASSWORD_LEN        8U
#define WIFI_MIN_CHANNEL                1U
#define WIFI_MAX_CHANNEL                14U
/* World-safe regulatory domain (ESP-IDF default: "01", channels 1-11, policy AUTO: the library
 * follows the country an AP advertises). Own transmissions on request stay in this range */
#define WIFI_WORLD_SAFE_CC              "01"
#define WIFI_WORLD_SAFE_NCHAN           11U
#define WIFI_WORLD_SAFE_MAX_CHANNEL     (WIFI_MIN_CHANNEL + WIFI_WORLD_SAFE_NCHAN - 1U)

/* NVS Table Byte Offsets for IEEE 802.11b Low Rate Configuration */
#define WIFI_NVS_OFFSET_STA_LOW_RATE    1185U
#define WIFI_NVS_OFFSET_AP_LOW_RATE     1341U
#define WIFI_NVS_STUB_DEFAULT_HANDLE    1U
#define WIFI_NVS_LOW_RATE_ENABLED       1U

/* Fallback Event Identifiers for Host Simulation */
#define WIFI_VENDOR_EVENT_AP_START       12
#define WIFI_VENDOR_EVENT_AP_STOP        13
#define WIFI_VENDOR_EVENT_AP_STACONNECTED 14
#define WIFI_VENDOR_EVENT_AP_STADISCONNECTED 15


/* RX ring descriptors and buffers must lie in RAM data: [_sdata, _stack_top)
 * (ld/link.ld). Linker symbols, not fixed addresses: the boundary moves with
 * the IRAM code and DRAM constants size (REV-34/35). */

/* Bounded Polling Timeout */
#define WIFI_DEFAULT_TIMEOUT_US          1000U

/* ========================================================================= */
/* eFuse Memory-Mapped Registers for MAC Address Extraction                  */
/* ========================================================================= */
#ifndef EFUSE_CONTROLLER_BASE
#define EFUSE_CONTROLLER_BASE            0x600B0800U
#define EFUSE_MAC_SYS_0_OFFSET           0x0044U
#define EFUSE_MAC_SYS_1_OFFSET           0x0048U

#define EFUSE_MAC_SYS_0_REG              ((volatile uint32_t *)(EFUSE_CONTROLLER_BASE + EFUSE_MAC_SYS_0_OFFSET))
#define EFUSE_MAC_SYS_1_REG              ((volatile uint32_t *)(EFUSE_CONTROLLER_BASE + EFUSE_MAC_SYS_1_OFFSET))
#endif

/* ========================================================================= */
/* Driver State & Status Enumerations                                        */
/* ========================================================================= */
typedef enum {
    WIFI_STATE_OFF = 0,
    WIFI_STATE_INIT,
    WIFI_STATE_IDLE,
    WIFI_STATE_ACTIVE,
    WIFI_STATE_SCANNING,
    WIFI_STATE_CONNECTED,
    WIFI_STATE_DISCONNECTED,
    WIFI_STATE_AP_ACTIVE
} wifi_state_t;

typedef enum {
    WIFI_OK = 0,
    WIFI_ERR_INVALID_ARG = -1,
    WIFI_ERR_UNALIGNED = -2,
    WIFI_ERR_OUT_OF_BOUNDS = -3,
    WIFI_ERR_RING_FULL = -4,
    WIFI_ERR_RING_EMPTY = -5,
    WIFI_ERR_NOT_INITIALIZED = -6,
    WIFI_ERR_DMA_FAULT = -7,
    WIFI_ERR_TIMEOUT = -8,
    WIFI_ERR_IF_DOWN = -9,      /* TX interface not started / not connected */
    WIFI_ERR_TX_FAILED = -10,   /* Blob rejected the frame (esp_wifi_internal_tx) */
    WIFI_ERR_DRIVER = -11       /* Blob driver init or SoftAP start failed */
} wifi_status_t;

/* TX interface; values match the blob's wifi_interface_t (WIFI_IF_STA = 0, WIFI_IF_AP = 1) */
typedef enum {
    WIFI_TX_IF_STA = 0,
    WIFI_TX_IF_AP = 1
} wifi_tx_if_t;

/* ========================================================================= */
/* Concrete Data Structures (docs/development-roadmap.md:681-685)            */
/* ========================================================================= */
/**
 * @brief RX queue entry
 *
 * The blob's RX callback copies each frame into one of these and frees its own
 * buffer immediately. dma_desc is only used as a software owner/length record
 * (DMA_OWNER_DMA = free slot, DMA_OWNER_CPU = frame waiting); no GDMA channel
 * touches these buffers.
 */
typedef struct {
    dma_descriptor_t dma_desc;
    uint8_t payload[PACKET_BUFFER_SIZE];
    uint8_t rx_if;                       /* wifi_tx_if_t the frame arrived on (after payload: keeps it aligned) */
} __attribute__((aligned(4))) net_packet_t;

/**
 * @brief Wi-Fi MAC Subsystem Telemetry Structure
 */
typedef struct {
    wifi_state_t state;
    uint8_t mac_addr[WIFI_MAC_ADDR_LEN];
    uint32_t rx_ring_capacity;
    uint32_t rx_ring_head;
    uint32_t rx_ring_tail;
    uint32_t rx_packets;
    uint32_t tx_packets;
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t ring_full_drops;   /* RX frames dropped because the queue was full */
    uint32_t rx_ring_queued;    /* frames waiting for the main loop now */
    uint32_t rx_ring_peak;      /* most frames waiting at once (REV-32 RAM budget) */
    uint32_t tx_errors;         /* TX attempts refused (interface down or blob error) */
} wifi_telemetry_t;

/* ========================================================================= */
/* Public Driver APIs                                                        */
/* ========================================================================= */

/* Core lifecycle initialization */
wifi_status_t wifi_init(void);
/* Main loop: the later resets after a failed wifi_init() */
void wifi_init_retry_tick(uint64_t now_us);
/* Wait before the next reset once `resets` were made in a row (0: at once) */
uint64_t wifi_init_retry_delay_us(uint32_t resets);

/* Packet Ring Initialization & Verification */
wifi_status_t wifi_rx_ring_init(void);
wifi_status_t wifi_verify_rx_ring(uint32_t *out_visited_count);

/* Packet Reception (software queue) & Transmission (blob) */
wifi_status_t wifi_rx_poll(net_packet_t **out_packet, uint16_t *out_len);
wifi_status_t wifi_rx_release(net_packet_t *packet);
/* Restart the queue peak at the current fill (`mem reset`) */
void wifi_rx_ring_peak_reset(void);
wifi_status_t wifi_tx_packet(wifi_tx_if_t ifx, const uint8_t *payload, uint16_t len);
/* Interface that owns the IP configuration: STA once associated, otherwise the SoftAP */
wifi_tx_if_t wifi_get_ip_tx_if(void);
#if !defined(__riscv)
/* Host builds: last frame handed to wifi_tx_packet, for tests */
const uint8_t *wifi_host_last_tx(uint16_t *out_len, wifi_tx_if_t *out_ifx);
/* Host tests: called with every valid frame (NULL to stop); returning false makes wifi_tx_packet fail
 * with WIFI_ERR_TX_FAILED (driver out of TX buffers) */
typedef bool (*wifi_host_tx_hook_t)(const uint8_t *frame, uint16_t len);
/* Host tests: esp_err_t the next driver init / SoftAP start returns (0: success). Also forgets an
 * earlier failed init, as a reset does */
void wifi_host_set_driver_errors(int32_t init_err, int32_t ap_err);
#define WIFI_HOST_AP_NO_EVENT            (-1)    /* ap_err: accepted, but AP_START never comes */
/* Host tests: software resets asked for after a failed driver init */
uint32_t wifi_host_init_resets(void);
void wifi_host_set_tx_hook(wifi_host_tx_hook_t hook);
/* Host tests: a frame as the blob's RX callback hands it over; false if it was dropped */
bool wifi_host_rx_push(wifi_tx_if_t rx_if, const void *frame, uint16_t len);
#endif
void wifi_poll_rx_traffic(void);

/* Identity & Telemetry Queries */
wifi_state_t wifi_get_state(void);
wifi_status_t wifi_get_mac_addr(uint8_t *out_mac);
wifi_status_t wifi_get_ap_mac_addr(uint8_t *out_mac);
wifi_status_t wifi_get_telemetry(wifi_telemetry_t *out_telemetry);
const net_packet_t *wifi_get_rx_packet(uint32_t index);

/* Event Handling from Vendor Wi-Fi Stack */
void wifi_handle_vendor_event(int32_t event_id, void *event_data);

/* SSIDs come from the air: control and non-ASCII bytes become '?' so a name cannot drive the
 * terminal. wifi_print_ssid() writes that to the console; every SSID printed there goes through it */
void wifi_ssid_printable(const char *ssid, char out[WIFI_MAX_SSID_LEN + 1U]);
void wifi_print_ssid(const char *ssid);

/* Active/Passive Scanning & Sniffing */
wifi_status_t wifi_scan(const char *ssid, uint8_t channel, bool passive, uint32_t duration_ms) FLASH_TEXT_ATTR;
wifi_status_t wifi_sniffer(uint8_t channel, uint32_t duration_sec) FLASH_TEXT_ATTR;

/* Baseband DMA Linkage & Timings (Task 3) */
uint32_t wifi_get_bb_tx_on_delay(void);
uint32_t wifi_get_tx_ramp_delay(void);
uint32_t wifi_get_tx_cca_start_ts(void);

/* SoftAP Broadcasting Subsystem (Task 5.7.2) */
wifi_status_t wifi_start_ap(const char *ssid, const char *password, uint8_t channel);
wifi_status_t wifi_stop_ap(void);
bool wifi_is_ap_active(void);
/* Stations currently associated with the SoftAP (0 while it is down) */
uint8_t wifi_get_ap_station_count(void);
/* Seconds of station silence before the blob deauths it (0 if unavailable) */
uint16_t wifi_get_inactive_time_s(wifi_tx_if_t ifx);
const char *wifi_get_ap_ssid(void);
uint8_t wifi_get_ap_channel(void);

/* PHY CCA Control APIs (Task 5.7.3) */
wifi_status_t wifi_set_cca_enabled(bool enabled);
bool wifi_is_cca_enabled(void);

/* Wi-Fi Station (STA) Subsystem (Task 8.2) */
wifi_status_t wifi_start_sta(const char *ssid, const char *password) FLASH_TEXT_ATTR;
wifi_status_t wifi_start_sta_chan(const char *ssid, const char *password, uint8_t channel) FLASH_TEXT_ATTR;
/* Joins one AP: given BSSID on the given channel (link manager fast path, REV-12) */
wifi_status_t wifi_start_sta_bssid(const char *ssid, const char *password, uint8_t channel,
                                   const uint8_t *bssid) FLASH_TEXT_ATTR;
/* Ends the current association or join attempt (also the blob's own retries); STA stays started */
wifi_status_t wifi_sta_end_attempt(void) FLASH_TEXT_ATTR;
/* Channel of the last STA association */
uint8_t wifi_sta_get_channel(void);
wifi_status_t wifi_stop_sta(void) FLASH_TEXT_ATTR;
bool wifi_is_sta_connected(void) FLASH_TEXT_ATTR;
wifi_status_t wifi_sta_get_bssid(uint8_t *out_bssid) FLASH_TEXT_ATTR;
/* Joins while the SoftAP keeps running (APSTA); the IP stack stays on the SoftAP until
 * wifi_sta_take_over() (REV-29 portal hand-over) */
wifi_status_t wifi_start_sta_keep_ap(const char *ssid, const char *password, uint8_t channel) FLASH_TEXT_ATTR;
/* Drops the SoftAP and moves the IP stack (MAC, RX path, DHCP client) to the joined STA */
wifi_status_t wifi_sta_take_over(void) FLASH_TEXT_ATTR;
/* Abandons a keep-AP join: disconnects the STA and returns to SoftAP-only mode */
wifi_status_t wifi_sta_abort_keep_ap(void) FLASH_TEXT_ATTR;
/* Disconnect events seen so far and the reason of the last one */
uint32_t wifi_get_sta_disconnect_count(void);
uint16_t wifi_get_sta_last_disconnect_reason(void);
const char *wifi_disconnect_reason_str(uint32_t reason);

/* Records of the last scan (kept until the next one; reading does not consume them) */
const wifi_ap_record_t *wifi_get_scan_records(uint16_t *out_count);
#if !defined(__riscv)
void wifi_host_set_scan_records(const wifi_ap_record_t *recs, uint16_t count);
void wifi_host_set_sta_connected(bool connected);
void wifi_host_post_sta_disconnect(uint16_t reason);
void wifi_host_set_sta_link(const uint8_t *bssid, uint8_t channel);
/* Target of the last STA join: returns whether a BSSID was set */
bool wifi_host_last_sta_target(uint8_t *out_bssid, uint8_t *out_channel);
uint32_t wifi_host_sta_disconnect_calls(void);
/* SSID (WIFI_MAX_SSID_LEN bytes) and password (WIFI_MAX_PASSPHRASE_LEN bytes) fields of the last STA join */
void wifi_host_last_sta_credentials(uint8_t *out_ssid, uint8_t *out_password);
#endif

#endif /* IRON_V_WIFI_H */



