/* Regression tests: wifi */
#include "regress.h"
#include "string.h"
#include "wifi.h"
#include "wdt.h"
#include "net.h"
#include "wpa2_client.h"
#include "wpa_driver.h"
#include "wpa_ie.h"
#include "shell.h"
#include "gpio.h"
#include "console.h"
#include "power.h"
#include "provisioning.h"
#include "wifi_os_adapter.h"
#include "nvs.h"
#include "systimer.h"


/* ------------------------------------------------------------------------- */
/* A WPA2 access point for the supplicant                                     */
/* ------------------------------------------------------------------------- */
static const uint8_t s_ap[WPA2_MAC_ADDR_LEN] = {0x10, 0x02, 0x03, 0x04, 0x05, 0x06};
static uint8_t s_pmk_ieee[WPA2_PMK_LEN];
static uint8_t s_sta[WPA2_MAC_ADDR_LEN];
static uint8_t s_ie[WPA_IE_MAX_LEN];
static size_t  s_ie_len;
static uint8_t s_replay;

static uint16_t ap_frame(uint8_t *buf, uint16_t key_info, const uint8_t *nonce,
                         const uint8_t *kd, uint16_t kd_len, const uint8_t *kck)
{
    memset(buf, 0, WPA2_EAPOL_KEY_FRAME_MIN_LEN);
    eapol_1x_hdr_t *x = (eapol_1x_hdr_t *)buf;
    eapol_key_header_t *k = (eapol_key_header_t *)(buf + sizeof(*x));
    x->version = EAPOL_VERSION_2;
    x->type = EAPOL_TYPE_KEY;
    x->length = NET_HTONS((uint16_t)(sizeof(*k) + kd_len));
    k->descriptor_type = EAPOL_DESC_TYPE_RSN;
    k->key_info = NET_HTONS(key_info);
    k->key_length = NET_HTONS((uint16_t)WPA2_TK_LEN);
    k->replay_counter[WPA2_REPLAY_LEN - 1U] = ++s_replay;
    if (nonce != NULL)
    {
        memcpy(k->key_nonce, nonce, WPA2_NONCE_LEN);
    }
    k->key_data_length = NET_HTONS(kd_len);
    if (kd_len > 0U)
    {
        memcpy(buf + WPA2_EAPOL_KEY_FRAME_MIN_LEN, kd, kd_len);
    }
    uint16_t len = (uint16_t)(WPA2_EAPOL_KEY_FRAME_MIN_LEN + kd_len);
    if (kck != NULL)
    {
        wpa2_crypto_compute_mic(kck, buf, len, k->key_mic);
    }
    return len;
}

static uint16_t ap_kd(uint8_t *out, const uint8_t *kek, bool with_ie, uint8_t gtk_byte, uint8_t idx)
{
    uint8_t plain[96];
    size_t n = 0U;
    if (with_ie)
    {
        memcpy(plain, s_ie, s_ie_len);
        n = s_ie_len;
    }
    plain[n++] = WPA_KDE_TYPE;
    plain[n++] = (uint8_t)(RSN_SELECTOR_LEN + WPA_KDE_GTK_INFO_LEN + WPA2_GTK_LEN);
    plain[n++] = 0x00U; plain[n++] = 0x0FU; plain[n++] = 0xACU; plain[n++] = 0x01U;
    plain[n++] = idx;
    plain[n++] = 0x00U;
    memset(&plain[n], gtk_byte, WPA2_GTK_LEN);
    n += WPA2_GTK_LEN;
    if ((n % WPA2_AES_KEYWRAP_BLOCK) != 0U)
    {
        plain[n++] = WPA_KDE_TYPE;
        while ((n % WPA2_AES_KEYWRAP_BLOCK) != 0U)
        {
            plain[n++] = 0x00U;
        }
    }
    uint16_t wl = 0U;
    wpa2_crypto_aes_wrap(kek, plain, (uint16_t)n, out, &wl);
    return wl;
}

static void sta_snonce(uint8_t *out)
{
    const uint8_t *f = g_wpa_drv_host.last_tx + sizeof(eapol_eth_hdr_t) + sizeof(eapol_1x_hdr_t);
    memcpy(out, ((const eapol_key_header_t *)f)->key_nonce, WPA2_NONCE_LEN);
}

static void sta_tx_result(bool failed)
{
    uint8_t m[256];
    uint16_t n = (uint16_t)(g_wpa_drv_host.last_tx_len - sizeof(eapol_eth_hdr_t));
    memcpy(m, g_wpa_drv_host.last_tx + sizeof(eapol_eth_hdr_t), n);
    wpa2_client_eapol_txdone(m, n, failed);
}

static void sta_tx_done(void)
{
    sta_tx_result(false);
}

static wpa2_status_t ap_m1(const uint8_t *anonce)
{
    uint8_t f[256];
    uint16_t n = ap_frame(f, WPA2_MSG1_KEY_INFO_NOMINAL, anonce, NULL, 0U, NULL);
    return wpa2_client_rx_eapol(s_ap, f, n);
}

/* M3, then the TX-done of the M4 it triggers */
static wpa2_status_t ap_m3(const uint8_t *anonce, const wpa2_ptk_t *ptk, uint8_t gtk_byte, uint8_t idx)
{
    uint8_t f[256];
    uint8_t kd[128];
    uint16_t k = ap_kd(kd, ptk->kek, true, gtk_byte, idx);
    uint16_t n = ap_frame(f, WPA2_MSG3_KEY_INFO_NOMINAL, anonce, kd, k, ptk->kck);
    wpa2_status_t st = wpa2_client_rx_eapol(s_ap, f, n);
    if (st == WPA2_OK)
    {
        sta_tx_done();
    }
    return st;
}

static wpa2_status_t ap_group(const wpa2_ptk_t *ptk, uint8_t gtk_byte, uint8_t idx)
{
    uint8_t f[256];
    uint8_t kd[128];
    uint16_t k = ap_kd(kd, ptk->kek, false, gtk_byte, idx);
    uint16_t n = ap_frame(f, WPA2_GROUP1_KEY_INFO_NOMINAL, NULL, kd, k, ptk->kck);
    return wpa2_client_rx_eapol(s_ap, f, n);
}

/* PTK the AP derives from its ANonce and the SNonce of the last M2 */
static void ap_ptk(const uint8_t *anonce, wpa2_ptk_t *out)
{
    uint8_t sn[WPA2_NONCE_LEN];
    sta_snonce(sn);
    wpa2_crypto_prf512(s_pmk_ieee, s_ap, s_sta, anonce, sn, out);
}

static void ap_setup(void)
{
    wpa2_telemetry_t t;
    wpa_drv_host_reset();
    g_wpa_drv_host.random_fill = 0x5AU;
    strcpy(g_wpa_drv_host.profile.ssid, "IEEE");
    s_ie_len = wpa_ie_build_rsn(s_ie, sizeof(s_ie), WPA_CIPHER_CCMP, WPA_CIPHER_CCMP, WPA_KEY_MGMT_PSK, 0U);
    g_wpa_drv_host.ap_rsn_ie = s_ie;
    wpa2_client_init();
    wpa2_client_configure("IEEE", "password");
    wpa2_client_get_telemetry(&t);
    memcpy(s_sta, t.local_mac, sizeof(s_sta));
    wpa2_crypto_pbkdf2_sha1("password", "IEEE", WPA2_PBKDF2_ITERATIONS, s_pmk_ieee);
    s_replay = 0U;
}

