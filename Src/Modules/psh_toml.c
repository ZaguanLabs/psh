/* SPDX-License-Identifier: Apache-2.0 */
/*
 * psh_toml.c — Native TOML v1.0.0 parser & ztoml accelerator (`zmodload psh/toml`).
 *
 * Builtins:
 *   _psh_ztoml_parse <text> [source]            (publishes _ztoml_* associative arrays)
 *   psh_toml_parse   [-f file] <text> [source]  (fast in-memory C DOM)
 *   psh_toml_get     [-v var] [-t tvar] [k...]  (lookup in active C DOM)
 *   psh_toml_keys    [-a arr] [k...]            (insertion-ordered keys/indices)
 */
#include "psh_toml.mdh"
#include "psh_toml.pro"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

#define TOML_MAX_BYTES (4u * 1024u * 1024u)
#define TOML_MAX_DEPTH 128u

enum toml_kind {
    TK_HEADER = 0,
    TK_IMPLICIT,
    TK_DOTTED,
    TK_INLINE,
    TK_ARRAY,
    TK_ARRAY_TABLES,
    TK_STRING,
    TK_BOOL,
    TK_INTEGER,
    TK_FLOAT,
    TK_DATETIME,
    TK_DATETIME_LOCAL,
    TK_DATE_LOCAL,
    TK_TIME_LOCAL
};

typedef struct {
    uint32_t id;          /* 1-based node id (root = 1) */
    uint32_t parent;
    uint32_t first_child;
    uint32_t last_child;
    uint32_t next_sibling;
    uint32_t prev_sibling;
    uint32_t count;       /* child count */
    uint32_t name_off;    /* offset into pool */
    uint32_t name_len;
    uint32_t val_off;     /* offset into pool */
    uint32_t val_len;
    uint8_t  kind;
    uint8_t  has_name;
} toml_node_t;

typedef struct {
    uint8_t     *src;      /* normalized (\r\n -> \n) input */
    size_t       src_len;
    size_t       pos;
    toml_node_t *nodes;    /* 1-based: index 0 unused, nodes[1] = root */
    uint32_t     count;    /* number of nodes (last valid id = count) */
    uint32_t     cap;
    uint8_t     *pool;
    size_t       pool_len;
    size_t       pool_cap;
    uint32_t     current;  /* current active table node id */
    const char  *source_name;
    char         err[256];
} toml_doc_t;

static toml_doc_t toml_active;

static void
toml_doc_free(toml_doc_t *d)
{
    free(d->src);
    free(d->nodes);
    free(d->pool);
    memset(d, 0, sizeof(*d));
}

static void
toml_set_err_at(toml_doc_t *d, size_t at, const char *msg)
{
    if (d->err[0])
        return;
    if (at > d->src_len)
        at = d->src_len;
    size_t line = 1, col = 1;
    for (size_t i = 0; i < at; i++) {
        if (d->src[i] == '\n') {
            line++;
            col = 1;
        } else {
            col++;
        }
    }
    snprintf(d->err, sizeof(d->err), "%s:%zu:%zu: %s",
             d->source_name ? d->source_name : "<string>", line, col, msg);
}

static int
toml_pool_reserve(toml_doc_t *d, size_t add)
{
    if (d->pool_len + add <= d->pool_cap)
        return 1;
    size_t nc = d->pool_cap ? d->pool_cap * 2u : 2048u;
    while (nc < d->pool_len + add)
        nc *= 2u;
    uint8_t *nb = (uint8_t *)realloc(d->pool, nc);
    if (!nb)
        return 0;
    d->pool = nb;
    d->pool_cap = nc;
    return 1;
}

static int
toml_pool_append(toml_doc_t *d, const uint8_t *data, size_t len,
                 uint32_t *out_off, uint32_t *out_len)
{
    if (!toml_pool_reserve(d, len))
        return 0;
    uint32_t off = (uint32_t)d->pool_len;
    if (len > 0) {
        memcpy(d->pool + d->pool_len, data, len);
        d->pool_len += len;
    }
    *out_off = off;
    *out_len = (uint32_t)len;
    return 1;
}

