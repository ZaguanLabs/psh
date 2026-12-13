/* SPDX-License-Identifier: Apache-2.0 */
/*
 * psh/util — Opt-in native utility builtins for psh (zero core footprint
 * unless explicitly loaded via `zmodload psh/util`).
 *
 * Builtins:
 *   psh_b64enc    [-u] [-n] [-v var] [--] <string>
 *   psh_b64dec    [-v var] [--] <string>
 *   psh_urlencode [-v var] [--] <string>
 *   psh_urldecode [-p] [-v var] [--] <string>
 *   psh_sha256    [-f] [-v var] [--] <string-or-file>
 *   psh_monons    [-v var]
 *   psh_strwidth  [-a] [-v var] [--] <string>
 */

#include "psh_util.mdh"
#include "psh_util.pro"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

static int
psh_util_valid_var(const char *nam, const char *var)
{
    if (!var || !isident((char *)var)) {
        zwarnnam(nam, "invalid variable name: %s", var ? var : "");
        return 0;
    }
    return 1;
}

/* Store an integer result without converting an unset/scalar default REPLY
 * into PM_INTEGER (which would coerce subsequent string writes into arithmetic).
 * Preserves PM_INTEGER when an explicit -v target is already declared integer. */
static void
psh_util_set_int(const char *varname, zlong val, int explicit_var)
{
    if (explicit_var) {
        Param pm = (Param)paramtab->getnode(paramtab, varname);
        if (pm && !(pm->node.flags & PM_UNSET) &&
            PM_TYPE(pm->node.flags) == PM_INTEGER) {
            setiparam((char *)varname, val);
            return;
        }
    }
    {
        char buf[32];
        snprintf(buf, sizeof(buf), "%lld", (long long)val);
        setsparam((char *)varname, ztrdup(buf));
    }
}

/* --- Base64 --- */

static const char b64_std[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char b64_url[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static int
bin_psh_b64enc(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    int urlsafe = 0, nopad = 0;
    const char *varname = "REPLY";
    const char *alpha;
    char *raw, *out;
    int rawlen = 0;
    size_t len, olen, i, j;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-u")) { urlsafe = 1; args++; }
        else if (!strcmp(*args, "-n")) { nopad = 1; args++; }
        else if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args || args[1]) {
        zwarnnam(nam, "usage: psh_b64enc [-u] [-n] [-v var] [--] <string>");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;

    raw = ztrdup(*args);
    unmetafy(raw, &rawlen);
    len = (size_t)rawlen;
    if (len > (SIZE_MAX / 4u) * 3u - 4u) {
        zsfree(raw);
        zwarnnam(nam, "input too large");
        return 1;
    }
    olen = ((len + 2u) / 3u) * 4u;
    out = (char *)zalloc(olen + 1u);
    alpha = urlsafe ? b64_url : b64_std;

    for (i = 0, j = 0; i + 3u <= len; i += 3u) {
        uint32_t v = ((uint32_t)(unsigned char)raw[i] << 16) |
                     ((uint32_t)(unsigned char)raw[i + 1] << 8) |
                     ((uint32_t)(unsigned char)raw[i + 2]);
        out[j++] = alpha[(v >> 18) & 63u];
        out[j++] = alpha[(v >> 12) & 63u];
        out[j++] = alpha[(v >> 6) & 63u];
        out[j++] = alpha[v & 63u];
    }
    if (i < len) {
        uint32_t v = (uint32_t)(unsigned char)raw[i] << 16;
        if (i + 1u < len)
            v |= (uint32_t)(unsigned char)raw[i + 1] << 8;
        out[j++] = alpha[(v >> 18) & 63u];
        out[j++] = alpha[(v >> 12) & 63u];
        if (i + 1u < len) {
            out[j++] = alpha[(v >> 6) & 63u];
            if (!nopad) out[j++] = '=';
        } else if (!nopad) {
            out[j++] = '=';
            out[j++] = '=';
        }
    }
    out[j] = '\0';
    zsfree(raw);
    setsparam((char *)varname, out);
    return 0;
}

static int
b64_val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 26);
    if (c >= '0' && c <= '9') return (int)(c - '0' + 52);
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static int
bin_psh_b64dec(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    char *raw;
    unsigned char *out;
    int rawlen = 0;
    size_t i, j = 0, cap, data_count = 0, pad_count = 0;
    uint32_t acc = 0;
    int bits = 0;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args || args[1]) {
        zwarnnam(nam, "usage: psh_b64dec [-v var] [--] <string>");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;

    raw = ztrdup(*args);
    unmetafy(raw, &rawlen);
    cap = ((size_t)rawlen / 4u + 1u) * 3u + 1u;
    out = (unsigned char *)malloc(cap);
    if (!out) {
        zsfree(raw);
        return 1;
    }

    for (i = 0; i < (size_t)rawlen; i++) {
        unsigned char c = (unsigned char)raw[i];
        int v;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            continue;
        if (c == '=') {
            pad_count++;
            continue;
        }
        if (pad_count > 0) {
            free(out);
            zsfree(raw);
            zwarnnam(nam, "invalid base64 padding");
            return 1;
        }
        v = b64_val(c);
        if (v < 0) {
            free(out);
            zsfree(raw);
            zwarnnam(nam, "invalid base64 character");
            return 1;
        }
        data_count++;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[j++] = (unsigned char)((acc >> bits) & 0xffu);
        }
    }
    if ((data_count & 3u) == 1u) {
        free(out);
        zsfree(raw);
        zwarnnam(nam, "truncated base64 input");
        return 1;
    }
    if (pad_count > 0) {
        size_t rem = data_count & 3u;
        if (!((rem == 2u && pad_count == 2u) || (rem == 3u && pad_count == 1u))) {
            free(out);
            zsfree(raw);
            zwarnnam(nam, "invalid base64 padding");
            return 1;
        }
    }
    setsparam((char *)varname, metafy((char *)out, (int)j, META_DUP));
    free(out);
    zsfree(raw);
    return 0;
}

