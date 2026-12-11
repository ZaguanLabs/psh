/*
 * pshd_http.c — Lazy-dlopen libcurl (curl_multi_socket_action) async HTTP/SSE engine.
 *
 * Key properties:
 * - Zero link-time libcurl dependency and 0 bytes PSS overhead if unused.
 * - On first PSHD_MSG_HTTP_REQ, lazily dlopen()s libcurl.so.4 (or libcurl.so /
 *   libcurl.4.dylib on macOS) and integrates curl sockets directly into pshd's
 *   single-threaded poll(2) loop via CURLMOPT_SOCKETFUNCTION + TIMERFUNCTION.
 * - Credential hygiene: request headers (Authorization, API keys) and body are
 *   never placed in environ and are wiped with pshd_secure_wipe() immediately
 *   when the transfer finishes, cancels, or errors.
 * - Supports buffered responses, raw streaming chunks, line-delimited SSE streams
 *   with true TCP backpressure (CURL_WRITEFUNC_PAUSE / curl_easy_pause), custom
 *   CA bundles, Unix-socket HTTP, and instant mid-stream cancellation.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pshd_internal.h"
#include "utf8_ansi.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Frozen libcurl ABI constants (verified against libcurl 8.23.0; stable since 7.x). */
#define C_GLOBAL_DEFAULT          3L
#define C_OPT_URL                 10002
#define C_OPT_CUSTOMREQUEST       10036
#define C_OPT_HTTPHEADER          10023
#define C_OPT_POSTFIELDS          10015
#define C_OPT_POSTFIELDSIZE_LARGE 30120
#define C_OPT_WRITEFUNCTION       20011
#define C_OPT_WRITEDATA           10001
#define C_OPT_HEADERFUNCTION      20079
#define C_OPT_HEADERDATA          10029
#define C_OPT_READFUNCTION        20012
#define C_OPT_READDATA            10009
#define C_OPT_NOBODY              44
#define C_OPT_UPLOAD              46
#define C_OPT_POST                47
#define C_OPT_INFILESIZE_LARGE    30115
#define C_OPT_TIMEOUT_MS          155
#define C_OPT_CONNECTTIMEOUT_MS   156
#define C_OPT_NOSIGNAL            99
#define C_OPT_FOLLOWLOCATION      52
#define C_OPT_SSL_VERIFYPEER      64
#define C_OPT_SSL_VERIFYHOST      81
#define C_OPT_CAINFO              10065
#define C_OPT_UNIX_SOCKET_PATH    10231
#define C_OPT_ERRORBUFFER         10010
#define C_OPT_PRIVATE             10103
#define C_OPT_ACCEPT_ENCODING     10102
#define C_INFO_RESPONSE_CODE      2097154

#define C_MOPT_SOCKETFUNCTION     20001
#define C_MOPT_SOCKETDATA         10002
#define C_MOPT_TIMERFUNCTION      20004
#define C_MOPT_TIMERDATA          10005

#define C_POLL_IN                 1
#define C_POLL_OUT                2
#define C_POLL_INOUT              3
#define C_POLL_REMOVE             4

#define C_CSELECT_IN              1
#define C_CSELECT_OUT             2
#define C_CSELECT_ERR             4

#define C_SOCKET_TIMEOUT          (-1)
#define C_MSG_DONE                1
#define C_ERR_OPERATION_TIMEDOUT  28
#define C_WRITEFUNC_PAUSE         0x10000001UL
#define C_PAUSE_CONT              0

#define MAX_CURL_SOCKS            128
#define MAX_RESP_HDRS             (32u * 1024u)

typedef void CURL_h;
typedef void CURLM_h;
struct curl_slist_s {
    char *data;
    struct curl_slist_s *next;
};
struct curl_msg_s {
    int msg;
    CURL_h *easy_handle;
    union {
        void *whatever;
        int result;
    } data;
};

typedef int (*fn_global_init)(long);
typedef void (*fn_global_cleanup)(void);
typedef CURL_h *(*fn_easy_init)(void);
typedef void (*fn_easy_cleanup)(CURL_h *);
typedef int (*fn_easy_setopt)(CURL_h *, int, ...);
typedef int (*fn_easy_getinfo)(CURL_h *, int, ...);
typedef int (*fn_easy_pause)(CURL_h *, int);
typedef const char *(*fn_easy_strerror)(int);
typedef struct curl_slist_s *(*fn_slist_append)(struct curl_slist_s *, const char *);
typedef void (*fn_slist_free_all)(struct curl_slist_s *);
typedef CURLM_h *(*fn_multi_init)(void);
typedef int (*fn_multi_cleanup)(CURLM_h *);
typedef int (*fn_multi_setopt)(CURLM_h *, int, ...);
typedef int (*fn_multi_add_handle)(CURLM_h *, CURL_h *);
typedef int (*fn_multi_remove_handle)(CURLM_h *, CURL_h *);
typedef int (*fn_multi_socket_action)(CURLM_h *, int, int, int *);
typedef struct curl_msg_s *(*fn_multi_info_read)(CURLM_h *, int *);

