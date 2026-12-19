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
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#if defined(__linux__)
#include <sys/random.h>
#endif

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
psh_sha256_final_raw(struct psh_sha256_ctx *c, unsigned char out[32])
{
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
        out[i * 4 + 0] = (unsigned char)((v >> 24) & 0xffu);
        out[i * 4 + 1] = (unsigned char)((v >> 16) & 0xffu);
        out[i * 4 + 2] = (unsigned char)((v >> 8) & 0xffu);
        out[i * 4 + 3] = (unsigned char)(v & 0xffu);
    }
}

static void
psh_sha256_final_hex(struct psh_sha256_ctx *c, char out[65])
{
    static const char hex[17] = "0123456789abcdef";
    unsigned char raw[32];
    int i;

    psh_sha256_final_raw(c, raw);
    for (i = 0; i < 32; i++) {
        out[i * 2 + 0] = hex[(raw[i] >> 4) & 0xfu];
        out[i * 2 + 1] = hex[raw[i] & 0xfu];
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

/* --- HMAC-SHA256 (RFC 2104) --- */

static void
psh_util_wipe(void *p, size_t n)
{
    volatile unsigned char *vp = (volatile unsigned char *)p;
    while (n--) *vp++ = 0;
}

static int
bin_psh_hmac_sha256(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!args[0] || !args[1] || args[2]) {
        zwarnnam(nam, "usage: psh_hmac_sha256 [-v var] [--] <key> <message>");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;

    int klen = 0, mlen = 0;
    char *kraw = ztrdup(args[0]); unmetafy(kraw, &klen);
    char *mraw = ztrdup(args[1]); unmetafy(mraw, &mlen);

    unsigned char key_blk[64], ipad[64], opad[64], inner_digest[32];
    memset(key_blk, 0, sizeof(key_blk));
    if ((size_t)klen > 64u) {
        struct psh_sha256_ctx kc;
        psh_sha256_init(&kc);
        psh_sha256_update(&kc, (const unsigned char *)kraw, (size_t)klen);
        psh_sha256_final_raw(&kc, key_blk);
    } else if (klen > 0) {
        memcpy(key_blk, kraw, (size_t)klen);
    }
    for (int i = 0; i < 64; i++) {
        ipad[i] = key_blk[i] ^ 0x36u;
        opad[i] = key_blk[i] ^ 0x5cu;
    }

    struct psh_sha256_ctx ic, oc;
    psh_sha256_init(&ic);
    psh_sha256_update(&ic, ipad, 64u);
    psh_sha256_update(&ic, (const unsigned char *)mraw, (size_t)mlen);
    psh_sha256_final_raw(&ic, inner_digest);

    char hexout[65];
    psh_sha256_init(&oc);
    psh_sha256_update(&oc, opad, 64u);
    psh_sha256_update(&oc, inner_digest, 32u);
    psh_sha256_final_hex(&oc, hexout);

    psh_util_wipe(key_blk, sizeof(key_blk));
    psh_util_wipe(ipad, sizeof(ipad));
    psh_util_wipe(opad, sizeof(opad));
    psh_util_wipe(inner_digest, sizeof(inner_digest));
    psh_util_wipe(kraw, (size_t)klen);
    zsfree(kraw);
    zsfree(mraw);

    setsparam((char *)varname, ztrdup(hexout));
    return 0;
}

/* --- Hex encode / decode --- */

static int
bin_psh_hexenc(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    int upper = 0;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-U")) { upper = 1; args++; }
        else if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args || args[1]) {
        zwarnnam(nam, "usage: psh_hexenc [-U] [-v var] [--] <string>");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;
    const char *hex = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int rawlen = 0;
    char *raw = ztrdup(*args);
    unmetafy(raw, &rawlen);
    size_t n = (size_t)rawlen;
    char *out = (char *)zalloc(n * 2u + 1u);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)raw[i];
        out[i * 2u + 0u] = hex[c >> 4];
        out[i * 2u + 1u] = hex[c & 0x0fu];
    }
    out[n * 2u] = '\0';
    zsfree(raw);
    setsparam((char *)varname, out);
    return 0;
}