/* --- URL percent-encoding / decoding --- */

static int
hex_val(unsigned char c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    return -1;
}

static int
bin_psh_urlencode(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    static const char hex[17] = "0123456789ABCDEF";
    const char *varname = "REPLY";
    char *raw, *out;
    int rawlen = 0;
    size_t i, j = 0;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args || args[1]) {
        zwarnnam(nam, "usage: psh_urlencode [-v var] [--] <string>");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;

    raw = ztrdup(*args);
    unmetafy(raw, &rawlen);
    if ((size_t)rawlen > (SIZE_MAX - 1u) / 3u) {
        zsfree(raw);
        zwarnnam(nam, "input too large");
        return 1;
    }
    out = (char *)zalloc((size_t)rawlen * 3u + 1u);
    for (i = 0; i < (size_t)rawlen; i++) {
        unsigned char c = (unsigned char)raw[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out[j++] = (char)c;
        } else {
            out[j++] = '%';
            out[j++] = hex[c >> 4];
            out[j++] = hex[c & 0x0fu];
        }
    }
    out[j] = '\0';
    zsfree(raw);
    setsparam((char *)varname, out);
    return 0;
}

static int
bin_psh_urldecode(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    int plus_space = 0;
    char *raw;
    unsigned char *out;
    int rawlen = 0;
    size_t i, j = 0;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-p")) { plus_space = 1; args++; }
        else if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args || args[1]) {
        zwarnnam(nam, "usage: psh_urldecode [-p] [-v var] [--] <string>");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;

    raw = ztrdup(*args);
    unmetafy(raw, &rawlen);
    out = (unsigned char *)malloc((size_t)rawlen + 1u);
    if (!out) {
        zsfree(raw);
        return 1;
    }
    for (i = 0; i < (size_t)rawlen; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c == '%') {
            int hi, lo;
            if (i + 2u >= (size_t)rawlen ||
                (hi = hex_val((unsigned char)raw[i + 1])) < 0 ||
                (lo = hex_val((unsigned char)raw[i + 2])) < 0) {
                free(out);
                zsfree(raw);
                zwarnnam(nam, "invalid percent-encoding");
                return 1;
            }
            out[j++] = (unsigned char)((hi << 4) | lo);
            i += 2u;
        } else if (plus_space && c == '+') {
            out[j++] = ' ';
        } else {
            out[j++] = c;
        }
    }
    setsparam((char *)varname, metafy((char *)out, (int)j, META_DUP));
    free(out);
    zsfree(raw);
    return 0;
}

/* --- Compact FIPS 180-4 SHA-256 --- */

struct psh_sha256_ctx {
    uint32_t state[8];
    uint64_t total;
    unsigned char buf[64];
    size_t fill;
};

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffa,  0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t
rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static void
psh_sha256_init(struct psh_sha256_ctx *c)
{
    c->state[0] = 0x6a09e667u;
    c->state[1] = 0xbb67ae85u;
    c->state[2] = 0x3c6ef372u;
    c->state[3] = 0xa54ff53au;
    c->state[4] = 0x510e527fu;
    c->state[5] = 0x9b05688cu;
    c->state[6] = 0x1f83d9abu;
    c->state[7] = 0x5be0cd19u;
    c->total = 0;
    c->fill = 0;
}

