/* Regression tests: the printf formatter (src/format.c) */
#include "regress.h"
#include <limits.h>
#include "string.h"
#include "utils.h"

#define FMT_BUF_LEN   64U
#define FMT_GUARD     0x5A    /* fills the buffer; bytes past the given size must keep it */

/* Output, return value (characters written) and nothing past size */
#define FMT_CHECK_N(size, want, ...) do {                                                        \
    char buf_[FMT_BUF_LEN];                                                                      \
    memset(buf_, FMT_GUARD, sizeof(buf_));                                                       \
    int n_ = mini_snprintf(buf_, (size), __VA_ARGS__);                                           \
    REGRESS_ASSERT(strcmp(buf_, (want)) == 0 && n_ == (int)strlen(want), "format gives " want);  \
    for (size_t i_ = (size); i_ < sizeof(buf_); i_++)                                            \
    {                                                                                            \
        REGRESS_ASSERT(buf_[i_] == FMT_GUARD, "format stays inside the buffer: " want);          \
    }                                                                                            \
} while (0)

#define FMT_CHECK(want, ...) FMT_CHECK_N(FMT_BUF_LEN, want, __VA_ARGS__)

static void regress_format_conversions(void)
{
    FMT_CHECK("plain", "plain");
    FMT_CHECK("abc|", "%s|", "abc");
    FMT_CHECK("(null)|", "%s|", (const char *)NULL);
    FMT_CHECK("-42 42 0", "%d %i %d", -42, 42, 0);
    FMT_CHECK("2147483647", "%d", INT_MAX);
    FMT_CHECK("-2147483648", "%d", INT_MIN);
    FMT_CHECK("0 4294967295", "%u %u", 0U, UINT32_MAX);
    FMT_CHECK("0 deadbeef cafe", "%x %x %X", 0U, 0xDEADBEEFU, 0xCAFEU);    /* %X is lowercase */
    FMT_CHECK("40800000", "%p", 0x40800000U);
    FMT_CHECK("A%", "%c%%", 'A');
    FMT_CHECK("0.00 7", "%f %d", 1.5, 7);                                   /* no floating point */
    FMT_CHECK("%q", "%q");
    FMT_CHECK("50%", "50%");
    FMT_CHECK("1 2 3", "%lu %hu %zu", 1U, 2U, 3U);                          /* 32-bit on the target */
}

static void regress_format_64bit(void)
{
    FMT_CHECK("18446744073709551615", "%llu", UINT64_MAX);
    FMT_CHECK("4294967296 1000000000000 0", "%llu %llu %llu", 4294967296ULL, 1000000000000ULL, 0ULL);
    FMT_CHECK("-9223372036854775808", "%lld", LLONG_MIN);
    FMT_CHECK("9223372036854775807 -1", "%lld %lld", LLONG_MAX, -1LL);
    FMT_CHECK("123456789abcdef0", "%llx", 0x123456789ABCDEF0ULL);
    FMT_CHECK("[  5000000000][-05000000000]", "[%12llu][%012lld]", 5000000000ULL, -5000000000LL);
    FMT_CHECK("7 8 9", "%llu %d %u", 7ULL, 8, 9U);              /* the next argument is still in step */
}

static void regress_format_width(void)
{
    FMT_CHECK("[   ab][ab   ]", "[%5s][%-5s]", "ab", "ab");
    FMT_CHECK("[abcdef]", "[%3s]", "abcdef");
    FMT_CHECK("[   -5][-5   ]", "[%5d][%-5d]", -5, -5);
    FMT_CHECK("[00042][-0042]", "[%05d][%05d]", 42, -42);
    FMT_CHECK("[-42  ]", "[%-05d]", -42);
    FMT_CHECK("[  42][0042]", "[%4u][%04u]", 42U, 42U);
    FMT_CHECK("[  ff][00ff][ff  ]", "[%4x][%04x][%-4x]", 0xFFU, 0xFFU, 0xFFU);
    FMT_CHECK("[ 7][+7]", "[% 2d][+%d]", 7, 7);                             /* ' ' and '+' add nothing */
    FMT_CHECK("[abcd][ 12]", "[%.2s][%3.1d]", "abcd", 12);                  /* precision is skipped */
}

static void regress_format_truncation(void)
{
    FMT_CHECK_N(4U, "abc", "abcdef");
    FMT_CHECK_N(4U, "abc", "%s", "abcdef");
    FMT_CHECK_N(4U, "   ", "%8s", "x");
    FMT_CHECK_N(4U, "123", "%d", 123456);
    FMT_CHECK_N(4U, "x  ", "%-8s|", "x");
    FMT_CHECK_N(3U, "ab", "ab%c%%", 'c');
    FMT_CHECK_N(1U, "", "%u", 5U);

    char one = FMT_GUARD;
    REGRESS_ASSERT(mini_snprintf(&one, 0U, "%d", 1) == 0 && one == FMT_GUARD, "size 0 writes nothing");
    REGRESS_ASSERT(mini_snprintf(NULL, 8U, "%d", 1) == 0, "NULL buffer writes nothing");
    REGRESS_ASSERT(mini_snprintf(&one, 1U, NULL) == 0 && one == '\0', "NULL format gives an empty string");
}

void regress_format(void)
{
    regress_format_conversions();
    regress_format_64bit();
    regress_format_width();
    regress_format_truncation();
}
