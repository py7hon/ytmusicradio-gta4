/* proto.h - line protocol helpers shared by the ASI plugin and unit tests.
 * Protocol: UTF-8 lines, tab-separated fields, '\n' terminated.
 * Fields must never contain tabs or newlines; proto_sanitize enforces that. */
#ifndef YTM_PROTO_H
#define YTM_PROTO_H

#include <string.h>
#include <stddef.h>

/* Split line in place on tabs. Returns field count (<= max_fields).
 * Trailing \r\n stripped. Empty fields are preserved. */
static int proto_split(char *line, char **fields, int max_fields)
{
    int n = 0;
    char *p = line;
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        line[--len] = '\0';
    if (max_fields <= 0)
        return 0;
    fields[n++] = p;
    while (*p && n < max_fields) {
        if (*p == '\t') {
            *p = '\0';
            fields[n++] = p + 1;
        }
        p++;
    }
    return n;
}

/* Copy src to dst replacing tab/CR/LF with space; always NUL-terminates. */
static void proto_sanitize(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (cap == 0)
        return;
    if (!src)
        src = "";
    for (; src[i] && i + 1 < cap; i++) {
        char c = src[i];
        dst[i] = (c == '\t' || c == '\r' || c == '\n') ? ' ' : c;
    }
    dst[i] = '\0';
}

/* Decode one UTF-8 codepoint; returns bytes consumed (>=1).
 * Invalid bytes decode as '?' consuming 1 byte. */
static int proto_utf8_next(const char *s, unsigned int *cp)
{
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *cp = ((c & 0x1F) << 6) | (s[1] & 0x3F);
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *cp = ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        return 3;
    }
    if ((c & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 &&
        (s[3] & 0xC0) == 0x80) {
        *cp = ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) |
              ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
        return 4;
    }
    *cp = '?';
    return 1;
}

/* Remove last UTF-8 character from a NUL-terminated string (for Backspace). */
static void proto_utf8_pop(char *s)
{
    size_t len = strlen(s);
    if (len == 0)
        return;
    len--;
    while (len > 0 && ((unsigned char)s[len] & 0xC0) == 0x80)
        len--;
    s[len] = '\0';
}

#endif