typedef struct {
    void *dl;
    int loaded;
    int load_failed;
    CURLM_h *multi;
    fn_global_init         global_init;
    fn_global_cleanup      global_cleanup;
    fn_easy_init           easy_init;
    fn_easy_cleanup        easy_cleanup;
    fn_easy_setopt         easy_setopt;
    fn_easy_getinfo        easy_getinfo;
    fn_easy_pause          easy_pause;
    fn_easy_strerror       easy_strerror;
    fn_slist_append        slist_append;
    fn_slist_free_all      slist_free_all;
    fn_multi_init          multi_init;
    fn_multi_cleanup       multi_cleanup;
    fn_multi_setopt        multi_setopt;
    fn_multi_add_handle    multi_add_handle;
    fn_multi_remove_handle multi_remove_handle;
    fn_multi_socket_action multi_socket_action;
    fn_multi_info_read     multi_info_read;
} curl_api_t;

typedef struct {
    int active;
    int fd;
    int what; /* C_POLL_IN / OUT / INOUT */
} curl_sock_t;

typedef struct {
    int active;
    int owner;
    uint32_t id;
    uint32_t flags;
    uint32_t max_bytes;
    CURL_h *easy;
    struct curl_slist_s *req_hdrs;
    uint8_t *req_body;
    size_t req_body_len;
    char errbuf[256];

    /* Response header capture */
    uint8_t *resp_hdrs;
    size_t resp_hdrs_len;
    size_t resp_hdrs_cap;
    int head_emitted;

    /* Buffered body OR line/chunk streaming accumulation buffer */
    uint8_t *buf;
    size_t buf_len;
    size_t buf_cap;
    uint64_t total_bytes;
    int truncated;

    /* Optional direct file upload (-f) and download (-o) descriptors */
    int in_fd;
    int out_fd;
    int file_err;

    /* Streaming credit window & TCP pause state */
    uint32_t credits;
    int paused;
} http_req_t;

static curl_api_t curl;
static curl_sock_t csocks[MAX_CURL_SOCKS];
static http_req_t hreqs[PSHD_MAX_HTTP];
static int64_t curl_timer_at_ms = 0; /* 0 = no timer armed */

/* --- curl_multi callbacks --- */

static int cb_socket(CURL_h *easy, int s, int what, void *userp, void *socketp) {
    (void)easy; (void)userp; (void)socketp;
    int slot = -1;
    for (int i = 0; i < MAX_CURL_SOCKS; i++) {
        if (csocks[i].active && csocks[i].fd == s) { slot = i; break; }
    }
    if (what == C_POLL_REMOVE) {
        if (slot >= 0) { csocks[slot].active = 0; csocks[slot].fd = -1; csocks[slot].what = 0; }
        return 0;
    }
    if (slot < 0) {
        for (int i = 0; i < MAX_CURL_SOCKS; i++) {
            if (!csocks[i].active) { slot = i; break; }
        }
    }
    if (slot >= 0) {
        csocks[slot].active = 1;
        csocks[slot].fd = s;
        csocks[slot].what = what;
    }
    return 0;
}

static int cb_timer(CURLM_h *multi, long timeout_ms, void *userp) {
    (void)multi; (void)userp;
    if (timeout_ms < 0) {
        curl_timer_at_ms = 0;
    } else {
        curl_timer_at_ms = pshd_now_ms() + (int64_t)timeout_ms;
        if (curl_timer_at_ms == 0) curl_timer_at_ms = 1;
    }
    return 0;
}