static int
bin_psh_hexdec(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args || args[1]) {
        zwarnnam(nam, "usage: psh_hexdec [-v var] [--] <hex>");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;
    int rawlen = 0;
    char *raw = ztrdup(*args);
    unmetafy(raw, &rawlen);
    unsigned char *out = (unsigned char *)malloc(((size_t)rawlen / 2u) + 1u);
    if (!out) { zsfree(raw); return 1; }
    size_t j = 0;
    int hi = -1;
    for (size_t i = 0; i < (size_t)rawlen; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            continue;
        int v = hex_val(c);
        if (v < 0) {
            free(out); zsfree(raw);
            zwarnnam(nam, "invalid hex character");
            return 1;
        }
        if (hi < 0) {
            hi = v;
        } else {
            out[j++] = (unsigned char)((hi << 4) | v);
            hi = -1;
        }
    }
    if (hi >= 0) {
        free(out); zsfree(raw);
        zwarnnam(nam, "odd number of hex digits");
        return 1;
    }
    setsparam((char *)varname, metafy((char *)out, (int)j, META_DUP));
    free(out);
    zsfree(raw);
    return 0;
}

/* --- Cryptographic UUID v4 / v7 (RFC 9562) --- */

static int
psh_fill_random(unsigned char *buf, size_t n)
{
    size_t off = 0;
#if defined(__linux__)
    while (off < n) {
        ssize_t r = getrandom(buf + off, n - off, 0);
        if (r > 0) { off += (size_t)r; continue; }
        if (r < 0 && errno == EINTR) continue;
        break;
    }
    if (off == n) return 1;
#endif
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    while (off < n) {
        ssize_t r = read(fd, buf + off, n - off);
        if (r > 0) { off += (size_t)r; continue; }
        if (r < 0 && errno == EINTR) continue;
        close(fd);
        return 0;
    }
    close(fd);
    return 1;
}

