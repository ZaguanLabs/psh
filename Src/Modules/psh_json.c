/* SPDX-License-Identifier: Apache-2.0 */

#include "psh_json.mdh"
#include "psh_json.pro"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

/* Bound the temporary index. Inputs outside these limits use zjson's
 * ordinary scanner. Byte positions are relative to the unmetafied source. */
#define JSON_MAX_BYTES (16 * 1024 * 1024)
#define JSON_MAX_NODES 65536
#define JSON_MAX_KEY 128

enum json_type {
    JSON_OBJECT, JSON_ARRAY, JSON_STRING, JSON_RAW_STRING,
    JSON_NUMBER, JSON_TRUE, JSON_FALSE, JSON_NULL
};

struct json_node {
    const unsigned char *start, *end, *key;
    unsigned parent, slot, key_len, children;
    enum json_type type;
};

struct json_index {
    const unsigned char *source, *pos, *end;
    struct json_node *nodes;
    unsigned count, capacity;
};

static void
json_space(struct json_index *index)
{
    while (index->pos < index->end &&
           (*index->pos == ' ' || *index->pos == '\t' ||
            *index->pos == '\r' || *index->pos == '\n'))
        ++index->pos;
}

static int
json_take(struct json_index *index, unsigned char byte)
{
    if (index->pos == index->end || *index->pos != byte)
        return 0;
    ++index->pos;
    return 1;
}

/* The lead byte has already been consumed. Reject overlong encodings,
 * surrogate code points, and scalars above U+10FFFF. */
static int
json_utf8(struct json_index *index, unsigned char lead)
{
    unsigned width, low = 0x80, high = 0xbf;
    const unsigned char *p = index->pos;

    if (lead < 0xc2 || lead > 0xf4)
        return 0;
    if (lead < 0xe0)
        width = 1;
    else if (lead < 0xf0)
        width = 2;
    else
        width = 3;
    switch (lead) {
    case 0xe0: low = 0xa0; break;
    case 0xed: high = 0x9f; break;
    case 0xf0: low = 0x90; break;
    case 0xf4: high = 0x8f; break;
    }
    if (index->end - p < width || *p < low || *p > high)
        return 0;
    for (unsigned i = 1; i < width; ++i)
        if (p[i] < 0x80 || p[i] > 0xbf)
            return 0;
    index->pos += width;
    return 1;
}

/* Leave escape decoding to zjson on lookup. */
static int
json_string(struct json_index *index, enum json_type *type)
{
    *type = JSON_STRING;
    while (index->pos < index->end) {
        unsigned char byte = *index->pos++;
        if (byte == '"')
            return 1;
        if (byte < 0x20)
            return 0;
        if (byte == '\\') {
            if (index->pos == index->end ||
                !memchr("\"\\/bfnrt", *index->pos++, 8))
                return 0;
            *type = JSON_RAW_STRING;
        } else if (byte >= 0x80) {
            if (!json_utf8(index, byte))
                return 0;
            *type = JSON_RAW_STRING;
        }
    }
    return 0;
}

static int
json_digits(struct json_index *index)
{
    const unsigned char *start = index->pos;
    while (index->pos < index->end && *index->pos >= '0' && *index->pos <= '9')
        ++index->pos;
    return index->pos != start;
}

static int
json_number(struct json_index *index)
{
    json_take(index, '-');
    if (!json_take(index, '0') && !json_digits(index))
        return 0;
    if (json_take(index, '.') && !json_digits(index))
        return 0;
    if (json_take(index, 'e') || json_take(index, 'E')) {
        if (!json_take(index, '+'))
            json_take(index, '-');
        return json_digits(index);
    }
    return 1;
}

static int
json_literal(struct json_index *index, const char *literal, size_t length)
{
    if ((size_t)(index->end - index->pos) < length ||
        memcmp(index->pos, literal, length))
        return 0;
    index->pos += length;
    return 1;
}

static int json_value(struct json_index *, unsigned);

static int
json_container(struct json_index *index, unsigned parent, unsigned depth,
               enum json_type type)
{
    unsigned char close = type == JSON_OBJECT ? '}' : ']';
    unsigned slot = 0;

    json_space(index);
    if (json_take(index, close))
        return 1;
    do {
        const unsigned char *key = NULL;
        unsigned key_len = 0, child = index->count;
        json_space(index);
        if (type == JSON_OBJECT) {
            enum json_type key_type;
            if (!json_take(index, '"'))
                return 0;
            key = index->pos;
            if (!json_string(index, &key_type) || key_type != JSON_STRING ||
                index->pos - key - 1 > JSON_MAX_KEY)
                return 0;
            key_len = index->pos - key - 1;
            json_space(index);
            if (!json_take(index, ':'))
                return 0;
        }
        if (!json_value(index, depth))
            return 0;
        index->nodes[child].parent = parent;
        index->nodes[child].slot = ++slot;
        index->nodes[child].key = key;
        index->nodes[child].key_len = key_len;
        json_space(index);
    } while (json_take(index, ','));
    index->nodes[parent].children = slot;
    return json_take(index, close);
}

static int
json_value(struct json_index *index, unsigned depth)
{
    unsigned id = index->count;
    enum json_type type;
    const unsigned char *start;

    json_space(index);
    if (index->pos == index->end || id == JSON_MAX_NODES)
        return 0;
    if (id == index->capacity) {
        index->capacity = id ? id * 2 : 256;
        index->nodes = zrealloc(index->nodes, index->capacity * sizeof(*index->nodes));
    }
    ++index->count;
    start = index->pos;
    index->nodes[id].children = 0;
    switch (*start) {
    case '{':
    case '[':
        type = *start == '{' ? JSON_OBJECT : JSON_ARRAY;
        ++index->pos;
        if (depth == 128 || !json_container(index, id, depth + 1, type))
            return 0;
        break;
    case '"':
        ++index->pos;
        if (!json_string(index, &type))
            return 0;
        if (index->pos - start - 2 > 128)
            type = JSON_RAW_STRING;
        break;
    default:
        if (*start == 't') {
            type = JSON_TRUE;
            if (!json_literal(index, "true", 4))
                return 0;
        } else if (*start == 'f') {
            type = JSON_FALSE;
            if (!json_literal(index, "false", 5))
                return 0;
        } else if (*start == 'n') {
            type = JSON_NULL;
            if (!json_literal(index, "null", 4))
                return 0;
        } else {
            type = JSON_NUMBER;
            if (!json_number(index))
                return 0;
        }
        break;
    }
    index->nodes[id].start = start;
    index->nodes[id].end = index->pos;
    index->nodes[id].type = type;
    return 1;
}