/* The driver could not send M4: no key goes in, and the AP's next M3 completes the join */
static void test_m4_tx_failure_recovers(void)
{
    uint8_t an[WPA2_NONCE_LEN];
    uint8_t f[256];
    uint8_t kd[128];
    wpa2_ptk_t p;
    wpa2_telemetry_t t;
    memset(an, 0x33, sizeof(an));

    ap_setup();
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    ap_ptk(an, &p);
    uint16_t k = ap_kd(kd, p.kek, true, 0x11U, 1U);
    uint16_t n = ap_frame(f, WPA2_MSG3_KEY_INFO_NOMINAL, an, kd, k, p.kck);
    REGRESS_ASSERT(wpa2_client_rx_eapol(s_ap, f, n) == WPA2_OK, "M3 accepted");
    sta_tx_result(true);
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(t.last_fail == WPA2_FAIL_M4_TX && !wpa2_client_is_authenticated() &&
                   g_wpa_drv_host.set_key_calls == 0U, "failed M4: no key installed");
    REGRESS_ASSERT(ap_m3(an, &p, 0x11U, 1U) == WPA2_OK && wpa2_client_is_authenticated() &&
                   g_wpa_drv_host.set_key_calls == 2U && g_wpa_drv_host.auth_done_calls == 1U,
                   "the retransmitted M3 completes the join");
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(t.last_fail == WPA2_FAIL_NONE, "failure cleared");
}

/* M3 without the TX done of its M4; returns the M4 the station sent (or tried to) */
#define M4_LEN  WPA2_EAPOL_KEY_FRAME_MIN_LEN
static wpa2_status_t ap_m3_only(const uint8_t *anonce, const wpa2_ptk_t *ptk, uint8_t gtk_byte, uint8_t *m4)
{
    uint8_t f[256];
    uint8_t kd[128];
    uint16_t k = ap_kd(kd, ptk->kek, true, gtk_byte, 1U);
    uint16_t n = ap_frame(f, WPA2_MSG3_KEY_INFO_NOMINAL, anonce, kd, k, ptk->kck);
    wpa2_status_t st = wpa2_client_rx_eapol(s_ap, f, n);
    memcpy(m4, g_wpa_drv_host.last_tx + sizeof(eapol_eth_hdr_t), M4_LEN);
    return st;
}

/* Several M4s in flight: any one that went out completes the handshake, exactly once */
static void test_m4_several_in_flight(void)
{
    uint8_t an[WPA2_NONCE_LEN];
    uint8_t an2[WPA2_NONCE_LEN];
    uint8_t m4a[M4_LEN];
    uint8_t m4b[M4_LEN];
    uint8_t late[M4_LEN];
    wpa2_ptk_t p;
    wpa2_ptk_t p2;
    memset(an, 0x33, sizeof(an));
    memset(an2, 0x44, sizeof(an2));

    ap_setup();
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    ap_ptk(an, &p);
    ap_m3_only(an, &p, 0x11U, m4a);
    ap_m3_only(an, &p, 0x11U, m4b);
    wpa2_client_eapol_txdone(m4a, M4_LEN, true);
    REGRESS_ASSERT(!wpa2_client_is_authenticated() && g_wpa_drv_host.set_key_calls == 0U, "first M4 lost: no keys");
    wpa2_client_eapol_txdone(m4b, M4_LEN, false);
    REGRESS_ASSERT(wpa2_client_is_authenticated() && g_wpa_drv_host.set_key_calls == 2U &&
                   g_wpa_drv_host.auth_done_calls == 1U, "the second M4 completes the join");
    wpa2_client_eapol_txdone(m4a, M4_LEN, false);
    REGRESS_ASSERT(g_wpa_drv_host.set_key_calls == 2U && g_wpa_drv_host.auth_done_calls == 1U,
                   "a further M4 installs nothing");

    /* The driver refuses the second M4, the first one goes out */
    ap_setup();
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    ap_ptk(an, &p);
    ap_m3_only(an, &p, 0x11U, m4a);
    g_wpa_drv_host.fail_tx = true;
    REGRESS_ASSERT(ap_m3_only(an, &p, 0x11U, m4b) == WPA2_ERR_TX_FAIL, "second M4 refused");
    g_wpa_drv_host.fail_tx = false;
    wpa2_client_eapol_txdone(m4a, M4_LEN, false);
    REGRESS_ASSERT(wpa2_client_is_authenticated() && g_wpa_drv_host.set_key_calls == 2U,
                   "the first M4 completes the join");

    /* PTK rekey: the M4 of the join is stale, the second M4 of the rekey counts */
    memcpy(late, m4a, sizeof(late));
    g_wpa_drv_host.random_fill = 0x7CU;
    ap_m1(an2);
    ap_ptk(an2, &p2);
    ap_m3_only(an2, &p2, 0x11U, m4a);
    ap_m3_only(an2, &p2, 0x11U, m4b);
    wpa2_client_eapol_txdone(late, M4_LEN, false);
    REGRESS_ASSERT(g_wpa_drv_host.set_key_calls == 2U, "M4 of the earlier handshake installs nothing");
    wpa2_client_eapol_txdone(m4a, M4_LEN, true);
    wpa2_client_eapol_txdone(m4b, M4_LEN, false);
    REGRESS_ASSERT(g_wpa_drv_host.set_key_calls == 3U && wpa2_client_is_authenticated() &&
                   memcmp(g_wpa_drv_host.last_key, p2.tk, WPA2_TK_LEN) == 0, "rekey: the new TK is installed");
    host_clock_advance_us(2ULL * WPA2_REKEY_CONFIRM_TIMEOUT_US);
    wpa2_client_tick();
    REGRESS_ASSERT(wpa2_client_is_authenticated() && g_wpa_drv_host.disconnect_calls == 0U,
                   "a finished rekey keeps the connection");

    /* New association, same replay counters: the M4 of the old one is stale */
    wpa2_client_on_disconnected(3U);
    s_replay = 0U;
    g_wpa_drv_host.random_fill = 0x21U;
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    ap_ptk(an, &p);
    ap_m3_only(an, &p, 0x11U, m4a);
    wpa2_client_eapol_txdone(late, M4_LEN, false);
    REGRESS_ASSERT(!wpa2_client_is_authenticated() && g_wpa_drv_host.set_key_calls == 3U,
                   "M4 of an earlier association installs nothing");
    wpa2_client_eapol_txdone(m4a, M4_LEN, false);
    REGRESS_ASSERT(wpa2_client_is_authenticated() && g_wpa_drv_host.set_key_calls == 5U, "its own M4 does");
    wpa2_client_on_disconnected(3U);
}