static int
toml_pool_put_utf8(toml_doc_t *d, uint32_t cp)
{
    if (!toml_pool_reserve(d, 4u))
        return 0;
    if (cp < 0x80u) {
        d->pool[d->pool_len++] = (uint8_t)cp;
    } else if (cp < 0x800u) {
        d->pool[d->pool_len++] = (uint8_t)(0xC0u | (cp >> 6));
        d->pool[d->pool_len++] = (uint8_t)(0x80u | (cp & 0x3Fu));
    } else if (cp < 0x10000u) {
        d->pool[d->pool_len++] = (uint8_t)(0xE0u | (cp >> 12));
        d->pool[d->pool_len++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        d->pool[d->pool_len++] = (uint8_t)(0x80u | (cp & 0x3Fu));
    } else {
        d->pool[d->pool_len++] = (uint8_t)(0xF0u | (cp >> 18));
        d->pool[d->pool_len++] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        d->pool[d->pool_len++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        d->pool[d->pool_len++] = (uint8_t)(0x80u | (cp & 0x3Fu));
    }
    return 1;
}

static int
toml_validate_utf8(toml_doc_t *d)
{
    const uint8_t *s = d->src;
    size_t n = d->src_len;
    size_t i = 0;
    while (i < n) {
        uint8_t b = s[i];
        if (b == 0) {
            toml_set_err_at(d, i, "unexpected NUL byte");
            return 0;
        }
        if (b < 0x80u) {
            i++;
            continue;
        }
        size_t width;
        uint8_t low = 0x80u, high = 0xBFu;
        if (b < 0xC2u || b > 0xF4u) {
            toml_set_err_at(d, i, "invalid UTF-8");
            return 0;
        }
        if (b < 0xE0u) width = 1u;
        else if (b < 0xF0u) width = 2u;
        else width = 3u;
        switch (b) {
        case 0xE0u: low = 0xA0u; break;
        case 0xEDu: high = 0x9Fu; break;
        case 0xF0u: low = 0x90u; break;
        case 0xF4u: high = 0x8Fu; break;
        }
        if (n - i - 1u < width || s[i + 1u] < low || s[i + 1u] > high) {
            toml_set_err_at(d, i, "invalid UTF-8");
            return 0;
        }
        for (size_t k = 2u; k <= width; k++) {
            if (s[i + k] < 0x80u || s[i + k] > 0xBFu) {
                toml_set_err_at(d, i, "invalid UTF-8");
                return 0;
            }
        }
        i += 1u + width;
    }
    return 1;
}

static inline int
toml_is_bare_key_char(uint8_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}

static inline int
toml_is_ctrl(uint8_t c)
{
    return (c >= 0x01u && c <= 0x08u) || (c >= 0x0Bu && c <= 0x1Fu) || c == 0x7Fu;
}

static inline void
toml_skip_hspace(toml_doc_t *d)
{
    while (d->pos < d->src_len && (d->src[d->pos] == ' ' || d->src[d->pos] == '\t'))
        d->pos++;
}

static int
toml_skip_comment(toml_doc_t *d)
{
    /* Caller sits on '#' */
    d->pos++;
    while (d->pos < d->src_len && d->src[d->pos] != '\n') {
        if (toml_is_ctrl(d->src[d->pos])) {
            toml_set_err_at(d, d->pos, "control character in comment");
            return 0;
        }
        d->pos++;
    }
    return 1;
}

static int
toml_skip_array_space(toml_doc_t *d)
{
    for (;;) {
        toml_skip_hspace(d);
        if (d->pos >= d->src_len)
            return 1;
        if (d->src[d->pos] == '#') {
            if (!toml_skip_comment(d))
                return 0;
        } else if (d->src[d->pos] == '\n') {
            d->pos++;
        } else {
            return 1;
        }
    }
}

static uint32_t
toml_find_child(const toml_doc_t *d, uint32_t parent_id, const uint8_t *name, size_t nlen)
{
    const toml_node_t *p = &d->nodes[parent_id];
    if (p->kind == TK_ARRAY || p->kind == TK_ARRAY_TABLES) {
        if (nlen == 0 || (nlen > 1u && name[0] == '0'))
            return 0;
        uint32_t idx = 0;
        for (size_t i = 0; i < nlen; i++) {
            if (name[i] < '0' || name[i] > '9')
                return 0;
            idx = idx * 10u + (uint32_t)(name[i] - '0');
            if (idx > p->count)
                return 0;
        }
        if (idx == 0)
            return 0;
        uint32_t c = p->first_child;
        for (uint32_t i = 1; i < idx && c; i++)
            c = d->nodes[c].next_sibling;
        return c;
    }
    for (uint32_t c = p->first_child; c; c = d->nodes[c].next_sibling) {
        const toml_node_t *cn = &d->nodes[c];
        if (cn->has_name && cn->name_len == nlen &&
            (nlen == 0 || memcmp(d->pool + cn->name_off, name, nlen) == 0))
            return c;
    }
    return 0;
}

static uint32_t
toml_add_node(toml_doc_t *d, uint32_t parent_id,
              const uint8_t *name, size_t nlen, int has_name,
              uint8_t kind, uint32_t val_off, uint32_t val_len)
{
    if (d->count + 2u > d->cap) {
        uint32_t nc = d->cap ? d->cap * 2u : 128u;
        toml_node_t *nn = (toml_node_t *)realloc(d->nodes, (size_t)nc * sizeof(toml_node_t));
        if (!nn) {
            toml_set_err_at(d, d->pos, "out of memory");
            return 0;
        }
        d->nodes = nn;
        d->cap = nc;
    }
    uint32_t noff = 0, nl = 0;
    if (has_name) {
        if (!toml_pool_append(d, name, nlen, &noff, &nl)) {
            toml_set_err_at(d, d->pos, "out of memory");
            return 0;
        }
    }
    uint32_t id = ++d->count;
    toml_node_t *n = &d->nodes[id];
    memset(n, 0, sizeof(*n));
    n->id = id;
    n->parent = parent_id;
    n->kind = kind;
    n->has_name = (uint8_t)(has_name ? 1 : 0);
    n->name_off = noff;
    n->name_len = nl;
    n->val_off = val_off;
    n->val_len = val_len;

    if (parent_id > 0) {
        toml_node_t *p = &d->nodes[parent_id];
        n->prev_sibling = p->last_child;
        if (p->last_child)
            d->nodes[p->last_child].next_sibling = id;
        else
            p->first_child = id;
        p->last_child = id;
        p->count++;
    }
    return id;
}

static int
toml_parse_hex(const uint8_t *p, size_t ndigits, uint32_t *out)
{
    uint32_t v = 0;
    for (size_t i = 0; i < ndigits; i++) {
        uint8_t c = p[i];
        uint32_t nib;
        if (c >= '0' && c <= '9') nib = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') nib = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') nib = (uint32_t)(c - 'A' + 10);
        else return 0;
        v = (v << 4) | nib;
    }
    *out = v;
    return 1;
}

/* Parse TOML basic or literal string (single-line or multi-line if allow_multi).
 * Writes decoded bytes into d->pool and returns offset/len. */
static int
toml_parse_string(toml_doc_t *d, int allow_multi, uint32_t *out_off, uint32_t *out_len)
{
    uint8_t q = d->src[d->pos];
    int multi = 0;
    if (allow_multi && d->src_len - d->pos >= 3u &&
        d->src[d->pos + 1u] == q && d->src[d->pos + 2u] == q) {
        multi = 1;
        d->pos += 3u;
        if (d->pos < d->src_len && d->src[d->pos] == '\n')
            d->pos++;
    } else {
        d->pos++;
    }

    size_t start_pool = d->pool_len;
    while (d->pos < d->src_len) {
        uint8_t c = d->src[d->pos];
        if (c == q) {
            if (!multi) {
                d->pos++;
                *out_off = (uint32_t)start_pool;
                *out_len = (uint32_t)(d->pool_len - start_pool);
                return 1;
            }
            if (d->src_len - d->pos >= 3u &&
                d->src[d->pos + 1u] == q && d->src[d->pos + 2u] == q) {
                d->pos += 3u;
                for (int extra = 0; extra < 2 && d->pos < d->src_len && d->src[d->pos] == q; extra++) {
                    if (!toml_pool_reserve(d, 1u)) {
                        toml_set_err_at(d, d->pos, "out of memory");
                        return 0;
                    }
                    d->pool[d->pool_len++] = q;
                    d->pos++;
                }
                *out_off = (uint32_t)start_pool;
                *out_len = (uint32_t)(d->pool_len - start_pool);
                return 1;
            }
            if (!toml_pool_reserve(d, 1u)) {
                toml_set_err_at(d, d->pos, "out of memory");
                return 0;
            }
            d->pool[d->pool_len++] = q;
            d->pos++;
            continue;
        }
        if (c == '\\' && q == '"') {
            d->pos++;
            if (d->pos >= d->src_len) {
                toml_set_err_at(d, d->pos, "unterminated string");
                return 0;
            }
            uint8_t e = d->src[d->pos];
            if (e == '"' || e == '\\' || e == 'b' || e == 't' || e == 'n' || e == 'f' || e == 'r') {
                uint8_t outc = e;
                if (e == 'b') outc = '\b';
                else if (e == 't') outc = '\t';
                else if (e == 'n') outc = '\n';
                else if (e == 'f') outc = '\f';
                else if (e == 'r') outc = '\r';
                if (!toml_pool_reserve(d, 1u)) {
                    toml_set_err_at(d, d->pos, "out of memory");
                    return 0;
                }
                d->pool[d->pool_len++] = outc;
                d->pos++;
            } else if (e == 'u' || e == 'U') {
                size_t nd = (e == 'u') ? 4u : 8u;
                uint32_t cp = 0;
                if (d->src_len - d->pos - 1u < nd || !toml_parse_hex(d->src + d->pos + 1u, nd, &cp)) {
                    toml_set_err_at(d, d->pos, "invalid Unicode escape");
                    return 0;
                }
                if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
                    toml_set_err_at(d, d->pos, "invalid Unicode scalar value");
                    return 0;
                }
                if (!toml_pool_put_utf8(d, cp)) {
                    toml_set_err_at(d, d->pos, "out of memory");
                    return 0;
                }
                d->pos += 1u + nd;
            } else if (multi && (e == ' ' || e == '\t' || e == '\n')) {
                toml_skip_hspace(d);
                if (d->pos >= d->src_len || d->src[d->pos] != '\n') {
                    toml_set_err_at(d, d->pos, "expected a newline after line continuation");
                    return 0;
                }
                while (d->pos < d->src_len &&
                       (d->src[d->pos] == ' ' || d->src[d->pos] == '\t' || d->src[d->pos] == '\n'))
                    d->pos++;
            } else {
                toml_set_err_at(d, d->pos, "invalid string escape");
                return 0;
            }
            continue;
        }
        if (c == '\n' && !multi) {
            toml_set_err_at(d, d->pos, "newline in single-line string");
            return 0;
        }
        if (toml_is_ctrl(c)) {
            toml_set_err_at(d, d->pos, "control character in string");
            return 0;
        }
        if (!toml_pool_reserve(d, 1u)) {
            toml_set_err_at(d, d->pos, "out of memory");
            return 0;
        }
        d->pool[d->pool_len++] = c;
        d->pos++;
    }
    toml_set_err_at(d, d->pos, "unterminated string");
    return 0;
}