static int
bin_psh_uuid(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    int v7 = 0;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-7")) { v7 = 1; args++; }
        else if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (*args) {
        zwarnnam(nam, "usage: psh_uuid [-7] [-v var]");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;

    unsigned char b[16];
    if (!psh_fill_random(b, sizeof(b))) {
        zwarnnam(nam, "failed to obtain random bytes");
        return 1;
    }
    if (v7) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
        b[0] = (unsigned char)((ms >> 40) & 0xffu);
        b[1] = (unsigned char)((ms >> 32) & 0xffu);
        b[2] = (unsigned char)((ms >> 24) & 0xffu);
        b[3] = (unsigned char)((ms >> 16) & 0xffu);
        b[4] = (unsigned char)((ms >> 8)  & 0xffu);
        b[5] = (unsigned char)(ms & 0xffu);
        b[6] = (unsigned char)((b[6] & 0x0fu) | 0x70u); /* version 7 */
    } else {
        b[6] = (unsigned char)((b[6] & 0x0fu) | 0x40u); /* version 4 */
    }
    b[8] = (unsigned char)((b[8] & 0x3fu) | 0x80u); /* RFC 4122 / 9562 variant */

    char out[37];
    snprintf(out, sizeof(out),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    setsparam((char *)varname, ztrdup(out));
    return 0;
}

/* --- Atomic mktemp (mkstemp / mkdtemp, zero fork) --- */

static int
bin_psh_mktemp(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    const char *fdvar = NULL;
    const char *dir = NULL;
    int make_dir = 0;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-d")) { make_dir = 1; args++; }
        else if (!strcmp(*args, "-p") && args[1]) { dir = args[1]; args += 2; }
        else if (!strcmp(*args, "-u") && args[1]) { fdvar = args[1]; args += 2; }
        else if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (args[0] && args[1]) {
        zwarnnam(nam, "usage: psh_mktemp [-d] [-p dir] [-u fdvar] [-v var] [template]");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;
    if (fdvar && (make_dir || !psh_util_valid_var(nam, fdvar))) {
        zwarnnam(nam, "invalid -u fd variable");
        return 1;
    }

    const char *tmpl = args[0] ? args[0] : "tmp.XXXXXX";
    int tlen = 0, dlen = 0;
    char *tu = ztrdup(tmpl); unmetafy(tu, &tlen);
    char *du = NULL;
    if (dir) {
        du = ztrdup(dir); unmetafy(du, &dlen);
    } else if (!memchr(tu, '/', (size_t)tlen)) {
        const char *td = getsparam("TMPDIR");
        if (!td || !*td) td = "/tmp";
        du = ztrdup(td); unmetafy(du, &dlen);
    }

    /* Ensure template ends with at least 6 X's for mkstemp/mkdtemp */
    int trailing_x = 0;
    for (int i = tlen - 1; i >= 0 && tu[i] == 'X'; i--) trailing_x++;
    if (trailing_x < 6) {
        zsfree(tu);
        if (du) zsfree(du);
        zwarnnam(nam, "template must end with at least 6 X characters");
        return 1;
    }

    size_t plen = (du ? (size_t)dlen + 1u : 0u) + (size_t)tlen;
    char *path = (char *)malloc(plen + 1u);
    if (!path) { zsfree(tu); if (du) zsfree(du); return 1; }
    size_t pos = 0;
    if (du) {
        memcpy(path, du, (size_t)dlen);
        pos = (size_t)dlen;
        if (pos > 0 && path[pos - 1u] != '/') path[pos++] = '/';
    }
    memcpy(path + pos, tu, (size_t)tlen);
    pos += (size_t)tlen;
    path[pos] = '\0';
    zsfree(tu);
    if (du) zsfree(du);

    mode_t old_um = umask(0077);
    if (make_dir) {
        char *res = mkdtemp(path);
        int err = errno;
        umask(old_um);
        if (!res) {
            free(path);
            zwarnnam(nam, "mkdtemp failed: %e", err);
            return 1;
        }
        setsparam((char *)varname, metafy(path, (int)pos, META_DUP));
        free(path);
        return 0;
    }
    int fd = mkstemp(path);
    int err = errno;
    umask(old_um);
    if (fd < 0) {
        free(path);
        zwarnnam(nam, "mkstemp failed: %e", err);
        return 1;
    }
    if (fdvar) {
        int mfd = movefd(fd);
        if (mfd < 0) {
            unlink(path);
            free(path);
            return 1;
        }
#ifdef FD_CLOEXEC
        fcntl(mfd, F_SETFD, FD_CLOEXEC);
#endif
        fdtable[mfd] = FDT_EXTERNAL;
        setiparam((char *)fdvar, (zlong)mfd);
        if (errflag)
            zclose(mfd);
    } else {
        close(fd);
    }
    setsparam((char *)varname, metafy(path, (int)pos, META_DUP));
    free(path);
    return 0;
}

/* --- Single-pass terminal control / C1 / bidi / zero-width sanitizer --- */

typedef struct {
    unsigned char *buf;
    size_t len;
    size_t cap;
} util_buf_t;

static void
ub_reserve(util_buf_t *b, size_t add)
{
    if (b->len + add <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2u : 256u;
    while (nc < b->len + add) nc *= 2u;
    b->buf = (unsigned char *)realloc(b->buf, nc);
    b->cap = nc;
}

static inline void
ub_put(util_buf_t *b, const void *src, size_t n)
{
    if (n == 0) return;
    ub_reserve(b, n);
    memcpy(b->buf + b->len, src, n);
    b->len += n;
}

static int
is_bidi_or_zw(uint32_t cp)
{
    if (cp == 0x061Cu || cp == 0xFEFFu) return 1;
    if (cp >= 0x200Bu && cp <= 0x200Fu) return 1; /* ZWSP, ZWNJ, ZWJ, LRM, RLM */
    if (cp >= 0x202Au && cp <= 0x202Eu) return 1; /* LRE, RLE, PDF, LRO, RLO */
    if (cp >= 0x2066u && cp <= 0x2069u) return 1; /* LRI, RLI, FSI, PDI */
    return 0;
}

static size_t
utf8_decode_one(const unsigned char *p, size_t rem, uint32_t *cp_out)
{
    unsigned char b0 = p[0];
    if (b0 < 0x80u) { *cp_out = b0; return 1u; }
    if ((b0 & 0xE0u) == 0xC0u && rem >= 2u && (p[1] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
        if (cp >= 0x80u) { *cp_out = cp; return 2u; }
    } else if ((b0 & 0xF0u) == 0xE0u && rem >= 3u &&
               (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
                      ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu);
        if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) { *cp_out = cp; return 3u; }
    } else if ((b0 & 0xF8u) == 0xF0u && rem >= 4u &&
               (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u && (p[3] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3Fu) << 12) |
                      ((uint32_t)(p[2] & 0x3Fu) << 6) | (uint32_t)(p[3] & 0x3Fu);
        if (cp >= 0x10000u && cp <= 0x10FFFFu) { *cp_out = cp; return 4u; }
    }
    *cp_out = 0xFFFDu;
    return 0u; /* invalid */
}

/* psh_sanitize [-b] [-n] [-v var] [--] <string> */
static int
bin_psh_sanitize(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    int strip_bidi = 0, escape_nl = 0;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-b")) { strip_bidi = 1; args++; }
        else if (!strcmp(*args, "-n")) { escape_nl = 1; args++; }
        else if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args || args[1]) {
        zwarnnam(nam, "usage: psh_sanitize [-b] [-n] [-v var] [--] <string>");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;

    int rawlen = 0;
    char *raw = ztrdup(*args);
    unmetafy(raw, &rawlen);
    const unsigned char *s = (const unsigned char *)raw;
    size_t n = (size_t)rawlen;

    /* Fast path: scan if entirely safe printable ASCII (+ \t, +\n if !escape_nl) */
    size_t fast_i = 0;
    while (fast_i < n) {
        unsigned char c = s[fast_i];
        if ((c >= 0x20u && c < 0x7fu) || c == '\t' || (!escape_nl && c == '\n'))
            fast_i++;
        else
            break;
    }
    if (fast_i == n) {
        setsparam((char *)varname, metafy(raw, rawlen, META_DUP));
        zsfree(raw);
        return 0;
    }

    util_buf_t out = { NULL, 0, 0 };
    ub_reserve(&out, n + 32u);
    if (fast_i > 0) ub_put(&out, s, fast_i);

    size_t i = fast_i;
    while (i < n) {
        unsigned char c = s[i];
        if ((c >= 0x20u && c < 0x7fu) || c == '\t' || (!escape_nl && c == '\n')) {
            size_t run = i;
            i++;
            while (i < n && ((s[i] >= 0x20u && s[i] < 0x7fu) || s[i] == '\t' || (!escape_nl && s[i] == '\n')))
                i++;
            ub_put(&out, s + run, i - run);
            continue;
        }
        if (c < 0x80u) {
            char esc[8];
            int el = snprintf(esc, sizeof(esc), "\\x%02x", (unsigned)c);
            ub_put(&out, esc, (size_t)el);
            i++;
            continue;
        }
        uint32_t cp = 0;
        size_t ulen = utf8_decode_one(s + i, n - i, &cp);
        if (ulen == 0) {
            char esc[8];
            int el = snprintf(esc, sizeof(esc), "\\x%02x", (unsigned)c);
            ub_put(&out, esc, (size_t)el);
            i++;
            continue;
        }
        if ((cp >= 0x80u && cp <= 0x9Fu) || (strip_bidi && is_bidi_or_zw(cp))) {
            char esc[12];
            int el = snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)cp);
            ub_put(&out, esc, (size_t)el);
        } else {
            ub_put(&out, s + i, ulen);
        }
        i += ulen;
    }

    setsparam((char *)varname, metafy((char *)out.buf, (int)out.len, META_DUP));
    free(out.buf);
    zsfree(raw);
    return 0;
}

/* --- Display-width ANSI + UTF-8 truncate / pad --- */

static size_t
measure_plain_width(const unsigned char *s, size_t n)
{
    size_t w = 0, i = 0;
    mbstate_t mbs;
    memset(&mbs, 0, sizeof(mbs));
    while (i < n) {
        unsigned char c = s[i];
        if (c >= 0x20u && c < 0x7fu) { w++; i++; continue; }
        if (c < 0x80u) { i++; continue; }
        wchar_t wc = 0;
        size_t r = mbrtowc(&wc, (const char *)(s + i), n - i, &mbs);
        if (r == (size_t)-1 || r == (size_t)-2 || r == 0) {
            memset(&mbs, 0, sizeof(mbs));
            w++; i++;
        } else {
            int cw = wcwidth(wc);
            if (cw > 0) w += (size_t)cw;
            i += r;
        }
    }
    return w;
}

/* psh_strtrunc [-a] [-e ellipsis] [-p] [-v var] <max_width> [--] <string> */
static int
bin_psh_strtrunc(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *varname = "REPLY";
    const char *ellipsis = "";
    int ansi_mode = 0, pad_mode = 0;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-a")) { ansi_mode = 1; args++; }
        else if (!strcmp(*args, "-p")) { pad_mode = 1; args++; }
        else if (!strcmp(*args, "-e") && args[1]) { ellipsis = args[1]; args += 2; }
        else if (!strcmp(*args, "-v") && args[1]) { varname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!args[0]) {
        zwarnnam(nam, "usage: psh_strtrunc [-a] [-e ellipsis] [-p] [-v var] <max_width> [--] <string>");
        return 1;
    }
    zlong maxw_z = mathevali(args[0]);
    if (errflag || maxw_z < 0) {
        if (!errflag) zwarnnam(nam, "invalid max_width: %s", args[0]);
        return 1;
    }
    args++;
    if (*args && !strcmp(*args, "--")) args++;
    if (!*args || args[1]) {
        zwarnnam(nam, "usage: psh_strtrunc [-a] [-e ellipsis] [-p] [-v var] <max_width> [--] <string>");
        return 1;
    }
    if (!psh_util_valid_var(nam, varname))
        return 1;

    size_t maxw = (size_t)maxw_z;
    int rawlen = 0, elllen = 0;
    char *raw = ztrdup(*args); unmetafy(raw, &rawlen);
    char *ell = ztrdup(ellipsis); unmetafy(ell, &elllen);
    size_t ell_w = elllen > 0 ? measure_plain_width((const unsigned char *)ell, (size_t)elllen) : 0u;

    const unsigned char *p = (const unsigned char *)raw;
    const unsigned char *end = p + (size_t)rawlen;
    util_buf_t out = { NULL, 0, 0 };
    ub_reserve(&out, (size_t)rawlen + (size_t)elllen + 16u);

    /* Track last output byte offset where width <= maxw - ell_w for clean ellipsis cut */
    size_t budget = (ell_w > 0 && ell_w <= maxw) ? (maxw - ell_w) : maxw;
    size_t cut_byte = 0, cut_width = 0;
    int have_cut_mark = 1;
    size_t cur_w = 0;
    int truncated = 0, saw_ansi = 0;
    mbstate_t mbs;
    memset(&mbs, 0, sizeof(mbs));

    while (p < end) {
        unsigned char c = *p;
        if (ansi_mode && c == 0x1bu && p + 1 < end) {
            const unsigned char *seq_start = p;
            unsigned char n = p[1];
            if (n == '[') {
                p += 2;
                while (p < end && (*p < 0x40u || *p > 0x7eu)) p++;
                if (p < end) p++;
            } else if (n == ']') {
                p += 2;
                while (p < end) {
                    if (*p == 0x07u) { p++; break; }
                    if (*p == 0x1bu && p + 1 < end && p[1] == '\\') { p += 2; break; }
                    p++;
                }
            } else if (n >= 0x40u && n <= 0x5fu) {
                p += 2;
            } else {
                p++;
            }
            saw_ansi = 1;
            ub_put(&out, seq_start, (size_t)(p - seq_start));
            if (cur_w <= budget) { cut_byte = out.len; cut_width = cur_w; }
            continue;
        }
        size_t clen = 1u;
        size_t cw = 0;
        if (c >= 0x20u && c < 0x7fu) {
            cw = 1u;
        } else if (c < 0x80u) {
            cw = 0u;
        } else {
            wchar_t wc = 0;
            size_t r = mbrtowc(&wc, (const char *)p, (size_t)(end - p), &mbs);
            if (r == (size_t)-1 || r == (size_t)-2 || r == 0) {
                memset(&mbs, 0, sizeof(mbs));
                clen = 1u;
                cw = 1u;
            } else {
                clen = r;
                int iw = wcwidth(wc);
                cw = iw > 0 ? (size_t)iw : 0u;
            }
        }
        if (cur_w + cw > maxw) {
            truncated = 1;
            break;
        }
        ub_put(&out, p, clen);
        cur_w += cw;
        p += clen;
        if (cur_w <= budget) {
            cut_byte = out.len;
            cut_width = cur_w;
            have_cut_mark = 1;
        }
    }

    if (truncated && elllen > 0 && ell_w <= maxw && have_cut_mark) {
        out.len = cut_byte;
        cur_w = cut_width;
        ub_put(&out, ell, (size_t)elllen);
        cur_w += ell_w;
    }
    if (truncated && ansi_mode && saw_ansi) {
        ub_put(&out, "\x1b[0m", 4u);
    }
    if (pad_mode && cur_w < maxw) {
        size_t pad = maxw - cur_w;
        ub_reserve(&out, pad);
        memset(out.buf + out.len, ' ', pad);
        out.len += pad;
        cur_w = maxw;
    }

    queue_signals();
    setsparam((char *)varname, metafy((char *)out.buf, (int)out.len, META_DUP));
    setiparam("PSH_STRTRUNC_WIDTH", (zlong)cur_w);
    setiparam("PSH_STRTRUNC_CUT", (zlong)truncated);
    unqueue_signals();

    free(out.buf);
    zsfree(raw);
    zsfree(ell);
    return 0;
}

/* --- Multi-tier native fuzzy path / command ranker --- */

typedef struct {
    const char *orig;
    int32_t     score;
    uint32_t    index;
} fuzzy_hit_t;

static inline unsigned char
ascii_lower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

static inline int
is_sep_char(unsigned char c)
{
    return c == '/' || c == '_' || c == '-' || c == '.' || c == ' ';
}

static int
fuzzy_score_one(const unsigned char *q, size_t qlen,
                const unsigned char *s, size_t slen,
                int case_sens, int32_t *score_out)
{
    if (qlen == 0) {
        *score_out = -(int32_t)slen;
        return 1;
    }
    if (qlen > slen)
        return 0;

    /* Find basename start (after last '/') */
    size_t base = 0;
    for (size_t i = slen; i > 0; i--) {
        if (s[i - 1u] == '/') { base = i; break; }
    }

    /* Fast greedy forward check + score, trying basename-first if it matches! */
    int best_matched = 0;
    int32_t best_score = INT32_MIN;

    for (int pass = (base > 0 ? 0 : 1); pass < 2; pass++) {
        size_t start = (pass == 0) ? base : 0u;
        if (slen - start < qlen)
            continue;
        size_t qi = 0;
        int32_t score = (pass == 0) ? 20 : 0; /* basename-only match bonus */
        size_t prev_pos = SIZE_MAX;
        int consecutive = 0;

        for (size_t si = start; si < slen && qi < qlen; si++) {
            unsigned char sc = case_sens ? s[si] : ascii_lower(s[si]);
            unsigned char qc = q[qi];
            if (sc == qc) {
                score += 10;
                if (prev_pos != SIZE_MAX && si == prev_pos + 1u) {
                    consecutive++;
                    score += 12 + (consecutive < 4 ? consecutive * 2 : 8);
                } else {
                    consecutive = 0;
                    if (prev_pos != SIZE_MAX) {
                        size_t gap = si - prev_pos - 1u;
                        score -= (int32_t)(gap > 16u ? 16u : gap);
                    }
                }
                if (si == 0 || si == base) {
                    score += 24;
                } else if (is_sep_char(s[si - 1u])) {
                    score += 16;
                } else if (s[si] >= 'A' && s[si] <= 'Z' && s[si - 1u] >= 'a' && s[si - 1u] <= 'z') {
                    score += 14; /* camelCase boundary */
                }
                if (s[si] == q[qi]) score += 1; /* exact case match tie-breaker */
                prev_pos = si;
                qi++;
            }
        }
        if (qi == qlen) {
            /* Exact basename or exact prefix bonus */
            if (pass == 0 && (slen - base) == qlen) score += 80;
            else if (pass == 1 && slen == qlen) score += 80;
            score -= (int32_t)(slen > 200u ? 200u : slen) / 2;
            if (!best_matched || score > best_score) {
                best_matched = 1;
                best_score = score;
            }
        }
    }

    if (!best_matched)
        return 0;
    *score_out = best_score;
    return 1;
}

static int
fuzzy_cmp(const void *a, const void *b)
{
    const fuzzy_hit_t *ha = (const fuzzy_hit_t *)a;
    const fuzzy_hit_t *hb = (const fuzzy_hit_t *)b;
    if (ha->score != hb->score)
        return (hb->score > ha->score) ? 1 : -1;
    return (ha->index < hb->index) ? -1 : (ha->index > hb->index ? 1 : 0);
}

/* psh_fuzzy [-n max] [-s] [-a out_arr] [-A scores_arr] <query> (<src_arr> | -- <items...>) */
static int
bin_psh_fuzzy(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *out_arr = "reply";
    const char *score_arr = NULL;
    size_t max_k = 50u;
    int case_sens = 0;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-s")) { case_sens = 1; args++; }
        else if (!strcmp(*args, "-n") && args[1]) {
            long v = strtol(args[1], NULL, 10);
            max_k = v > 0 ? (size_t)v : 0u; /* 0 = unlimited */
            args += 2;
        } else if (!strcmp(*args, "-a") && args[1]) { out_arr = args[1]; args += 2; }
        else if (!strcmp(*args, "-A") && args[1]) { score_arr = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!args[0]) {
        zwarnnam(nam, "usage: psh_fuzzy [-n K] [-s] [-a arr] [-A scores] <query> (<src_arr> | -- items...)");
        return 1;
    }
    if (!psh_util_valid_var(nam, out_arr)) return 1;
    if (score_arr && !psh_util_valid_var(nam, score_arr)) return 1;

    int qlen = 0;
    char *qu = ztrdup(args[0]);
    unmetafy(qu, &qlen);
    if (!case_sens) {
        for (int i = 0; i < qlen; i++)
            qu[i] = (char)ascii_lower((unsigned char)qu[i]);
    }
    args++;

    char **cands = NULL;
    if (*args && !strcmp(*args, "--")) {
        args++;
        cands = args;
    } else if (*args && !args[1]) {
        cands = getaparam(*args);
    } else if (*args) {
        cands = args;
    }

    size_t cap = 64u, nhits = 0;
    fuzzy_hit_t *hits = (fuzzy_hit_t *)malloc(cap * sizeof(fuzzy_hit_t));
    if (!hits) { zsfree(qu); return 1; }

    if (cands) {
        uint32_t idx = 0;
        for (char **p = cands; *p; p++, idx++) {
            const char *raw_c = *p;
            size_t clen = strlen(raw_c);
            char *tmp_u = NULL;
            const unsigned char *cp = (const unsigned char *)raw_c;
            if (memchr(raw_c, Meta, clen)) {
                int ul = 0;
                tmp_u = ztrdup(raw_c);
                unmetafy(tmp_u, &ul);
                cp = (const unsigned char *)tmp_u;
                clen = (size_t)ul;
            }
            int32_t sc = 0;
            if (fuzzy_score_one((const unsigned char *)qu, (size_t)qlen, cp, clen, case_sens, &sc)) {
                if (nhits == cap) {
                    cap *= 2u;
                    fuzzy_hit_t *nh = (fuzzy_hit_t *)realloc(hits, cap * sizeof(fuzzy_hit_t));
                    if (!nh) { if (tmp_u) zsfree(tmp_u); break; }
                    hits = nh;
                }
                hits[nhits].orig = raw_c;
                hits[nhits].score = sc;
                hits[nhits].index = idx;
                nhits++;
            }
            if (tmp_u) zsfree(tmp_u);
        }
    }
    zsfree(qu);

    if (nhits > 1u)
        qsort(hits, nhits, sizeof(fuzzy_hit_t), fuzzy_cmp);

    size_t emit = (max_k > 0 && nhits > max_k) ? max_k : nhits;
    char **res = (char **)zalloc((emit + 1u) * sizeof(char *));
    char **scs = score_arr ? (char **)zalloc((emit + 1u) * sizeof(char *)) : NULL;
    for (size_t i = 0; i < emit; i++) {
        res[i] = ztrdup(hits[i].orig);
        if (scs) {
            char sbuf[24];
            snprintf(sbuf, sizeof(sbuf), "%d", (int)hits[i].score);
            scs[i] = ztrdup(sbuf);
        }
    }
    res[emit] = NULL;
    if (scs) scs[emit] = NULL;
    free(hits);

    queue_signals();
    setaparam((char *)out_arr, res);
    if (scs) setaparam((char *)score_arr, scs);
    setiparam("PSH_FUZZY_TOTAL", (zlong)nhits);
    unqueue_signals();
    return 0;
}

static struct builtin bintab[] = {
    BUILTIN("psh_b64enc",      BINF_HANDLES_OPTS, bin_psh_b64enc,      1, -1, 0, NULL, NULL),
    BUILTIN("psh_b64dec",      BINF_HANDLES_OPTS, bin_psh_b64dec,      1, -1, 0, NULL, NULL),
    BUILTIN("psh_urlencode",   BINF_HANDLES_OPTS, bin_psh_urlencode,   1, -1, 0, NULL, NULL),
    BUILTIN("psh_urldecode",   BINF_HANDLES_OPTS, bin_psh_urldecode,   1, -1, 0, NULL, NULL),
    BUILTIN("psh_sha256",      BINF_HANDLES_OPTS, bin_psh_sha256,      1, -1, 0, NULL, NULL),
    BUILTIN("psh_hmac_sha256", BINF_HANDLES_OPTS, bin_psh_hmac_sha256, 2, -1, 0, NULL, NULL),
    BUILTIN("psh_hexenc",      BINF_HANDLES_OPTS, bin_psh_hexenc,      1, -1, 0, NULL, NULL),
    BUILTIN("psh_hexdec",      BINF_HANDLES_OPTS, bin_psh_hexdec,      1, -1, 0, NULL, NULL),
    BUILTIN("psh_uuid",        BINF_HANDLES_OPTS, bin_psh_uuid,        0, -1, 0, NULL, NULL),
    BUILTIN("psh_mktemp",      BINF_HANDLES_OPTS, bin_psh_mktemp,      0, -1, 0, NULL, NULL),
    BUILTIN("psh_monons",      BINF_HANDLES_OPTS, bin_psh_monons,      0, -1, 0, NULL, NULL),
    BUILTIN("psh_sanitize",    BINF_HANDLES_OPTS, bin_psh_sanitize,    1, -1, 0, NULL, NULL),
    BUILTIN("psh_strwidth",    BINF_HANDLES_OPTS, bin_psh_strwidth,    1, -1, 0, NULL, NULL),
    BUILTIN("psh_strtrunc",    BINF_HANDLES_OPTS, bin_psh_strtrunc,    2, -1, 0, NULL, NULL),
    BUILTIN("psh_fuzzy",       BINF_HANDLES_OPTS, bin_psh_fuzzy,       1, -1, 0, NULL, NULL),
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