/* PTK rekey whose M4 is never confirmed: the AP may use the new key, so the connection is left */
static void test_rekey_unconfirmed_leaves(void)
{
    uint8_t an[WPA2_NONCE_LEN];
    uint8_t an2[WPA2_NONCE_LEN];
    uint8_t m4[M4_LEN];
    wpa2_ptk_t p;
    wpa2_ptk_t p2;
    wpa2_telemetry_t t;
    memset(an, 0x33, sizeof(an));
    memset(an2, 0x44, sizeof(an2));

    ap_setup();
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    ap_ptk(an, &p);
    ap_m3(an, &p, 0x11U, 1U);
    g_wpa_drv_host.random_fill = 0x7CU;
    ap_m1(an2);
    ap_ptk(an2, &p2);
    ap_m3_only(an2, &p2, 0x11U, m4);
    wpa2_client_eapol_txdone(m4, M4_LEN, true);
    host_clock_advance_us(WPA2_REKEY_CONFIRM_TIMEOUT_US - 1U);
    wpa2_client_tick();
    REGRESS_ASSERT(wpa2_client_is_authenticated() && g_wpa_drv_host.disconnect_calls == 0U,
                   "time for the AP's M3 retransmits");
    ap_m3_only(an2, &p2, 0x11U, m4);        /* does not extend the time */
    host_clock_advance_us(1U);
    wpa2_client_tick();
    wpa2_client_tick();
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(!wpa2_client_is_authenticated() && g_wpa_drv_host.disconnect_calls == 1U &&
                   t.last_fail == WPA2_FAIL_M4_TX, "then the connection is left, once");
    wpa2_client_eapol_txdone(m4, M4_LEN, false);
    REGRESS_ASSERT(!wpa2_client_is_authenticated() && g_wpa_drv_host.set_key_calls == 2U,
                   "a late TX done does not revive it");
    wpa2_client_on_disconnected(8U);
}

/* A forged plaintext M1 between M2 and M3 neither fails the join nor blames the password */
static void test_forged_m1(void)
{
    uint8_t an[WPA2_NONCE_LEN];
    uint8_t forged[WPA2_NONCE_LEN];
    uint8_t m4[M4_LEN];
    wpa2_ptk_t p;
    wpa2_ptk_t wrong;
    wpa2_telemetry_t t;
    memset(an, 0x33, sizeof(an));
    memset(forged, 0x99, sizeof(forged));

    ap_setup();
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    ap_ptk(an, &p);
    ap_m1(forged);
    REGRESS_ASSERT(ap_m3(an, &p, 0x11U, 1U) == WPA2_OK && wpa2_client_is_authenticated() &&
                   memcmp(g_wpa_drv_host.last_key, "\x11\x11", 2U) == 0 && g_wpa_drv_host.set_key_calls == 2U,
                   "the AP's M3 still completes the join");
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(t.mic_failures == 0U, "and is no MIC failure");
    /* A forged M1 after the join, then the AP's M3 again: nothing reinstalled */
    ap_m1(forged);
    REGRESS_ASSERT(ap_m3(an, &p, 0x11U, 1U) == WPA2_OK && g_wpa_drv_host.set_key_calls == 2U,
                   "no key reinstalled");

    /* Forged M3: rejected, and the failed join is not blamed on the password */
    wpa2_client_on_disconnected(3U);
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    memset(&wrong, 0x77, sizeof(wrong));
    REGRESS_ASSERT(ap_m3_only(forged, &wrong, 0x11U, m4) == WPA2_ERR_MIC_FAIL, "forged M3 refused");
    wpa2_client_on_disconnected(15U);
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(t.last_fail == WPA2_FAIL_M3_MIC && t.mic_failures == 1U, "reported as bad frames");
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    wpa2_client_on_disconnected(15U);
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(t.last_fail == WPA2_FAIL_NO_M3, "no M3 at all still points at the password");
}

/* stop() and configure() end the handshake: a TX done that is still on its way opens nothing */
static void test_stop_ends_handshake(void)
{
    uint8_t an[WPA2_NONCE_LEN];
    uint8_t m4[M4_LEN];
    wpa2_ptk_t p;
    memset(an, 0x33, sizeof(an));
    for (int by_configure = 0; by_configure < 2; by_configure++)
    {
        ap_setup();
        wpa2_client_sta_connect(s_ap);
        ap_m1(an);
        ap_ptk(an, &p);
        ap_m3_only(an, &p, 0x11U, m4);
        if (by_configure != 0)
        {
            wpa2_client_configure("other", "password2");
        }
        else
        {
            wpa2_client_stop();
        }
        wpa2_client_start();        /* a new attempt began meanwhile */
        wpa2_client_eapol_txdone(m4, M4_LEN, false);
        REGRESS_ASSERT(!wpa2_client_is_authenticated() && g_wpa_drv_host.set_key_calls == 0U &&
                       g_wpa_drv_host.auth_done_calls == 0U, "late M4 ignored after stop/configure");
        REGRESS_ASSERT(wpa2_client_get_ptk(&p) != WPA2_OK, "session keys gone");
    }
    /* A passphrase that is refused outright leaves a running session alone */
    ap_setup();
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    ap_ptk(an, &p);
    ap_m3(an, &p, 0x11U, 1U);
    REGRESS_ASSERT(wpa2_client_configure("other", "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef") ==
                   WPA2_ERR_UNSUPPORTED && wpa2_client_is_authenticated() &&
                   ap_group(&p, 0x22U, 2U) == WPA2_OK, "refused credentials keep the session");
    wpa2_client_on_disconnected(3U);
}

/* Key data up to WPA2_KEY_DATA_MAX_LEN, e.g. an AP with vendor KDEs in M3 */
static void test_large_key_data(void)
{
    uint8_t an[WPA2_NONCE_LEN];
    uint8_t plain[WPA2_KEY_DATA_MAX_LEN];
    uint8_t back[WPA2_KEY_DATA_MAX_LEN];
    uint8_t kd[WPA2_KEY_DATA_MAX_LEN + 8U];
    uint8_t f[WPA2_EAPOL_KEY_FRAME_MIN_LEN + WPA2_KEY_DATA_MAX_LEN];
    uint16_t wl = 0U;
    uint16_t pl = 0U;
    wpa2_ptk_t p;
    memset(an, 0x33, sizeof(an));
    for (size_t i = 0U; i < sizeof(plain); i++)
    {
        plain[i] = (uint8_t)i;
    }
    for (uint16_t n = 16U; n <= WPA2_KEY_DATA_MAX_LEN - 8U; n = (uint16_t)(n + 8U))
    {
        REGRESS_ASSERT(wpa2_crypto_aes_wrap(an, plain, n, kd, &wl) == WPA2_OK && wl == n + 8U &&
                       wpa2_crypto_aes_unwrap(an, kd, wl, back, &pl) == WPA2_OK && pl == n &&
                       memcmp(back, plain, n) == 0, "key wrap round trip");
    }
    REGRESS_ASSERT(wpa2_crypto_aes_unwrap(an, kd, WPA2_KEY_DATA_MAX_LEN + 8U, back, &pl) == WPA2_ERR_BUFFER_SMALL,
                   "larger than the buffers");

    /* M3 with 248 bytes of key data: RSN IE, vendor element, GTK KDE */
    ap_setup();
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    ap_ptk(an, &p);
    const size_t gtk_kde = 2U + RSN_SELECTOR_LEN + WPA_KDE_GTK_INFO_LEN + WPA2_GTK_LEN;
    size_t n = s_ie_len;
    size_t extra = WPA2_KEY_DATA_MAX_LEN - 8U - gtk_kde - n - 2U;
    memcpy(plain, s_ie, n);
    plain[n++] = WPA_KDE_TYPE;
    plain[n++] = (uint8_t)extra;
    memset(&plain[n], 0x01, extra);
    n += extra;
    const uint8_t kde_hdr[8] = {WPA_KDE_TYPE, (uint8_t)(gtk_kde - 2U), 0x00U, 0x0FU, 0xACU, 0x01U, 0x01U, 0x00U};
    memcpy(&plain[n], kde_hdr, sizeof(kde_hdr));
    memset(&plain[n + sizeof(kde_hdr)], 0x5C, WPA2_GTK_LEN);
    wpa2_crypto_aes_wrap(p.kek, plain, (uint16_t)(n + gtk_kde), kd, &wl);
    REGRESS_ASSERT(wl == WPA2_KEY_DATA_MAX_LEN, "largest key data");
    uint16_t len = ap_frame(f, WPA2_MSG3_KEY_INFO_NOMINAL, an, kd, wl, p.kck);
    REGRESS_ASSERT(wpa2_client_rx_eapol(s_ap, f, len) == WPA2_OK, "M3 accepted");
    sta_tx_done();
    REGRESS_ASSERT(wpa2_client_is_authenticated() && g_wpa_drv_host.last_key[0] == 0x5CU, "and its GTK installed");
    wpa2_client_on_disconnected(3U);
}