typedef struct {
    uint32_t off;
    uint32_t len;
} toml_seg_t;

static int
toml_parse_key_path(toml_doc_t *d, toml_seg_t **out_segs, size_t *out_count)
{
    toml_seg_t *segs = NULL;
    size_t count = 0, cap = 0;

    for (;;) {
        toml_skip_hspace(d);
        if (d->pos >= d->src_len) {
            free(segs);
            toml_set_err_at(d, d->pos, "expected a key");
            return 0;
        }
        uint32_t koff = 0, klen = 0;
        uint8_t c = d->src[d->pos];
        if (c == '"' || c == '\'') {
            if (!toml_parse_string(d, 0, &koff, &klen)) {
                free(segs);
                return 0;
            }
        } else {
            size_t start = d->pos;
            while (d->pos < d->src_len && toml_is_bare_key_char(d->src[d->pos]))
                d->pos++;
            if (d->pos == start) {
                free(segs);
                toml_set_err_at(d, d->pos, "expected a key");
                return 0;
            }
            if (!toml_pool_append(d, d->src + start, d->pos - start, &koff, &klen)) {
                free(segs);
                toml_set_err_at(d, d->pos, "out of memory");
                return 0;
            }
        }
        if (count == cap) {
            size_t nc = cap ? cap * 2u : 8u;
            toml_seg_t *ns = (toml_seg_t *)realloc(segs, nc * sizeof(toml_seg_t));
            if (!ns) {
                free(segs);
                toml_set_err_at(d, d->pos, "out of memory");
                return 0;
            }
            segs = ns;
            cap = nc;
        }
        segs[count].off = koff;
        segs[count].len = klen;
        count++;

        toml_skip_hspace(d);
        if (d->pos < d->src_len && d->src[d->pos] == '.') {
            d->pos++;
            continue;
        }
        break;
    }
    *out_segs = segs;
    *out_count = count;
    return 1;
}

static int
toml_check_digits_underscore(const uint8_t *s, size_t n, int base, int allow_leading_zero)
{
    if (n == 0)
        return 0;
    if (!allow_leading_zero && s[0] == '0' && n > 1u)
        return 0;
    int prev_u = 1; /* disallow leading '_' */
    for (size_t i = 0; i < n; i++) {
        uint8_t c = s[i];
        if (c == '_') {
            if (prev_u || i + 1u == n)
                return 0;
            prev_u = 1;
            continue;
        }
        prev_u = 0;
        int ok = 0;
        if (base == 10) ok = (c >= '0' && c <= '9');
        else if (base == 16) ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        else if (base == 8) ok = (c >= '0' && c <= '7');
        else if (base == 2) ok = (c == '0' || c == '1');
        if (!ok)
            return 0;
    }
    return 1;
}

static int
toml_check_int64_range(const uint8_t *s, size_t n)
{
    int neg = 0;
    size_t i = 0;
    int base = 10;
    if (i < n && (s[i] == '+' || s[i] == '-')) {
        neg = (s[i] == '-');
        i++;
    } else if (n >= 2u && s[0] == '0') {
        if (s[1] == 'x') { base = 16; i = 2u; }
        else if (s[1] == 'o') { base = 8; i = 2u; }
        else if (s[1] == 'b') { base = 2; i = 2u; }
    }
    uint64_t limit = neg ? 9223372036854775808ULL : 9223372036854775807ULL;
    uint64_t acc = 0;
    for (; i < n; i++) {
        uint8_t c = s[i];
        if (c == '_') continue;
        uint64_t d = 0;
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint64_t)(c - 'A' + 10);
        if (acc > (limit - d) / (uint64_t)base)
            return 0;
        acc = acc * (uint64_t)base + d;
    }
    return 1;
}