static int
json_compare_edges(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static char *
json_decimal(size_t value)
{
    char text[32];
    snprintf(text, sizeof(text), "%zu", value);
    return ztrdup(text);
}

/* Publish only after validating the complete document. The original walker
 * handles repeated keys and their unique-child counts. */
static int
json_publish(struct json_index *index)
{
    static const char *const names[] = {
        "{", "[", "string", "raw_string", "number", "true", "false", "null"
    };
    unsigned count = index->count, containers = 0, si = 0;
    char **edges = zhalloc(count * sizeof(*edges));
    char **ordered = zhalloc(count * sizeof(*ordered));
    char **children, **types, **values, **sizes;

    for (unsigned i = 0; i < count; ++i) {
        const struct json_node *node = &index->nodes[i];
        if (node->children)
            ++containers;
        if (i) {
            size_t parent = index->nodes[node->parent].start - index->source + 1;
            char text[JSON_MAX_KEY + 64];
            if (node->key)
                snprintf(text, sizeof(text), "%zu/%.*s", parent,
                         (int)node->key_len, (const char *)node->key);
            else
                snprintf(text, sizeof(text), "%zu/%u", parent, node->slot);
            edges[i - 1] = ordered[i - 1] = dupstring(text);
        }
    }
    qsort(ordered, count - 1, sizeof(*ordered), json_compare_edges);
    for (unsigned i = 1; i + 1 < count; ++i)
        if (!strcmp(ordered[i - 1], ordered[i]))
            return 0;

    children = zalloc((2 * (count - 1) + 1) * sizeof(*children));
    types = zalloc((2 * count + 1) * sizeof(*types));
    values = zalloc((2 * count + 1) * sizeof(*values));
    sizes = zalloc((2 * containers + 1) * sizeof(*sizes));
    for (unsigned i = 0; i < count; ++i) {
        const struct json_node *node = &index->nodes[i];
        enum json_type type = node->type;
        char *start = json_decimal(node->start - index->source + 1);
        if (i) {
            children[2 * (i - 1)] = ztrdup(edges[i - 1]);
            children[2 * (i - 1) + 1] = ztrdup(start);
        }
        types[2 * i] = start;
        types[2 * i + 1] = ztrdup(names[type]);
        values[2 * i] = ztrdup(start);
        if (type == JSON_OBJECT || type == JSON_ARRAY || type == JSON_RAW_STRING)
            values[2 * i + 1] = json_decimal(node->end - index->source);
        else if (type == JSON_STRING)
            values[2 * i + 1] = metafy((char *)node->start + 1,
                                       node->end - node->start - 2, META_DUP);
        else
            values[2 * i + 1] = metafy((char *)node->start,
                                       node->end - node->start, META_DUP);
        if (node->children) {
            sizes[si++] = ztrdup(start);
            sizes[si++] = json_decimal(node->children);
        }
    }
    children[2 * (count - 1)] = types[2 * count] = values[2 * count] = sizes[si] = NULL;

    queue_signals();
    sethparam("_zjson_document_children", children);
    sethparam("_zjson_document_types", types);
    sethparam("_zjson_document_values", values);
    sethparam("_zjson_document_sizes", sizes);
    setiparam("_zjson_native_root", index->nodes[0].start - index->source + 1);
    unqueue_signals();
    return 1;
}

static int
bin_psh_json_index(UNUSED(char *name), char **args, UNUSED(Options ops),
                   UNUSED(int func))
{
    static const char *const outputs[] = {
        "_zjson_document_children", "_zjson_document_types",
        "_zjson_document_values", "_zjson_document_sizes"
    };
    struct json_index index = { 0 };
    char *source;
    int length, success = 0;

    if (strlen(args[0]) > 2 * JSON_MAX_BYTES)
        return 1;
    for (unsigned i = 0; i < sizeof(outputs) / sizeof(*outputs); ++i) {
        Param pm = (Param)gethashnode2(paramtab, outputs[i]);
        if (!pm || PM_TYPE(pm->node.flags) != PM_HASHED ||
            (pm->node.flags & (PM_READONLY | PM_SPECIAL)) || pm->gsu.h != &stdhash_gsu)
            return 1;
    }
    source = dupstring(args[0]);
    unmetafy(source, &length);
    if (length > JSON_MAX_BYTES)
        return 1;
    index.source = index.pos = (unsigned char *)source;
    index.end = index.pos + length;
    if (json_value(&index, 0)) {
        json_space(&index);
        if (index.pos == index.end && !errflag)
            success = json_publish(&index);
    }
    free(index.nodes);
    return success ? 0 : 1;
}

/* =========================================================================
 * psh/json v2: Full RFC 8259 DOM, UTF-16 surrogates, raw slicing, JSONL
 * batch projection, and fast JSON encoding.
 * ========================================================================= */

#define J2_MAX_BYTES   (64u * 1024u * 1024u)
#define J2_MAX_NODES   (4u * 1024u * 1024u)
#define J2_MAX_DEPTH   512u
#define J2_NO_POOL     UINT32_MAX

enum j2_type {
    J2_OBJECT = 0,
    J2_ARRAY  = 1,
    J2_STRING = 2,
    J2_NUMBER = 3,
    J2_TRUE   = 4,
    J2_FALSE  = 5,
    J2_NULL   = 6
};

typedef struct {
    uint32_t start;
    uint32_t end;
    uint32_t first_child;
    uint32_t last_child;
    uint32_t next_sibling;
    uint32_t key_off;    /* offset into str_pool if key_pooled, else into src */
    uint32_t key_len;
    uint32_t val_off;    /* J2_NO_POOL => unescaped slice src[start+1..end-1] */
    uint32_t val_len;
    uint32_t children;
    uint8_t  type;
    uint8_t  key_pooled;
} j2_node_t;

typedef struct {
    uint8_t   *owned_src;
    const uint8_t *src;
    size_t     src_len;
    size_t     pos;
    j2_node_t *nodes;
    uint32_t   count;
    uint32_t   cap;
    uint8_t   *pool;
    size_t     pool_len;
    size_t     pool_cap;
    char       err[160];
} j2_doc_t;

static j2_doc_t j2_active;

static void
j2_doc_free(j2_doc_t *d)
{
    free(d->owned_src);
    free(d->nodes);
    free(d->pool);
    memset(d, 0, sizeof(*d));
}

static void
j2_doc_reset_arena(j2_doc_t *d, const uint8_t *src, size_t len)
{
    d->src = src;
    d->src_len = len;
    d->pos = 0;
    d->count = 0;
    d->pool_len = 0;
    d->err[0] = '\0';
}

static int
j2_pool_reserve(j2_doc_t *d, size_t add)
{
    if (d->pool_len + add <= d->pool_cap)
        return 1;
    size_t nc = d->pool_cap ? d->pool_cap * 2u : 1024u;
    while (nc < d->pool_len + add)
        nc *= 2u;
    if (nc > J2_MAX_BYTES * 2u)
        return 0;
    uint8_t *nb = (uint8_t *)realloc(d->pool, nc);
    if (!nb)
        return 0;
    d->pool = nb;
    d->pool_cap = nc;
    return 1;
}

static int
j2_pool_put_utf8(j2_doc_t *d, uint32_t cp)
{
    if (!j2_pool_reserve(d, 4u))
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

static void
j2_set_err(j2_doc_t *d, const char *msg)
{
    if (!d->err[0])
        snprintf(d->err, sizeof(d->err), "offset %zu: %s", d->pos, msg);
}

static inline void
j2_skip_ws(j2_doc_t *d)
{
    while (d->pos < d->src_len) {
        uint8_t c = d->src[d->pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            d->pos++;
        else
            break;
    }
}

static int
j2_hex4(const uint8_t *p, uint32_t *out)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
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

static int
j2_validate_utf8_at(j2_doc_t *d, uint8_t lead)
{
    size_t width;
    uint8_t low = 0x80u, high = 0xBFu;
    if (lead < 0xC2u || lead > 0xF4u)
        return 0;
    if (lead < 0xE0u) width = 1u;
    else if (lead < 0xF0u) width = 2u;
    else width = 3u;
    switch (lead) {
    case 0xE0u: low = 0xA0u; break;
    case 0xEDu: high = 0x9Fu; break;
    case 0xF0u: low = 0x90u; break;
    case 0xF4u: high = 0x8Fu; break;
    }
    if (d->src_len - d->pos < width)
        return 0;
    const uint8_t *p = d->src + d->pos;
    if (p[0] < low || p[0] > high)
        return 0;
    for (size_t i = 1; i < width; i++) {
        if (p[i] < 0x80u || p[i] > 0xBFu)
            return 0;
    }
    d->pos += width;
    return 1;
}

/* Parse a JSON string starting AFTER opening '"'.
 * If unescaped, sets *pooled = 0, *out_off = start offset in src, *out_len = raw len.
 * If escaped, decodes into d->pool and sets *pooled = 1, *out_off = pool offset, *out_len = decoded len. */
static int
j2_parse_string(j2_doc_t *d, uint32_t *out_off, uint32_t *out_len, uint8_t *pooled)
{
    size_t content_start = d->pos;
    int has_escape = 0;
    size_t pool_start = d->pool_len;

    while (d->pos < d->src_len) {
        uint8_t b = d->src[d->pos++];
        if (b == '"') {
            if (!has_escape) {
                *pooled = 0;
                *out_off = (uint32_t)content_start;
                *out_len = (uint32_t)((d->pos - 1u) - content_start);
            } else {
                *pooled = 1;
                *out_off = (uint32_t)pool_start;
                *out_len = (uint32_t)(d->pool_len - pool_start);
            }
            return 1;
        }
        if (b < 0x20u) {
            j2_set_err(d, "unescaped control character in string");
            return 0;
        }
        if (b == '\\') {
            if (!has_escape) {
                has_escape = 1;
                pool_start = d->pool_len;
                size_t prefix_len = (d->pos - 1u) - content_start;
                if (prefix_len > 0) {
                    if (!j2_pool_reserve(d, prefix_len)) {
                        j2_set_err(d, "out of memory");
                        return 0;
                    }
                    memcpy(d->pool + d->pool_len, d->src + content_start, prefix_len);
                    d->pool_len += prefix_len;
                }
            }
            if (d->pos >= d->src_len) {
                j2_set_err(d, "unterminated escape");
                return 0;
            }
            uint8_t esc = d->src[d->pos++];
            uint8_t outc = 0;
            switch (esc) {
            case '"':  outc = '"';  break;
            case '\\': outc = '\\'; break;
            case '/':  outc = '/';  break;
            case 'b':  outc = '\b'; break;
            case 'f':  outc = '\f'; break;
            case 'n':  outc = '\n'; break;
            case 'r':  outc = '\r'; break;
            case 't':  outc = '\t'; break;
            case 'u': {
                uint32_t u1 = 0;
                if (d->src_len - d->pos < 4u || !j2_hex4(d->src + d->pos, &u1)) {
                    j2_set_err(d, "invalid \\uXXXX escape");
                    return 0;
                }
                d->pos += 4u;
                uint32_t cp = u1;
                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                    uint32_t u2 = 0;
                    if (d->src_len - d->pos < 6u ||
                        d->src[d->pos] != '\\' || d->src[d->pos + 1u] != 'u' ||
                        !j2_hex4(d->src + d->pos + 2u, &u2) ||
                        u2 < 0xDC00u || u2 > 0xDFFFu) {
                        j2_set_err(d, "unpaired high surrogate");
                        return 0;
                    }
                    d->pos += 6u;
                    cp = 0x10000u + ((u1 - 0xD800u) << 10) + (u2 - 0xDC00u);
                } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                    j2_set_err(d, "unpaired low surrogate");
                    return 0;
                }
                if (!j2_pool_put_utf8(d, cp)) {
                    j2_set_err(d, "out of memory");
                    return 0;
                }
                continue;
            }
            default:
                j2_set_err(d, "invalid escape sequence");
                return 0;
            }
            if (!j2_pool_reserve(d, 1u)) {
                j2_set_err(d, "out of memory");
                return 0;
            }
            d->pool[d->pool_len++] = outc;
        } else if (b >= 0x80u) {
            size_t ustart = d->pos - 1u;
            if (!j2_validate_utf8_at(d, b)) {
                j2_set_err(d, "invalid UTF-8 in string");
                return 0;
            }
            if (has_escape) {
                size_t ulen = d->pos - ustart;
                if (!j2_pool_reserve(d, ulen)) {
                    j2_set_err(d, "out of memory");
                    return 0;
                }
                memcpy(d->pool + d->pool_len, d->src + ustart, ulen);
                d->pool_len += ulen;
            }
        } else if (has_escape) {
            if (!j2_pool_reserve(d, 1u)) {
                j2_set_err(d, "out of memory");
                return 0;
            }
            d->pool[d->pool_len++] = b;
        }
    }
    j2_set_err(d, "unterminated string");
    return 0;
}

static int
j2_parse_number(j2_doc_t *d)
{
    if (d->pos < d->src_len && d->src[d->pos] == '-')
        d->pos++;
    if (d->pos >= d->src_len) {
        j2_set_err(d, "expected digit");
        return 0;
    }
    if (d->src[d->pos] == '0') {
        d->pos++;
    } else if (d->src[d->pos] >= '1' && d->src[d->pos] <= '9') {
        while (d->pos < d->src_len && d->src[d->pos] >= '0' && d->src[d->pos] <= '9')
            d->pos++;
    } else {
        j2_set_err(d, "invalid number");
        return 0;
    }
    if (d->pos < d->src_len && d->src[d->pos] == '.') {
        d->pos++;
        size_t s = d->pos;
        while (d->pos < d->src_len && d->src[d->pos] >= '0' && d->src[d->pos] <= '9')
            d->pos++;
        if (d->pos == s) {
            j2_set_err(d, "invalid fractional number");
            return 0;
        }
    }
    if (d->pos < d->src_len && (d->src[d->pos] == 'e' || d->src[d->pos] == 'E')) {
        d->pos++;
        if (d->pos < d->src_len && (d->src[d->pos] == '+' || d->src[d->pos] == '-'))
            d->pos++;
        size_t s = d->pos;
        while (d->pos < d->src_len && d->src[d->pos] >= '0' && d->src[d->pos] <= '9')
            d->pos++;
        if (d->pos == s) {
            j2_set_err(d, "invalid exponent");
            return 0;
        }
    }
    return 1;
}

static int j2_parse_value(j2_doc_t *d, unsigned depth, uint32_t *out_idx);

static int
j2_alloc_node(j2_doc_t *d, uint32_t *out_idx)
{
    if (d->count >= J2_MAX_NODES) {
        j2_set_err(d, "node limit exceeded");
        return 0;
    }
    if (d->count == d->cap) {
        uint32_t nc = d->cap ? d->cap * 2u : 128u;
        if (nc > J2_MAX_NODES) nc = J2_MAX_NODES;
        j2_node_t *nn = (j2_node_t *)realloc(d->nodes, (size_t)nc * sizeof(j2_node_t));
        if (!nn) {
            j2_set_err(d, "out of memory");
            return 0;
        }
        d->nodes = nn;
        d->cap = nc;
    }
    uint32_t id = d->count++;
    memset(&d->nodes[id], 0, sizeof(j2_node_t));
    d->nodes[id].first_child = UINT32_MAX;
    d->nodes[id].last_child = UINT32_MAX;
    d->nodes[id].next_sibling = UINT32_MAX;
    d->nodes[id].val_off = J2_NO_POOL;
    *out_idx = id;
    return 1;
}

static int
j2_parse_value(j2_doc_t *d, unsigned depth, uint32_t *out_idx)
{
    j2_skip_ws(d);
    if (d->pos >= d->src_len) {
        j2_set_err(d, "unexpected end of input");
        return 0;
    }
    uint32_t id = 0;
    if (!j2_alloc_node(d, &id))
        return 0;
    uint32_t start = (uint32_t)d->pos;
    uint8_t c = d->src[d->pos];

    if (c == '{' || c == '[') {
        if (depth >= J2_MAX_DEPTH) {
            j2_set_err(d, "maximum nesting depth exceeded");
            return 0;
        }
        uint8_t is_obj = (c == '{');
        uint8_t close_ch = is_obj ? '}' : ']';
        d->nodes[id].type = is_obj ? J2_OBJECT : J2_ARRAY;
        d->pos++;
        j2_skip_ws(d);
        if (d->pos < d->src_len && d->src[d->pos] == close_ch) {
            d->pos++;
        } else {
            for (;;) {
                uint32_t koff = 0, klen = 0;
                uint8_t kpooled = 0;
                j2_skip_ws(d);
                if (is_obj) {
                    if (d->pos >= d->src_len || d->src[d->pos] != '"') {
                        j2_set_err(d, "expected object key string");
                        return 0;
                    }
                    d->pos++;
                    if (!j2_parse_string(d, &koff, &klen, &kpooled))
                        return 0;
                    j2_skip_ws(d);
                    if (d->pos >= d->src_len || d->src[d->pos] != ':') {
                        j2_set_err(d, "expected ':' after object key");
                        return 0;
                    }
                    d->pos++;
                }
                uint32_t cid = 0;
                if (!j2_parse_value(d, depth + 1u, &cid))
                    return 0;
                d->nodes[cid].key_off = koff;
                d->nodes[cid].key_len = klen;
                d->nodes[cid].key_pooled = kpooled;
                if (d->nodes[id].first_child == UINT32_MAX) {
                    d->nodes[id].first_child = cid;
                    d->nodes[id].last_child = cid;
                } else {
                    d->nodes[d->nodes[id].last_child].next_sibling = cid;
                    d->nodes[id].last_child = cid;
                }
                d->nodes[id].children++;
                j2_skip_ws(d);
                if (d->pos < d->src_len && d->src[d->pos] == ',') {
                    d->pos++;
                    continue;
                }
                if (d->pos < d->src_len && d->src[d->pos] == close_ch) {
                    d->pos++;
                    break;
                }
                j2_set_err(d, is_obj ? "expected ',' or '}'" : "expected ',' or ']'");
                return 0;
            }
        }
    } else if (c == '"') {
        uint32_t voff = 0, vlen = 0;
        uint8_t vpooled = 0;
        d->nodes[id].type = J2_STRING;
        d->pos++;
        if (!j2_parse_string(d, &voff, &vlen, &vpooled))
            return 0;
        if (vpooled) {
            d->nodes[id].val_off = voff;
            d->nodes[id].val_len = vlen;
        }
    } else if (c == 't') {
        if (d->src_len - d->pos < 4u || memcmp(d->src + d->pos, "true", 4) != 0) {
            j2_set_err(d, "invalid literal");
            return 0;
        }
        d->nodes[id].type = J2_TRUE;
        d->pos += 4u;
    } else if (c == 'f') {
        if (d->src_len - d->pos < 5u || memcmp(d->src + d->pos, "false", 5) != 0) {
            j2_set_err(d, "invalid literal");
            return 0;
        }
        d->nodes[id].type = J2_FALSE;
        d->pos += 5u;
    } else if (c == 'n') {
        if (d->src_len - d->pos < 4u || memcmp(d->src + d->pos, "null", 4) != 0) {
            j2_set_err(d, "invalid literal");
            return 0;
        }
        d->nodes[id].type = J2_NULL;
        d->pos += 4u;
    } else {
        d->nodes[id].type = J2_NUMBER;
        if (!j2_parse_number(d))
            return 0;
    }

    d->nodes[id].start = start;
    d->nodes[id].end = (uint32_t)d->pos;
    if (out_idx) *out_idx = id;
    return 1;
}

static int
j2_parse_doc(j2_doc_t *d, const uint8_t *src, size_t len)
{
    if (len > J2_MAX_BYTES) {
        snprintf(d->err, sizeof(d->err), "input exceeds %u bytes", J2_MAX_BYTES);
        return 0;
    }
    j2_doc_reset_arena(d, src, len);
    uint32_t root = 0;
    if (!j2_parse_value(d, 0, &root))
        return 0;
    j2_skip_ws(d);
    if (d->pos != d->src_len) {
        j2_set_err(d, "trailing data after JSON value");
        return 0;
    }
    return 1;
}

static const char *
j2_type_name(uint8_t t)
{
    switch (t) {
    case J2_OBJECT: return "object";
    case J2_ARRAY:  return "array";
    case J2_STRING: return "string";
    case J2_NUMBER: return "number";
    case J2_TRUE:
    case J2_FALSE:  return "bool";
    case J2_NULL:   return "null";
    default:        return "unknown";
    }
}

static void
j2_node_key(const j2_doc_t *d, const j2_node_t *n, const uint8_t **ptr, size_t *len)
{
    *ptr = n->key_pooled ? (d->pool + n->key_off) : (d->src + n->key_off);
    *len = n->key_len;
}

static void
j2_node_value(const j2_doc_t *d, const j2_node_t *n, int raw,
              const uint8_t **ptr, size_t *len)
{
    if (raw || n->type == J2_OBJECT || n->type == J2_ARRAY ||
        n->type == J2_NUMBER || n->type == J2_TRUE || n->type == J2_FALSE) {
        *ptr = d->src + n->start;
        *len = (size_t)(n->end - n->start);
        return;
    }
    if (n->type == J2_NULL) {
        *ptr = (const uint8_t *)"";
        *len = 0;
        return;
    }
    /* J2_STRING */
    if (n->val_off != J2_NO_POOL) {
        *ptr = d->pool + n->val_off;
        *len = n->val_len;
    } else {
        *ptr = d->src + n->start + 1u;
        *len = (size_t)(n->end - n->start - 2u);
    }
}

static int
j2_step_segment(const j2_doc_t *d, uint32_t cur, const uint8_t *seg, size_t seglen,
                uint32_t *next_out)
{
    const j2_node_t *n = &d->nodes[cur];
    if (n->type == J2_OBJECT) {
        uint32_t found = UINT32_MAX;
        for (uint32_t c = n->first_child; c != UINT32_MAX; c = d->nodes[c].next_sibling) {
            const uint8_t *kp = NULL;
            size_t kl = 0;
            j2_node_key(d, &d->nodes[c], &kp, &kl);
            if (kl == seglen && (kl == 0 || memcmp(kp, seg, kl) == 0))
                found = c; /* last-wins for duplicate keys */
        }
        if (found == UINT32_MAX)
            return 0;
        *next_out = found;
        return 1;
    }
    if (n->type == J2_ARRAY) {
        if (seglen == 0)
            return 0;
        if (seglen > 1u && seg[0] == '0')
            return 0;
        uint32_t idx = 0;
        for (size_t i = 0; i < seglen; i++) {
            if (seg[i] < '0' || seg[i] > '9')
                return 0;
            idx = idx * 10u + (uint32_t)(seg[i] - '0');
            if (idx >= n->children)
                return 0;
        }
        uint32_t c = n->first_child;
        for (uint32_t i = 0; i < idx && c != UINT32_MAX; i++)
            c = d->nodes[c].next_sibling;
        if (c == UINT32_MAX)
            return 0;
        *next_out = c;
        return 1;
    }
    return 0;
}

/* Resolve an RFC 6901 JSON Pointer ("/a/b/0", "" for root, or "a/b" shorthand). */
static int
j2_resolve_pointer(const j2_doc_t *d, uint32_t root, const char *ptr, size_t ptr_len,
                   uint32_t *out_idx)
{
    uint32_t cur = root;
    if (ptr_len == 0) {
        *out_idx = cur;
        return 1;
    }
    size_t pos = 0;
    if (ptr[0] == '/')
        pos = 1u;
    uint8_t stack_seg[256];
    while (pos <= ptr_len) {
        size_t start = pos;
        while (pos < ptr_len && ptr[pos] != '/')
            pos++;
        size_t raw_len = pos - start;
        const uint8_t *seg_ptr = (const uint8_t *)(ptr + start);
        size_t seg_len = raw_len;
        uint8_t *heap_seg = NULL;
        if (memchr(seg_ptr, '~', raw_len)) {
            uint8_t *dst = raw_len <= sizeof(stack_seg)
                               ? stack_seg
                               : (heap_seg = (uint8_t *)malloc(raw_len));
            if (!dst) return 0;
            size_t di = 0;
            for (size_t k = 0; k < raw_len; k++) {
                if (seg_ptr[k] == '~' && k + 1u < raw_len) {
                    if (seg_ptr[k + 1u] == '1') { dst[di++] = '/'; k++; continue; }
                    if (seg_ptr[k + 1u] == '0') { dst[di++] = '~'; k++; continue; }
                }
                dst[di++] = seg_ptr[k];
            }
            seg_ptr = dst;
            seg_len = di;
        }
        uint32_t next = 0;
        int ok = j2_step_segment(d, cur, seg_ptr, seg_len, &next);
        free(heap_seg);
        if (!ok)
            return 0;
        cur = next;
        if (pos >= ptr_len)
            break;
        pos++; /* skip '/' */
    }
    *out_idx = cur;
    return 1;
}

static uint8_t *
j2_read_file_all(const char *path, size_t *out_len)
{
    *out_len = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size > J2_MAX_BYTES) {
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

/* psh_json_parse [-f <file>] <json_text> */
static int
bin_psh_json_parse(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *file_path = NULL;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-f") && args[1]) { file_path = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    if (file_path) {
        int plen = 0;
        char *fp = ztrdup(file_path);
        unmetafy(fp, &plen);
        raw = j2_read_file_all(fp, &raw_len);
        zsfree(fp);
        if (!raw) {
            setsparam("PSH_JSON_ERROR", ztrdup("could not read file"));
            return 1;
        }
    } else {
        if (!args[0]) {
            zwarnnam(nam, "usage: psh_json_parse [-f file] [json]");
            return 1;
        }
        int ulen = 0;
        char *dup = ztrdup(args[0]);
        unmetafy(dup, &ulen);
        raw = (uint8_t *)malloc((size_t)ulen ? (size_t)ulen : 1u);
        if (!raw) { zsfree(dup); return 1; }
        if (ulen > 0) memcpy(raw, dup, (size_t)ulen);
        raw_len = (size_t)ulen;
        zsfree(dup);
    }

    j2_doc_t next_doc;
    memset(&next_doc, 0, sizeof(next_doc));
    if (!j2_parse_doc(&next_doc, raw, raw_len)) {
        setsparam("PSH_JSON_ERROR", ztrdup(next_doc.err[0] ? next_doc.err : "parse error"));
        free(raw);
        j2_doc_free(&next_doc);
        return 1;
    }
    next_doc.owned_src = raw;
    j2_doc_free(&j2_active);
    j2_active = next_doc;

    const j2_node_t *root = &j2_active.nodes[0];
    queue_signals();
    setsparam("PSH_JSON_TYPE", ztrdup(j2_type_name(root->type)));
    setiparam("PSH_JSON_LEN", (zlong)root->children);
    setsparam("PSH_JSON_ERROR", ztrdup(""));
    unqueue_signals();
    return 0;
}

/* psh_json_get [-r] [-s <json>] [-p <ptr>] [-v <var>] [-t <type_var>] [seg...] */
static int
bin_psh_json_get(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    int raw_mode = 0;
    const char *inline_json = NULL;
    const char *pointer = NULL;
    const char *out_var = "REPLY";
    const char *type_var = "PSH_JSON_TYPE";

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-r")) { raw_mode = 1; args++; }
        else if (!strcmp(*args, "-s") && args[1]) { inline_json = args[1]; args += 2; }
        else if (!strcmp(*args, "-p") && args[1]) { pointer = args[1]; args += 2; }
        else if (!strcmp(*args, "-v") && args[1]) { out_var = args[1]; args += 2; }
        else if (!strcmp(*args, "-t") && args[1]) { type_var = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }

    j2_doc_t tmp_doc;
    memset(&tmp_doc, 0, sizeof(tmp_doc));
    char *tmp_src = NULL;
    const j2_doc_t *doc = &j2_active;

    if (inline_json) {
        int ulen = 0;
        tmp_src = ztrdup(inline_json);
        unmetafy(tmp_src, &ulen);
        if (!j2_parse_doc(&tmp_doc, (const uint8_t *)tmp_src, (size_t)ulen)) {
            setsparam("PSH_JSON_ERROR", ztrdup(tmp_doc.err[0] ? tmp_doc.err : "parse error"));
            j2_doc_free(&tmp_doc);
            zsfree(tmp_src);
            return 1;
        }
        doc = &tmp_doc;
    } else if (doc->count == 0) {
        return 1;
    }

    uint32_t cur = 0;
    int ok = 1;
    if (pointer) {
        int plen = 0;
        char *pu = ztrdup(pointer);
        unmetafy(pu, &plen);
        ok = j2_resolve_pointer(doc, 0, pu, (size_t)plen, &cur);
        zsfree(pu);
    }
    while (ok && *args) {
        int slen = 0;
        char *su = ztrdup(*args);
        unmetafy(su, &slen);
        ok = j2_step_segment(doc, cur, (const uint8_t *)su, (size_t)slen, &cur);
        zsfree(su);
        args++;
    }

    if (ok) {
        const j2_node_t *n = &doc->nodes[cur];
        const uint8_t *vp = NULL;
        size_t vl = 0;
        j2_node_value(doc, n, raw_mode, &vp, &vl);
        queue_signals();
        setsparam((char *)out_var, metafy((char *)vp, (int)vl, META_DUP));
        setsparam((char *)type_var, ztrdup(j2_type_name(n->type)));
        setiparam("PSH_JSON_LEN", (zlong)n->children);
        unqueue_signals();
    }

    if (inline_json) {
        j2_doc_free(&tmp_doc);
        zsfree(tmp_src);
    }
    return ok ? 0 : 1;
}

/* psh_json_keys [-s <json>] [-p <ptr>] [-a <arr>] [seg...] */
static int
bin_psh_json_keys(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *inline_json = NULL;
    const char *pointer = NULL;
    const char *arr_var = "reply";

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-s") && args[1]) { inline_json = args[1]; args += 2; }
        else if (!strcmp(*args, "-p") && args[1]) { pointer = args[1]; args += 2; }
        else if (!strcmp(*args, "-a") && args[1]) { arr_var = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }

    j2_doc_t tmp_doc;
    memset(&tmp_doc, 0, sizeof(tmp_doc));
    char *tmp_src = NULL;
    const j2_doc_t *doc = &j2_active;

    if (inline_json) {
        int ulen = 0;
        tmp_src = ztrdup(inline_json);
        unmetafy(tmp_src, &ulen);
        if (!j2_parse_doc(&tmp_doc, (const uint8_t *)tmp_src, (size_t)ulen)) {
            j2_doc_free(&tmp_doc);
            zsfree(tmp_src);
            return 1;
        }
        doc = &tmp_doc;
    } else if (doc->count == 0) {
        return 1;
    }

    uint32_t cur = 0;
    int ok = 1;
    if (pointer) {
        int plen = 0;
        char *pu = ztrdup(pointer);
        unmetafy(pu, &plen);
        ok = j2_resolve_pointer(doc, 0, pu, (size_t)plen, &cur);
        zsfree(pu);
    }
    while (ok && *args) {
        int slen = 0;
        char *su = ztrdup(*args);
        unmetafy(su, &slen);
        ok = j2_step_segment(doc, cur, (const uint8_t *)su, (size_t)slen, &cur);
        zsfree(su);
        args++;
    }

    int rc = 1;
    if (ok) {
        const j2_node_t *n = &doc->nodes[cur];
        if (n->type == J2_OBJECT || n->type == J2_ARRAY) {
            char **arr = (char **)zalloc(((size_t)n->children + 1u) * sizeof(char *));
            size_t count = 0;
            if (n->type == J2_ARRAY) {
                for (uint32_t i = 0; i < n->children; i++) {
                    char ibuf[24];
                    snprintf(ibuf, sizeof(ibuf), "%u", i);
                    arr[count++] = ztrdup(ibuf);
                }
            } else {
                for (uint32_t c = n->first_child; c != UINT32_MAX; c = doc->nodes[c].next_sibling) {
                    const uint8_t *kp = NULL;
                    size_t kl = 0;
                    j2_node_key(doc, &doc->nodes[c], &kp, &kl);
                    /* Deduplicate duplicate keys preserving first-seen key order */
                    int dup = 0;
                    for (uint32_t p = n->first_child; p != c; p = doc->nodes[p].next_sibling) {
                        const uint8_t *pp = NULL;
                        size_t pl = 0;
                        j2_node_key(doc, &doc->nodes[p], &pp, &pl);
                        if (pl == kl && (kl == 0 || memcmp(pp, kp, kl) == 0)) {
                            dup = 1;
                            break;
                        }
                    }
                    if (!dup)
                        arr[count++] = metafy((char *)kp, (int)kl, META_DUP);
                }
            }
            arr[count] = NULL;
            setaparam((char *)arr_var, arr);
            rc = 0;
        }
    }

    if (inline_json) {
        j2_doc_free(&tmp_doc);
        zsfree(tmp_src);
    }
    return rc;
}

typedef struct {
    char  *var_name;
    char  *ptr;
    size_t ptr_len;
    int    mode; /* 0 = decoded, 1 = raw, 2 = type */
    char **items;
    size_t len;
    size_t cap;
} j2_proj_col_t;

static void
j2_proj_push(j2_proj_col_t *col, char *val)
{
    if (col->len + 1u >= col->cap) {
        size_t nc = col->cap ? col->cap * 2u : 64u;
        col->items = (char **)zrealloc(col->items, (nc + 1u) * sizeof(char *));
        col->cap = nc;
    }
    col->items[col->len++] = val;
}

/* psh_json_project [-f <file>] [-l] [-e <err_lines_arr>] <arr>=[raw:|type:]<ptr>... [-- <text>] */
static int
bin_psh_json_project(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *file_path = NULL;
    const char *err_var = NULL;
    int jsonl_mode = 0;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-f") && args[1]) { file_path = args[1]; args += 2; }
        else if (!strcmp(*args, "-e") && args[1]) { err_var = args[1]; args += 2; }
        else if (!strcmp(*args, "-l")) { jsonl_mode = 1; args++; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }

    j2_proj_col_t cols[64];
    int ncols = 0;
    const char *inline_text = NULL;
    while (*args) {
        if (!strcmp(*args, "--")) {
            args++;
            if (*args) inline_text = *args;
            break;
        }
        char *eq = strchr(*args, '=');
        if (!eq || eq == *args) {
            if (!file_path && !inline_text) {
                inline_text = *args;
                break;
            }
            zwarnnam(nam, "invalid projection spec: %s", *args);
            for (int i = 0; i < ncols; i++) {
                zsfree(cols[i].var_name);
                zsfree(cols[i].ptr);
            }
            return 1;
        }
        if (ncols >= 64) {
            zwarnnam(nam, "too many projection columns");
            for (int i = 0; i < ncols; i++) {
                zsfree(cols[i].var_name);
                zsfree(cols[i].ptr);
            }
            return 1;
        }
        memset(&cols[ncols], 0, sizeof(cols[ncols]));
        size_t vlen = (size_t)(eq - *args);
        cols[ncols].var_name = (char *)zalloc(vlen + 1u);
        memcpy(cols[ncols].var_name, *args, vlen);
        cols[ncols].var_name[vlen] = '\0';

        const char *spec = eq + 1;
        int mode = 0;
        if (strncmp(spec, "raw:", 4) == 0) { mode = 1; spec += 4; }
        else if (strncmp(spec, "type:", 5) == 0) { mode = 2; spec += 5; }
        int plen = 0;
        char *pu = ztrdup(spec);
        unmetafy(pu, &plen);
        cols[ncols].ptr = pu;
        cols[ncols].ptr_len = (size_t)plen;
        cols[ncols].mode = mode;
        ncols++;
        args++;
    }
    if (ncols == 0) {
        zwarnnam(nam, "usage: psh_json_project [-f file] [-l] <arr>=[raw:|type:]<ptr>... [-- text]");
        return 1;
    }

    uint8_t *raw = NULL;
    size_t raw_len = 0;
    int free_raw = 0;
    char *unmeta_inline = NULL;

    if (file_path) {
        int plen = 0;
        char *fp = ztrdup(file_path);
        unmetafy(fp, &plen);
        raw = j2_read_file_all(fp, &raw_len);
        zsfree(fp);
        if (!raw) {
            for (int i = 0; i < ncols; i++) { zsfree(cols[i].var_name); zsfree(cols[i].ptr); }
            setsparam("PSH_JSON_ERROR", ztrdup("could not read file"));
            return 1;
        }
        free_raw = 1;
    } else if (inline_text) {
        int ulen = 0;
        unmeta_inline = ztrdup(inline_text);
        unmetafy(unmeta_inline, &ulen);
        raw = (uint8_t *)unmeta_inline;
        raw_len = (size_t)ulen;
    } else if (!jsonl_mode && j2_active.count > 0) {
        /* Project directly over active parsed JSON array */
        raw = NULL;
    } else {
        for (int i = 0; i < ncols; i++) { zsfree(cols[i].var_name); zsfree(cols[i].ptr); }
        zwarnnam(nam, "missing input text or -f file");
        return 1;
    }

    for (int i = 0; i < ncols; i++) {
        cols[i].cap = 64u;
        cols[i].items = (char **)zalloc((cols[i].cap + 1u) * sizeof(char *));
        cols[i].len = 0;
    }
    j2_proj_col_t err_col;
    memset(&err_col, 0, sizeof(err_col));
    if (err_var) {
        err_col.cap = 16u;
        err_col.items = (char **)zalloc((err_col.cap + 1u) * sizeof(char *));
    }

    zlong rows = 0, errors = 0;
    j2_doc_t work;
    memset(&work, 0, sizeof(work));

    if (jsonl_mode) {
        size_t off = 0;
        size_t lineno = 0;
        while (off < raw_len) {
            lineno++;
            size_t ls = off;
            const uint8_t *nl = (const uint8_t *)memchr(raw + off, '\n', raw_len - off);
            size_t le = nl ? (size_t)(nl - raw) : raw_len;
            off = nl ? (le + 1u) : raw_len;
            if (le > ls && raw[le - 1u] == '\r')
                le--;
            /* Skip whitespace-only lines */
            size_t ws = ls;
            while (ws < le && (raw[ws] == ' ' || raw[ws] == '\t')) ws++;
            if (ws == le)
                continue;

            if (!j2_parse_doc(&work, raw + ls, le - ls)) {
                errors++;
                if (err_var) {
                    char lbuf[32];
                    snprintf(lbuf, sizeof(lbuf), "%zu", lineno);
                    j2_proj_push(&err_col, ztrdup(lbuf));
                }
                continue;
            }
            for (int c = 0; c < ncols; c++) {
                uint32_t target = 0;
                if (j2_resolve_pointer(&work, 0, cols[c].ptr, cols[c].ptr_len, &target)) {
                    const j2_node_t *n = &work.nodes[target];
                    if (cols[c].mode == 2) {
                        j2_proj_push(&cols[c], ztrdup(j2_type_name(n->type)));
                    } else {
                        const uint8_t *vp = NULL;
                        size_t vl = 0;
                        j2_node_value(&work, n, cols[c].mode == 1, &vp, &vl);
                        j2_proj_push(&cols[c], metafy((char *)vp, (int)vl, META_DUP));
                    }
                } else {
                    j2_proj_push(&cols[c], ztrdup(""));
                }
            }
            rows++;
        }
    } else {
        const j2_doc_t *src_doc = &j2_active;
        if (raw) {
            if (!j2_parse_doc(&work, raw, raw_len)) {
                setsparam("PSH_JSON_ERROR", ztrdup(work.err[0] ? work.err : "parse error"));
                j2_doc_free(&work);
                if (free_raw) free(raw);
                if (unmeta_inline) zsfree(unmeta_inline);
                for (int i = 0; i < ncols; i++) {
                    zfree(cols[i].items, (cols[i].cap + 1u) * sizeof(char *));
                    zsfree(cols[i].var_name);
                    zsfree(cols[i].ptr);
                }
                if (err_var) zfree(err_col.items, (err_col.cap + 1u) * sizeof(char *));
                return 1;
            }
            src_doc = &work;
        }
        const j2_node_t *root = &src_doc->nodes[0];
        if (root->type == J2_ARRAY) {
            for (uint32_t el = root->first_child; el != UINT32_MAX; el = src_doc->nodes[el].next_sibling) {
                for (int c = 0; c < ncols; c++) {
                    uint32_t target = 0;
                    if (j2_resolve_pointer(src_doc, el, cols[c].ptr, cols[c].ptr_len, &target)) {
                        const j2_node_t *n = &src_doc->nodes[target];
                        if (cols[c].mode == 2) {
                            j2_proj_push(&cols[c], ztrdup(j2_type_name(n->type)));
                        } else {
                            const uint8_t *vp = NULL;
                            size_t vl = 0;
                            j2_node_value(src_doc, n, cols[c].mode == 1, &vp, &vl);
                            j2_proj_push(&cols[c], metafy((char *)vp, (int)vl, META_DUP));
                        }
                    } else {
                        j2_proj_push(&cols[c], ztrdup(""));
                    }
                }
                rows++;
            }
        } else {
            /* Single JSON document: project once into 1-element arrays */
            for (int c = 0; c < ncols; c++) {
                uint32_t target = 0;
                if (j2_resolve_pointer(src_doc, 0, cols[c].ptr, cols[c].ptr_len, &target)) {
                    const j2_node_t *n = &src_doc->nodes[target];
                    if (cols[c].mode == 2) {
                        j2_proj_push(&cols[c], ztrdup(j2_type_name(n->type)));
                    } else {
                        const uint8_t *vp = NULL;
                        size_t vl = 0;
                        j2_node_value(src_doc, n, cols[c].mode == 1, &vp, &vl);
                        j2_proj_push(&cols[c], metafy((char *)vp, (int)vl, META_DUP));
                    }
                } else {
                    j2_proj_push(&cols[c], ztrdup(""));
                }
            }
            rows = 1;
        }
    }

    queue_signals();
    for (int i = 0; i < ncols; i++) {
        cols[i].items[cols[i].len] = NULL;
        setaparam(cols[i].var_name, cols[i].items);
    }
    if (err_var) {
        err_col.items[err_col.len] = NULL;
        setaparam((char *)err_var, err_col.items);
    }
    setiparam("PSH_JSON_ROWS", rows);
    setiparam("PSH_JSON_ERRORS", errors);
    setsparam("PSH_JSON_ERROR", ztrdup(""));
    unqueue_signals();

    j2_doc_free(&work);
    if (free_raw) free(raw);
    if (unmeta_inline) zsfree(unmeta_inline);
    for (int i = 0; i < ncols; i++) {
        zsfree(cols[i].var_name);
        zsfree(cols[i].ptr);
    }
    return 0;
}

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} j2_sbuf_t;

