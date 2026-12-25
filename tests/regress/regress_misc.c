/* Regression tests: misc */
#include "regress.h"
#include "string.h"
#include "shell.h"
#include "nvs.h"
#include "looptime.h"

#define MISC_STRNCPY_GUARD      0xA5U    /* bytes around the destination; must never change */
#define MISC_STRNCPY_FILL       0xEEU    /* destination bytes before the call; only [0, n) may change */
#define MISC_STRNCPY_GUARD_LEN  8U
#define MISC_STRNCPY_DEST_LEN   16U

typedef char *(*misc_strncpy_fn_t)(char *dest, const char *src, size_t n);

/* Volatile, so the compiler cannot see the callee and replace the call with a builtin or libc copy */
static misc_strncpy_fn_t volatile s_misc_strncpy = strncpy;

/* Copies src with n bytes of room and checks every byte of the buffer against the standard result */
static void misc_strncpy_case(const char *src, size_t n, const char *label)
{
    unsigned char buf[MISC_STRNCPY_GUARD_LEN + MISC_STRNCPY_DEST_LEN + MISC_STRNCPY_GUARD_LEN];
    char *dest = (char *)&buf[MISC_STRNCPY_GUARD_LEN];
    size_t src_len = strlen(src);

    memset(buf, MISC_STRNCPY_GUARD, sizeof(buf));
    memset(dest, MISC_STRNCPY_FILL, MISC_STRNCPY_DEST_LEN);

    char *ret = s_misc_strncpy(dest, src, n);
    REGRESS_ASSERT(ret == dest, label);

    for (size_t i = 0U; i < n; i++)
    {
        char want = (i < src_len) ? src[i] : '\0';
        REGRESS_ASSERT((unsigned char)dest[i] == (unsigned char)want, label);
    }
    for (size_t i = n; i < MISC_STRNCPY_DEST_LEN; i++)
    {
        REGRESS_ASSERT((unsigned char)dest[i] == MISC_STRNCPY_FILL, label);
    }
    for (size_t i = 0U; i < MISC_STRNCPY_GUARD_LEN; i++)
    {
        REGRESS_ASSERT(buf[i] == MISC_STRNCPY_GUARD, label);
        REGRESS_ASSERT(buf[MISC_STRNCPY_GUARD_LEN + MISC_STRNCPY_DEST_LEN + i] == MISC_STRNCPY_GUARD, label);
    }
}

/* strncpy wrote n+1 bytes when the source was shorter than n: the NUL terminator was not counted */
static void regress_strncpy_exact_length(void)
{
    misc_strncpy_case("abc", 0U, "strncpy n=0 writes nothing");
    misc_strncpy_case("ab", 5U, "strncpy short source writes exactly n bytes");
    misc_strncpy_case("abcde", 5U, "strncpy source equal to n writes no terminator");
    misc_strncpy_case("abcdefgh", 5U, "strncpy longer source writes exactly n bytes");
    misc_strncpy_case("", 4U, "strncpy empty source pads exactly n bytes");
    misc_strncpy_case("a", 1U, "strncpy one byte into one byte");
}

/* nvs has no type query: a u32 entry is 4 bytes, a text entry is its characters (nvs_get_u32 does not check) */
static void misc_nvs_set_text(const char *key, const char *value, const char *expect, const char *label)
{
    char cmd[NVS_KEY_MAX_LEN + NVS_VAL_MAX_LEN + 16U];
    uint8_t raw[NVS_VAL_MAX_LEN];
    size_t len = 0U;

    snprintf(cmd, sizeof(cmd), "nvs set %s %s", key, value);
    shell_execute(cmd);
    REGRESS_ASSERT(nvs_get_blob(key, raw, sizeof(raw), &len) == NVS_OK, label);
    REGRESS_ASSERT(len == strlen(expect) + 1U && memcmp(raw, expect, len) == 0, label);   /* text is stored with its NUL */
}

static void misc_nvs_set_number(const char *key, const char *value, uint32_t expect, const char *label)
{
    char cmd[NVS_KEY_MAX_LEN + NVS_VAL_MAX_LEN + 16U];
    uint8_t raw[NVS_VAL_MAX_LEN];
    size_t len = 0U;
    uint32_t num = 0U;

    snprintf(cmd, sizeof(cmd), "nvs set %s %s", key, value);
    shell_execute(cmd);
    REGRESS_ASSERT(nvs_get_blob(key, raw, sizeof(raw), &len) == NVS_OK, label);
    REGRESS_ASSERT(len == sizeof(uint32_t), label);
    REGRESS_ASSERT(nvs_get_u32(key, &num) == NVS_OK && num == expect, label);
}