static void
psh_sha256_block(struct psh_sha256_ctx *c, const unsigned char b[64])
{
    uint32_t w[64], a, b0, c0, d, e, f, g, h;
    int i;

    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)b[i * 4] << 24) |
               ((uint32_t)b[i * 4 + 1] << 16) |
               ((uint32_t)b[i * 4 + 2] << 8) |
               ((uint32_t)b[i * 4 + 3]);
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = c->state[0]; b0 = c->state[1]; c0 = c->state[2]; d = c->state[3];
    e = c->state[4]; f = c->state[5]; g = c->state[6]; h = c->state[7];
    for (i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + sha256_k[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b0) ^ (a & c0) ^ (b0 & c0);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c0; c0 = b0; b0 = a; a = t1 + t2;
    }
    c->state[0] += a; c->state[1] += b0; c->state[2] += c0; c->state[3] += d;
    c->state[4] += e; c->state[5] += f;  c->state[6] += g;  c->state[7] += h;
}

static void
psh_sha256_update(struct psh_sha256_ctx *c, const unsigned char *data, size_t len)
{
    c->total += (uint64_t)len;
    if (c->fill > 0) {
        size_t take = 64u - c->fill;
        if (take > len) take = len;
        memcpy(c->buf + c->fill, data, take);
        c->fill += take;
        data += take;
        len -= take;
        if (c->fill == 64u) {
            psh_sha256_block(c, c->buf);
            c->fill = 0;
        }
    }
    while (len >= 64u) {
        psh_sha256_block(c, data);
        data += 64u;
        len -= 64u;
    }
    if (len > 0) {
        memcpy(c->buf, data, len);
        c->fill = len;
    }
}

static void
psh_sha256_final_hex(struct psh_sha256_ctx *c, char out[65])
{
    static const char hex[17] = "0123456789abcdef";
    uint64_t bits = c->total * 8u;
    int i;

    c->buf[c->fill++] = 0x80u;
    if (c->fill > 56u) {
        memset(c->buf + c->fill, 0, 64u - c->fill);
        psh_sha256_block(c, c->buf);
        c->fill = 0;
    }
    memset(c->buf + c->fill, 0, 56u - c->fill);
    for (i = 0; i < 8; i++)
        c->buf[56 + i] = (unsigned char)(bits >> (56 - i * 8));
    psh_sha256_block(c, c->buf);

    for (i = 0; i < 8; i++) {
        uint32_t v = c->state[i];
        out[i * 8 + 0] = hex[(v >> 28) & 0xfu];
        out[i * 8 + 1] = hex[(v >> 24) & 0xfu];
        out[i * 8 + 2] = hex[(v >> 20) & 0xfu];
        out[i * 8 + 3] = hex[(v >> 16) & 0xfu];
        out[i * 8 + 4] = hex[(v >> 12) & 0xfu];
        out[i * 8 + 5] = hex[(v >> 8) & 0xfu];
        out[i * 8 + 6] = hex[(v >> 4) & 0xfu];
        out[i * 8 + 7] = hex[v & 0xfu];
    }
    out[64] = '\0';
}

static int
bin_psh_sha256(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    int is_file = 0;
    struct psh_sha256_ctx ctx;
    char hexout[65];

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-f")) { is_file = 1; args++; }
        else if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args || args[1]) {
        zwarnnam(nam, "usage: psh_sha256 [-f] [-v var] [--] <string-or-file>");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;

    psh_sha256_init(&ctx);
    if (is_file) {
        char *path = ztrdup(*args);
        int plen = 0, fd;
        unsigned char io[16384];
        ssize_t n;
        unmetafy(path, &plen);
        fd = open(path, O_RDONLY);
        zsfree(path);
        if (fd < 0) {
            zwarnnam(nam, "cannot open %s: %e", *args, errno);
            return 1;
        }
        for (;;) {
            n = read(fd, io, sizeof(io));
            if (n > 0) {
                psh_sha256_update(&ctx, io, (size_t)n);
            } else if (n == 0) {
                break;
            } else if (errno != EINTR) {
                int saved = errno;
                close(fd);
                zwarnnam(nam, "read error on %s: %e", *args, saved);
                return 1;
            }
        }
        close(fd);
    } else {
        int rawlen = 0;
        char *raw = ztrdup(*args);
        unmetafy(raw, &rawlen);
        psh_sha256_update(&ctx, (const unsigned char *)raw, (size_t)rawlen);
        zsfree(raw);
    }
    psh_sha256_final_hex(&ctx, hexout);
    setsparam((char *)varname, ztrdup(hexout));
    return 0;
}

