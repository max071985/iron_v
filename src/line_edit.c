/*
 * src/line_edit.c
 *
 * Line editor of the serial console (see line_edit.h).
 */

#include "line_edit.h"
#include "utils.h"

line_edit_event_t line_edit_feed(line_edit_t *ed, char c, char *out, size_t max_len)
{
    /* The '\n' of a CRLF pair is not a second, blank line */
    bool crlf = ed->prev_was_cr && c == '\n';
    ed->prev_was_cr = (c == '\r');
    if (crlf)
    {
        return LINE_EDIT_IGNORED;
    }

    if (c == '\r' || c == '\n')
    {
        /* A cut-off command could do something else than what was typed: hand over nothing */
        bool too_long = ed->overflow || ed->len >= max_len;
        bool non_ascii = ed->non_ascii;
        size_t n = (too_long || non_ascii) ? 0U : ed->len;
        for (size_t i = 0U; i < n; i++)
        {
            out[i] = ed->buf[i];
        }
        out[n] = '\0';
        ed->len = 0U;
        ed->overflow = false;
        ed->non_ascii = false;
        if (too_long)
        {
            return LINE_EDIT_TOO_LONG;
        }
        return non_ascii ? LINE_EDIT_NOT_ASCII : LINE_EDIT_DONE;
    }

    if (c == ASCII_BS || c == ASCII_DEL)
    {
        if (ed->len == 0U)
        {
            return LINE_EDIT_IGNORED;
        }
        ed->len--;
        return LINE_EDIT_ERASED;
    }

    if ((unsigned char)c > ASCII_DEL)
    {
        ed->non_ascii = true;   /* e.g. a passphrase with an umlaut: not the text that was typed */
        return LINE_EDIT_IGNORED;
    }
    if (c < ASCII_PRINTABLE_MIN || c > ASCII_PRINTABLE_MAX)
    {
        return LINE_EDIT_IGNORED;
    }
    if (ed->len >= LINE_EDIT_MAX_LEN - 1U)
    {
        ed->overflow = true;
        return LINE_EDIT_IGNORED;
    }
    ed->buf[ed->len++] = c;
    return LINE_EDIT_ADDED;
}
