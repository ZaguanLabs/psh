/*
 * fuzz_proto.c — Standalone ASan/UBSan/Valgrind fuzzing & property harness for:
 *   - pshd_parse_submit()
 *   - pshd_parse_sock()
 *   - pshd_parse_http()
 *   - pshd_trim_head_safe() / pshd_trim_tail_safe()
 */
#include "pshd_proto.h"
#include "utf8_ansi.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;

static uint32_t xorshift32(void) {
    uint64_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    rng_state = x;
    return (uint32_t)(x >> 32);
}

static void check_valid_utf8_prefix(const uint8_t *buf, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t b = buf[i];
        size_t need = 1;
        if ((b & 0x80u) == 0x00u) need = 1;
        else if ((b & 0xE0u) == 0xC0u) need = 2;
        else if ((b & 0xF0u) == 0xE0u) need = 3;
        else if ((b & 0xF8u) == 0xF0u) need = 4;
        else assert(!"invalid UTF-8 lead byte after trim");
        assert(i + need <= len);
        for (size_t k = 1; k < need; k++) {
            assert((buf[i + k] & 0xC0u) == 0x80u);
        }
        i += need;
    }
}

static void test_utf8_ansi_properties(void) {
    const char *sample = "hello \xC3\xA5 \xE2\x80\xA6 \xF0\x9F\x8E\x89 world";
    size_t slen = strlen(sample);
    for (size_t cut = 0; cut <= slen; cut++) {
        size_t safe = pshd_trim_head_safe((const uint8_t *)sample, cut);
        assert(safe <= cut);
        check_valid_utf8_prefix((const uint8_t *)sample, safe);
        size_t skip = pshd_trim_tail_safe((const uint8_t *)sample + cut, slen - cut);
        assert(skip <= slen - cut);
        check_valid_utf8_prefix((const uint8_t *)sample + cut + skip, (slen - cut) - skip);
    }

    const char *ansi = "prefix \x1b[38;5;208mcolored\x1b[0m suffix";
    size_t alen = strlen(ansi);
    for (size_t cut = 0; cut <= alen; cut++) {
        size_t safe = pshd_trim_head_safe((const uint8_t *)ansi, cut);
        assert(safe <= cut);
        if (safe > 0) assert(ansi[safe - 1] != 0x1B);
        if (cut >= 8 && cut <= 17) assert(safe == 7);
    }
    assert(pshd_trim_head_safe((const uint8_t *)ansi, 18) == 18);

    const char *dangling = "[38;5;208mcolored";
    size_t tskip = pshd_trim_tail_safe((const uint8_t *)dangling, strlen(dangling));
    assert(strcmp(dangling + tskip, "colored") == 0);

    const char *osc = "abc\x1b]0;Window Title";
    assert(pshd_trim_head_safe((const uint8_t *)osc, strlen(osc)) == 3);
    const char *osc_done = "abc\x1b]0;Title\x07";
    assert(pshd_trim_head_safe((const uint8_t *)osc_done, strlen(osc_done)) == strlen(osc_done));
}

static size_t build_valid_submit(uint8_t *buf) {
    size_t off = 0;
    pshd_put_u32(buf + off, 0); off += 4;
    pshd_put_u32(buf + off, 5000); off += 4;
    pshd_put_u32(buf + off, 200); off += 4;
    pshd_put_u32(buf + off, 0); off += 4;
    pshd_put_u32(buf + off, 8192); off += 4;
    pshd_put_u64(buf + off, 0); off += 8;
    pshd_put_u16(buf + off, 24); off += 2;
    pshd_put_u16(buf + off, 80); off += 2;
    pshd_put_u32(buf + off, 7); off += 4; memcpy(buf + off, "preview", 7); off += 7;
    pshd_put_u32(buf + off, 4); off += 4; memcpy(buf + off, "/tmp", 4); off += 4;
    pshd_put_u32(buf + off, 0); off += 4; /* out_file */
    pshd_put_u32(buf + off, 0); off += 4; /* stdin_file */
    pshd_put_u32(buf + off, 5); off += 4; memcpy(buf + off, "a\0b\nc", 5); off += 5; /* stdin_data (binary) */
    pshd_put_u32(buf + off, 1); off += 4;
    pshd_put_u32(buf + off, 7); off += 4; memcpy(buf + off, "FOO=bar", 7); off += 7;
    pshd_put_u32(buf + off, 2); off += 4;
    pshd_put_u32(buf + off, 4); off += 4; memcpy(buf + off, "echo", 4); off += 4;
    pshd_put_u32(buf + off, 2); off += 4; memcpy(buf + off, "hi", 2); off += 2;
    return off;
}