static void
j2_sb_reserve(j2_sbuf_t *sb, size_t add)
{
    if (sb->len + add + 1u <= sb->cap)
        return;
    size_t nc = sb->cap ? sb->cap * 2u : 256u;
    while (nc < sb->len + add + 1u)
        nc *= 2u;
    sb->buf = (char *)realloc(sb->buf, nc);
    sb->cap = nc;
}

static inline void
j2_sb_putc(j2_sbuf_t *sb, char c)
{
    j2_sb_reserve(sb, 1u);
    sb->buf[sb->len++] = c;
}

static inline void
j2_sb_puts(j2_sbuf_t *sb, const char *s, size_t n)
{
    if (n == 0) return;
    j2_sb_reserve(sb, n);
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
}

static void
j2_sb_quote(j2_sbuf_t *sb, const uint8_t *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    j2_sb_reserve(sb, n + 2u);
    sb->buf[sb->len++] = '"';
    for (size_t i = 0; i < n; i++) {
        uint8_t c = s[i];
        if (c == '"' || c == '\\') {
            j2_sb_reserve(sb, 2u);
            sb->buf[sb->len++] = '\\';
            sb->buf[sb->len++] = (char)c;
        } else if (c < 0x20u) {
            j2_sb_reserve(sb, 6u);
            switch (c) {
            case '\b': sb->buf[sb->len++] = '\\'; sb->buf[sb->len++] = 'b'; break;
            case '\f': sb->buf[sb->len++] = '\\'; sb->buf[sb->len++] = 'f'; break;
            case '\n': sb->buf[sb->len++] = '\\'; sb->buf[sb->len++] = 'n'; break;
            case '\r': sb->buf[sb->len++] = '\\'; sb->buf[sb->len++] = 'r'; break;
            case '\t': sb->buf[sb->len++] = '\\'; sb->buf[sb->len++] = 't'; break;
            default:
                sb->buf[sb->len++] = '\\';
                sb->buf[sb->len++] = 'u';
                sb->buf[sb->len++] = '0';
                sb->buf[sb->len++] = '0';
                sb->buf[sb->len++] = hex[(c >> 4) & 0xFu];
                sb->buf[sb->len++] = hex[c & 0xFu];
                break;
            }
        } else {
            j2_sb_reserve(sb, 1u);
            sb->buf[sb->len++] = (char)c;
        }
    }
    j2_sb_putc(sb, '"');
}