static int ensure_curl_loaded(void) {
    if (curl.loaded) return 0;
    if (curl.load_failed) return -1;

    static const char *const candidates[] = {
#if defined(__APPLE__)
        "libcurl.4.dylib", "libcurl.dylib",
#else
        "libcurl.so.4", "libcurl.so",
#endif
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        curl.dl = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
        if (curl.dl) break;
    }
    if (!curl.dl) { curl.load_failed = 1; return -1; }

#define LOAD_SYM(field, name) \
    do { *(void **)(&curl.field) = dlsym(curl.dl, name); if (!curl.field) goto fail; } while (0)

    LOAD_SYM(global_init,         "curl_global_init");
    LOAD_SYM(global_cleanup,      "curl_global_cleanup");
    LOAD_SYM(easy_init,           "curl_easy_init");
    LOAD_SYM(easy_cleanup,        "curl_easy_cleanup");
    LOAD_SYM(easy_setopt,         "curl_easy_setopt");
    LOAD_SYM(easy_getinfo,        "curl_easy_getinfo");
    LOAD_SYM(easy_pause,          "curl_easy_pause");
    LOAD_SYM(easy_strerror,       "curl_easy_strerror");
    LOAD_SYM(slist_append,        "curl_slist_append");
    LOAD_SYM(slist_free_all,      "curl_slist_free_all");
    LOAD_SYM(multi_init,          "curl_multi_init");
    LOAD_SYM(multi_cleanup,       "curl_multi_cleanup");
    LOAD_SYM(multi_setopt,        "curl_multi_setopt");
    LOAD_SYM(multi_add_handle,    "curl_multi_add_handle");
    LOAD_SYM(multi_remove_handle, "curl_multi_remove_handle");
    LOAD_SYM(multi_socket_action, "curl_multi_socket_action");
    LOAD_SYM(multi_info_read,     "curl_multi_info_read");
#undef LOAD_SYM

    if (curl.global_init(C_GLOBAL_DEFAULT) != 0) goto fail;
    curl.multi = curl.multi_init();
    if (!curl.multi) goto fail;

    curl.multi_setopt(curl.multi, C_MOPT_SOCKETFUNCTION, cb_socket);
    curl.multi_setopt(curl.multi, C_MOPT_SOCKETDATA, NULL);
    curl.multi_setopt(curl.multi, C_MOPT_TIMERFUNCTION, cb_timer);
    curl.multi_setopt(curl.multi, C_MOPT_TIMERDATA, NULL);

    curl.loaded = 1;
    pshd_set_cap_bit(PSHD_CAP_HTTP_LOADED);
    return 0;

fail:
    if (curl.multi) curl.multi_cleanup(curl.multi);
    if (curl.dl) dlclose(curl.dl);
    memset(&curl, 0, sizeof(curl));
    curl.load_failed = 1;
    return -1;
}

static void wipe_and_free_slist(struct curl_slist_s *list) {
    for (struct curl_slist_s *n = list; n; n = n->next) {
        if (n->data) pshd_secure_wipe(n->data, strlen(n->data));
    }
    if (list && curl.slist_free_all) curl.slist_free_all(list);
}

static void free_http_req(http_req_t *r) {
    if (!r->active) return;
    if (r->easy) {
        curl.multi_remove_handle(curl.multi, r->easy);
        curl.easy_cleanup(r->easy);
    }
    if (r->req_hdrs) wipe_and_free_slist(r->req_hdrs);
    if (r->req_body) {
        pshd_secure_wipe(r->req_body, r->req_body_len);
        free(r->req_body);
    }
    if (r->in_fd >= 0) close(r->in_fd);
    if (r->out_fd >= 0) close(r->out_fd);
    free(r->resp_hdrs);
    free(r->buf);
    memset(r, 0, sizeof(*r));
    r->in_fd = -1;
    r->out_fd = -1;
}

static int is_streaming(const http_req_t *r) {
    return (r->flags & (PSHD_HTTP_STREAM_CHUNKS | PSHD_HTTP_STREAM_LINES)) != 0;
}

static void emit_http_head(http_req_t *r) {
    if (r->head_emitted || !pshd_client_active(r->owner)) return;
    r->head_emitted = 1;
    long code = 0;
    curl.easy_getinfo(r->easy, C_INFO_RESPONSE_CODE, &code);
    uint32_t hlen = (uint32_t)r->resp_hdrs_len;
    uint8_t hdr[12];
    pshd_put_u32(hdr + 0, r->id);
    pshd_put_u32(hdr + 4, (uint32_t)code);
    pshd_put_u32(hdr + 8, hlen);
    struct iovec iov[2];
    iov[0].iov_base = hdr; iov[0].iov_len = sizeof(hdr);
    int n = 1;
    if (hlen > 0 && r->resp_hdrs) { iov[1].iov_base = r->resp_hdrs; iov[1].iov_len = hlen; n = 2; }
    pshd_client_push_framev(r->owner, PSHD_MSG_HTTP_HEAD, r->id, iov, n);
}