/* Cleared credentials take the cached PMK with them */
static void test_clear_forgets_pmk(void)
{
    wpa2_telemetry_t t;
    ap_setup();
    REGRESS_ASSERT(provisioning_clear_credentials() == PROV_OK, "credentials cleared");
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(!t.has_pmk && wpa2_client_sta_connect(s_ap) != 0, "no join with the old PMK");
    wpa2_client_configure("IEEE", "password");
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(t.has_pmk && t.pmk_derivations == 2U && t.pmk_cache_hits == 0U, "derived again, not cached");
}

static void test_key_reinstallation(void)
{
    uint8_t an1[WPA2_NONCE_LEN];
    uint8_t an2[WPA2_NONCE_LEN];
    uint8_t forged[WPA2_NONCE_LEN];
    uint8_t sn1[WPA2_NONCE_LEN];
    uint8_t sn2[WPA2_NONCE_LEN];
    wpa2_ptk_t p1;
    wpa2_ptk_t p2;
    wpa2_ptk_t cur;
    wpa2_telemetry_t t;
    memset(an1, 0x33, sizeof(an1));
    memset(an2, 0x44, sizeof(an2));
    memset(forged, 0x99, sizeof(forged));

    ap_setup();
    wpa2_client_sta_connect(s_ap);
    ap_m1(an1);
    sta_snonce(sn1);
    g_wpa_drv_host.random_fill = 0x6BU;
    ap_m1(an1);
    sta_snonce(sn2);
    REGRESS_ASSERT(memcmp(sn1, sn2, sizeof(sn1)) == 0, "M1 retransmit keeps the SNonce");
    ap_ptk(an1, &p1);
    REGRESS_ASSERT(ap_m3(an1, &p1, 0x11U, 1U) == WPA2_OK && wpa2_client_is_authenticated() &&
                   g_wpa_drv_host.set_key_calls == 2U && g_wpa_drv_host.auth_done_calls == 1U,
                   "first join installs PTK and GTK");
    REGRESS_ASSERT(ap_m3(an1, &p1, 0x11U, 1U) == WPA2_OK && g_wpa_drv_host.set_key_calls == 2U,
                   "M3 retransmit: M4 again, nothing reinstalled");

    /* KRACK: forged plaintext M1, then the AP's genuine retransmitted M3 */
    uint32_t tx = g_wpa_drv_host.tx_calls;
    REGRESS_ASSERT(ap_m1(an1) == WPA2_OK && wpa2_client_is_authenticated(),
                   "forged M1 leaves the session authenticated");
    REGRESS_ASSERT(ap_group(&p1, 0x22U, 2U) == WPA2_OK && g_wpa_drv_host.set_key_calls == 3U,
                   "group rekey still served after a forged M1");
    REGRESS_ASSERT(ap_m1(forged) == WPA2_OK, "forged M1 with another ANonce");
    REGRESS_ASSERT(ap_m3(an1, &p1, 0x22U, 2U) == WPA2_OK && g_wpa_drv_host.tx_calls == tx + 4U,
                   "current PTK still answers the M3 retransmit after a forged M1");
    REGRESS_ASSERT(g_wpa_drv_host.set_key_calls == 3U && g_wpa_drv_host.auth_done_calls == 1U,
                   "no TK or GTK reinstalled");
    REGRESS_ASSERT(ap_group(&p1, 0x11U, 1U) == WPA2_OK && g_wpa_drv_host.set_key_calls == 3U,
                   "an earlier GTK with the same index is not installed again");

    /* Genuine PTK rekey by the AP */
    g_wpa_drv_host.random_fill = 0x7CU;
    REGRESS_ASSERT(ap_m1(an2) == WPA2_OK && wpa2_client_is_authenticated(), "rekey M1");
    sta_snonce(sn2);
    REGRESS_ASSERT(memcmp(sn1, sn2, sizeof(sn1)) != 0, "new handshake, new SNonce");
    REGRESS_ASSERT(wpa2_client_get_ptk(&cur) == WPA2_OK && memcmp(cur.tk, p1.tk, WPA2_TK_LEN) == 0,
                   "old PTK current until the new M3");
    ap_ptk(an2, &p2);
    REGRESS_ASSERT(ap_m3(an2, &p2, 0x22U, 2U) == WPA2_OK && g_wpa_drv_host.set_key_calls == 4U &&
                   (g_wpa_drv_host.last_key_flag & WPA_DRV_KEY_FLAG_PAIRWISE) != 0U &&
                   memcmp(g_wpa_drv_host.last_key, p2.tk, WPA2_TK_LEN) == 0 && wpa2_client_is_authenticated(),
                   "rekey installs the new TK only");
    REGRESS_ASSERT(ap_group(&p2, 0x33U, 1U) == WPA2_OK && g_wpa_drv_host.set_key_calls == 5U,
                   "group rekey with the new PTK");
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(t.handshakes_completed == 2U, "two handshakes completed");

    /* Reconnect to the same AP: the memory of installed keys is cleared */
    wpa2_client_on_disconnected(3U);
    wpa2_client_sta_connect(s_ap);
    g_wpa_drv_host.random_fill = 0x7CU;
    ap_m1(an2);
    ap_ptk(an2, &p2);
    REGRESS_ASSERT(ap_m3(an2, &p2, 0x33U, 1U) == WPA2_OK && g_wpa_drv_host.set_key_calls == 7U &&
                   wpa2_client_is_authenticated(), "same keys install again after a reconnect");
    wpa2_client_on_disconnected(3U);
}

