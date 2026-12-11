/*
 * utf8_ansi.h — Boundary-safe UTF-8 and ANSI CSI/OSC trimming
 * for bounded head+tail output assembly.
 */
#ifndef PSHD_UTF8_ANSI_H
#define PSHD_UTF8_ANSI_H

#include <stddef.h>
#include <stdint.h>

static inline size_t pshd_trim_head_safe(const uint8_t *buf, size_t len) {
    if (!buf || len == 0) return 0;

    /* 1. Trim incomplete trailing UTF-8 sequence (at most 3 trailing continuation bytes). */
    size_t i = len;
    size_t cont = 0;
    while (i > 0 && cont < 3 && (buf[i - 1] & 0xC0u) == 0x80u) {
        i--;
        cont++;
    }
    if (i > 0) {
        uint8_t lead = buf[i - 1];
        size_t expected = 1;
        if ((lead & 0x80u) == 0x00u) expected = 1;
        else if ((lead & 0xE0u) == 0xC0u) expected = 2;
        else if ((lead & 0xF0u) == 0xE0u) expected = 3;
        else if ((lead & 0xF8u) == 0xF0u) expected = 4;
        else expected = 0;

        size_t have = len - (i - 1);
        if (expected == 0 || have < expected) {
            len = i - 1;
        }
    } else if (cont > 0) {
        len = 0;
    }

    /* 2. Trim incomplete trailing ANSI CSI or OSC sequence (lookback <= 64 bytes). */
    size_t lookback = len < 64 ? len : 64;
    for (size_t pos = len; pos > len - lookback; pos--) {
        if (buf[pos - 1] == 0x1Bu) {
            size_t esc = pos - 1;
            size_t rem = len - esc;
            if (rem == 1) return esc;
            uint8_t next = buf[esc + 1];
            if (next == '[') {
                int complete = 0;
                for (size_t k = esc + 2; k < len; k++) {
                    if (buf[k] >= 0x40u && buf[k] <= 0x7Eu) {
                        complete = 1;
                        break;
                    }
                }
                if (!complete) return esc;
            } else if (next == ']') {
                int complete = 0;
                for (size_t k = esc + 2; k < len; k++) {
                    if (buf[k] == 0x07u || (buf[k] == '\\' && k > esc + 2 && buf[k - 1] == 0x1Bu)) {
                        complete = 1;
                        break;
                    }
                }
                if (!complete) return esc;
            }
            break;
        }
    }
    return len;
}

static inline size_t pshd_trim_tail_safe(const uint8_t *buf, size_t len) {
    if (!buf || len == 0) return 0;
    size_t start = 0;

    /* 1. Skip leading UTF-8 continuation bytes. */
    while (start < len && (buf[start] & 0xC0u) == 0x80u) {
        start++;
    }

    /* 2. Skip dangling mid-CSI sequence fragment if ESC was cut off before tail. */
    if (start < len && buf[start] == '[') {
        size_t k = start + 1;
        size_t limit = start + 24 < len ? start + 24 : len;
        int saw_param = 0;
        while (k < limit && ((buf[k] >= '0' && buf[k] <= '9') || buf[k] == ';' || buf[k] == '?')) {
            saw_param = 1;
            k++;
        }
        if (saw_param && k < limit && buf[k] >= 0x40u && buf[k] <= 0x7Eu) {
            start = k + 1;
        }
    }
    return start;
}

#endif /* PSHD_UTF8_ANSI_H */