static void emit_http_data(http_req_t *r, const uint8_t *data, size_t len) {
    if (len == 0 || !pshd_client_active(r->owner)) return;
    uint8_t hdr[8];
    pshd_put_u32(hdr + 0, r->id);
    pshd_put_u32(hdr + 4, (uint32_t)len);
    struct iovec iov[2] = {
        { hdr, sizeof(hdr) },
        { (void *)data, len },
    };
    if (pshd_client_push_framev(r->owner, PSHD_MSG_HTTP_DATA, r->id, iov, 2) == 0) {
        r->credits = (len >= r->credits) ? 0 : (r->credits - (uint32_t)len);
    }
}

static void flush_http_chunks(http_req_t *r, int force_flush) {
    while (r->buf_len > 0 && (r->credits > 0 || force_flush)) {
        size_t take = r->buf_len;
        if (take > r->max_bytes) take = r->max_bytes;
        if (!force_flush && take > r->credits) take = r->credits;
        emit_http_data(r, r->buf, take);
        if (take < r->buf_len) memmove(r->buf, r->buf + take, r->buf_len - take);
        r->buf_len -= take;
    }
}

static size_t cb_read_file(char *ptr, size_t size, size_t nmemb, void *userdata) {
    http_req_t *r = (http_req_t *)userdata;
    if (!r || !r->active || r->in_fd < 0) return 0;
    size_t cap = size * nmemb;
    if (cap == 0) return 0;
    for (;;) {
        ssize_t n = read(r->in_fd, ptr, cap);
        if (n < 0) {
            if (errno == EINTR) continue;
            r->file_err = errno;
            return 0x10000000UL; /* CURL_READFUNC_ABORT */
        }
        return (size_t)n;
    }
}

static void flush_http_lines(http_req_t *r, int force_flush) {
    while (r->buf_len > 0 && (r->credits > 0 || force_flush)) {
        uint8_t *nl = (uint8_t *)memchr(r->buf, '\n', r->buf_len);
        size_t emit = 0;
        if (nl) emit = (size_t)(nl - r->buf) + 1;
        else if (force_flush || r->buf_len >= r->max_bytes) emit = r->buf_len;
        else break;

        if (!force_flush && emit > r->credits) {
            if (r->credits < r->max_bytes) break;
            emit = r->credits;
        }
        emit_http_data(r, r->buf, emit);
        if (emit < r->buf_len) memmove(r->buf, r->buf + emit, r->buf_len - emit);
        r->buf_len -= emit;
    }
}

static size_t cb_header(char *ptr, size_t size, size_t nmemb, void *userdata) {
    http_req_t *r = (http_req_t *)userdata;
    size_t total = size * nmemb;
    if (!r || !r->active) return 0;

    /* Reset accumulated headers if a redirect produced a new HTTP/ status line */
    if (total >= 5 && memcmp(ptr, "HTTP/", 5) == 0) {
        r->resp_hdrs_len = 0;
    }

    if (r->resp_hdrs_len + total <= MAX_RESP_HDRS) {
        if (r->resp_hdrs_len + total > r->resp_hdrs_cap) {
            size_t nc = r->resp_hdrs_cap ? r->resp_hdrs_cap * 2 : 2048;
            while (nc < r->resp_hdrs_len + total) nc *= 2;
            if (nc > MAX_RESP_HDRS) nc = MAX_RESP_HDRS;
            uint8_t *nb = (uint8_t *)realloc(r->resp_hdrs, nc);
            if (nb) { r->resp_hdrs = nb; r->resp_hdrs_cap = nc; }
        }
        if (r->resp_hdrs && r->resp_hdrs_len + total <= r->resp_hdrs_cap) {
            memcpy(r->resp_hdrs + r->resp_hdrs_len, ptr, total);
            r->resp_hdrs_len += total;
        }
    }

    /* End of final headers (\r\n) in streaming mode -> emit HTTP_HEAD immediately */
    if (is_streaming(r) && total == 2 && ptr[0] == '\r' && ptr[1] == '\n') {
        long code = 0;
        curl.easy_getinfo(r->easy, C_INFO_RESPONSE_CODE, &code);
        if (!(r->flags & PSHD_HTTP_FOLLOW_REDIR) || code < 300 || code >= 400) {
            emit_http_head(r);
        }
    }
    return total;
}