/* 32-byte SSIDs and 64-byte passwords fill their driver fields completely */
static void test_full_length_credentials(void)
{
    static const char ssid[] = "0123456789abcdefghijklmnopqrstuv";
    static const char pass[] = "0123456789012345678901234567890123456789012345678901234567890123";
    uint8_t got_ssid[WIFI_MAX_SSID_LEN];
    uint8_t got_pass[WIFI_MAX_PASSPHRASE_LEN];
    REGRESS_ASSERT(sizeof(ssid) == WIFI_MAX_SSID_LEN + 1U && sizeof(pass) == WIFI_MAX_PASSPHRASE_LEN + 1U,
                   "maximum lengths");
    wifi_start_sta_chan(ssid, pass, 0U);
    wifi_host_last_sta_credentials(got_ssid, got_pass);
    REGRESS_ASSERT(memcmp(got_ssid, ssid, WIFI_MAX_SSID_LEN) == 0, "32-byte SSID reaches the driver whole");
    REGRESS_ASSERT(memcmp(got_pass, pass, WIFI_MAX_PASSPHRASE_LEN) == 0, "64-byte password reaches the driver whole");
}

/* SoftAP and manual scan stay inside the world-safe channels; joining a channel 13 AP stays possible */
/* An SSID from the air must not drive the terminal */
static void test_ssid_printable(void)
{
    char out[WIFI_MAX_SSID_LEN + 1U];
    wifi_ssid_printable("net\x1b[2J\r\n\x7f\x80\xff ~!", out);
    REGRESS_ASSERT(strcmp(out, "net?[2J????? ~!") == 0, "control and high bytes replaced");
    wifi_ssid_printable("0123456789abcdefghijklmnopqrstuvXYZ", out);
    REGRESS_ASSERT(strcmp(out, "0123456789abcdefghijklmnopqrstuv") == 0, "at most 32 bytes");
}

/* `health` reports what happened instead of a fixed "100 % healthy" */
static void test_health_verdict(void)
{
    system_health_telemetry_t h;
    memset(&h, 0, sizeof(h));
    h.reset_cause = RESET_CAUSE_CHIP_POWER_ON;
    REGRESS_ASSERT(shell_health_problems(&h) == 0U, "clean boot passes");
    h.reset_cause = RESET_CAUSE_MWDT0_CORE;
    REGRESS_ASSERT(shell_health_problems(&h) == SHELL_HEALTH_WDT_RESET, "watchdog reset fails");
    h.reset_cause = RESET_CAUSE_SW_CPU;
    h.dpc_queue_drops = 1U;
    h.wifi_timers_refused = 1U;
    REGRESS_ASSERT(shell_health_problems(&h) == (SHELL_HEALTH_DPC_DROPS | SHELL_HEALTH_TIMERS_REFUSED),
                   "drops and refused timers fail");

    uint32_t before = 0U;
    uint32_t after = 0U;
    wifi_os_adapter_get_fault_stats(&before, NULL, NULL);
    REGRESS_ASSERT(wifi_osi_malloc(1024U * 1024U) == NULL, "more than the Wi-Fi heap");
    wifi_os_adapter_get_fault_stats(&after, NULL, NULL);
    shell_get_health_telemetry(&h);
    REGRESS_ASSERT(after == before + 1U && (shell_health_problems(&h) & SHELL_HEALTH_HEAP_FAILURES) != 0U,
                   "a failed Wi-Fi allocation is counted and fails the verdict");
    wifi_os_adapter_init();
}

/* The console waits for the UART: nothing is printed with interrupts off */
extern uint32_t g_host_irqs_off;     /* src/wifi_os_adapter.c */
static uint32_t s_prints;
static uint32_t s_prints_irqs_off;

static void count_prints(const char *s)
{
    (void)s;
    s_prints++;
    s_prints_irqs_off += g_host_irqs_off;
}

static void test_oom_message_with_interrupts_on(void)
{
    s_prints = 0U;
    s_prints_irqs_off = 0U;
    g_host_console_hook = count_prints;
    REGRESS_ASSERT(wifi_osi_malloc(1024U * 1024U) == NULL, "more than the Wi-Fi heap");
    REGRESS_ASSERT(s_prints > 0U && s_prints_irqs_off == 0U && g_host_irqs_off == 0U, "message printed outside");

    uint8_t *a = (uint8_t *)wifi_osi_malloc(16U);
    memset(a, 0, 64U);      /* runs over the next block header */
    s_prints = 0U;
    REGRESS_ASSERT(wifi_osi_malloc(16U) == NULL && s_prints > 0U && s_prints_irqs_off == 0U && g_host_irqs_off == 0U,
                   "the same for a damaged heap");
    g_host_console_hook = NULL;
    wifi_os_adapter_init();
}

#define HEAP_BUF     1700U       /* a received frame */
#define HEAP_BUFS    40U
static void *s_heap_buf[HEAP_BUFS];

/* Allocates frame buffers until one is refused; returns how many there are */
static uint32_t heap_fill(void)
{
    uint32_t n = 0U;
    wifi_os_adapter_init();
    while (n < HEAP_BUFS && (s_heap_buf[n] = wifi_osi_malloc(HEAP_BUF)) != NULL)
    {
        n++;
    }
    return n;
}

static uint32_t heap_watch(uint64_t wait_us)
{
    uint32_t before = wifi_os_adapter_host_restarts();
    host_clock_advance_us(wait_us);
    wifi_os_adapter_watch_task();
    return wifi_os_adapter_host_restarts() - before;
}

/* A damaged heap restarts the board: from the main loop, with settings saved, not right after a boot */
static void test_heap_damage_restarts(void)
{
    (void)wifi_init();
    wifi_os_adapter_init();
    REGRESS_ASSERT(heap_watch(0U) == 0U, "sound heap");
    nvs_mock_reset();
    (void)nvs_init();
    (void)nvs_set_u32("rwheap", 7U);

    uint8_t *a = (uint8_t *)wifi_osi_malloc(16U);
    void *b = wifi_osi_malloc(16U);
    uint32_t before = wifi_os_adapter_host_restarts();
    memset(a, 0x41, 16U + 2U * sizeof(size_t));      /* size and link of the next block, not its magic */
    REGRESS_ASSERT(wifi_osi_malloc(16U) == NULL, "a broken link is not followed");
    REGRESS_ASSERT(wifi_os_adapter_host_restarts() == before, "no reset inside the allocator");
    REGRESS_ASSERT(heap_watch(WIFI_HEAP_RESTART_MIN_UPTIME_US - 1U) == 0U, "time for the console after a boot");
    REGRESS_ASSERT(nvs_commit_pending() && heap_watch(1U) == 1U && !nvs_commit_pending(),
                   "then a restart, with the pending setting saved");

    /* Found when a block is freed, too */
    wifi_os_adapter_init();
    a = (uint8_t *)wifi_osi_malloc(16U);
    b = wifi_osi_malloc(16U);
    void *c = wifi_osi_malloc(16U);
    memset(b, 0x41, 16U + sizeof(size_t));
    wifi_osi_free(a);
    REGRESS_ASSERT(heap_watch(1000U) == 1U, "damage found by a free");
    (void)c;
    wifi_os_adapter_init();
    REGRESS_ASSERT(heap_watch(1000U) == 0U, "a new heap is sound");
    nvs_mock_reset();
    (void)nvs_init();
}