static int
toml_is_date(const uint8_t *s, size_t n)
{
    if (n != 10u) return 0;
    if (s[4] != '-' || s[7] != '-') return 0;
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) continue;
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    int y = (s[0]-'0')*1000 + (s[1]-'0')*100 + (s[2]-'0')*10 + (s[3]-'0');
    int m = (s[5]-'0')*10 + (s[6]-'0');
    int d = (s[8]-'0')*10 + (s[9]-'0');
    if (m < 1 || m > 12 || d < 1) return 0;
    static const int mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int lim = mdays[m - 1];
    if (m == 2 && (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)))
        lim = 29;
    return d <= lim;
}

static int
toml_is_time(const uint8_t *s, size_t n)
{
    if (n < 8u || s[2] != ':' || s[5] != ':') return 0;
    for (int i = 0; i < 8; i++) {
        if (i == 2 || i == 5) continue;
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    int hh = (s[0]-'0')*10 + (s[1]-'0');
    int mm = (s[3]-'0')*10 + (s[4]-'0');
    int ss = (s[6]-'0')*10 + (s[7]-'0');
    if (hh > 23 || mm > 59 || ss > 59) return 0;
    if (n == 8u) return 1;
    if (s[8] != '.' || n == 9u) return 0;
    for (size_t i = 9u; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    return 1;
}

static int
toml_classify_datetime(const uint8_t *s, size_t n, uint8_t *kind_out)
{
    if (n == 10u && toml_is_date(s, 10u)) {
        *kind_out = TK_DATE_LOCAL;
        return 1;
    }
    if (n >= 8u && s[2] == ':' && toml_is_time(s, n)) {
        *kind_out = TK_TIME_LOCAL;
        return 1;
    }
    if (n >= 19u && toml_is_date(s, 10u) && (s[10] == 'T' || s[10] == 't' || s[10] == ' ')) {
        const uint8_t *t = s + 11u;
        size_t tlen = n - 11u;
        int has_tz = 0;
        if (tlen >= 1u && (t[tlen - 1u] == 'Z' || t[tlen - 1u] == 'z')) {
            has_tz = 1;
            tlen -= 1u;
        } else if (tlen >= 6u && (t[tlen - 6u] == '+' || t[tlen - 6u] == '-') &&
                   t[tlen - 3u] == ':' &&
                   t[tlen - 5u] >= '0' && t[tlen - 5u] <= '9' &&
                   t[tlen - 4u] >= '0' && t[tlen - 4u] <= '9' &&
                   t[tlen - 2u] >= '0' && t[tlen - 2u] <= '9' &&
                   t[tlen - 1u] >= '0' && t[tlen - 1u] <= '9') {
            int oh = (t[tlen - 5u] - '0') * 10 + (t[tlen - 4u] - '0');
            int om = (t[tlen - 2u] - '0') * 10 + (t[tlen - 1u] - '0');
            if (oh > 23 || om > 59) return 0;
            has_tz = 1;
            tlen -= 6u;
        }
        if (toml_is_time(t, tlen)) {
            *kind_out = has_tz ? TK_DATETIME : TK_DATETIME_LOCAL;
            return 1;
        }
    }
    return 0;
}

static int
toml_parse_scalar(toml_doc_t *d, uint8_t *kind_out, uint32_t *val_off, uint32_t *val_len)
{
    size_t start = d->pos;
    while (d->pos < d->src_len) {
        uint8_t c = d->src[d->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
            c == ',' || c == ']' || c == '}' || c == '#')
            break;
        d->pos++;
    }
    /* Space-separated date + time (YYYY-MM-DD HH:MM:SS...) */
    if (d->pos - start == 10u && toml_is_date(d->src + start, 10u) &&
        d->src_len - d->pos >= 3u && d->src[d->pos] == ' ' &&
        d->src[d->pos + 1u] >= '0' && d->src[d->pos + 1u] <= '9' &&
        d->src[d->pos + 2u] >= '0' && d->src[d->pos + 2u] <= '9') {
        d->pos++;
        while (d->pos < d->src_len) {
            uint8_t c = d->src[d->pos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                c == ',' || c == ']' || c == '}' || c == '#')
                break;
            d->pos++;
        }
    }
    const uint8_t *tok = d->src + start;
    size_t len = d->pos - start;
    if (len == 0) {
        toml_set_err_at(d, start, "expected a TOML value");
        return 0;
    }

    uint8_t kind = 0;
    if ((len == 4u && memcmp(tok, "true", 4) == 0) ||
        (len == 5u && memcmp(tok, "false", 5) == 0)) {
        kind = TK_BOOL;
    } else if ((len == 3u && (memcmp(tok, "inf", 3) == 0 || memcmp(tok, "nan", 3) == 0)) ||
               (len == 4u && (tok[0] == '+' || tok[0] == '-') &&
                (memcmp(tok + 1u, "inf", 3) == 0 || memcmp(tok + 1u, "nan", 3) == 0))) {
        kind = TK_FLOAT;
    } else if (toml_classify_datetime(tok, len, &kind)) {
        /* datetime / date / time matched */
    } else {
        /* Integer or float */
        int is_int = 0, is_flt = 0;
        if (len >= 3u && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'o' || tok[1] == 'b')) {
            int base = (tok[1] == 'x') ? 16 : (tok[1] == 'o' ? 8 : 2);
            is_int = toml_check_digits_underscore(tok + 2u, len - 2u, base, 1);
        } else {
            size_t p = (tok[0] == '+' || tok[0] == '-') ? 1u : 0u;
            const uint8_t *dot = (const uint8_t *)memchr(tok + p, '.', len - p);
            const uint8_t *exp = (const uint8_t *)memchr(tok + p, 'e', len - p);
            if (!exp) exp = (const uint8_t *)memchr(tok + p, 'E', len - p);
            if (!dot && !exp) {
                is_int = toml_check_digits_underscore(tok + p, len - p, 10, 0);
            } else {
                const uint8_t *int_end = dot ? dot : exp;
                if (int_end > tok + p &&
                    toml_check_digits_underscore(tok + p, (size_t)(int_end - (tok + p)), 10, 0)) {
                    int ok = 1;
                    if (dot) {
                        const uint8_t *frac_end = exp ? exp : (tok + len);
                        if (frac_end <= dot + 1u ||
                            !toml_check_digits_underscore(dot + 1u, (size_t)(frac_end - (dot + 1u)), 10, 1))
                            ok = 0;
                    }
                    if (ok && exp) {
                        const uint8_t *ep = exp + 1u;
                        if (ep < tok + len && (*ep == '+' || *ep == '-')) ep++;
                        if (ep >= tok + len ||
                            !toml_check_digits_underscore(ep, (size_t)((tok + len) - ep), 10, 1))
                            ok = 0;
                    }
                    is_flt = ok;
                }
            }
        }
        if (is_int) {
            if (!toml_check_int64_range(tok, len)) {
                toml_set_err_at(d, start, "integer outside signed 64-bit range");
                return 0;
            }
            kind = TK_INTEGER;
        } else if (is_flt) {
            kind = TK_FLOAT;
        } else {
            toml_set_err_at(d, start, "expected a TOML value");
            return 0;
        }
    }

    if (!toml_pool_append(d, tok, len, val_off, val_len)) {
        toml_set_err_at(d, start, "out of memory");
        return 0;
    }
    *kind_out = kind;
    return 1;
}

static int toml_parse_assign(toml_doc_t *d, uint32_t container, unsigned depth);

static int
toml_parse_value(toml_doc_t *d, uint32_t owner, const uint8_t *key, size_t klen,
                 int has_name, unsigned depth)
{
    if (d->pos >= d->src_len) {
        toml_set_err_at(d, d->pos, "expected a TOML value");
        return 0;
    }
    uint8_t c = d->src[d->pos];
    if (c == '"' || c == '\'') {
        uint32_t voff = 0, vlen = 0;
        if (!toml_parse_string(d, 1, &voff, &vlen))
            return 0;
        return toml_add_node(d, owner, key, klen, has_name, TK_STRING, voff, vlen) != 0;
    }
    if (c == '[' || c == '{') {
        if (depth + 1u > TOML_MAX_DEPTH) {
            toml_set_err_at(d, d->pos, "value nesting exceeds 128 levels");
            return 0;
        }
        if (c == '[') {
            uint32_t arr_id = toml_add_node(d, owner, key, klen, has_name, TK_ARRAY, 0, 0);
            if (!arr_id) return 0;
            d->pos++;
            if (!toml_skip_array_space(d)) return 0;
            while (d->pos < d->src_len && d->src[d->pos] != ']') {
                if (!toml_parse_value(d, arr_id, NULL, 0, 0, depth + 1u))
                    return 0;
                if (!toml_skip_array_space(d)) return 0;
                if (d->pos < d->src_len && d->src[d->pos] == ']')
                    break;
                if (d->pos >= d->src_len || d->src[d->pos] != ',') {
                    toml_set_err_at(d, d->pos, "expected comma or closing bracket");
                    return 0;
                }
                d->pos++;
                if (!toml_skip_array_space(d)) return 0;
            }
            if (d->pos >= d->src_len || d->src[d->pos] != ']') {
                toml_set_err_at(d, d->pos, "expected closing bracket");
                return 0;
            }
            d->pos++;
            return 1;
        } else {
            uint32_t inl_id = toml_add_node(d, owner, key, klen, has_name, TK_INLINE, 0, 0);
            if (!inl_id) return 0;
            d->pos++;
            toml_skip_hspace(d);
            if (d->pos < d->src_len && d->src[d->pos] != '}') {
                for (;;) {
                    if (!toml_parse_assign(d, inl_id, depth + 1u))
                        return 0;
                    toml_skip_hspace(d);
                    if (d->pos < d->src_len && d->src[d->pos] == '}')
                        break;
                    if (d->pos >= d->src_len || d->src[d->pos] != ',') {
                        toml_set_err_at(d, d->pos, "expected comma or closing brace");
                        return 0;
                    }
                    d->pos++;
                }
            }
            if (d->pos >= d->src_len || d->src[d->pos] != '}') {
                toml_set_err_at(d, d->pos, "expected closing brace");
                return 0;
            }
            d->pos++;
            return 1;
        }
    }
    uint8_t kind = 0;
    uint32_t voff = 0, vlen = 0;
    if (!toml_parse_scalar(d, &kind, &voff, &vlen))
        return 0;
    return toml_add_node(d, owner, key, klen, has_name, kind, voff, vlen) != 0;
}

static int
toml_parse_assign(toml_doc_t *d, uint32_t container, unsigned depth)
{
    toml_seg_t *segs = NULL;
    size_t nsegs = 0;
    if (!toml_parse_key_path(d, &segs, &nsegs))
        return 0;
    if (d->pos >= d->src_len || d->src[d->pos] != '=') {
        free(segs);
        toml_set_err_at(d, d->pos, "expected equals sign");
        return 0;
    }
    d->pos++;
    toml_skip_hspace(d);

    for (size_t i = 0; i + 1u < nsegs; i++) {
        uint32_t child = toml_find_child(d, container, d->pool + segs[i].off, segs[i].len);
        if (!child) {
            uint8_t *kcopy = NULL;
            uint8_t kstack[128];
            const uint8_t *kp = d->pool + segs[i].off;
            size_t kl = segs[i].len;
            if (kl > sizeof(kstack)) {
                kcopy = (uint8_t *)malloc(kl);
                if (!kcopy) { free(segs); toml_set_err_at(d, d->pos, "out of memory"); return 0; }
                memcpy(kcopy, kp, kl);
                kp = kcopy;
            } else if (kl > 0) {
                memcpy(kstack, kp, kl);
                kp = kstack;
            }
            child = toml_add_node(d, container, kp, kl, 1, TK_DOTTED, 0, 0);
            free(kcopy);
            if (!child) { free(segs); return 0; }
        } else {
            uint8_t ck = d->nodes[child].kind;
            if (ck == TK_IMPLICIT) d->nodes[child].kind = TK_DOTTED;
            else if (ck != TK_DOTTED) {
                free(segs);
                toml_set_err_at(d, d->pos, "dotted key conflicts with an existing value");
                return 0;
            }
        }
        container = child;
    }

    size_t last = nsegs - 1u;
    if (toml_find_child(d, container, d->pool + segs[last].off, segs[last].len)) {
        free(segs);
        toml_set_err_at(d, d->pos, "key is already defined");
        return 0;
    }
    uint8_t kstack[256];
    uint8_t *kcopy = NULL;
    size_t kl = segs[last].len;
    const uint8_t *kp = d->pool + segs[last].off;
    if (kl > sizeof(kstack)) {
        kcopy = (uint8_t *)malloc(kl);
        if (!kcopy) { free(segs); toml_set_err_at(d, d->pos, "out of memory"); return 0; }
        memcpy(kcopy, kp, kl);
        kp = kcopy;
    } else if (kl > 0) {
        memcpy(kstack, kp, kl);
        kp = kstack;
    }
    free(segs);
    int ok = toml_parse_value(d, container, kp, kl, 1, depth);
    free(kcopy);
    return ok;
}

static int
toml_parse_header(toml_doc_t *d)
{
    int is_array = 0;
    d->pos++; /* skip '[' */
    if (d->pos < d->src_len && d->src[d->pos] == '[') {
        is_array = 1;
        d->pos++;
    }
    toml_seg_t *segs = NULL;
    size_t nsegs = 0;
    if (!toml_parse_key_path(d, &segs, &nsegs))
        return 0;
    if (d->pos >= d->src_len || d->src[d->pos] != ']') {
        free(segs);
        toml_set_err_at(d, d->pos, "expected closing bracket");
        return 0;
    }
    d->pos++;
    if (is_array) {
        if (d->pos >= d->src_len || d->src[d->pos] != ']') {
            free(segs);
            toml_set_err_at(d, d->pos, "expected second closing bracket");
            return 0;
        }
        d->pos++;
    }

    uint32_t container = 1u;
    for (size_t i = 0; i + 1u < nsegs; i++) {
        uint32_t child = toml_find_child(d, container, d->pool + segs[i].off, segs[i].len);
        if (!child) {
            uint8_t kstack[128];
            uint8_t *kcopy = NULL;
            size_t kl = segs[i].len;
            const uint8_t *kp = d->pool + segs[i].off;
            if (kl > sizeof(kstack)) {
                kcopy = (uint8_t *)malloc(kl);
                if (!kcopy) { free(segs); toml_set_err_at(d, d->pos, "out of memory"); return 0; }
                memcpy(kcopy, kp, kl);
                kp = kcopy;
            } else if (kl > 0) {
                memcpy(kstack, kp, kl);
                kp = kstack;
            }
            child = toml_add_node(d, container, kp, kl, 1, TK_IMPLICIT, 0, 0);
            free(kcopy);
            if (!child) { free(segs); return 0; }
        } else {
            uint8_t ck = d->nodes[child].kind;
            if (ck == TK_ARRAY_TABLES) child = d->nodes[child].last_child;
            else if (ck != TK_HEADER && ck != TK_IMPLICIT && ck != TK_DOTTED) {
                free(segs);
                toml_set_err_at(d, d->pos, "table path conflicts with an existing value");
                return 0;
            }
        }
        container = child;
    }

    size_t last = nsegs - 1u;
    uint32_t child = toml_find_child(d, container, d->pool + segs[last].off, segs[last].len);
    uint8_t kstack[256];
    uint8_t *kcopy = NULL;
    size_t kl = segs[last].len;
    const uint8_t *kp = d->pool + segs[last].off;
    if (kl > sizeof(kstack)) {
        kcopy = (uint8_t *)malloc(kl);
        if (!kcopy) { free(segs); toml_set_err_at(d, d->pos, "out of memory"); return 0; }
        memcpy(kcopy, kp, kl);
        kp = kcopy;
    } else if (kl > 0) {
        memcpy(kstack, kp, kl);
        kp = kstack;
    }
    free(segs);

    if (is_array) {
        if (!child) {
            child = toml_add_node(d, container, kp, kl, 1, TK_ARRAY_TABLES, 0, 0);
            if (!child) { free(kcopy); return 0; }
        } else if (d->nodes[child].kind != TK_ARRAY_TABLES) {
            free(kcopy);
            toml_set_err_at(d, d->pos, "array of tables conflicts with an existing value");
            return 0;
        }
        uint32_t elem = toml_add_node(d, child, NULL, 0, 0, TK_HEADER, 0, 0);
        free(kcopy);
        if (!elem) return 0;
        d->current = elem;
    } else if (!child) {
        uint32_t tbl = toml_add_node(d, container, kp, kl, 1, TK_HEADER, 0, 0);
        free(kcopy);
        if (!tbl) return 0;
        d->current = tbl;
    } else if (d->nodes[child].kind == TK_IMPLICIT) {
        free(kcopy);
        d->nodes[child].kind = TK_HEADER;
        d->current = child;
    } else {
        free(kcopy);
        toml_set_err_at(d, d->pos, "table is already defined");
        return 0;
    }
    return 1;
}

static int
toml_parse_doc(toml_doc_t *d, const uint8_t *raw, size_t raw_len, const char *source_name)
{
    memset(d, 0, sizeof(*d));
    d->source_name = source_name ? source_name : "<string>";
    if (raw_len > TOML_MAX_BYTES) {
        snprintf(d->err, sizeof(d->err), "%s: input exceeds 4 MiB", d->source_name);
        return 2;
    }

    /* Normalize \r\n -> \n into owned buffer */
    uint8_t *norm = (uint8_t *)malloc(raw_len ? raw_len : 1u);
    if (!norm) {
        snprintf(d->err, sizeof(d->err), "%s: out of memory", d->source_name);
        return 1;
    }
    size_t nlen = 0;
    for (size_t i = 0; i < raw_len; i++) {
        if (raw[i] == '\r' && i + 1u < raw_len && raw[i + 1u] == '\n')
            continue;
        norm[nlen++] = raw[i];
    }
    d->src = norm;
    d->src_len = nlen;

    if (!toml_validate_utf8(d))
        return 1;

    if (!toml_add_node(d, 0, NULL, 0, 0, TK_HEADER, 0, 0))
        return 1;
    d->current = 1u;

    while (d->pos < d->src_len) {
        toml_skip_hspace(d);
        if (d->pos >= d->src_len)
            break;
        uint8_t c = d->src[d->pos];
        if (c == '\n') {
            d->pos++;
            continue;
        }
        if (c == '#') {
            if (!toml_skip_comment(d)) return 1;
            if (d->pos < d->src_len && d->src[d->pos] == '\n') d->pos++;
            continue;
        }
        if (c == '[') {
            if (!toml_parse_header(d)) return 1;
        } else {
            if (!toml_parse_assign(d, d->current, 0)) return 1;
        }
        toml_skip_hspace(d);
        if (d->pos < d->src_len && d->src[d->pos] == '#') {
            if (!toml_skip_comment(d)) return 1;
        }
        if (d->pos < d->src_len) {
            if (d->src[d->pos] != '\n') {
                toml_set_err_at(d, d->pos, "expected end of line");
                return 1;
            }
            d->pos++;
        }
    }
    return 0;
}

static const char *
toml_kind_ztoml_str(uint8_t kind)
{
    switch (kind) {
    case TK_HEADER:         return "header";
    case TK_IMPLICIT:       return "implicit";
    case TK_DOTTED:         return "dotted";
    case TK_INLINE:         return "inline";
    case TK_ARRAY:          return "array";
    case TK_ARRAY_TABLES:   return "array-tables";
    case TK_STRING:         return "string";
    case TK_BOOL:           return "bool";
    case TK_INTEGER:        return "integer";
    case TK_FLOAT:          return "float";
    case TK_DATETIME:       return "datetime";
    case TK_DATETIME_LOCAL: return "datetime-local";
    case TK_DATE_LOCAL:     return "date-local";
    case TK_TIME_LOCAL:     return "time-local";
    default:                return "unknown";
    }
}

static const char *
toml_kind_public_type(uint8_t kind)
{
    switch (kind) {
    case TK_HEADER:
    case TK_IMPLICIT:
    case TK_DOTTED:
    case TK_INLINE:
        return "table";
    case TK_ARRAY:
    case TK_ARRAY_TABLES:
        return "array";
    default:
        return toml_kind_ztoml_str(kind);
    }
}

static char *
toml_u32_str(uint32_t v)
{
    char buf[24];
    snprintf(buf, sizeof(buf), "%u", v);
    return ztrdup(buf);
}

static void
toml_publish_ztoml(const toml_doc_t *d)
{
    uint32_t n = d->count;
    size_t name_cnt = 0, edge_cnt = 0, lc_cnt = 0;
    for (uint32_t i = 1; i <= n; i++) {
        if (d->nodes[i].has_name) name_cnt++;
        if (d->nodes[i].parent > 0) edge_cnt++;
        if (d->nodes[i].last_child > 0) lc_cnt++;
    }

    char **a_nodes = (char **)zalloc((2u * n + 1u) * sizeof(char *));
    char **a_names = (char **)zalloc((2u * name_cnt + 1u) * sizeof(char *));
    char **a_edges = (char **)zalloc((2u * edge_cnt + 1u) * sizeof(char *));
    char **a_lc    = (char **)zalloc((2u * lc_cnt + 1u) * sizeof(char *));
    char **a_ps    = (char **)zalloc((2u * edge_cnt + 1u) * sizeof(char *));

    size_t ni = 0, nmi = 0, ei = 0, lci = 0, psi = 0;
    uint32_t *arr_idx = (uint32_t *)calloc((size_t)n + 1u, sizeof(uint32_t));

    for (uint32_t i = 1; i <= n; i++) {
        const toml_node_t *nd = &d->nodes[i];
        char *id_s = toml_u32_str(i);
        a_nodes[ni++] = id_s;
        if (nd->kind <= TK_ARRAY_TABLES) {
            a_nodes[ni++] = ztrdup(toml_kind_ztoml_str(nd->kind));
        } else {
            const char *kstr = toml_kind_ztoml_str(nd->kind);
            size_t klen = strlen(kstr);
            size_t tot = klen + 1u + nd->val_len;
            char *tmp = (char *)malloc(tot ? tot : 1u);
            memcpy(tmp, kstr, klen);
            tmp[klen] = ':';
            if (nd->val_len > 0)
                memcpy(tmp + klen + 1u, d->pool + nd->val_off, nd->val_len);
            a_nodes[ni++] = metafy(tmp, (int)tot, META_DUP);
            free(tmp);
        }

        if (nd->has_name) {
            a_names[nmi++] = ztrdup(id_s);
            a_names[nmi++] = metafy((char *)(d->pool + nd->name_off), (int)nd->name_len, META_DUP);
        }

        if (nd->last_child > 0) {
            a_lc[lci++] = ztrdup(id_s);
            a_lc[lci++] = toml_u32_str(nd->last_child);
        }

        if (nd->parent > 0) {
            const toml_node_t *par = &d->nodes[nd->parent];
            char pbuf[24];
            int plen = snprintf(pbuf, sizeof(pbuf), "%u:", nd->parent);
            if (par->kind == TK_ARRAY || par->kind == TK_ARRAY_TABLES) {
                uint32_t cidx = ++arr_idx[nd->parent];
                char ebuf[48];
                snprintf(ebuf, sizeof(ebuf), "%u:%u", nd->parent, cidx);
                a_edges[ei++] = ztrdup(ebuf);
            } else {
                size_t elen = (size_t)plen + nd->name_len;
                char *ebuf = (char *)malloc(elen ? elen : 1u);
                memcpy(ebuf, pbuf, (size_t)plen);
                if (nd->name_len > 0)
                    memcpy(ebuf + plen, d->pool + nd->name_off, nd->name_len);
                a_edges[ei++] = metafy(ebuf, (int)elen, META_DUP);
                free(ebuf);
            }
            a_edges[ei++] = ztrdup(id_s);

            a_ps[psi++] = ztrdup(id_s);
            a_ps[psi++] = nd->prev_sibling ? toml_u32_str(nd->prev_sibling) : ztrdup("");
        }
    }
    free(arr_idx);

    a_nodes[ni] = a_names[nmi] = a_edges[ei] = a_lc[lci] = a_ps[psi] = NULL;

    queue_signals();
    sethparam("_ztoml_nodes", a_nodes);
    sethparam("_ztoml_names", a_names);
    sethparam("_ztoml_edges", a_edges);
    sethparam("_ztoml_last_child", a_lc);
    sethparam("_ztoml_previous_sibling", a_ps);
    setsparam("ZTOML_ERROR", ztrdup(""));
    unqueue_signals();
}

static uint8_t *
toml_read_file_all(const char *path, size_t *out_len, int *too_large)
{
    *out_len = 0;
    *too_large = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return NULL;
    }
    if ((uint64_t)st.st_size > TOML_MAX_BYTES) {
        *too_large = 1;
        close(fd);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz ? sz : 1u);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t got = 0;
    while (got < sz) {
        ssize_t r = read(fd, buf + got, sz - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return NULL;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    *out_len = got;
    return buf;
}

/* _psh_ztoml_parse <text> [source] */
static int
bin_psh_ztoml_parse(UNUSED(char *nam), char **args, UNUSED(Options ops), UNUSED(int func))
{
    int ulen = 0;
    char *u = ztrdup(args[0]);
    unmetafy(u, &ulen);
    const char *sname = args[1] ? args[1] : "<string>";
    toml_doc_t doc;
    int rc = toml_parse_doc(&doc, (const uint8_t *)u, (size_t)ulen, sname);
    zsfree(u);
    if (rc != 0) {
        setsparam("ZTOML_ERROR", ztrdup(doc.err[0] ? doc.err : "parse error"));
        toml_doc_free(&doc);
        return rc;
    }
    toml_publish_ztoml(&doc);
    toml_doc_free(&doc);
    return 0;
}

/* psh_toml_parse [-f file] [text] [source] */
static int
bin_psh_toml_parse(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *file_path = NULL;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-f") && args[1]) { file_path = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    char *unmeta = NULL;
    const char *sname = "<string>";
    if (file_path) {
        int plen = 0, too_large = 0;
        char *fp = ztrdup(file_path);
        unmetafy(fp, &plen);
        raw = toml_read_file_all(fp, &raw_len, &too_large);
        sname = file_path;
        zsfree(fp);
        if (!raw) {
            setsparam("PSH_TOML_ERROR", ztrdup(too_large ? "input exceeds 4 MiB" : "could not read file"));
            return 2;
        }
    } else {
        if (!args[0]) {
            zwarnnam(nam, "usage: psh_toml_parse [-f file] [text] [source]");
            return 2;
        }
        int ulen = 0;
        unmeta = ztrdup(args[0]);
        unmetafy(unmeta, &ulen);
        raw = (uint8_t *)unmeta;
        raw_len = (size_t)ulen;
        if (args[1]) sname = args[1];
    }

    toml_doc_t next_doc;
    int rc = toml_parse_doc(&next_doc, raw, raw_len, sname);
    if (file_path) free(raw);
    if (unmeta) zsfree(unmeta);
    if (rc != 0) {
        setsparam("PSH_TOML_ERROR", ztrdup(next_doc.err[0] ? next_doc.err : "parse error"));
        toml_doc_free(&next_doc);
        return rc;
    }
    toml_doc_free(&toml_active);
    toml_active = next_doc;
    setsparam("PSH_TOML_ERROR", ztrdup(""));
    return 0;
}

static uint32_t
toml_resolve_args(const toml_doc_t *d, char **args)
{
    if (d->count == 0)
        return 0;
    uint32_t cur = 1u;
    while (*args) {
        int slen = 0;
        char *su = ztrdup(*args);
        unmetafy(su, &slen);
        cur = toml_find_child(d, cur, (const uint8_t *)su, (size_t)slen);
        zsfree(su);
        if (!cur)
            return 0;
        args++;
    }
    return cur;
}

/* psh_toml_get [-v var] [-t type_var] [key...] */
static int
bin_psh_toml_get(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *out_var = "REPLY";
    const char *type_var = "PSH_TOML_TYPE";
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-v") && args[1]) { out_var = args[1]; args += 2; }
        else if (!strcmp(*args, "-t") && args[1]) { type_var = args[1]; args += 2; }
        else break;
    }
    uint32_t id = toml_resolve_args(&toml_active, args);
    if (!id)
        return 1;
    const toml_node_t *nd = &toml_active.nodes[id];
    queue_signals();
    setsparam((char *)type_var, ztrdup(toml_kind_public_type(nd->kind)));
    if (nd->kind <= TK_ARRAY_TABLES) {
        setsparam((char *)out_var, ztrdup(""));
    } else {
        setsparam((char *)out_var, metafy((char *)(toml_active.pool + nd->val_off),
                                          (int)nd->val_len, META_DUP));
    }
    unqueue_signals();
    return 0;
}

/* psh_toml_keys [-a arr] [key...] */
static int
bin_psh_toml_keys(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *arr_var = "reply";
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-a") && args[1]) { arr_var = args[1]; args += 2; }
        else break;
    }
    uint32_t id = toml_resolve_args(&toml_active, args);
    if (!id)
        return 1;
    const toml_node_t *nd = &toml_active.nodes[id];
    if (nd->kind > TK_ARRAY_TABLES)
        return 1;
    char **arr = (char **)zalloc(((size_t)nd->count + 1u) * sizeof(char *));
    size_t idx = 0;
    if (nd->kind == TK_ARRAY || nd->kind == TK_ARRAY_TABLES) {
        for (uint32_t i = 1; i <= nd->count; i++)
            arr[idx++] = toml_u32_str(i);
    } else {
        for (uint32_t c = nd->first_child; c; c = toml_active.nodes[c].next_sibling) {
            const toml_node_t *cn = &toml_active.nodes[c];
            arr[idx++] = metafy((char *)(toml_active.pool + cn->name_off),
                                (int)cn->name_len, META_DUP);
        }
    }
    arr[idx] = NULL;
    setaparam((char *)arr_var, arr);
    return 0;
}