static size_t cb_write(char *ptr, size_t size, size_t nmemb, void *userdata) {
    http_req_t *r = (http_req_t *)userdata;
    size_t total = size * nmemb;
    if (!r || !r->active) return 0;

    if (r->out_fd >= 0) {
        size_t off = 0;
        while (off < total) {
            ssize_t w = write(r->out_fd, ptr + off, total - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                r->file_err = errno;
                return 0;
            }
            off += (size_t)w;
        }
        r->total_bytes += (uint64_t)total;
        return total;
    }

    if (is_streaming(r)) {
        if (!r->head_emitted) emit_http_head(r);
        if (r->credits == 0 || ((r->flags & PSHD_HTTP_STREAM_CHUNKS) && r->buf_len > 0)) {
            r->paused = 1;
            return C_WRITEFUNC_PAUSE;
        }
        r->total_bytes += (uint64_t)total;
        if (r->flags & PSHD_HTTP_STREAM_LINES) {
            if (r->buf_len + total > r->buf_cap) {
                size_t nc = r->buf_cap ? r->buf_cap * 2 : 4096;
                while (nc < r->buf_len + total) nc *= 2;
                uint8_t *nb = (uint8_t *)realloc(r->buf, nc);
                if (!nb) return 0;
                r->buf = nb;
                r->buf_cap = nc;
            }
            memcpy(r->buf + r->buf_len, ptr, total);
            r->buf_len += total;
            flush_http_lines(r, 0);
        } else {
            /* Exact byte-accurate chunk backpressure: emit up to credits, buffer remainder */
            size_t off = 0;
            while (off < total && r->credits > 0) {
                size_t take = total - off;
                if (take > r->max_bytes) take = r->max_bytes;
                if (take > r->credits) take = r->credits;
                emit_http_data(r, (const uint8_t *)ptr + off, take);
                off += take;
            }
            if (off < total) {
                size_t rem = total - off;
                if (r->buf_len + rem > r->buf_cap) {
                    size_t nc = r->buf_cap ? r->buf_cap * 2 : 4096;
                    while (nc < r->buf_len + rem) nc *= 2;
                    uint8_t *nb = (uint8_t *)realloc(r->buf, nc);
                    if (!nb) return 0;
                    r->buf = nb;
                    r->buf_cap = nc;
                }
                memcpy(r->buf + r->buf_len, ptr + off, rem);
                r->buf_len += rem;
            }
        }
        return total;
    }

    /* Buffered mode: collect up to max_bytes */
    r->total_bytes += (uint64_t)total;
    if (r->buf_len >= r->max_bytes) {
        r->truncated = 1;
        return total;
    }
    size_t take = total;
    if (r->buf_len + take > r->max_bytes) {
        take = r->max_bytes - r->buf_len;
        r->truncated = 1;
    }
    if (r->buf_len + take > r->buf_cap) {
        size_t nc = r->buf_cap ? r->buf_cap * 2 : 2048;
        while (nc < r->buf_len + take) nc *= 2;
        if (nc > r->max_bytes) nc = r->max_bytes;
        uint8_t *nb = (uint8_t *)realloc(r->buf, nc);
        if (!nb) return 0;
        r->buf = nb;
        r->buf_cap = nc;
    }
    memcpy(r->buf + r->buf_len, ptr, take);
    r->buf_len += take;
    return total;
}

static void emit_http_done(http_req_t *r, uint32_t status_code, uint32_t dflags, const char *err) {
    if (is_streaming(r) && !(dflags & PSHD_DONE_CANCELLED)) {
        if (r->flags & PSHD_HTTP_STREAM_LINES) flush_http_lines(r, 1);
        else flush_http_chunks(r, 1);
    }
    if (!pshd_client_active(r->owner)) {
        free_http_req(r);
        return;
    }

    size_t blen = 0;
    const uint8_t *bptr = NULL;
    if (!is_streaming(r) && r->out_fd < 0) {
        blen = r->truncated ? pshd_trim_head_safe(r->buf, r->buf_len) : r->buf_len;
        bptr = r->buf;
    }
    size_t hlen = r->resp_hdrs_len;
    size_t elen = err ? strlen(err) : 0;

    uint8_t h1[24], h2[4], h3[4];
    pshd_put_u32(h1 + 0, r->id);
    pshd_put_u32(h1 + 4, status_code);
    pshd_put_u32(h1 + 8, dflags);
    pshd_put_u64(h1 + 12, r->total_bytes);
    pshd_put_u32(h1 + 20, (uint32_t)blen);
    pshd_put_u32(h2 + 0, (uint32_t)hlen);
    pshd_put_u32(h3 + 0, (uint32_t)elen);

    struct iovec iov[6];
    int n = 0;
    iov[n].iov_base = h1; iov[n].iov_len = sizeof(h1); n++;
    if (blen > 0 && bptr) { iov[n].iov_base = (void *)bptr; iov[n].iov_len = blen; n++; }
    iov[n].iov_base = h2; iov[n].iov_len = sizeof(h2); n++;
    if (hlen > 0 && r->resp_hdrs) { iov[n].iov_base = r->resp_hdrs; iov[n].iov_len = hlen; n++; }
    iov[n].iov_base = h3; iov[n].iov_len = sizeof(h3); n++;
    if (elen > 0 && err) { iov[n].iov_base = (void *)err; iov[n].iov_len = elen; n++; }
    pshd_client_push_framev(r->owner, PSHD_MSG_HTTP_DONE, r->id, iov, n);
    free_http_req(r);
}