static void test_heap_exhaustion_restarts(void)
{
    const uint64_t sec = 1000000ULL;
    uint32_t restarts = 0U;

    /* A page load: many refusals at once, then the buffers are free again; the next one much later */
    for (uint32_t burst = 0U; burst < 3U; burst++)
    {
        uint32_t n = heap_fill();
        for (uint32_t i = 0U; i < 500U; i++)
        {
            REGRESS_ASSERT(wifi_osi_malloc(HEAP_BUF) == NULL, "full");
            restarts += heap_watch(sec / 50U);
        }
        for (uint32_t i = 0U; i < n; i++)
        {
            wifi_osi_free(s_heap_buf[i]);
        }
        restarts += heap_watch(600U * sec);
    }
    REGRESS_ASSERT(restarts == 0U, "bursts are survived");

    /* An hour of load at the limit: refused all the time, but buffers come and go */
    uint32_t n = heap_fill();
    for (uint32_t i = 0U; i < 36000U; i++)
    {
        restarts += (wifi_osi_malloc(HEAP_BUF) != NULL) ? 1U : 0U;
        if (i % 50U == 0U)
        {
            wifi_osi_free(s_heap_buf[i % n]);
            s_heap_buf[i % n] = wifi_osi_malloc(HEAP_BUF);
        }
        restarts += heap_watch(sec / 10U);
    }
    REGRESS_ASSERT(restarts == 0U, "a busy heap is not a stuck one");

    /* Requests that fit beside nothing but an empty heap say nothing about it */
    for (uint32_t i = 0U; i < 10U; i++)
    {
        (void)wifi_osi_malloc(8192U);
        restarts += heap_watch(300U * sec);
    }
    REGRESS_ASSERT(restarts == 0U, "large requests are ignored");

    /* Never freed. Small requests still work, somebody needs a frame buffer every six minutes only */
    (void)heap_fill();
    restarts += heap_watch(3600U * sec);
    REGRESS_ASSERT(restarts == 0U, "refused once, then nobody asked: no reason to restart");
    void *small = wifi_osi_malloc(40U);
    REGRESS_ASSERT(small != NULL, "a small one fits");
    wifi_osi_free(small);
    restarts += heap_watch(0U);
    REGRESS_ASSERT(restarts == 0U, "and is no failure");
    REGRESS_ASSERT(wifi_osi_malloc(HEAP_BUF) == NULL && heap_watch(0U) == 1U, "still refused: restart");

    /* The same with failures all the time: not before WIFI_HEAP_STUCK_US */
    (void)heap_fill();
    uint32_t secs = 0U;
    while (secs < 1000U && restarts == 0U)
    {
        (void)wifi_osi_malloc(HEAP_BUF + 8U * (secs % 4U));
        restarts += heap_watch(sec);
        secs++;
    }
    REGRESS_ASSERT(restarts == 1U && secs >= WIFI_HEAP_STUCK_US / sec && secs <= WIFI_HEAP_STUCK_US / sec + 5U,
                   "a full heap restarts after the limit");
    wifi_os_adapter_init();
}

/* The SPI flash pins, the USB pins and pins that do not exist are refused */
static void test_gpio_flash_pins(void)
{
    for (uint32_t pin = 24U; pin <= 30U; pin++)
    {
        REGRESS_ASSERT(gpio_set_direction(pin, GPIO_DIR_OUTPUT) == GPIO_ERR_INVALID_PIN &&
                       gpio_set_level(pin, 1U) == GPIO_ERR_INVALID_PIN &&
                       gpio_set_pull(pin, GPIO_PULL_DOWN) == GPIO_ERR_INVALID_PIN &&
                       gpio_get_level(pin) == GPIO_ERR_INVALID_PIN, "flash pin refused");
    }
    for (uint32_t pin = 12U; pin <= 13U; pin++)
    {
        REGRESS_ASSERT(gpio_set_direction(pin, GPIO_DIR_OUTPUT) == GPIO_ERR_INVALID_PIN &&
                       gpio_set_level(pin, 1U) == GPIO_ERR_INVALID_PIN &&
                       gpio_set_pull(pin, GPIO_PULL_DOWN) == GPIO_ERR_INVALID_PIN, "USB pin refused");
    }
    REGRESS_ASSERT(!gpio_pin_usable(31U) && gpio_pin_usable(11U) && gpio_pin_usable(14U) && gpio_pin_usable(23U),
                   "other pins as before");
}

/* A driver that fails to init or to start the SoftAP is reported, not silently assumed to work */
static void test_driver_errors(void)
{
    wifi_stop_ap();
    wifi_host_set_driver_errors(0, 0x101);
    REGRESS_ASSERT(wifi_start_ap(NULL, NULL, 1U) == WIFI_ERR_DRIVER && !wifi_is_ap_active() &&
                   wifi_get_state() != WIFI_STATE_AP_ACTIVE, "SoftAP start error: no AP state");
    REGRESS_ASSERT(provisioning_setup_open(1000U) == PROV_ERR_WIFI, "setup mode reports it");
    prov_setup_info_t setup;
    provisioning_get_setup(&setup);
    REGRESS_ASSERT(!setup.active && !wifi_is_ap_active(), "and is not left on");

    wifi_host_set_driver_errors(0, WIFI_HOST_AP_NO_EVENT);
    REGRESS_ASSERT(wifi_start_ap(NULL, NULL, 1U) == WIFI_ERR_DRIVER && !wifi_is_ap_active(),
                   "a start that AP_START never confirms is an error");

    wifi_host_set_driver_errors(0x101, 0);
    REGRESS_ASSERT(wifi_init() == WIFI_ERR_DRIVER, "init error returned");
    REGRESS_ASSERT(wifi_init() == WIFI_ERR_DRIVER && wifi_start_ap(NULL, NULL, 1U) == WIFI_ERR_DRIVER &&
                   wifi_scan(NULL, 0U, false, 1U) == WIFI_ERR_DRIVER &&
                   wifi_start_sta("x", "password") == WIFI_ERR_DRIVER, "and no later call pretends to work");
    REGRESS_ASSERT(wpa2_client_join("IEEE", "password", 0U, NULL, false) == WPA2_ERR_STATE &&
                   !wifi_is_ap_active(), "a join fails at once");

    wifi_host_set_driver_errors(0, 0);
    REGRESS_ASSERT(wifi_init() == WIFI_OK && wifi_start_ap(NULL, NULL, 1U) == WIFI_OK, "works again");
    wifi_stop_ap();
}

/* A failed driver init is retried by a few software resets, never in an endless loop */
static void test_init_failure_resets(void)
{
    uint32_t before = wifi_host_init_resets();
    (void)power_write_retained_store(WIFI_INIT_RESET_STORE, 0U);        /* power cycle */
    for (uint32_t boot = 0U; boot < WIFI_INIT_MAX_RESETS + 3U; boot++)
    {
        wifi_host_set_driver_errors(0x101, 0);
        REGRESS_ASSERT(wifi_init() == WIFI_ERR_DRIVER, "init fails on every boot");
        REGRESS_ASSERT(wifi_init() == WIFI_ERR_DRIVER, "a second call in one boot asks for no reset");
    }
    REGRESS_ASSERT(wifi_host_init_resets() - before == WIFI_INIT_MAX_RESETS, "then the board stays up");

    /* Unknown register contents count as no resets; a working init clears the count */
    before = wifi_host_init_resets();
    (void)power_write_retained_store(WIFI_INIT_RESET_STORE, 0xA5A5A5FFU);
    wifi_host_set_driver_errors(0x101, 0);
    (void)wifi_init();
    REGRESS_ASSERT(wifi_host_init_resets() - before == 1U &&
                   power_read_retained_store(WIFI_INIT_RESET_STORE) == (WIFI_INIT_RESET_MAGIC | 1U), "count starts at 1");
    wifi_host_set_driver_errors(0, 0);
    REGRESS_ASSERT(wifi_init() == WIFI_OK && power_read_retained_store(WIFI_INIT_RESET_STORE) == 0U,
                   "success clears it");
}

