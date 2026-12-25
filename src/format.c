/*
 * Iron V - Minimal printf formatter. Portable: in the firmware and in the host tests.
 * Placed in IRAM like utils.c (ld/link.ld). The libc names (snprintf, ...) stay in utils.c.
 */
#include "utils.h"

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

    size_t written = 0U;
    size_t max_chars = size - 1U;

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
            while (*fmt == 'l' || *fmt == 'h' || *fmt == 'z') fmt++;

            if (*fmt == 's')
            {
                const char *s = va_arg(ap, const char *);
                if (s == NULL) s = "(null)";
                int slen = 0;
                while (s[slen] != '\0') slen++;
                if (!left_justify)
                {
                    while (width > slen && written < max_chars)
                    {
                        buf[written++] = ' ';
                        width--;
                    }
                }
                while (*s != '\0' && written < max_chars)
                {
                    buf[written++] = *s++;
                }
                if (left_justify)
                {
                    while (width > slen && written < max_chars)
                    {
                        buf[written++] = ' ';
                        width--;
                    }
                }
            }
            else if (*fmt == 'd' || *fmt == 'i')
            {
                int val = va_arg(ap, int);
                int is_neg = (val < 0);
                if (is_neg)
                {
                    val = -val;
                }
                char num_buf[16];
                int n_idx = 0;
                if (val == 0) num_buf[n_idx++] = '0';
                while (val > 0)
                {
                    num_buf[n_idx++] = (char)('0' + (val % 10));
                    val /= 10;
                }
                if (is_neg) num_buf[n_idx++] = '-';
                if (!left_justify)
                {
                    while (width > n_idx && written < max_chars)
                    {
                        buf[written++] = pad_zero ? '0' : ' ';
                        width--;
                    }
                }
                for (int i = n_idx - 1; i >= 0 && written < max_chars; i--)
                {
                    buf[written++] = num_buf[i];
                }
                if (left_justify)
                {
                    while (width > n_idx && written < max_chars)
                    {
                        buf[written++] = ' ';
                        width--;
                    }
                }
            }
            else if (*fmt == 'u')
            {
                uint32_t val = va_arg(ap, uint32_t);
                char num_buf[16];
                int n_idx = 0;
                if (val == 0U) num_buf[n_idx++] = '0';
                while (val > 0U)
                {
                    num_buf[n_idx++] = (char)('0' + (val % 10U));
                    val /= 10U;
                }
                if (!left_justify)
                {
                    while (width > n_idx && written < max_chars)
                    {
                        buf[written++] = pad_zero ? '0' : ' ';
                        width--;
                    }
                }
                for (int i = n_idx - 1; i >= 0 && written < max_chars; i--)
                {
                    buf[written++] = num_buf[i];
                }
                if (left_justify)
                {
                    while (width > n_idx && written < max_chars)
                    {
                        buf[written++] = ' ';
                        width--;
                    }
                }
            }
            else if (*fmt == 'x' || *fmt == 'X' || *fmt == 'p')
            {
                uint32_t val = va_arg(ap, uint32_t);
                char hex_digits[] = "0123456789abcdef";
                char hex_buf[16];
                int h_idx = 0;
                if (val == 0U) hex_buf[h_idx++] = '0';
                while (val > 0U)
                {
                    hex_buf[h_idx++] = hex_digits[val & 0x0FU];
                    val >>= 4U;
                }
                if (!left_justify)
                {
                    while (width > h_idx && written < max_chars)
                    {
                        buf[written++] = pad_zero ? '0' : ' ';
                        width--;
                    }
                }
                for (int i = h_idx - 1; i >= 0 && written < max_chars; i--)
                {
                    buf[written++] = hex_buf[i];
                }
                if (left_justify)
                {
                    while (width > h_idx && written < max_chars)
                    {
                        buf[written++] = ' ';
                        width--;
                    }
                }
            }
            else if (*fmt == 'f')
            {
                (void)va_arg(ap, double);
                const char *fstr = "0.00";
                while (*fstr != '\0' && written < max_chars)
                {
                    buf[written++] = *fstr++;
                }
            }
            else if (*fmt == 'c')
            {
                int c = va_arg(ap, int);
                if (written < max_chars) buf[written++] = (char)c;
            }
            else if (*fmt == '%')
            {
                if (written < max_chars) buf[written++] = '%';
            }
            else
            {
                if (written < max_chars) buf[written++] = '%';
                if (*fmt != '\0' && written < max_chars) buf[written++] = *fmt;
            }
        }
        else
        {
            if (written < max_chars) buf[written++] = *fmt;
        }
        if (*fmt != '\0')
        {
            fmt++;
        }
    }

    buf[written] = '\0';
    return (int)written;
}

int mini_snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int res = mini_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return res;
}
