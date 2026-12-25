/* Regression tests: misc */
#include "regress.h"
#include "string.h"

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

void regress_misc(void)
{
    printf("  [TEST] regressions: misc...\n");
    regress_strncpy_exact_length();
}
