/* Regression tests: JSON string escapes (src/json_lite.c and the configure endpoint) */
#include "regress.h"
#include <stdlib.h>
#include "string.h"
#include "json_lite.h"
#include "provisioning.h"
#include "wifi.h"

#define RJ_OUT_LEN     64U
#define RJ_RESP_LEN    256U

/* Parses the string literal text (quotes included) from a buffer of exactly its length */
static bool rj_parse(const char *text, char *out, size_t out_max, bool *truncated)
{
    size_t len = strlen(text);
    char *exact = malloc(len);      /* a read past the end is caught by the address sanitizer */
    if (exact == NULL)
    {
        return false;
    }
    memcpy(exact, text, len);
    jl_cur_t c;
    jl_init(&c, exact, len);
    bool ok = jl_string(&c, out, out_max, truncated);
    free(exact);
    return ok;
}

static void regress_json_decode(void)
{
    static const struct { const char *in; const char *want; } cases[] = {
        { "\"a\\\"b\\\\c\\/d\"",         "a\"b\\c/d" },
        { "\"\\b\\f\\n\\r\\t\"",         "\b\f\n\r\t" },
        { "\"\\u0041\\u00e9\\u20AC\"",   "A\xC3\xA9\xE2\x82\xAC" },
        { "\"\\ud83d\\ude00\"",          "\xF0\x9F\x98\x80" },          /* surrogate pair */
        { "\"\\u007f\\u0080\\u07ff\\u0800\\uffff\"", "\x7F\xC2\x80\xDF\xBF\xE0\xA0\x80\xEF\xBF\xBF" },
    };
    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        char out[RJ_OUT_LEN];
        bool truncated = true;
        REGRESS_ASSERT(rj_parse(cases[i].in, out, sizeof(out), &truncated) && !truncated &&
                       strcmp(out, cases[i].want) == 0, cases[i].in);
    }

    static const char *const bad[] = {
        "\"\\x41\"", "\"\\'\"", "\"\\u0000\"", "\"\\u12g4\"", "\"\\u12\"",
        "\"\\udc00\"", "\"\\ud800\"", "\"\\ud800x\"", "\"\\ud800\\n\"", "\"\\ud800\\u0041\"",
        /* cut off inside an escape: nothing behind the end may be read */
        "\"\\", "\"\\u", "\"\\u00", "\"\\ud83d", "\"\\ud83d\\", "\"\\ud83d\\u", "\"\\ud83d\\ude0",
    };
    for (size_t i = 0U; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        char out[RJ_OUT_LEN];
        REGRESS_ASSERT(!rj_parse(bad[i], out, sizeof(out), NULL), bad[i]);
        REGRESS_ASSERT(!rj_parse(bad[i], NULL, 0U, NULL), bad[i]);      /* skipped values too */
    }
}

/* A character that does not fit is left out whole, and nothing follows it */
static void regress_json_truncation(void)
{
    static const struct { const char *in; size_t max; const char *want; bool cut; } cases[] = {
        { "\"ab\\u00e9z\"",       4U, "ab", true },
        { "\"ab\\u00e9\"",        5U, "ab\xC3\xA9", false },
        { "\"ab\xC3\xA9z\"",      4U, "ab", true },         /* raw UTF-8 */
        { "\"a\xF0\x9F\x98\x80\"", 5U, "a", true },
        { "\"ab\\ud83d\\ude00\"", 6U, "ab", true },
        { "\"\xE2\x82\xAC\"",     3U, "", true },
        { "\"abcd\"",             4U, "abc", true },
    };
    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        char out[RJ_OUT_LEN];
        bool truncated = false;
        bool ok = rj_parse(cases[i].in, out, cases[i].max, &truncated);
        REGRESS_ASSERT(ok && truncated == cases[i].cut && strcmp(out, cases[i].want) == 0, cases[i].in);
    }
}

/* Sends a configure request from the setup network; true if exactly these credentials were saved */
static bool rj_configure(const char *body, const char *ssid, const char *pass)
{
    char resp[RJ_RESP_LEN];
    wifi_credentials_t creds;
    (void)provisioning_clear_credentials();
    provisioning_http_handler_configure(body, resp, sizeof(resp));
    bool saved = provisioning_get_credentials(&creds) == PROV_OK;
    if (ssid == NULL)
    {
        return !saved;
    }
    return saved && strcmp(creds.ssid, ssid) == 0 && strcmp(creds.passphrase, pass) == 0;
}

static void regress_json_configure(void)
{
    (void)provisioning_init();
    REGRESS_ASSERT(wifi_start_ap("rj-setup", NULL, 1U) == WIFI_OK, "setup network up");

    REGRESS_ASSERT(rj_configure("{\"ssid\":\"a\\\"b\\\\c\",\"password\":\"x\\/y12345678\"}",
                                "a\"b\\c", "x/y12345678"), "quote, backslash and solidus");
    REGRESS_ASSERT(rj_configure("{\"ssid\":\"caf\\u00e9 \\ud83d\\ude00\",\"password\":\"pw\\u00e912345\\t\"}",
                                "caf\xC3\xA9 \xF0\x9F\x98\x80", "pw\xC3\xA9" "12345\t"), "\\u and \\t");
    REGRESS_ASSERT(rj_configure("{\"ssid\":\"abcdefghijklmnopqrstuvwxyz0123\\u00e9\",\"password\":\"12345678\"}",
                                "abcdefghijklmnopqrstuvwxyz0123\xC3\xA9", "12345678"), "32 bytes of SSID fit");
    REGRESS_ASSERT(rj_configure("{\"ssid\":\"abcdefghijklmnopqrstuvwxyz01234\\u00e9\",\"password\":\"12345678\"}",
                                NULL, NULL), "33 bytes are too long, not cut");

    static const char *const bad[] = {
        "{\"ssid\":\"a\\qb\",\"password\":\"12345678\"}",
        "{\"ssid\":\"a\\u0000b\",\"password\":\"12345678\"}",
        "{\"ssid\":\"a\\ud800b\",\"password\":\"12345678\"}",
        "{\"ssid\":\"net\",\"password\":\"12345678\\udc00\"}",
        "{\"ssid\":\"net\",\"password\":\"12345678\\u00",
        "{\"ssid\":\"net\\",
    };
    for (size_t i = 0U; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        REGRESS_ASSERT(rj_configure(bad[i], NULL, NULL), bad[i]);
    }

    /* Form encoding is as before: backslashes are ordinary characters */
    REGRESS_ASSERT(rj_configure("ssid=a%5Cu0041+b&password=12345678", "a\\u0041 b", "12345678"),
                   "form-encoded input");

    (void)provisioning_clear_credentials();
    (void)wifi_stop_ap();
}

void regress_json(void)
{
    regress_json_decode();
    regress_json_truncation();
    regress_json_configure();
}