static size_t build_valid_submit_ext(uint8_t *buf) {
    size_t off = build_valid_submit(buf);
    pshd_put_u32(buf + 0, PSHD_JOB_HAS_EXT | PSHD_JOB_AFTER_OK | PSHD_JOB_NO_NET);
    pshd_put_u32(buf + off, 2); off += 4; /* pool_limit */
    pshd_put_u32(buf + off, 5); off += 4; memcpy(buf + off, "build", 5); off += 5;
    pshd_put_u32(buf + off, 2); off += 4; /* dep_count */
    pshd_put_u32(buf + off, 1); off += 4;
    pshd_put_u32(buf + off, 2); off += 4;
    pshd_put_u64(buf + off, 67108864ULL); off += 8; /* rlimit_as */
    pshd_put_u32(buf + off, 5); off += 4;           /* rlimit_cpu */
    pshd_put_u32(buf + off, 64); off += 4;          /* rlimit_nofile */
    pshd_put_u32(buf + off, 16); off += 4;          /* rlimit_nproc */
    pshd_put_u32(buf + off, 1); off += 4;           /* landlock_count */
    pshd_put_u32(buf + off, PSHD_LL_RO); off += 4;
    pshd_put_u32(buf + off, 4); off += 4; memcpy(buf + off, "/tmp", 4); off += 4;
    return off;
}

static size_t build_valid_sock(uint8_t *buf) {
    size_t off = 0;
    pshd_put_u32(buf + off, PSHD_SOCK_LINE_MODE); off += 4;
    pshd_put_u32(buf + off, 0600); off += 4;
    pshd_put_u32(buf + off, 8192); off += 4;
    pshd_put_u32(buf + off, 12); off += 4; memcpy(buf + off, "/tmp/a.sock1", 12); off += 12;
    return off;
}

static size_t build_valid_http(uint8_t *buf) {
    size_t off = 0;
    pshd_put_u32(buf + off, PSHD_HTTP_STREAM_LINES); off += 4;
    pshd_put_u32(buf + off, 5000); off += 4;
    pshd_put_u32(buf + off, 1000); off += 4; /* connect_timeout_ms */
    pshd_put_u32(buf + off, 16384); off += 4;
    pshd_put_u32(buf + off, 4); off += 4; memcpy(buf + off, "POST", 4); off += 4;
    pshd_put_u32(buf + off, 21); off += 4; memcpy(buf + off, "http://127.0.0.1/chat", 21); off += 21;
    pshd_put_u32(buf + off, 0); off += 4; /* cainfo */
    pshd_put_u32(buf + off, 0); off += 4; /* unix_sock */
    pshd_put_u32(buf + off, 0); off += 4; /* in_file */
    pshd_put_u32(buf + off, 0); off += 4; /* out_file */
    pshd_put_u32(buf + off, 0); off += 4; /* proxy */
    pshd_put_u32(buf + off, 0); off += 4; /* noproxy */
    pshd_put_u32(buf + off, 1); off += 4; /* hdrs */
    pshd_put_u32(buf + off, 13); off += 4; memcpy(buf + off, "X-Test: value", 13); off += 13;
    pshd_put_u32(buf + off, 9); off += 4; memcpy(buf + off, "{\"a\":1}\0!", 9); off += 9; /* binary body w/ NUL */
    return off;
}

static size_t build_valid_timer(uint8_t *buf) {
    size_t off = 0;
    pshd_put_u32(buf + off, PSHD_TIMER_REPEAT); off += 4;
    pshd_put_u32(buf + off, 250); off += 4;
    pshd_put_u32(buf + off, 4); off += 4; memcpy(buf + off, "tick", 4); off += 4;
    pshd_put_u32(buf + off, 7); off += 4; memcpy(buf + off, "spinner", 7); off += 7;
    return off;
}

static size_t build_valid_watch(uint8_t *buf) {
    size_t off = 0;
    pshd_put_u32(buf + off, 0); off += 4;
    pshd_put_u32(buf + off, 25); off += 4;
    pshd_put_u32(buf + off, 4); off += 4; memcpy(buf + off, "/tmp", 4); off += 4;
    return off;
}

static void mutate_into(uint8_t *dst, const uint8_t *src, size_t len) {
    memcpy(dst, src, len);
    uint32_t flips = 1 + (xorshift32() % 6);
    for (uint32_t f = 0; f < flips; f++) {
        dst[xorshift32() % len] = (uint8_t)xorshift32();
    }
    if ((xorshift32() & 7u) == 0 && len > 4) {
        pshd_put_u32(dst + (xorshift32() % (len - 4)), 0xFFFFFFF0u + (xorshift32() & 15u));
    }
}