/* After these resets the board tries again, seldom enough to be used without Wi-Fi in between */
static void test_init_failure_late_retry(void)
{
    const uint64_t minute = 60000000ULL;
    static const uint32_t wait_min[] = {15U, 30U, 60U, 120U, 240U, 240U, 240U};
    (void)power_write_retained_store(WIFI_INIT_RESET_STORE, WIFI_INIT_RESET_MAGIC | WIFI_INIT_MAX_RESETS);
    for (uint32_t i = 0U; i < sizeof(wait_min) / sizeof(wait_min[0]); i++)
    {
        uint32_t before = wifi_host_init_resets();
        wifi_host_set_driver_errors(0x101, 0);          /* the board has reset */
        REGRESS_ASSERT(wifi_init() == WIFI_ERR_DRIVER, "init fails again");
        wifi_os_adapter_watch_task();
        host_clock_advance_us(wait_min[i] * minute - 1U);
        wifi_os_adapter_watch_task();
        REGRESS_ASSERT(wifi_host_init_resets() == before, "the board stays up for the whole wait");
        host_clock_advance_us(1U);
        wifi_os_adapter_watch_task();
        REGRESS_ASSERT(wifi_host_init_resets() == before + 1U, "then one reset");
    }

    /* The largest count does not wrap to the quick resets */
    (void)power_write_retained_store(WIFI_INIT_RESET_STORE, WIFI_INIT_RESET_MAGIC | WIFI_INIT_RESET_COUNT_MASK);
    wifi_host_set_driver_errors(0x101, 0);
    (void)wifi_init();
    host_clock_advance_us(WIFI_INIT_RETRY_MAX_US);
    wifi_os_adapter_watch_task();
    REGRESS_ASSERT(power_read_retained_store(WIFI_INIT_RESET_STORE) ==
                   (WIFI_INIT_RESET_MAGIC | WIFI_INIT_RESET_COUNT_MASK), "count stays at its end");

    uint32_t before = wifi_host_init_resets();
    wifi_host_set_driver_errors(0, 0);
    REGRESS_ASSERT(wifi_init() == WIFI_OK && power_read_retained_store(WIFI_INIT_RESET_STORE) == 0U, "works again");
    host_clock_advance_us(2U * WIFI_INIT_RETRY_MAX_US);
    wifi_os_adapter_watch_task();
    REGRESS_ASSERT(wifi_host_init_resets() == before, "a working driver is never reset");
}

/* Leaving the network does not stop the STA interface: the state must still allow the next join to send */
static void test_stop_sta_keeps_interface(void)
{
    wifi_host_set_sta_connected(true);
    REGRESS_ASSERT(wifi_stop_sta() == WIFI_OK && !wifi_is_sta_connected() &&
                   wifi_get_state() == WIFI_STATE_ACTIVE, "STA left, interface up");
}

static void test_world_safe_channels(void)
{
    bool ap_was_active = wifi_is_ap_active();
    uint8_t ap_channel = wifi_get_ap_channel();
    REGRESS_ASSERT(wifi_start_ap(NULL, NULL, 12U) == WIFI_ERR_OUT_OF_BOUNDS &&
                   wifi_start_ap(NULL, NULL, 14U) == WIFI_ERR_OUT_OF_BOUNDS &&
                   wifi_get_ap_channel() == ap_channel, "SoftAP on channel 12-14 is refused");
    REGRESS_ASSERT(wifi_start_ap(NULL, NULL, 11U) == WIFI_OK && wifi_get_ap_channel() == 11U, "channel 11 works");
    REGRESS_ASSERT(wifi_scan(NULL, 13U, false, 1U) == WIFI_ERR_OUT_OF_BOUNDS, "manual scan of channel 13 is refused");

    uint8_t bssid[WIFI_MAC_ADDR_LEN];
    uint8_t channel = 0U;
    wifi_start_sta_chan("IEEE", "password", 13U);
    wifi_host_last_sta_target(bssid, &channel);
    REGRESS_ASSERT(channel == 13U, "a saved channel 13 network is still tried");

    wifi_stop_ap();
    if (ap_was_active)
    {
        wifi_start_ap(NULL, NULL, ap_channel);
    }
}

/* Wait loops feed the watchdogs only while the main loop is making progress */
static void test_wait_feed_decision(void)
{
    const uint64_t t = 5000000ULL;
    REGRESS_ASSERT(wdt_progress_recent(t, t), "fresh progress feeds");
    REGRESS_ASSERT(wdt_progress_recent(t + WDT_PROGRESS_LIMIT_US - 1ULL, t), "feeds up to the limit");
    REGRESS_ASSERT(!wdt_progress_recent(t + WDT_PROGRESS_LIMIT_US, t), "a stalled main loop stops the feeds");
    REGRESS_ASSERT(WDT_PROGRESS_LIMIT_US >= 60000000ULL, "limit leaves room for long operations");
}

/* The Wi-Fi task counts as blocked only after a minute of main-loop time without one idle pass */
static void test_task_watch(void)
{
    const uint64_t step = 1000ULL;
    wdt_task_watch_t w = {0};
    uint64_t t = 3600000000ULL;
    uint32_t marks = 0U;
    bool blocked = false;
    for (uint32_t i = 0U; i < 200000U; i++, t += step)
    {
        blocked |= wdt_task_blocked(&w, ++marks, t);
    }
    REGRESS_ASSERT(!blocked, "an idle task is healthy for ever");

    /* Main loop stuck for ten minutes, then the task is busy with one message for a while */
    t += 600000000ULL;
    for (uint32_t i = 0U; i < 1000U; i++, t += step)
    {
        blocked |= wdt_task_blocked(&w, marks, t);
    }
    REGRESS_ASSERT(!blocked, "time the task could not run in does not count");

    uint64_t from = t;
    while (!wdt_task_blocked(&w, marks, t) && t < from + 2ULL * WDT_TASK_LIMIT_US)
    {
        t += step;
    }
    REGRESS_ASSERT(t - from > WDT_TASK_LIMIT_US - 2000000ULL && t - from <= WDT_TASK_LIMIT_US, "a blocked one is found");
    REGRESS_ASSERT(!wdt_task_blocked(&w, marks + 1U, t), "one pass clears it");
}

/* A join without a beacon RSN IE still works and is counted */
static void test_missing_beacon_ie(void)
{
    uint8_t an[WPA2_NONCE_LEN];
    wpa2_ptk_t ptk;
    wpa2_telemetry_t t;
    memset(an, 0x55, sizeof(an));
    ap_setup();
    g_wpa_drv_host.ap_rsn_ie = NULL;
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    ap_ptk(an, &ptk);
    REGRESS_ASSERT(ap_m3(an, &ptk, 0x11U, 1U) == WPA2_OK && wpa2_client_is_authenticated(), "join still works");
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(t.rsn_ie_unchecked == 1U, "skipped downgrade check is counted");
    wpa2_client_on_disconnected(3U);
}

