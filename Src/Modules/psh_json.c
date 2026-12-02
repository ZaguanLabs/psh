/* SPDX-License-Identifier: Apache-2.0 */

#include "psh_json.mdh"
#include "psh_json.pro"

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

static struct builtin bintab[] = {
    BUILTIN("_psh_zjson_index", 0, bin_psh_json_index, 1, 1, 0, NULL, NULL),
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
    return setfeatureenables(m, &module_features, NULL);
}

/**/
int
finish_(UNUSED(Module m))
{
    return 0;
}
