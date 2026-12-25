/*
 * Iron V - Minimal JSON reader (REV-23). See json_lite.h.
 */
#include "json_lite.h"
#include "string.h"

void jl_init(jl_cur_t *c, const char *text, size_t len)
{
    c->p = text;
    c->end = text + len;
}

void jl_ws(jl_cur_t *c)
{
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n'))
    {
        c->p++;
    }
}

bool jl_take(jl_cur_t *c, char ch)
{
    jl_ws(c);
    if (c->p < c->end && *c->p == ch)
    {
        c->p++;
        return true;
    }
    return false;
}

bool jl_peek(jl_cur_t *c, char ch)
{
    jl_ws(c);
    return c->p < c->end && *c->p == ch;
}

#define JL_HEX_DIGITS          4U        /* digits of \uXXXX */
#define JL_HIGH_SURROGATE      0xD800U
#define JL_LOW_SURROGATE       0xDC00U
#define JL_SURROGATE_END       0xE000U
#define JL_SUPPLEMENTARY       0x10000U
#define JL_UTF8_CONT_MASK      0xC0U     /* continuation byte: 10xxxxxx */
#define JL_UTF8_CONT           0x80U
#define JL_UTF8_LEAD           0xC0U     /* first byte of a multi-byte sequence: 11xxxxxx */

static bool jl_hex4(const char **p, const char *end, uint32_t *out)
{
    if ((size_t)(end - *p) < JL_HEX_DIGITS)
    {
        return false;
    }
    uint32_t v = 0U;
    for (uint32_t i = 0U; i < JL_HEX_DIGITS; i++)
    {
        int digit = is_hex((*p)[i]);
        if (digit < 0)
        {
            return false;
        }
        v = (v << 4) | (uint32_t)digit;
    }
    *p += JL_HEX_DIGITS;
    *out = v;
    return true;
}

static size_t jl_utf8(uint32_t cp, char out[JL_UTF8_MAX])
{
    if (cp < 0x80U)
    {
        out[0] = (char)cp;
        return 1U;
    }
    size_t len = (cp < 0x800U) ? 2U : ((cp < JL_SUPPLEMENTARY) ? 3U : 4U);
    for (size_t i = len - 1U; i > 0U; i--)
    {
        out[i] = (char)(JL_UTF8_CONT | (cp & 0x3FU));
        cp >>= 6;
    }
    /* lead byte: len one bits, a zero, then the remaining bits */
    out[0] = (char)(((0xF0U << (4U - len)) & 0xFFU) | cp);
    return len;
}

size_t jl_unescape(const char **p, const char *end, char out[JL_UTF8_MAX])
{
    if (*p >= end)
    {
        return 0U;
    }
    char ch = *(*p)++;
    switch (ch)
    {
        case '"':
        case '\\':
        case '/': out[0] = ch;   return 1U;
        case 'b': out[0] = '\b'; return 1U;
        case 'f': out[0] = '\f'; return 1U;
        case 'n': out[0] = '\n'; return 1U;
        case 'r': out[0] = '\r'; return 1U;
        case 't': out[0] = '\t'; return 1U;
        case 'u': break;
        default:  return 0U;
    }

    uint32_t cp;
    if (!jl_hex4(p, end, &cp) || cp == 0U || (cp >= JL_LOW_SURROGATE && cp < JL_SURROGATE_END))
    {
        return 0U;
    }
    if (cp >= JL_HIGH_SURROGATE && cp < JL_LOW_SURROGATE)
    {
        uint32_t low;
        if ((size_t)(end - *p) < 2U || (*p)[0] != '\\' || (*p)[1] != 'u')
        {
            return 0U;
        }
        *p += 2;
        if (!jl_hex4(p, end, &low) || low < JL_LOW_SURROGATE || low >= JL_SURROGATE_END)
        {
            return 0U;
        }
        cp = JL_SUPPLEMENTARY + ((cp - JL_HIGH_SURROGATE) << 10) + (low - JL_LOW_SURROGATE);
    }
    return jl_utf8(cp, out);
}

/* Length of out[0..n) without the unfinished UTF-8 sequence at its end */
static size_t jl_utf8_drop_tail(const char *out, size_t n)
{
    size_t i = n;
    while (i > 0U && ((uint8_t)out[i - 1U] & JL_UTF8_CONT_MASK) == JL_UTF8_CONT)
    {
        i--;
    }
    return (i > 0U && (uint8_t)out[i - 1U] >= JL_UTF8_LEAD) ? (i - 1U) : n;
}