/* A join from the start: the blob picks the AP, four messages, M4 transmitted */
static void ap_join(const uint8_t *an, wpa2_ptk_t *p)
{
    wpa2_client_on_disconnected(3U);
    wpa2_client_sta_connect(s_ap);
    ap_m1(an);
    ap_ptk(an, p);
    ap_m3(an, p, 0x11U, 1U);
}

/* The join that follows a refused key: nothing is left over from the failure */
static void expect_clean_join(const uint8_t *an, const char *why)
{
    wpa2_ptk_t p;
    wpa2_telemetry_t t;
    g_wpa_drv_host.fail_set_key_call = 0U;
    uint32_t keys = g_wpa_drv_host.set_key_calls;
    uint32_t done = g_wpa_drv_host.auth_done_calls;
    uint32_t left = g_wpa_drv_host.disconnect_calls;
    ap_join(an, &p);
    wpa2_client_tick();
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(wpa2_client_is_authenticated() && t.has_ptk && t.has_gtk && t.last_fail == WPA2_FAIL_NONE &&
                   g_wpa_drv_host.set_key_calls == keys + 2U && g_wpa_drv_host.auth_done_calls == done + 1U &&
                   g_wpa_drv_host.disconnect_calls == left, why);
}

/* The driver refuses the PTK (fail_call 1) or the GTK (2) on a join */
static void test_key_install_failure_on_join(uint32_t fail_call)
{
    uint8_t an[WPA2_NONCE_LEN];
    wpa2_ptk_t p;
    wpa2_telemetry_t t;
    memset(an, 0x33, sizeof(an));

    ap_setup();
    g_wpa_drv_host.fail_set_key_call = fail_call;
    ap_join(an, &p);
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(!wpa2_client_is_authenticated() && t.state == WPA2_STATE_FAILED &&
                   g_wpa_drv_host.auth_done_calls == 0U, "refused key: port stays closed");
    REGRESS_ASSERT(t.last_fail == WPA2_FAIL_KEY_INSTALL && t.handshakes_completed == 0U,
                   "refused key: failure reported, not cleared");
    REGRESS_ASSERT(t.has_ptk == (fail_call > 1U) && !t.has_gtk && g_wpa_drv_host.set_key_calls == fail_call,
                   "only keys the driver took count as installed; a refused PTK stops the GTK");
    REGRESS_ASSERT(g_wpa_drv_host.disconnect_calls == 0U, "no driver teardown inside the TX-done callback");
    wpa2_client_tick();
    wpa2_client_tick();
    REGRESS_ASSERT(g_wpa_drv_host.disconnect_calls == 1U, "the main loop leaves the network, once");

    /* A retransmitted M3 and a late TX done change nothing */
    REGRESS_ASSERT(ap_m3(an, &p, 0x11U, 1U) != WPA2_OK, "M3 retransmit ignored after the failure");
    sta_tx_done();
    REGRESS_ASSERT(g_wpa_drv_host.set_key_calls == fail_call && g_wpa_drv_host.auth_done_calls == 0U &&
                   !wpa2_client_is_authenticated(), "no install, no open port from late frames");
    expect_clean_join(an, "a normal join works after the failed one");

    /* A new association before the main loop ran is not torn down */
    g_wpa_drv_host.fail_set_key_call = g_wpa_drv_host.set_key_calls + 1U;
    ap_join(an, &p);
    expect_clean_join(an, "a pending leave does not hit the next association");
    wpa2_client_on_disconnected(3U);
}

static void test_group_rekey_install_failure(void)
{
    uint8_t an[WPA2_NONCE_LEN];
    wpa2_ptk_t p;
    wpa2_telemetry_t t;
    memset(an, 0x33, sizeof(an));

    ap_setup();
    ap_join(an, &p);
    uint32_t tx = g_wpa_drv_host.tx_calls;
    g_wpa_drv_host.fail_set_key_call = g_wpa_drv_host.set_key_calls + 1U;
    REGRESS_ASSERT(ap_group(&p, 0x22U, 2U) == WPA2_ERR_KEY_INSTALL && g_wpa_drv_host.tx_calls == tx,
                   "refused group key: no group message 2");
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(t.state == WPA2_STATE_FAILED && t.last_fail == WPA2_FAIL_KEY_INSTALL &&
                   t.group_rekeys == 0U && g_wpa_drv_host.deauth_calls == 1U, "and the station deauthenticates");
    expect_clean_join(an, "a normal join works after the failed group rekey");
    wpa2_client_on_disconnected(3U);
}

static void test_ptk_rekey_install_failure(void)
{
    uint8_t an1[WPA2_NONCE_LEN];
    uint8_t an2[WPA2_NONCE_LEN];
    wpa2_ptk_t p1;
    wpa2_ptk_t p2;
    wpa2_telemetry_t t;
    memset(an1, 0x33, sizeof(an1));
    memset(an2, 0x44, sizeof(an2));

    ap_setup();
    ap_join(an1, &p1);
    g_wpa_drv_host.random_fill = 0x7CU;
    g_wpa_drv_host.fail_set_key_call = g_wpa_drv_host.set_key_calls + 1U;
    ap_m1(an2);
    ap_ptk(an2, &p2);
    ap_m3(an2, &p2, 0x11U, 1U);
    wpa2_client_tick();
    wpa2_client_get_telemetry(&t);
    REGRESS_ASSERT(!wpa2_client_is_authenticated() && t.last_fail == WPA2_FAIL_KEY_INSTALL &&
                   g_wpa_drv_host.auth_done_calls == 1U && g_wpa_drv_host.disconnect_calls == 1U &&
                   t.handshakes_completed == 1U, "refused PTK on a rekey: the session ends");
    expect_clean_join(an1, "a normal join works after the failed PTK rekey");
    wpa2_client_on_disconnected(3U);
}

void regress_wifi(void)
{
    printf("  [TEST] regressions: wifi...\n");
    test_key_reinstallation();
    test_m4_tx_failure_recovers();
    test_m4_several_in_flight();
    test_rekey_unconfirmed_leaves();
    test_forged_m1();
    test_stop_ends_handshake();
    test_large_key_data();
    test_clear_forgets_pmk();
    test_key_install_failure_on_join(1U);
    test_key_install_failure_on_join(2U);
    test_group_rekey_install_failure();
    test_ptk_rekey_install_failure();
    test_full_length_credentials();
    test_ssid_printable();
    test_health_verdict();
    test_oom_message_with_interrupts_on();
    test_heap_damage_restarts();
    test_heap_exhaustion_restarts();
    test_gpio_flash_pins();
    test_driver_errors();
    test_init_failure_resets();
    test_init_failure_late_retry();
    test_stop_sta_keeps_interface();
    test_world_safe_channels();
    test_wait_feed_decision();
    test_task_watch();
    test_missing_beacon_ie();
    wpa2_client_init();
    wpa_drv_host_reset();
}