/* An unquoted value is a number only when the whole token is one that fits in 32 bits */
static void regress_nvs_set_value_types(void)
{
    nvs_snapshot_t snap;
    bool rewritten = false;

    REGRESS_ASSERT(nvs_init() == NVS_OK, "nvs_init before the nvs set test");
    REGRESS_ASSERT(nvs_snapshot_save(&snap) == NVS_OK, "nvs snapshot before the nvs set test");

    misc_nvs_set_text("misc_t_ip", "192.168.1.10", "192.168.1.10", "dotted address is stored as text");
    misc_nvs_set_text("misc_t_floor", "3rdfloor", "3rdfloor", "digits followed by letters are text");
    misc_nvs_set_text("misc_t_ovf", "4294967296", "4294967296", "decimal above 32 bits is text");
    misc_nvs_set_text("misc_t_hex9", "0x123456789", "0x123456789", "hex with 9 digits is text");
    misc_nvs_set_text("misc_t_hex0", "0x", "0x", "0x with no digits is text");
    misc_nvs_set_text("misc_t_quote", "\"42\"", "42", "quoted digits are text");
    misc_nvs_set_number("misc_t_max", "4294967295", 0xFFFFFFFFU, "largest decimal is a number");
    misc_nvs_set_number("misc_t_hexmax", "0xFFFFFFFF", 0xFFFFFFFFU, "eight hex digits are a number");
    misc_nvs_set_number("misc_t_hex", "0x1F", 0x1FU, "hex value is a number");
    misc_nvs_set_number("misc_t_dec", "42", 42U, "all-digit value is a number");
    misc_nvs_set_number("misc_t_zero", "007", 7U, "leading zeros are decimal");

    REGRESS_ASSERT(nvs_snapshot_restore(&snap, &rewritten) == NVS_OK, "nvs snapshot restored after the nvs set test");
}

/* Call counters were 32-bit: after 2^32 calls the average divided by the wrapped count */
static void regress_looptime_counters(void)
{
    looptime_reset(0U);
    loop_stats_t *s = (loop_stats_t *)looptime_get();     /* preset a long-running window */
    loop_client_stats_t *c = &s->clients[LOOP_CLIENT_TCP];
    c->calls = UINT32_MAX;
    c->total_us = 10ULL * UINT32_MAX;
    s->hist[0] = UINT32_MAX;

    looptime_iter_begin(100U);
    looptime_mark(LOOP_CLIENT_TCP, 110U);
    looptime_iter_end(110U);

    REGRESS_ASSERT(c->calls == (uint64_t)UINT32_MAX + 1U, "call counter passes 32 bits");
    REGRESS_ASSERT(s->hist[0] == (uint64_t)UINT32_MAX + 1U, "histogram counter passes 32 bits");
    REGRESS_ASSERT(looptime_avg_us(c) == 10U, "average over more than 2^32 calls");
    c->calls = 1U;
    c->total_us = UINT64_MAX;
    REGRESS_ASSERT(looptime_avg_us(c) == UINT32_MAX, "average is clamped, not truncated");
    c->calls = 0U;
    REGRESS_ASSERT(looptime_avg_us(c) == 0U, "no calls, no average");
    looptime_reset(0U);
}

/* A ninth digit silently pushed the first one out: poke 0x123456780 wrote to 0x23456780 */
static void regress_htoi_overflow(void)
{
    static const struct { const char *in; bool ok; uint32_t value; } cases[] = {
        { "FFFFFFFF", true, 0xFFFFFFFFU },
        { "0x000000001", true, 1U },                 /* leading zeros do not count */
        { "00000000FFFFFFFF", true, 0xFFFFFFFFU },
        { "100000000", false, 0U },
        { "0x123456780", false, 0U },
        { "0x0FFFFFFFFF", false, 0U },
    };
    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        char text[24];
        strcpy(text, cases[i].in);
        char *p = text;
        uint32_t value = 0x5A5A5A5AU;
        bool ok = s_htoi(&p, &value) != 0;
        REGRESS_ASSERT(ok == cases[i].ok && value == cases[i].value, cases[i].in);
        REGRESS_ASSERT(p == (cases[i].ok ? text + strlen(text) : text), "position moves only on success");
    }
}

void regress_misc(void)
{
    printf("  [TEST] regressions: misc...\n");
    regress_strncpy_exact_length();
    regress_nvs_set_value_types();
    regress_looptime_counters();
    regress_htoi_overflow();
}