static struct builtin bintab[] = {
    BUILTIN("_psh_ztoml_parse", 0,                 bin_psh_ztoml_parse, 1,  2, 0, NULL, NULL),
    BUILTIN("psh_toml_parse",   BINF_HANDLES_OPTS, bin_psh_toml_parse,  1, -1, 0, NULL, NULL),
    BUILTIN("psh_toml_get",     BINF_HANDLES_OPTS, bin_psh_toml_get,    0, -1, 0, NULL, NULL),
    BUILTIN("psh_toml_keys",    BINF_HANDLES_OPTS, bin_psh_toml_keys,   0, -1, 0, NULL, NULL),
};

static struct features module_features = {
    bintab, sizeof(bintab) / sizeof(*bintab),
    NULL, 0, NULL, 0, NULL, 0, 0
};

/**/
int
setup_(Module m)
{
    psh_scope_module_ack(m);
    return 0;
}

/**/
int
features_(Module m, char ***features)
{
    *features = featuresarray(m, &module_features);
    return 0;
}

/**/
int
enables_(Module m, int **enables)
{
    return handlefeatures(m, &module_features, enables);
}

/**/
int
boot_(UNUSED(Module m))
{
    return 0;
}

/**/
int
cleanup_(Module m)
{
    toml_doc_free(&toml_active);
    return setfeatureenables(m, &module_features, NULL);
}

/**/
int
finish_(UNUSED(Module m))
{
    return 0;
}