static void drain_curl_completions(void) {
    if (!curl.loaded) return;
    int msgs = 0;
    struct curl_msg_s *m;
    while ((m = curl.multi_info_read(curl.multi, &msgs)) != NULL) {
        if (m->msg != C_MSG_DONE) continue;
        http_req_t *r = NULL;
        for (int i = 0; i < PSHD_MAX_HTTP; i++) {
            if (hreqs[i].active && hreqs[i].easy == m->easy_handle) {
                r = &hreqs[i];
                break;
            }
        }
        if (!r) continue;
        long status = 0;
        curl.easy_getinfo(r->easy, C_INFO_RESPONSE_CODE, &status);
        uint32_t dflags = r->truncated ? PSHD_DONE_TRUNCATED : 0u;
        const char *err = "";
        if (m->data.result != 0) {
            if (m->data.result == C_ERR_OPERATION_TIMEDOUT) dflags |= PSHD_DONE_TIMED_OUT;
            else dflags |= PSHD_DONE_HTTP_ERR;
            err = r->errbuf[0] ? r->errbuf : curl.easy_strerror(m->data.result);
        }
        emit_http_done(r, (uint32_t)status, dflags, err);
    }
}

void pshd_http_init(void) {
    /* Static .bss curl/csocks/hreqs start zeroed (active==0) on shared zero page. */
}

