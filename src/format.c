/*
 * Iron V - Minimal printf formatter. Portable: in the firmware and in the host tests.
 * Placed in IRAM like utils.c (ld/link.ld). The libc names (snprintf, ...) stay in utils.c.
 *
 * %s %d %i %u %x %X %p %c %% with '-', '0' and a width; ll selects 64 bits (%lld %llu %llx).
 * Precision is skipped, %X prints lowercase, %f prints 0.00. Returns the characters written.
 */
#include "utils.h"

#define FMT_NUM_LEN            24U     /* 20 digits of a 64-bit value and the sign */
#define FMT_BASE_DEC           10U
#define FMT_BASE_HEX           16U
#define FMT_LONG_LONG          2       /* number of 'l' modifiers that selects 64 bits */

typedef struct {
    char  *buf;
    size_t written;
    size_t max_chars;
} fmt_out_t;

static void fmt_put(fmt_out_t *o, char c)
{
    if (o->written < o->max_chars)
    {
        o->buf[o->written++] = c;
    }
}

/* Fills with c until len characters have reached the field width */
static void fmt_pad(fmt_out_t *o, char c, int len, int *width)
{
    while (*width > len && o->written < o->max_chars)
    {
        o->buf[o->written++] = c;
        (*width)--;
    }
}

static void fmt_number(fmt_out_t *o, uint64_t val, uint32_t base, int is_neg,
                       int width, int left_justify, int pad_zero)
{
    static const char digits[] = "0123456789abcdef";
    char num_buf[FMT_NUM_LEN];
    int n_idx = 0;

    /* 64-bit division (libgcc) only while the value needs it */
    while (val > UINT32_MAX)
    {
        num_buf[n_idx++] = digits[val % base];
        val /= base;
    }
    uint32_t low = (uint32_t)val;
    do
    {
        num_buf[n_idx++] = digits[low % base];
        low /= base;
    } while (low > 0U);
    if (is_neg) num_buf[n_idx++] = '-';

    if (!left_justify)
    {
        if (pad_zero && is_neg)
        {
            fmt_put(o, '-');          /* the sign goes before the zeros */
            n_idx--;
            width--;
        }
        fmt_pad(o, pad_zero ? '0' : ' ', n_idx, &width);
    }
    for (int i = n_idx - 1; i >= 0; i--)
    {
        fmt_put(o, num_buf[i]);
    }
    if (left_justify)
    {
        fmt_pad(o, ' ', n_idx, &width);
    }
}

int mini_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    if (buf == NULL || size == 0U)
    {
        return 0;
    }
    if (fmt == NULL)
    {
        buf[0] = '\0';
        return 0;
    }

    fmt_out_t o = { .buf = buf, .written = 0U, .max_chars = size - 1U };

    while (*fmt != '\0')
    {
        if (*fmt == '%')
        {
            fmt++;
            /* Optional flags */
            int left_justify = 0;
            int pad_zero = 0;
            int width = 0;
            while (*fmt == '-' || *fmt == '+' || *fmt == ' ' || *fmt == '0')
            {
                if (*fmt == '-') left_justify = 1;
                else if (*fmt == '0') pad_zero = 1;
                fmt++;
            }
            while (*fmt >= '0' && *fmt <= '9')
            {
                width = (width * 10) + (*fmt - '0');
                fmt++;
            }
            if (*fmt == '.')
            {
                fmt++;
                while (*fmt >= '0' && *fmt <= '9') fmt++;
            }
            int longs = 0;
            while (*fmt == 'l' || *fmt == 'h' || *fmt == 'z')
            {
                if (*fmt == 'l') longs++;
                fmt++;
            }

            if (*fmt == 's')
            {
                const char *s = va_arg(ap, const char *);
                if (s == NULL) s = "(null)";
                int slen = 0;
                while (s[slen] != '\0') slen++;
                if (!left_justify)
                {
                    fmt_pad(&o, ' ', slen, &width);
                }
                while (*s != '\0' && o.written < o.max_chars)
                {
                    fmt_put(&o, *s++);
                }
                if (left_justify)
                {
                    fmt_pad(&o, ' ', slen, &width);
                }
            }
            else if (*fmt == 'd' || *fmt == 'i')
            {
                long long val = (longs >= FMT_LONG_LONG) ? va_arg(ap, long long) : va_arg(ap, int);
                int is_neg = (val < 0);
                /* unsigned negation: also right for the most negative value */
                uint64_t mag = is_neg ? (0ULL - (uint64_t)val) : (uint64_t)val;
                fmt_number(&o, mag, FMT_BASE_DEC, is_neg, width, left_justify, pad_zero);
            }
            else if (*fmt == 'u' || *fmt == 'x' || *fmt == 'X' || *fmt == 'p')
            {
                uint64_t val = (longs >= FMT_LONG_LONG && *fmt != 'p') ? va_arg(ap, unsigned long long)
                                                                     : va_arg(ap, uint32_t);
                fmt_number(&o, val, (*fmt == 'u') ? FMT_BASE_DEC : FMT_BASE_HEX, 0,
                           width, left_justify, pad_zero);
            }
            else if (*fmt == 'f')
            {
                (void)va_arg(ap, double);
                const char *fstr = "0.00";
                while (*fstr != '\0')
                {
                    fmt_put(&o, *fstr++);
                }
            }
            else if (*fmt == 'c')
            {
                int c = va_arg(ap, int);
                fmt_put(&o, (char)c);
            }
            else if (*fmt == '%')
            {
                fmt_put(&o, '%');
            }
            else
            {
                fmt_put(&o, '%');
                if (*fmt != '\0') fmt_put(&o, *fmt);
            }
        }
        else
        {
            fmt_put(&o, *fmt);
        }
        if (*fmt != '\0')
        {
            fmt++;
        }
    }

    buf[o.written] = '\0';
    return (int)o.written;
}

int mini_snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int res = mini_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return res;
}