int main(int argc, char **argv) {
    unsigned long iters = argc > 1 ? strtoul(argv[1], NULL, 10) : 200000ul;
    test_utf8_ansi_properties();

    uint8_t b_sub[512], b_subx[512], b_sock[128], b_http[512], b_tmr[128], b_wat[128];
    size_t l_sub = build_valid_submit(b_sub);
    size_t l_subx = build_valid_submit_ext(b_subx);
    size_t l_sock = build_valid_sock(b_sock);
    size_t l_http = build_valid_http(b_http);
    size_t l_tmr = build_valid_timer(b_tmr);
    size_t l_wat = build_valid_watch(b_wat);

    pshd_submit_spec_t sp;
    pshd_sock_spec_t ssp;
    pshd_http_spec_t hsp;
    pshd_timer_spec_t tsp;
    pshd_watch_spec_t wsp;

    assert(pshd_parse_submit(b_sub, (uint32_t)l_sub, &sp) == 0 && sp.stdin_data_len == 5 && sp.dep_count == 0);
    assert(pshd_parse_submit(b_subx, (uint32_t)l_subx, &sp) == 0 && sp.pool_limit == 2 && sp.dep_count == 2 && sp.landlock_count == 1);
    assert(pshd_parse_sock(b_sock, (uint32_t)l_sock, &ssp) == 0);
    assert(pshd_parse_http(b_http, (uint32_t)l_http, &hsp) == 0 && hsp.body_len == 9);
    assert(pshd_parse_timer(b_tmr, (uint32_t)l_tmr, &tsp) == 0);
    assert(pshd_parse_watch(b_wat, (uint32_t)l_wat, &wsp) == 0);

    {
        size_t ht = 0, bl = 0;
        const char *cl1 = "Content-Length: 5\r\n\r\nhello";
        assert(pshd_parse_content_length_hdr((const uint8_t *)cl1, strlen(cl1), &ht, &bl) == 1);
        assert(ht == 21u && bl == 5u);
        const char *cl2 = "Content-Type: application/json\r\ncontent-length: 0\r\n\r\n";
        assert(pshd_parse_content_length_hdr((const uint8_t *)cl2, strlen(cl2), &ht, &bl) == 1);
        assert(ht == strlen(cl2) && bl == 0u);
        const char *cl3 = "Content-Length: 10\r\n";
        assert(pshd_parse_content_length_hdr((const uint8_t *)cl3, strlen(cl3), &ht, &bl) == 0);
        const char *cl4 = "X-Other: 1\r\n\r\n";
        assert(pshd_parse_content_length_hdr((const uint8_t *)cl4, strlen(cl4), &ht, &bl) == -1);
    }

    for (size_t t = 0; t < l_sub; t++) assert(pshd_parse_submit(b_sub, (uint32_t)t, &sp) == -1);
    for (size_t t = 0; t < l_subx; t++) assert(pshd_parse_submit(b_subx, (uint32_t)t, &sp) == -1);
    for (size_t t = 0; t < l_sock; t++) assert(pshd_parse_sock(b_sock, (uint32_t)t, &ssp) == -1);
    for (size_t t = 0; t < l_http; t++) assert(pshd_parse_http(b_http, (uint32_t)t, &hsp) == -1);
    for (size_t t = 0; t < l_tmr; t++) assert(pshd_parse_timer(b_tmr, (uint32_t)t, &tsp) == -1);
    for (size_t t = 0; t < l_wat; t++) assert(pshd_parse_watch(b_wat, (uint32_t)t, &wsp) == -1);

    uint8_t buf[2048];
    unsigned long accepted = 0;
    for (unsigned long i = 0; i < iters; i++) {
        uint32_t mode = xorshift32() % 10;
        size_t len = 0;
        if (mode == 0) {
            len = xorshift32() % sizeof(buf);
            for (size_t k = 0; k < len; k++) buf[k] = (uint8_t)xorshift32();
            if (pshd_parse_submit(buf, (uint32_t)len, &sp) == 0) accepted++;
            if (pshd_parse_sock(buf, (uint32_t)len, &ssp) == 0) accepted++;
            if (pshd_parse_http(buf, (uint32_t)len, &hsp) == 0) accepted++;
            if (pshd_parse_timer(buf, (uint32_t)len, &tsp) == 0) accepted++;
            if (pshd_parse_watch(buf, (uint32_t)len, &wsp) == 0) accepted++;
        } else if (mode == 1 || mode == 6) {
            len = (mode == 1) ? l_sub : l_subx;
            mutate_into(buf, (mode == 1) ? b_sub : b_subx, len);
            if (pshd_parse_submit(buf, (uint32_t)len, &sp) == 0) {
                accepted++;
                assert(sp.slot >= buf && sp.slot + sp.slot_len <= buf + len);
                assert(sp.cwd >= buf && sp.cwd + sp.cwd_len <= buf + len);
                assert(sp.out_file >= buf && sp.out_file + sp.out_file_len <= buf + len);
                assert(sp.stdin_file >= buf && sp.stdin_file + sp.stdin_file_len <= buf + len);
                assert(sp.stdin_data >= buf && sp.stdin_data + sp.stdin_data_len <= buf + len);
                for (uint32_t a = 0; a < sp.argc; a++) {
                    assert(sp.argv_ptrs[a] >= buf && sp.argv_ptrs[a] + sp.argv_lens[a] <= buf + len);
                    assert(!pshd_has_nul(sp.argv_ptrs[a], sp.argv_lens[a]));
                }
                for (uint32_t ll = 0; ll < sp.landlock_count; ll++) {
                    assert(sp.landlock_ptrs[ll] >= buf && sp.landlock_ptrs[ll] + sp.landlock_lens[ll] <= buf + len);
                    assert(!pshd_has_nul(sp.landlock_ptrs[ll], sp.landlock_lens[ll]));
                }
            }
        } else if (mode == 2) {
            len = l_sock; mutate_into(buf, b_sock, len);
            if (pshd_parse_sock(buf, (uint32_t)len, &ssp) == 0) {
                accepted++;
                assert(ssp.path >= buf && ssp.path + ssp.path_len <= buf + len);
                assert(!pshd_has_nul(ssp.path, ssp.path_len));
            }
        } else if (mode == 3) {
            len = l_http; mutate_into(buf, b_http, len);
            if (pshd_parse_http(buf, (uint32_t)len, &hsp) == 0) {
                accepted++;
                assert(hsp.method >= buf && hsp.method + hsp.method_len <= buf + len);
                assert(hsp.url >= buf && hsp.url + hsp.url_len <= buf + len);
                assert(hsp.in_file >= buf && hsp.in_file + hsp.in_file_len <= buf + len);
                assert(hsp.out_file >= buf && hsp.out_file + hsp.out_file_len <= buf + len);
                assert(hsp.proxy >= buf && hsp.proxy + hsp.proxy_len <= buf + len);
                assert(hsp.noproxy >= buf && hsp.noproxy + hsp.noproxy_len <= buf + len);
                assert(hsp.body >= buf && hsp.body + hsp.body_len <= buf + len);
                for (uint32_t h = 0; h < hsp.hdr_count; h++) {
                    assert(hsp.hdr_ptrs[h] >= buf && hsp.hdr_ptrs[h] + hsp.hdr_lens[h] <= buf + len);
                    assert(!pshd_has_nul(hsp.hdr_ptrs[h], hsp.hdr_lens[h]));
                }
            }
        } else if (mode == 4) {
            len = l_tmr; mutate_into(buf, b_tmr, len);
            if (pshd_parse_timer(buf, (uint32_t)len, &tsp) == 0) {
                accepted++;
                assert(tsp.slot >= buf && tsp.slot + tsp.slot_len <= buf + len);
                assert(tsp.tag >= buf && tsp.tag + tsp.tag_len <= buf + len);
            }
        } else if (mode == 5) {
            len = l_wat; mutate_into(buf, b_wat, len);
            if (pshd_parse_watch(buf, (uint32_t)len, &wsp) == 0) {
                accepted++;
                assert(wsp.path >= buf && wsp.path + wsp.path_len <= buf + len);
                assert(!pshd_has_nul(wsp.path, wsp.path_len));
            }
        } else {
            len = xorshift32() % 256;
            for (size_t k = 0; k < len; k++) buf[k] = (uint8_t)xorshift32();
            assert(pshd_trim_head_safe(buf, len) <= len);
            assert(pshd_trim_tail_safe(buf, len) <= len);
            {
                size_t ht = 0, bl = 0;
                int hr = pshd_parse_content_length_hdr(buf, len, &ht, &bl);
                if (hr == 1) {
                    assert(ht <= len && bl <= PSHD_MAX_FRAME);
                }
            }
        }
    }

    printf("fuzz_proto: PASS (%lu iterations, %lu valid mutations verified across submit/sock/http/timer/watch/utf8)\n",
           iters, accepted);
    return 0;
}