void pshd_http_handle_req(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    pshd_http_spec_t sp;
    if (pshd_parse_http(pl, plen, &sp) < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid http payload", 20);
        return;
    }
    if (ensure_curl_loaded() < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "libcurl unavailable", 19);
        return;
    }

    http_req_t *r = NULL;
    for (int i = 0; i < PSHD_MAX_HTTP; i++) {
        if (!hreqs[i].active) { r = &hreqs[i]; break; }
    }
    if (!r) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "http table full", 15);
        return;
    }

    CURL_h *eh = curl.easy_init();
    if (!eh) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "curl_easy_init failed", 21);
        return;
    }

    memset(r, 0, sizeof(*r));
    r->active = 1;
    r->owner = ci;
    r->id = pshd_alloc_id();
    r->flags = sp.flags;
    r->max_bytes = sp.max_bytes;
    r->easy = eh;
    r->in_fd = -1;
    r->out_fd = -1;
    r->credits = sp.max_bytes;

    /* Optional streaming upload file (-f) */
    if (sp.in_file_len > 0) {
        char *ifp = (char *)malloc(sp.in_file_len + 1);
        if (!ifp) { free_http_req(r); pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3); return; }
        memcpy(ifp, sp.in_file, sp.in_file_len);
        ifp[sp.in_file_len] = '\0';
        int fd = open(ifp, O_RDONLY | O_CLOEXEC);
        int oerr = errno;
        free(ifp);
        if (fd < 0) {
            const char *msg = strerror(oerr);
            free_http_req(r);
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
            return;
        }
        struct stat st;
        if (fstat(fd, &st) < 0) {
            int serr = errno;
            close(fd);
            const char *msg = strerror(serr);
            free_http_req(r);
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
            return;
        }
        r->in_fd = fd;
        curl.easy_setopt(eh, C_OPT_UPLOAD, 1L);
        curl.easy_setopt(eh, C_OPT_READFUNCTION, cb_read_file);
        curl.easy_setopt(eh, C_OPT_READDATA, r);
        curl.easy_setopt(eh, C_OPT_INFILESIZE_LARGE, (long long)st.st_size);
    }

    /* Optional streaming download file (-o) */
    if (sp.out_file_len > 0) {
        char *ofp = (char *)malloc(sp.out_file_len + 1);
        if (!ofp) { free_http_req(r); pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3); return; }
        memcpy(ofp, sp.out_file, sp.out_file_len);
        ofp[sp.out_file_len] = '\0';
        int fd = open(ofp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        int oerr = errno;
        free(ofp);
        if (fd < 0) {
            const char *msg = strerror(oerr);
            free_http_req(r);
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
            return;
        }
        r->out_fd = fd;
    }

    /* Copy null-terminated strings safely */
    char method[PSHD_MAX_METHOD_LEN + 1];
    memcpy(method, sp.method, sp.method_len);
    method[sp.method_len] = '\0';

    char *url = (char *)malloc(sp.url_len + 1);
    if (!url) { free_http_req(r); pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3); return; }
    memcpy(url, sp.url, sp.url_len);
    url[sp.url_len] = '\0';

    curl.easy_setopt(eh, C_OPT_URL, url);
    free(url);

    if (sp.flags & PSHD_HTTP_NOBODY) {
        curl.easy_setopt(eh, C_OPT_NOBODY, 1L);
        if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
            curl.easy_setopt(eh, C_OPT_CUSTOMREQUEST, method);
        }
    } else if (strcmp(method, "HEAD") == 0) {
        curl.easy_setopt(eh, C_OPT_NOBODY, 1L);
    } else {
        curl.easy_setopt(eh, C_OPT_CUSTOMREQUEST, method);
    }
    curl.easy_setopt(eh, C_OPT_NOSIGNAL, 1L);
    curl.easy_setopt(eh, C_OPT_ERRORBUFFER, r->errbuf);
    curl.easy_setopt(eh, C_OPT_WRITEFUNCTION, cb_write);
    curl.easy_setopt(eh, C_OPT_WRITEDATA, r);
    curl.easy_setopt(eh, C_OPT_HEADERFUNCTION, cb_header);
    curl.easy_setopt(eh, C_OPT_HEADERDATA, r);
    curl.easy_setopt(eh, C_OPT_ACCEPT_ENCODING, "");

    if (sp.timeout_ms > 0) curl.easy_setopt(eh, C_OPT_TIMEOUT_MS, (long)sp.timeout_ms);
    if (sp.connect_timeout_ms > 0) curl.easy_setopt(eh, C_OPT_CONNECTTIMEOUT_MS, (long)sp.connect_timeout_ms);
    if (sp.flags & PSHD_HTTP_FOLLOW_REDIR) curl.easy_setopt(eh, C_OPT_FOLLOWLOCATION, 1L);
    if (sp.flags & PSHD_HTTP_INSECURE_TLS) {
        curl.easy_setopt(eh, C_OPT_SSL_VERIFYPEER, 0L);
        curl.easy_setopt(eh, C_OPT_SSL_VERIFYHOST, 0L);
    }
    if (sp.cainfo_len > 0) {
        char *ca = (char *)malloc(sp.cainfo_len + 1);
        if (ca) {
            memcpy(ca, sp.cainfo, sp.cainfo_len);
            ca[sp.cainfo_len] = '\0';
            curl.easy_setopt(eh, C_OPT_CAINFO, ca);
            free(ca);
        }
    }
    if (sp.unix_sock_len > 0) {
        char us[PSHD_MAX_SOCK_PATH + 1];
        memcpy(us, sp.unix_sock, sp.unix_sock_len);
        us[sp.unix_sock_len] = '\0';
        curl.easy_setopt(eh, C_OPT_UNIX_SOCKET_PATH, us);
    }

    for (uint32_t i = 0; i < sp.hdr_count; i++) {
        char *h = (char *)malloc(sp.hdr_lens[i] + 1);
        if (!h) { free_http_req(r); pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3); return; }
        memcpy(h, sp.hdr_ptrs[i], sp.hdr_lens[i]);
        h[sp.hdr_lens[i]] = '\0';
        struct curl_slist_s *next = curl.slist_append(r->req_hdrs, h);
        pshd_secure_wipe(h, sp.hdr_lens[i]);
        free(h);
        if (!next) { free_http_req(r); pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3); return; }
        r->req_hdrs = next;
    }
    if (r->req_hdrs) curl.easy_setopt(eh, C_OPT_HTTPHEADER, r->req_hdrs);

    if (r->in_fd < 0 && sp.body_len > 0) {
        r->req_body = (uint8_t *)malloc(sp.body_len);
        if (!r->req_body) { free_http_req(r); pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3); return; }
        memcpy(r->req_body, sp.body, sp.body_len);
        r->req_body_len = sp.body_len;
        curl.easy_setopt(eh, C_OPT_POSTFIELDS, r->req_body);
        curl.easy_setopt(eh, C_OPT_POSTFIELDSIZE_LARGE, (long long)sp.body_len);
    }

    if (curl.multi_add_handle(curl.multi, eh) != 0) {
        free_http_req(r);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "curl_multi_add_handle failed", 28);
        return;
    }

    uint8_t ack[4];
    pshd_put_u32(ack, r->id);
    pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);

    /* Kick off transfer immediately */
    int running = 0;
    curl.multi_socket_action(curl.multi, C_SOCKET_TIMEOUT, 0, &running);
    drain_curl_completions();
}