/* psh_json_quote [-v <var>] <str> */
static int
bin_psh_json_quote(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *out_var = "REPLY";
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-v") && args[1]) { out_var = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!args[0]) {
        zwarnnam(nam, "usage: psh_json_quote [-v var] string");
        return 1;
    }
    int ulen = 0;
    char *u = ztrdup(args[0]);
    unmetafy(u, &ulen);
    j2_sbuf_t sb = { NULL, 0, 0 };
    j2_sb_quote(&sb, (const uint8_t *)u, (size_t)ulen);
    zsfree(u);
    setsparam((char *)out_var, metafy(sb.buf, (int)sb.len, META_DUP));
    free(sb.buf);
    return 0;
}

/* psh_json_encode [-v var] [-R] (-a arr_name | -A [elems...] | -O assoc_name | -o [k v...] | -r [k type val...]) */
static int
bin_psh_json_encode(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *out_var = "REPLY";
    int mode = 0; /* 'a', 'A', 'O', 'o', 'r' */
    int raw_elems = 0;
    const char *param_name = NULL;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-v") && args[1]) { out_var = args[1]; args += 2; }
        else if (!strcmp(*args, "-R")) { raw_elems = 1; args++; }
        else if (!strcmp(*args, "-a") && args[1]) { mode = 'a'; param_name = args[1]; args += 2; }
        else if (!strcmp(*args, "-O") && args[1]) { mode = 'O'; param_name = args[1]; args += 2; }
        else if (!strcmp(*args, "-A")) { mode = 'A'; args++; break; }
        else if (!strcmp(*args, "-o")) { mode = 'o'; args++; break; }
        else if (!strcmp(*args, "-r")) { mode = 'r'; args++; break; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!mode) {
        zwarnnam(nam, "usage: psh_json_encode [-v var] [-R] (-a arr | -A elems... | -O assoc | -o k v... | -r k type val...)");
        return 1;
    }

    j2_sbuf_t sb = { NULL, 0, 0 };
    if (mode == 'a' || mode == 'A') {
        j2_sb_putc(&sb, '[');
        char **vals = NULL;
        if (mode == 'a') {
            vals = getaparam((char *)param_name);
        } else {
            vals = args;
        }
        int first = 1;
        if (vals) {
            for (char **p = vals; *p; p++) {
                if (!first) j2_sb_putc(&sb, ',');
                first = 0;
                int ulen = 0;
                char *u = ztrdup(*p);
                unmetafy(u, &ulen);
                if (raw_elems) j2_sb_puts(&sb, u, (size_t)ulen);
                else j2_sb_quote(&sb, (const uint8_t *)u, (size_t)ulen);
                zsfree(u);
            }
        }
        j2_sb_putc(&sb, ']');
    } else if (mode == 'O') {
        j2_sb_putc(&sb, '{');
        Param pm = (Param)gethashnode2(paramtab, (char *)param_name);
        if (pm && PM_TYPE(pm->node.flags) == PM_HASHED && !(pm->node.flags & PM_UNSET)) {
            HashTable ht = pm->gsu.h->getfn(pm);
            if (ht) {
                int first = 1;
                for (int i = 0; i < ht->hsize; i++) {
                    for (HashNode hn = ht->nodes[i]; hn; hn = hn->next) {
                        Param vp = (Param)hn;
                        if (vp->node.flags & PM_UNSET) continue;
                        if (!first) j2_sb_putc(&sb, ',');
                        first = 0;
                        int klen = 0, vlen = 0;
                        char *ku = ztrdup(hn->nam);
                        unmetafy(ku, &klen);
                        j2_sb_quote(&sb, (const uint8_t *)ku, (size_t)klen);
                        zsfree(ku);
                        j2_sb_putc(&sb, ':');
                        char *vs = getstrvalue(&(struct value){ .pm = vp, .end = -1 });
                        char *vu = ztrdup(vs ? vs : "");
                        unmetafy(vu, &vlen);
                        if (raw_elems) j2_sb_puts(&sb, vu, (size_t)vlen);
                        else j2_sb_quote(&sb, (const uint8_t *)vu, (size_t)vlen);
                        zsfree(vu);
                    }
                }
            }
        }
        j2_sb_putc(&sb, '}');
    } else if (mode == 'o') {
        j2_sb_putc(&sb, '{');
        int first = 1;
        while (args[0] && args[1]) {
            if (!first) j2_sb_putc(&sb, ',');
            first = 0;
            int klen = 0, vlen = 0;
            char *ku = ztrdup(args[0]); unmetafy(ku, &klen);
            char *vu = ztrdup(args[1]); unmetafy(vu, &vlen);
            j2_sb_quote(&sb, (const uint8_t *)ku, (size_t)klen);
            j2_sb_putc(&sb, ':');
            if (raw_elems) j2_sb_puts(&sb, vu, (size_t)vlen);
            else j2_sb_quote(&sb, (const uint8_t *)vu, (size_t)vlen);
            zsfree(ku);
            zsfree(vu);
            args += 2;
        }
        j2_sb_putc(&sb, '}');
    } else if (mode == 'r') {
        j2_sb_putc(&sb, '{');
        int first = 1;
        while (args[0] && args[1]) {
            const char *ty = args[1];
            int is_null = (!strcmp(ty, "null"));
            if (!is_null && !args[2])
                break;
            if (!first) j2_sb_putc(&sb, ',');
            first = 0;
            int klen = 0, vlen = 0;
            char *ku = ztrdup(args[0]); unmetafy(ku, &klen);
            j2_sb_quote(&sb, (const uint8_t *)ku, (size_t)klen);
            j2_sb_putc(&sb, ':');
            zsfree(ku);
            if (is_null) {
                j2_sb_puts(&sb, "null", 4u);
                args += 2;
                continue;
            }
            char *vu = ztrdup(args[2]); unmetafy(vu, &vlen);
            if (!strcmp(ty, "s") || !strcmp(ty, "str") || !strcmp(ty, "string")) {
                j2_sb_quote(&sb, (const uint8_t *)vu, (size_t)vlen);
            } else if (!strcmp(ty, "b") || !strcmp(ty, "bool")) {
                if (!strcmp(vu, "1") || !strcmp(vu, "true")) j2_sb_puts(&sb, "true", 4u);
                else j2_sb_puts(&sb, "false", 5u);
            } else {
                /* "n"/"num"/"number" or "raw" */
                j2_sb_puts(&sb, vu, (size_t)vlen);
            }
            zsfree(vu);
            args += 3;
        }
        j2_sb_putc(&sb, '}');
    }

    setsparam((char *)out_var, metafy(sb.buf, (int)sb.len, META_DUP));
    free(sb.buf);
    return 0;
}

static struct builtin bintab[] = {
    BUILTIN("_psh_zjson_index", 0,                 bin_psh_json_index,   1,  1, 0, NULL, NULL),
    BUILTIN("psh_json_parse",   BINF_HANDLES_OPTS, bin_psh_json_parse,   1, -1, 0, NULL, NULL),
    BUILTIN("psh_json_get",     BINF_HANDLES_OPTS, bin_psh_json_get,     0, -1, 0, NULL, NULL),
    BUILTIN("psh_json_keys",    BINF_HANDLES_OPTS, bin_psh_json_keys,    0, -1, 0, NULL, NULL),
    BUILTIN("psh_json_project", BINF_HANDLES_OPTS, bin_psh_json_project, 1, -1, 0, NULL, NULL),
    BUILTIN("psh_json_quote",   BINF_HANDLES_OPTS, bin_psh_json_quote,   1, -1, 0, NULL, NULL),
    BUILTIN("psh_json_encode",  BINF_HANDLES_OPTS, bin_psh_json_encode,  1, -1, 0, NULL, NULL),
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
    j2_doc_free(&j2_active);
    return setfeatureenables(m, &module_features, NULL);
}

/**/
int
finish_(UNUSED(Module m))
{
    return 0;
}