/* --- Monotonic clock nanoseconds --- */

static int
bin_psh_monons(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    int explicit_var = 0;
    struct timespec ts;
    zlong ns;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; explicit_var = 1; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (*args) {
        zwarnnam(nam, "usage: psh_monons [-v var]");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        zwarnnam(nam, "clock_gettime failed: %e", errno);
        return 1;
    }
    ns = (zlong)ts.tv_sec * (zlong)1000000000LL + (zlong)ts.tv_nsec;
    psh_util_set_int(varname, ns, explicit_var);
    return 0;
}

/* --- Fast UTF-8 / ANSI-aware display width --- */

static int
bin_psh_strwidth(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    int explicit_var = 0;
    int strip_ansi = 0;
    char *raw;
    int rawlen = 0;
    const unsigned char *p, *end;
    zlong width = 0;
    mbstate_t mbs;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-a")) { strip_ansi = 1; args++; }
        else if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; explicit_var = 1; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args || args[1]) {
        zwarnnam(nam, "usage: psh_strwidth [-a] [-v var] [--] <string>");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;

    raw = ztrdup(*args);
    unmetafy(raw, &rawlen);
    p = (const unsigned char *)raw;
    end = p + (size_t)rawlen;
    memset(&mbs, 0, sizeof(mbs));

    while (p < end) {
        unsigned char c = *p;
        if (c >= 0x20u && c < 0x7fu) {
            /* Fast path for printable ASCII runs */
            do {
                width++;
                p++;
            } while (p < end && *p >= 0x20u && *p < 0x7fu);
            continue;
        }
        if (strip_ansi && c == 0x1bu && p + 1 < end) {
            unsigned char n = p[1];
            if (n == '[') {
                /* CSI sequence: ESC [ parameters final(0x40..0x7E) */
                p += 2;
                while (p < end && (*p < 0x40u || *p > 0x7eu))
                    p++;
                if (p < end) p++;
                continue;
            } else if (n == ']') {
                /* OSC sequence: ESC ] ... (BEL | ESC \) */
                p += 2;
                while (p < end) {
                    if (*p == 0x07u) { p++; break; }
                    if (*p == 0x1bu && p + 1 < end && p[1] == '\\') { p += 2; break; }
                    p++;
                }
                continue;
            } else if (n >= 0x40u && n <= 0x5fu) {
                p += 2;
                continue;
            }
        }
        if (c < 0x80u) {
            /* Control char (0x00..0x1f, 0x7f): zero display width */
            p++;
            continue;
        }
        {
            wchar_t wc = 0;
            size_t r = mbrtowc(&wc, (const char *)p, (size_t)(end - p), &mbs);
            if (r == (size_t)-1 || r == (size_t)-2 || r == 0) {
                memset(&mbs, 0, sizeof(mbs));
                width++;
                p++;
            } else {
                int w = wcwidth(wc);
                if (w > 0)
                    width += (zlong)w;
                p += r;
            }
        }
    }

    zsfree(raw);
    psh_util_set_int(varname, width, explicit_var);
    return 0;
}

static struct builtin bintab[] = {
    BUILTIN("psh_b64enc",    BINF_HANDLES_OPTS, bin_psh_b64enc,    1, -1, 0, NULL, NULL),
    BUILTIN("psh_b64dec",    BINF_HANDLES_OPTS, bin_psh_b64dec,    1, -1, 0, NULL, NULL),
    BUILTIN("psh_urlencode", BINF_HANDLES_OPTS, bin_psh_urlencode, 1, -1, 0, NULL, NULL),
    BUILTIN("psh_urldecode", BINF_HANDLES_OPTS, bin_psh_urldecode, 1, -1, 0, NULL, NULL),
    BUILTIN("psh_sha256",    BINF_HANDLES_OPTS, bin_psh_sha256,    1, -1, 0, NULL, NULL),
    BUILTIN("psh_monons",    BINF_HANDLES_OPTS, bin_psh_monons,    0, -1, 0, NULL, NULL),
    BUILTIN("psh_strwidth",  BINF_HANDLES_OPTS, bin_psh_strwidth,  1, -1, 0, NULL, NULL),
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