int pshd_http_cancel(int ci, uint32_t id) {
    for (int i = 0; i < PSHD_MAX_HTTP; i++) {
        if (hreqs[i].active && hreqs[i].id == id && hreqs[i].owner == ci) {
            emit_http_done(&hreqs[i], 0, PSHD_DONE_CANCELLED, "");
            return 1;
        }
    }
    return 0;
}

int pshd_http_add_credits(int ci, uint32_t id, uint32_t add) {
    for (int i = 0; i < PSHD_MAX_HTTP; i++) {
        http_req_t *r = &hreqs[i];
        if (r->active && r->id == id && r->owner == ci) {
            uint64_t next = (uint64_t)r->credits + (uint64_t)add;
            r->credits = next > PSHD_MAX_CAPTURE ? PSHD_MAX_CAPTURE : (uint32_t)next;
            if (r->flags & PSHD_HTTP_STREAM_LINES) flush_http_lines(r, 0);
            else if (r->flags & PSHD_HTTP_STREAM_CHUNKS) flush_http_chunks(r, 0);
            if (r->paused && r->credits > 0 &&
                (!(r->flags & PSHD_HTTP_STREAM_CHUNKS) || r->buf_len == 0) &&
                r->easy) {
                r->paused = 0;
                curl.easy_pause(r->easy, C_PAUSE_CONT);
                int running = 0;
                curl.multi_socket_action(curl.multi, C_SOCKET_TIMEOUT, 0, &running);
                drain_curl_completions();
            }
            return 1;
        }
    }
    return 0;
}

void pshd_http_close_client(int ci) {
    for (int i = 0; i < PSHD_MAX_HTTP; i++) {
        if (hreqs[i].active && hreqs[i].owner == ci) {
            free_http_req(&hreqs[i]);
        }
    }
}

void pshd_http_teardown_all(void) {
    for (int i = 0; i < PSHD_MAX_HTTP; i++) {
        if (hreqs[i].active) free_http_req(&hreqs[i]);
    }
    if (curl.loaded) {
        if (curl.multi) curl.multi_cleanup(curl.multi);
        if (curl.global_cleanup) curl.global_cleanup();
        if (curl.dl) dlclose(curl.dl);
        memset(&curl, 0, sizeof(curl));
    }
}

int pshd_http_active_count(void) {
    int c = 0;
    for (int i = 0; i < PSHD_MAX_HTTP; i++) if (hreqs[i].active) c++;
    return c;
}

int pshd_http_next_timeout_ms(int64_t now) {
    if (!curl.loaded || curl_timer_at_ms == 0) return -1;
    int64_t d = curl_timer_at_ms - now;
    return d < 0 ? 0 : (int)d;
}

int pshd_http_fill_poll(struct pollfd *pfds, int *tags, int max_n) {
    if (!curl.loaded) return 0;
    int n = 0;
    for (int i = 0; i < MAX_CURL_SOCKS && n < max_n; i++) {
        if (!csocks[i].active || csocks[i].fd < 0) continue;
        short ev = 0;
        if (csocks[i].what == C_POLL_IN || csocks[i].what == C_POLL_INOUT) ev |= POLLIN;
        if (csocks[i].what == C_POLL_OUT || csocks[i].what == C_POLL_INOUT) ev |= POLLOUT;
        if (!ev) continue;
        pfds[n].fd = csocks[i].fd;
        pfds[n].events = ev;
        pfds[n].revents = 0;
        tags[n] = csocks[i].fd;
        n++;
    }
    return n;
}

void pshd_http_handle_poll(const struct pollfd *pfds, const int *tags, int n, int64_t now) {
    if (!curl.loaded) return;
    int running = 0;
    for (int k = 0; k < n; k++) {
        short rev = pfds[k].revents;
        if (!rev) continue;
        int ev_bitmask = 0;
        if (rev & (POLLIN | POLLHUP)) ev_bitmask |= C_CSELECT_IN;
        if (rev & POLLOUT) ev_bitmask |= C_CSELECT_OUT;
        if (rev & POLLERR) ev_bitmask |= C_CSELECT_ERR;
        curl.multi_socket_action(curl.multi, tags[k], ev_bitmask, &running);
    }
    if (curl_timer_at_ms > 0 && now >= curl_timer_at_ms) {
        curl_timer_at_ms = 0;
        curl.multi_socket_action(curl.multi, C_SOCKET_TIMEOUT, 0, &running);
    }
    drain_curl_completions();
}
