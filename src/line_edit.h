/*
 * src/line_edit.h
 *
 * Line editor of the serial console: one character in, one event out. No I/O here, so the
 * host tests run the same code as the board; console.c does the echo.
 */

#ifndef LINE_EDIT_H
#define LINE_EDIT_H

#include <stddef.h>
#include <stdbool.h>

#define LINE_EDIT_MAX_LEN   128U    /* with the terminating NUL */

typedef struct {
    char   buf[LINE_EDIT_MAX_LEN];
    size_t len;
    bool   prev_was_cr;
    bool   overflow;                /* characters were dropped: the line must not run */
    bool   non_ascii;               /* likewise, for bytes of another character set */
} line_edit_t;

typedef enum {
    LINE_EDIT_IGNORED = 0,          /* nothing to echo */
    LINE_EDIT_ADDED,                /* the character was stored */
    LINE_EDIT_ERASED,               /* the last character was removed */
    LINE_EDIT_DONE,                 /* out holds the line */
    LINE_EDIT_TOO_LONG,             /* line ended but did not fit: out is empty */
    LINE_EDIT_NOT_ASCII             /* line ended but had non-ASCII characters: out is empty */
} line_edit_event_t;

/* Feeds one character; on DONE, TOO_LONG and NOT_ASCII out (max_len > 0 bytes) is written and the editor is empty */
line_edit_event_t line_edit_feed(line_edit_t *ed, char c, char *out, size_t max_len);

#endif /* LINE_EDIT_H */