bool jl_string(jl_cur_t *c, char *out, size_t out_max, bool *truncated)
{
    if (truncated != NULL)
    {
        *truncated = false;
    }
    if (!jl_take(c, '"'))
    {
        return false;
    }
    size_t n = 0U;
    bool full = false;
    while (c->p < c->end && *c->p != '"')
    {
        char utf8[JL_UTF8_MAX];
        size_t len = 1U;
        utf8[0] = *c->p++;
        if (utf8[0] == '\\')
        {
            len = jl_unescape(&c->p, c->end, utf8);
            if (len == 0U)
            {
                return false;
            }
        }
        if (out == NULL || full)
        {
            continue;
        }
        if (n + len < out_max)
        {
            for (size_t i = 0U; i < len; i++)
            {
                out[n++] = utf8[i];
            }
            continue;
        }
        full = true;
        /* a raw multi-byte character arrives byte by byte: take back its start */
        if (((uint8_t)utf8[0] & JL_UTF8_CONT_MASK) == JL_UTF8_CONT)
        {
            n = jl_utf8_drop_tail(out, n);
        }
        if (truncated != NULL)
        {
            *truncated = true;
        }
    }
    if (c->p >= c->end)
    {
        return false;
    }
    c->p++;   /* closing quote */
    if (out != NULL && out_max > 0U)
    {
        out[n] = '\0';
    }
    return true;
}

static bool jl_is_num_char(char ch)
{
    return (ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.' || ch == 'e' || ch == 'E';
}

bool jl_is_number_start(jl_cur_t *c)
{
    jl_ws(c);
    return c->p < c->end && jl_is_num_char(*c->p);
}

bool jl_number(jl_cur_t *c, uint32_t *val, bool *is_int)
{
    jl_ws(c);
    uint32_t v = 0U;
    bool digits = false;
    bool plain = true;
    while (c->p < c->end && jl_is_num_char(*c->p))
    {
        char ch = *c->p++;
        if (ch >= '0' && ch <= '9')
        {
            digits = true;
            if (v <= JL_NUM_LIMIT)
            {
                v = v * JL_DEC_BASE + (uint32_t)(ch - '0');
            }
        }
        else
        {
            plain = false;
        }
    }
    if (!digits)
    {
        return false;
    }
    *val = v;
    *is_int = plain;
    return true;
}

static bool jl_literal(jl_cur_t *c, const char *lit)
{
    jl_ws(c);
    size_t n = strlen(lit);
    if ((size_t)(c->end - c->p) < n || strncmp(c->p, lit, n) != 0)
    {
        return false;
    }
    c->p += n;
    return true;
}

bool jl_bool(jl_cur_t *c, bool *out)
{
    if (jl_literal(c, "true"))
    {
        *out = true;
        return true;
    }
    if (jl_literal(c, "false"))
    {
        *out = false;
        return true;
    }
    return false;
}

static bool jl_skip_at(jl_cur_t *c, uint32_t depth);

static bool jl_skip_container(jl_cur_t *c, char close, bool keyed, uint32_t depth)
{
    if (depth >= JL_MAX_DEPTH)
    {
        return false;
    }
    if (jl_take(c, close))
    {
        return true;
    }
    for (;;)
    {
        if (keyed && (!jl_string(c, NULL, 0U, NULL) || !jl_take(c, ':')))
        {
            return false;
        }
        if (!jl_skip_at(c, depth + 1U))
        {
            return false;
        }
        if (jl_take(c, close))
        {
            return true;
        }
        if (!jl_take(c, ','))
        {
            return false;
        }
    }
}

static bool jl_skip_at(jl_cur_t *c, uint32_t depth)
{
    jl_ws(c);
    if (c->p >= c->end)
    {
        return false;
    }
    if (*c->p == '"')
    {
        return jl_string(c, NULL, 0U, NULL);
    }
    if (jl_take(c, '{'))
    {
        return jl_skip_container(c, '}', true, depth);
    }
    if (jl_take(c, '['))
    {
        return jl_skip_container(c, ']', false, depth);
    }
    bool b;
    if (jl_bool(c, &b) || jl_literal(c, "null"))
    {
        return true;
    }
    uint32_t v;
    bool is_int;
    return jl_number(c, &v, &is_int);
}

bool jl_skip_value(jl_cur_t *c)
{
    return jl_skip_at(c, 0U);
}

bool jl_at_end(jl_cur_t *c)
{
    jl_ws(c);
    while (c->p < c->end && *c->p == '\0')
    {
        c->p++;
    }
    return c->p == c->end;
}
