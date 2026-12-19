/*
 * pshd_http.c — Lazy-dlopen libcurl async HTTP/SSE & WebSocket engine on pshd_io (epoll/poll).
 *
 * Key properties:
 * - Zero link-time libcurl dependency and 0 bytes PSS overhead if unused.
 * - Dynamic pointer tables (up to 256 concurrent HTTP + 256 concurrent WebSocket
 *   connections) with 0 bytes allocated when idle and 100% pointer stability.
 * - Direct epoll/poll registration inside libcurl's CURLMOPT_SOCKETFUNCTION.
 * - Full async WebSockets via CURLOPT_CONNECT_ONLY=2L + curl_ws_recv/curl_ws_send
 *   (ws://, wss:// with --cacert, --unix-socket, auto-PONG, fragment reassembly,
 *   non-blocking send queue, credit backpressure, and RFC 6455 close codes).
 * - Credential hygiene: headers & request bodies wiped via pshd_secure_wipe().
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

/* Frozen libcurl ABI constants (verified against libcurl 8.23.0). */
#define C_GLOBAL_DEFAULT          3L
#define C_OPT_URL                 10002
#define C_OPT_PROXY               10004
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
#define C_OPT_CONNECT_ONLY        141
#define C_OPT_TIMEOUT_MS          155
#define C_OPT_CONNECTTIMEOUT_MS   156
#define C_OPT_NOSIGNAL            99
#define C_OPT_FOLLOWLOCATION      52
#define C_OPT_SSL_VERIFYPEER      64
#define C_OPT_SSL_VERIFYHOST      81
#define C_OPT_CAINFO              10065
#define C_OPT_NOPROXY             10177
#define C_OPT_UNIX_SOCKET_PATH    10231
#define C_OPT_ERRORBUFFER         10010
#define C_OPT_ACCEPT_ENCODING     10102
#define C_OPT_PRIVATE             10103
#define C_INFO_PRIVATE            1048597
#define C_INFO_RESPONSE_CODE      2097154
#define C_INFO_ACTIVESOCKET       5242924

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
#define C_ERR_AGAIN               81
#define C_WRITEFUNC_PAUSE         0x10000001UL
#define C_PAUSE_CONT              0

/* libcurl WebSocket flags (verified against <curl/websockets.h>) */
#define C_WS_TEXT                 1u
#define C_WS_BINARY               2u
#define C_WS_CONT                 4u
#define C_WS_CLOSE                8u
#define C_WS_PING                 16u
#define C_WS_PONG                 64u

#define MAX_RESP_HDRS             (32u * 1024u)
#define MAX_WS_QUEUE_BYTES        (2u * 1024u * 1024u)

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
struct curl_ws_frame_s {
    int age;
    int flags;
    long long offset;
    long long bytesleft;
    size_t len;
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
typedef int (*fn_ws_recv)(CURL_h *, void *, size_t, size_t *, const struct curl_ws_frame_s **);
typedef int (*fn_ws_send)(CURL_h *, const void *, size_t, size_t *, long long, unsigned int);

typedef struct {
    void *dl;
    int loaded;
    int load_failed;
    int has_ws;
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
    fn_ws_recv             ws_recv;
    fn_ws_send             ws_send;
} curl_api_t;

typedef struct {
    int slot;
    int owner;
    uint32_t id;
    uint32_t flags;
    uint32_t max_bytes;
    CURL_h *easy;
    struct curl_slist_s *req_hdrs;
    uint8_t *req_body;
    size_t req_body_len;
    char errbuf[256];

    uint8_t *resp_hdrs;
    size_t resp_hdrs_len;
    size_t resp_hdrs_cap;
    int head_emitted;

    uint8_t *buf;
    size_t buf_len;
    size_t buf_cap;
    uint64_t total_bytes;
    uint64_t delivered_bytes;
    int truncated;

    int in_fd;
    int out_fd;
    int file_err;

    uint32_t credits;
    int paused;

    /* Native SSE coalescing state (PSHD_HTTP_SSE) */
    char sse_event[256];
    char sse_id[512];
    int32_t sse_retry;
    uint8_t *sse_data;
    size_t sse_data_len;
    size_t sse_data_cap;
    int sse_has_data;

    int curl_done;
    uint32_t done_status;
    uint32_t done_flags;
    char done_err[256];
} http_req_t;

typedef struct ws_frame_node {
    uint8_t *data;
    size_t len;
    size_t sent;
    unsigned int cflags;
    struct ws_frame_node *next;
} ws_frame_node_t;

typedef struct {
    int slot;
    int owner;
    uint32_t id;
    uint32_t max_bytes;
    CURL_h *easy;
    struct curl_slist_s *req_hdrs;
    char errbuf[256];
    int connecting; /* 1 while handshake in progress */
    int in_multi;   /* 1 while easy handle is attached to curl.multi */
    int fd;         /* live socket FD once connected */

    /* Inbound message assembly */
    uint8_t *in_buf;
    size_t in_len;
    size_t in_cap;
    uint32_t in_type_flags;
    int in_truncated;
    uint32_t credits;

    /* Outbound non-blocking frame queue */
    ws_frame_node_t *qhead;
    ws_frame_node_t *qtail;
    size_t qbytes;
} ws_conn_t;

static curl_api_t curl;
static http_req_t **hreqs = NULL;
static int hreqs_cap = 0;
static int hreqs_count = 0;

static ws_conn_t **wsconns = NULL;
static int wsconns_cap = 0;
static int wsconns_count = 0;

static int64_t curl_timer_at_ms = 0;

/* --- curl_multi callbacks directly wired to pshd_io (epoll/poll) --- */

static int cb_socket(CURL_h *easy, int s, int what, void *userp, void *socketp) {
    (void)easy; (void)userp; (void)socketp;
    if (what == C_POLL_REMOVE) {
        pshd_io_del(s);
        return 0;
    }
    uint32_t mask = 0;
    if (what == C_POLL_IN || what == C_POLL_INOUT) mask |= PSHD_IO_IN;
    if (what == C_POLL_OUT || what == C_POLL_INOUT) mask |= PSHD_IO_OUT;
    pshd_io_set(s, mask, PSHD_IO_HTTP, (uint32_t)s);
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

    /* Optional WebSocket API (libcurl >= 7.86+) */
    *(void **)(&curl.ws_recv) = dlsym(curl.dl, "curl_ws_recv");
    *(void **)(&curl.ws_send) = dlsym(curl.dl, "curl_ws_send");
    if (curl.ws_recv && curl.ws_send) {
        curl.has_ws = 1;
        pshd_set_cap_bit(PSHD_CAP_WS);
    }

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

/* --- HTTP table helpers --- */

static int alloc_http_slot(void) {
    for (int i = 0; i < hreqs_cap; i++) {
        if (!hreqs[i]) return i;
    }
    if (hreqs_cap >= PSHD_MAX_HTTP) return -1;
    int nc = hreqs_cap ? hreqs_cap * 2 : 8;
    if (nc > PSHD_MAX_HTTP) nc = PSHD_MAX_HTTP;
    http_req_t **arr = (http_req_t **)realloc(hreqs, (size_t)nc * sizeof(*arr));
    if (!arr) return -1;
    memset(arr + hreqs_cap, 0, (size_t)(nc - hreqs_cap) * sizeof(*arr));
    int idx = hreqs_cap;
    hreqs = arr;
    hreqs_cap = nc;
    return idx;
}

static void detach_http_curl(http_req_t *r) {
    if (!r) return;
    if (r->easy) {
        curl.multi_remove_handle(curl.multi, r->easy);
        curl.easy_cleanup(r->easy);
        r->easy = NULL;
    }
    if (r->req_hdrs) {
        wipe_and_free_slist(r->req_hdrs);
        r->req_hdrs = NULL;
    }
    if (r->req_body) {
        pshd_secure_wipe(r->req_body, r->req_body_len);
        free(r->req_body);
        r->req_body = NULL;
        r->req_body_len = 0;
    }
    if (r->in_fd >= 0) {
        close(r->in_fd);
        r->in_fd = -1;
    }
    if (r->out_fd >= 0) {
        close(r->out_fd);
        r->out_fd = -1;
    }
    r->paused = 0;
}

static void free_http_req(http_req_t *r) {
    if (!r) return;
    int slot = r->slot;
    if (slot >= 0 && slot < hreqs_cap && hreqs[slot] == r) {
        hreqs[slot] = NULL;
        if (hreqs_count > 0) hreqs_count--;
    }
    detach_http_curl(r);
    free(r->resp_hdrs);
    free(r->buf);
    free(r->sse_data);
    free(r);
}

/* --- WebSocket table & I/O helpers --- */

static int alloc_ws_slot(void) {
    for (int i = 0; i < wsconns_cap; i++) {
        if (!wsconns[i]) return i;
    }
    if (wsconns_cap >= PSHD_MAX_WS) return -1;
    int nc = wsconns_cap ? wsconns_cap * 2 : 8;
    if (nc > PSHD_MAX_WS) nc = PSHD_MAX_WS;
    ws_conn_t **arr = (ws_conn_t **)realloc(wsconns, (size_t)nc * sizeof(*arr));
    if (!arr) return -1;
    memset(arr + wsconns_cap, 0, (size_t)(nc - wsconns_cap) * sizeof(*arr));
    int idx = wsconns_cap;
    wsconns = arr;
    wsconns_cap = nc;
    return idx;
}

static void ws_sync_io(ws_conn_t *ws) {
    if (!ws || ws->connecting || ws->fd < 0) return;
    uint32_t mask = 0;
    if (ws->credits > 0) mask |= PSHD_IO_IN;
    if (ws->qhead) mask |= PSHD_IO_OUT;
    pshd_io_set(ws->fd, mask, PSHD_IO_WS, (uint32_t)ws->slot);
}

static void ws_queue_free(ws_conn_t *ws) {
    while (ws->qhead) {
        ws_frame_node_t *n = ws->qhead;
        ws->qhead = n->next;
        free(n->data);
        free(n);
    }
    ws->qtail = NULL;
    ws->qbytes = 0;
}

static int ws_queue_push(ws_conn_t *ws, unsigned int cflags, const uint8_t *data, size_t len) {
    if (ws->qbytes + len > MAX_WS_QUEUE_BYTES) return -1;
    ws_frame_node_t *n = (ws_frame_node_t *)calloc(1, sizeof(*n));
    if (!n) return -1;
    if (len > 0) {
        n->data = (uint8_t *)malloc(len);
        if (!n->data) { free(n); return -1; }
        memcpy(n->data, data, len);
    }
    n->len = len;
    n->cflags = cflags;
    if (ws->qtail) ws->qtail->next = n;
    else ws->qhead = n;
    ws->qtail = n;
    ws->qbytes += len;
    return 0;
}

static void free_ws_conn(ws_conn_t *ws, int notify_closed, uint32_t close_code, const char *err) {
    if (!ws) return;
    int slot = ws->slot;
    if (slot >= 0 && slot < wsconns_cap && wsconns[slot] == ws) {
        wsconns[slot] = NULL;
        if (wsconns_count > 0) wsconns_count--;
    }
    if (notify_closed && pshd_client_active(ws->owner)) {
        size_t elen = err ? strlen(err) : 0;
        uint8_t hdr[12];
        pshd_put_u32(hdr + 0, ws->id);
        pshd_put_u32(hdr + 4, close_code);
        pshd_put_u32(hdr + 8, (uint32_t)elen);
        struct iovec iov[2];
        iov[0].iov_base = hdr; iov[0].iov_len = sizeof(hdr);
        int n = 1;
        if (elen > 0) { iov[1].iov_base = (void *)err; iov[1].iov_len = elen; n = 2; }
        pshd_client_push_framev(ws->owner, PSHD_MSG_WS_CLOSED, ws->id, iov, n);
    }
    if (ws->fd >= 0) pshd_io_del(ws->fd);
    if (ws->easy) {
        if (ws->in_multi) curl.multi_remove_handle(curl.multi, ws->easy);
        curl.easy_cleanup(ws->easy);
    }
    if (ws->req_hdrs) wipe_and_free_slist(ws->req_hdrs);
    ws_queue_free(ws);
    free(ws->in_buf);
    free(ws);
}

static void emit_ws_msg(ws_conn_t *ws, uint32_t wflags, const uint8_t *data, size_t len) {
    if (!pshd_client_active(ws->owner)) return;
    uint8_t hdr[12];
    pshd_put_u32(hdr + 0, ws->id);
    pshd_put_u32(hdr + 4, wflags);
    pshd_put_u32(hdr + 8, (uint32_t)len);
    struct iovec iov[2];
    iov[0].iov_base = hdr; iov[0].iov_len = sizeof(hdr);
    int n = 1;
    if (len > 0 && data) { iov[1].iov_base = (void *)data; iov[1].iov_len = len; n = 2; }
    if (pshd_client_push_framev(ws->owner, PSHD_MSG_WS_MSG, ws->id, iov, n) == 0) {
        ws->credits = (len >= ws->credits) ? 0 : (ws->credits - (uint32_t)len);
    }
}

/* Returns 1 if ws was freed */
static int ws_flush_outq(ws_conn_t *ws) {
    if (!ws || ws->connecting || !ws->easy) return 0;
    while (ws->qhead) {
        ws_frame_node_t *n = ws->qhead;
        size_t sent = 0;
        const uint8_t *ptr = n->data ? (n->data + n->sent) : (const uint8_t *)"";
        size_t rem = n->len - n->sent;
        int rc = curl.ws_send(ws->easy, ptr, rem, &sent, 0, n->cflags);
        if (rc == C_ERR_AGAIN) {
            ws_sync_io(ws);
            return 0;
        }
        if (rc != 0) {
            free_ws_conn(ws, 1, 1006u, curl.easy_strerror(rc));
            return 1;
        }
        n->sent += sent;
        if (sent <= ws->qbytes) ws->qbytes -= sent;
        else ws->qbytes = 0;
        if (n->sent >= n->len) {
            ws->qhead = n->next;
            if (!ws->qhead) ws->qtail = NULL;
            free(n->data);
            free(n);
        } else {
            ws_sync_io(ws);
            return 0;
        }
    }
    ws_sync_io(ws);
    return 0;
}

static void ws_drain_read(ws_conn_t *ws) {
    uint8_t tmp[32768];
    while (ws->credits > 0) {
        size_t rlen = 0;
        const struct curl_ws_frame_s *meta = NULL;
        int rc = curl.ws_recv(ws->easy, tmp, sizeof(tmp), &rlen, &meta);
        if (rc == C_ERR_AGAIN) {
            ws_sync_io(ws);
            return;
        }
        if (rc != 0) {
            free_ws_conn(ws, 1, 1006u, curl.easy_strerror(rc));
            return;
        }
        if (!meta) {
            free_ws_conn(ws, 1, 1000u, "");
            return;
        }
        unsigned int fl = (unsigned int)meta->flags;
        if (fl & C_WS_CLOSE) {
            uint32_t code = 1000u;
            if (rlen >= 2) code = (uint32_t)pshd_get_u16(tmp);
            /* Best-effort RFC 6455 reciprocal close frame */
            size_t dummy = 0;
            uint8_t cbuf[2];
            pshd_put_u16(cbuf, (uint16_t)code);
            curl.ws_send(ws->easy, cbuf, 2, &dummy, 0, C_WS_CLOSE);
            free_ws_conn(ws, 1, code, "");
            return;
        }
        if (fl & C_WS_PING) {
            /* Auto-reply PONG with identical payload */
            if (ws_queue_push(ws, C_WS_PONG, tmp, rlen) == 0) {
                if (ws_flush_outq(ws)) return;
            }
            continue;
        }
        if (fl & C_WS_PONG) {
            emit_ws_msg(ws, PSHD_WS_PONG, tmp, rlen);
            continue;
        }

        /* Text / Binary / Continuation message assembly */
        if (ws->in_len == 0 && !ws->in_truncated) {
            ws->in_type_flags = (fl & C_WS_BINARY) ? PSHD_WS_BINARY : PSHD_WS_TEXT;
        }
        if (rlen > 0 && ws->in_len < ws->max_bytes) {
            size_t take = rlen;
            if (ws->in_len + take > ws->max_bytes) {
                take = ws->max_bytes - ws->in_len;
                ws->in_truncated = 1;
            }
            if (ws->in_len + take > ws->in_cap) {
                size_t nc = ws->in_cap ? ws->in_cap * 2 : 2048;
                while (nc < ws->in_len + take) nc *= 2;
                if (nc > ws->max_bytes) nc = ws->max_bytes;
                uint8_t *nb = (uint8_t *)realloc(ws->in_buf, nc);
                if (!nb) { free_ws_conn(ws, 1, 1011u, "oom"); return; }
                ws->in_buf = nb;
                ws->in_cap = nc;
            }
            memcpy(ws->in_buf + ws->in_len, tmp, take);
            ws->in_len += take;
        } else if (rlen > 0) {
            ws->in_truncated = 1;
        }

        /* Emit once the final fragment has no bytesleft */
        if (meta->bytesleft == 0 && !(fl & C_WS_CONT)) {
            uint32_t wf = ws->in_type_flags | (ws->in_truncated ? PSHD_WS_TRUNCATED : 0u);
            emit_ws_msg(ws, wf, ws->in_buf, ws->in_len);
            ws->in_len = 0;
            ws->in_truncated = 0;
            ws->in_type_flags = 0;
            if (ws->in_cap > 65536u) {
                free(ws->in_buf);
                ws->in_buf = NULL;
                ws->in_cap = 0;
            }
        }
    }
    ws_sync_io(ws);
}

/* --- HTTP streaming & completion --- */

static int is_streaming(const http_req_t *r) {
    return (r->flags & (PSHD_HTTP_STREAM_CHUNKS | PSHD_HTTP_STREAM_LINES | PSHD_HTTP_SSE)) != 0;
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

#define PSHD_MAX_HTTP_DATA (PSHD_MAX_FRAME - 8u)

static size_t http_max_frame_chunk(const http_req_t *r) {
    size_t lim = r->max_bytes;
    if (lim == 0 || lim > PSHD_MAX_HTTP_DATA) lim = PSHD_MAX_HTTP_DATA;
    return lim;
}

static int http_can_unpause(const http_req_t *r) {
    if (!r || r->curl_done || !r->paused || !r->easy || r->credits == 0) return 0;
    if (r->flags & PSHD_HTTP_STREAM_CHUNKS) return r->buf_len == 0;
    if (r->flags & (PSHD_HTTP_STREAM_LINES | PSHD_HTTP_SSE)) {
        size_t max_chunk = http_max_frame_chunk(r);
        return r->buf_len < max_chunk && r->buf_len < r->credits;
    }
    return 1;
}

static int emit_http_data(http_req_t *r, const uint8_t *data, size_t len) {
    if (len == 0) return 0;
    if (!pshd_client_active(r->owner) || len > PSHD_MAX_HTTP_DATA) return -1;
    uint8_t hdr[8];
    pshd_put_u32(hdr + 0, r->id);
    pshd_put_u32(hdr + 4, (uint32_t)len);
    struct iovec iov[2] = {
        { hdr, sizeof(hdr) },
        { (void *)data, len },
    };
    if (pshd_client_push_framev(r->owner, PSHD_MSG_HTTP_DATA, r->id, iov, 2) < 0)
        return -1;
    r->credits = (len >= r->credits) ? 0 : (r->credits - (uint32_t)len);
    r->delivered_bytes += (uint64_t)len;
    return 0;
}

static int flush_http_chunks(http_req_t *r, int force_flush) {
    size_t max_chunk = http_max_frame_chunk(r);
    size_t off = 0;
    int rc = 0;
    while (off < r->buf_len && (r->credits > 0 || force_flush)) {
        size_t take = r->buf_len - off;
        if (take > max_chunk) take = max_chunk;
        if (!force_flush && take > r->credits) take = r->credits;
        if (take == 0) break;
        if (emit_http_data(r, r->buf + off, take) < 0) { rc = -1; break; }
        off += take;
    }
    if (off > 0) {
        if (off < r->buf_len) memmove(r->buf, r->buf + off, r->buf_len - off);
        r->buf_len -= off;
    }
    return rc;
}

static int emit_http_sse(http_req_t *r) {
    if (!pshd_client_active(r->owner)) return -1;
    size_t ev_len = strlen(r->sse_event);
    size_t id_len = strlen(r->sse_id);
    size_t dlen   = r->sse_data_len;
    if (20u + ev_len + id_len + dlen > PSHD_MAX_FRAME) {
        dlen = PSHD_MAX_FRAME - (20u + ev_len + id_len);
    }
    uint8_t h1[12], h2[4], h3[4];
    pshd_put_u32(h1 + 0, r->id);
    pshd_put_u32(h1 + 4, (uint32_t)r->sse_retry);
    pshd_put_u32(h1 + 8, (uint32_t)ev_len);
    pshd_put_u32(h2 + 0, (uint32_t)id_len);
    pshd_put_u32(h3 + 0, (uint32_t)dlen);

    struct iovec iov[6];
    int n = 0;
    iov[n].iov_base = h1; iov[n].iov_len = sizeof(h1); n++;
    if (ev_len > 0) { iov[n].iov_base = r->sse_event; iov[n].iov_len = ev_len; n++; }
    iov[n].iov_base = h2; iov[n].iov_len = sizeof(h2); n++;
    if (id_len > 0) { iov[n].iov_base = r->sse_id; iov[n].iov_len = id_len; n++; }
    iov[n].iov_base = h3; iov[n].iov_len = sizeof(h3); n++;
    if (dlen > 0 && r->sse_data) { iov[n].iov_base = r->sse_data; iov[n].iov_len = dlen; n++; }

    if (pshd_client_push_framev(r->owner, PSHD_MSG_HTTP_SSE, r->id, iov, n) < 0)
        return -1;
    size_t cost = dlen ? dlen : 1u;
    r->credits = (cost >= r->credits) ? 0 : (r->credits - (uint32_t)cost);
    r->delivered_bytes += (uint64_t)dlen;
    return 0;
}

static void sse_append_data(http_req_t *r, const uint8_t *val, size_t vlen) {
    size_t max_d = http_max_frame_chunk(r);
    if (max_d > PSHD_MAX_FRAME - 1024u) max_d = PSHD_MAX_FRAME - 1024u;
    size_t add = (r->sse_has_data ? 1u : 0u) + vlen;
    if (r->sse_data_len >= max_d) {
        r->sse_has_data = 1;
        return;
    }
    if (r->sse_data_len + add > max_d) {
        size_t avail = max_d - r->sse_data_len;
        if (r->sse_has_data) {
            if (avail == 0) return;
            vlen = avail - 1u;
            add = avail;
        } else {
            vlen = avail;
            add = avail;
        }
    }
    if (r->sse_data_len + add > r->sse_data_cap) {
        size_t nc = r->sse_data_cap ? r->sse_data_cap * 2u : 1024u;
        while (nc < r->sse_data_len + add) nc *= 2u;
        if (nc > max_d) nc = max_d;
        uint8_t *nb = (uint8_t *)realloc(r->sse_data, nc);
        if (!nb) return;
        r->sse_data = nb;
        r->sse_data_cap = nc;
    }
    if (r->sse_has_data) r->sse_data[r->sse_data_len++] = '\n';
    if (vlen > 0) {
        memcpy(r->sse_data + r->sse_data_len, val, vlen);
        r->sse_data_len += vlen;
    }
    r->sse_has_data = 1;
}

static int flush_http_sse(http_req_t *r, int force_flush) {
    size_t off = 0;
    int rc = 0;
    while (off < r->buf_len && (r->credits > 0 || force_flush)) {
        size_t rem = r->buf_len - off;
        uint8_t *cur = r->buf + off;
        uint8_t *nl = (uint8_t *)memchr(cur, '\n', rem);
        if (!nl) {
            if (!force_flush) break;
            /* EOF without trailing newline: process final line only if blank? No, wait:
             * per WHATWG SSE spec, incomplete line at EOF is not dispatched. */
            off = r->buf_len;
            break;
        }
        size_t line_len = (size_t)(nl - cur);
        size_t step = line_len + 1u;
        if (line_len > 0 && cur[line_len - 1u] == '\r') line_len--;

        /* Strip UTF-8 BOM at very start of stream if present */
        if (r->delivered_bytes == 0 && r->sse_data_len == 0 && !r->sse_has_data &&
            line_len >= 3u && cur[0] == 0xEF && cur[1] == 0xBB && cur[2] == 0xBF) {
            cur += 3u;
            line_len -= 3u;
        }

        if (line_len == 0) {
            /* Blank line: dispatch accumulated event if any data: line was seen */
            if (r->sse_has_data) {
                size_t cost = r->sse_data_len ? r->sse_data_len : 1u;
                if (!force_flush && cost > r->credits) {
                    /* Hold blank line until credits replenish */
                    break;
                }
                if (emit_http_sse(r) < 0) { rc = -1; break; }
            }
            r->sse_event[0] = '\0';
            r->sse_data_len = 0;
            r->sse_has_data = 0;
            if (r->sse_data_cap > 65536u) {
                free(r->sse_data);
                r->sse_data = NULL;
                r->sse_data_cap = 0;
            }
            off += step;
            continue;
        }

        if (cur[0] == ':') {
            /* SSE comment line */
            off += step;
            continue;
        }

        uint8_t *colon = (uint8_t *)memchr(cur, ':', line_len);
        const uint8_t *field = cur;
        size_t flen = colon ? (size_t)(colon - cur) : line_len;
        const uint8_t *val = colon ? (colon + 1u) : (cur + line_len);
        size_t vlen = colon ? (line_len - flen - 1u) : 0u;
        if (vlen > 0 && val[0] == ' ') { val++; vlen--; }

        if (flen == 4u && memcmp(field, "data", 4) == 0) {
            sse_append_data(r, val, vlen);
        } else if (flen == 5u && memcmp(field, "event", 5) == 0) {
            size_t n = vlen < sizeof(r->sse_event) - 1u ? vlen : sizeof(r->sse_event) - 1u;
            memcpy(r->sse_event, val, n);
            r->sse_event[n] = '\0';
        } else if (flen == 2u && memcmp(field, "id", 2) == 0) {
            if (!memchr(val, '\0', vlen)) {
                size_t n = vlen < sizeof(r->sse_id) - 1u ? vlen : sizeof(r->sse_id) - 1u;
                memcpy(r->sse_id, val, n);
                r->sse_id[n] = '\0';
            }
        } else if (flen == 5u && memcmp(field, "retry", 5) == 0 && vlen > 0) {
            int ok = 1;
            uint64_t ms = 0;
            for (size_t k = 0; k < vlen; k++) {
                if (val[k] < '0' || val[k] > '9') { ok = 0; break; }
                ms = ms * 10u + (uint64_t)(val[k] - '0');
                if (ms > 0x7FFFFFFFu) { ok = 0; break; }
            }
            if (ok) r->sse_retry = (int32_t)ms;
        }
        off += step;
    }

    if (off > 0) {
        if (off < r->buf_len) {
            memmove(r->buf, r->buf + off, r->buf_len - off);
            r->buf_len -= off;
        } else {
            r->buf_len = 0;
            if (r->buf_cap > 65536u) {
                free(r->buf);
                r->buf = NULL;
                r->buf_cap = 0;
            }
        }
    }
    return rc;
}

static int flush_http_lines(http_req_t *r, int force_flush) {
    size_t max_chunk = http_max_frame_chunk(r);
    size_t off = 0;
    int rc = 0;
    while (off < r->buf_len && (r->credits > 0 || force_flush)) {
        size_t rem = r->buf_len - off;
        uint8_t *cur = r->buf + off;
        uint8_t *nl = (uint8_t *)memchr(cur, '\n', rem);
        size_t emit = 0;
        if (nl) emit = (size_t)(nl - cur) + 1;
        else if (force_flush || rem >= max_chunk) emit = rem;
        else break;

        int oversized = (!nl && rem >= max_chunk) || (emit > max_chunk);
        if (oversized) {
            if (emit > max_chunk) emit = max_chunk;
            if (!force_flush && emit > r->credits) emit = r->credits;
        } else if (!force_flush && emit > r->credits) {
            break;
        }
        if (emit == 0) break;
        if (emit_http_data(r, cur, emit) < 0) { rc = -1; break; }
        off += emit;
    }
    if (off > 0) {
        if (off < r->buf_len) memmove(r->buf, r->buf + off, r->buf_len - off);
        r->buf_len -= off;
    }
    return rc;
}

static size_t cb_read_file(char *ptr, size_t size, size_t nmemb, void *userdata) {
    http_req_t *r = (http_req_t *)userdata;
    if (!r || r->in_fd < 0) return 0;
    size_t cap = size * nmemb;
    if (cap == 0) return 0;
    for (;;) {
        ssize_t n = read(r->in_fd, ptr, cap);
        if (n < 0) {
            if (errno == EINTR) continue;
            r->file_err = errno;
            return 0x10000000UL;
        }
        return (size_t)n;
    }
}

static size_t cb_header(char *ptr, size_t size, size_t nmemb, void *userdata) {
    http_req_t *r = (http_req_t *)userdata;
    size_t total = size * nmemb;
    if (!r) return 0;

    if (total >= 5 && memcmp(ptr, "HTTP/", 5) == 0) r->resp_hdrs_len = 0;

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
    if (!r) return 0;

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
        size_t max_chunk = http_max_frame_chunk(r);
        if (r->credits == 0 ||
            ((r->flags & PSHD_HTTP_STREAM_CHUNKS) && r->buf_len > 0) ||
            ((r->flags & (PSHD_HTTP_STREAM_LINES | PSHD_HTTP_SSE)) &&
             (r->buf_len >= max_chunk || r->buf_len >= r->credits))) {
            r->paused = 1;
            return C_WRITEFUNC_PAUSE;
        }
        r->total_bytes += (uint64_t)total;
        if (r->flags & (PSHD_HTTP_STREAM_LINES | PSHD_HTTP_SSE)) {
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
            if (r->flags & PSHD_HTTP_SSE) flush_http_sse(r, 0);
            else flush_http_lines(r, 0);
        } else {
            size_t off = 0;
            while (off < total && r->credits > 0) {
                size_t take = total - off;
                if (take > max_chunk) take = max_chunk;
                if (take > r->credits) take = r->credits;
                if (emit_http_data(r, (const uint8_t *)ptr + off, take) < 0) break;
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

static void try_finish_http_done(http_req_t *r) {
    if (!r) return;
    if (!pshd_client_active(r->owner)) {
        free_http_req(r);
        return;
    }
    if (is_streaming(r) && !(r->done_flags & PSHD_DONE_CANCELLED) && r->buf_len > 0) {
        if (r->flags & PSHD_HTTP_SSE) flush_http_sse(r, 1);
        else if (r->flags & PSHD_HTTP_STREAM_LINES) flush_http_lines(r, 1);
        else flush_http_chunks(r, 1);
        if (r->buf_len > 0) return; /* Defer http_done until client outq drains. */
    }
    if (is_streaming(r) && !(r->flags & PSHD_HTTP_SSE) &&
        !(r->done_flags & (PSHD_DONE_CANCELLED | PSHD_DONE_HTTP_ERR | PSHD_DONE_TIMED_OUT)) &&
        r->delivered_bytes != r->total_bytes) {
        r->done_flags |= PSHD_DONE_HTTP_ERR;
        snprintf(r->done_err, sizeof(r->done_err), "incomplete streaming delivery");
    }

    size_t blen = 0;
    const uint8_t *bptr = NULL;
    if (!is_streaming(r) && !(r->done_flags & PSHD_DONE_CANCELLED) && r->buf_len > 0) {
        blen = r->truncated ? pshd_trim_head_safe(r->buf, r->buf_len) : r->buf_len;
        bptr = r->buf;
    }
    size_t hlen = r->resp_hdrs_len;
    size_t elen = strlen(r->done_err);

    int body_memfd = -1;
    uint32_t dflags = r->done_flags;
    size_t overhead = 32u + hlen + elen;
    if (blen > 0 && bptr && overhead + blen > PSHD_MAX_FRAME) {
        if (pshd_has_cap(PSHD_CAP_MEMFD)) {
            body_memfd = pshd_create_memfd(bptr, blen);
            if (body_memfd >= 0) {
                dflags |= PSHD_DONE_MEMFD;
            }
        }
        if (body_memfd < 0) {
            blen = (PSHD_MAX_FRAME > overhead) ? (PSHD_MAX_FRAME - overhead) : 0u;
            dflags |= PSHD_DONE_TRUNCATED;
        }
    }

    uint8_t h1[24], h2[4], h3[4];
    pshd_put_u32(h1 + 0, r->id);
    pshd_put_u32(h1 + 4, r->done_status);
    pshd_put_u32(h1 + 8, dflags);
    pshd_put_u64(h1 + 12, r->total_bytes);
    pshd_put_u32(h1 + 20, (uint32_t)blen);
    pshd_put_u32(h2 + 0, (uint32_t)hlen);
    pshd_put_u32(h3 + 0, (uint32_t)elen);

    struct iovec iov[6];
    int n = 0;
    iov[n].iov_base = h1; iov[n].iov_len = sizeof(h1); n++;
    if (body_memfd < 0 && blen > 0 && bptr) { iov[n].iov_base = (void *)bptr; iov[n].iov_len = blen; n++; }
    iov[n].iov_base = h2; iov[n].iov_len = sizeof(h2); n++;
    if (hlen > 0 && r->resp_hdrs) { iov[n].iov_base = r->resp_hdrs; iov[n].iov_len = hlen; n++; }
    iov[n].iov_base = h3; iov[n].iov_len = sizeof(h3); n++;
    if (elen > 0) { iov[n].iov_base = (void *)r->done_err; iov[n].iov_len = elen; n++; }
    if (pshd_client_push_framev_fd(r->owner, PSHD_MSG_HTTP_DONE, r->id, iov, n, body_memfd) < 0)
        return; /* Defer http_done until client outq drains. */
    free_http_req(r);
}

static void emit_http_done(http_req_t *r, uint32_t status_code, uint32_t dflags, const char *err) {
    int had_out_fd = (r->out_fd >= 0);
    detach_http_curl(r);
    r->curl_done = 1;
    r->done_status = status_code;
    r->done_flags = dflags;
    snprintf(r->done_err, sizeof(r->done_err), "%s", err ? err : "");
    if ((dflags & PSHD_DONE_CANCELLED) || had_out_fd) {
        r->buf_len = 0;
    }
    try_finish_http_done(r);
}

static void drain_curl_completions(void) {
    if (!curl.loaded) return;
    int msgs = 0;
    struct curl_msg_s *m;
    while ((m = curl.multi_info_read(curl.multi, &msgs)) != NULL) {
        if (m->msg != C_MSG_DONE) continue;

        /* O(1) completion lookup via CURLOPT_PRIVATE (LSB 0 = http_req_t, LSB 1 = ws_conn_t) */
        void *priv = NULL;
        curl.easy_getinfo(m->easy_handle, C_INFO_PRIVATE, &priv);
        uintptr_t pval = (uintptr_t)priv;

        http_req_t *r = NULL;
        ws_conn_t *ws = NULL;
        if (pval != 0) {
            if (pval & 1u) {
                ws_conn_t *cand = (ws_conn_t *)(pval & ~(uintptr_t)1u);
                if (cand->slot >= 0 && cand->slot < wsconns_cap &&
                    wsconns[cand->slot] == cand && cand->connecting &&
                    cand->easy == m->easy_handle) {
                    ws = cand;
                }
            } else {
                http_req_t *cand = (http_req_t *)pval;
                if (cand->slot >= 0 && cand->slot < hreqs_cap &&
                    hreqs[cand->slot] == cand && cand->easy == m->easy_handle) {
                    r = cand;
                }
            }
        }
        if (r) {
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
            continue;
        }
        if (ws) {
            int res = m->data.result;
            ws->connecting = 0;
            /* Wipe handshake headers (e.g. Authorization) immediately after upgrade */
            if (ws->req_hdrs) { wipe_and_free_slist(ws->req_hdrs); ws->req_hdrs = NULL; }
            if (res != 0) {
                const char *err = ws->errbuf[0] ? ws->errbuf : curl.easy_strerror(res);
                free_ws_conn(ws, 1, 1006u, err);
                continue;
            }
            int sfd = -1;
            curl.easy_getinfo(ws->easy, C_INFO_ACTIVESOCKET, &sfd);
            /* Keep ws->easy attached to curl.multi: libcurl owns the CONNECT_ONLY=2L
             * connection in the multi handle's connection cache until cleanup. */
            if (sfd < 0) {
                free_ws_conn(ws, 1, 1006u, "no active websocket fd");
                continue;
            }
            ws->fd = sfd;
            pshd_set_nonblock(ws->fd);
            uint8_t msg[4];
            pshd_put_u32(msg, ws->id);
            pshd_client_push_frame(ws->owner, PSHD_MSG_WS_OPENED, ws->id, msg, 4);
            ws_sync_io(ws);
            if (ws->qhead) {
                if (ws_flush_outq(ws)) continue;
            }
            /* Drain any frame bytes already piggybacked with the 101 response */
            ws_drain_read(ws);
        }
    }
}

void pshd_http_init(void) {
}

static int apply_common_tls_and_headers(CURL_h *eh, const pshd_http_spec_t *sp,
                                        struct curl_slist_s **out_hdrs) {
    char *url = (char *)malloc(sp->url_len + 1);
    if (!url) return -1;
    memcpy(url, sp->url, sp->url_len);
    url[sp->url_len] = '\0';
    curl.easy_setopt(eh, C_OPT_URL, url);
    free(url);

    curl.easy_setopt(eh, C_OPT_NOSIGNAL, 1L);
    if (sp->flags & PSHD_HTTP_INSECURE_TLS) {
        curl.easy_setopt(eh, C_OPT_SSL_VERIFYPEER, 0L);
        curl.easy_setopt(eh, C_OPT_SSL_VERIFYHOST, 0L);
    }
    if (sp->cainfo_len > 0) {
        char *ca = (char *)malloc(sp->cainfo_len + 1);
        if (!ca) return -1;
        memcpy(ca, sp->cainfo, sp->cainfo_len);
        ca[sp->cainfo_len] = '\0';
        curl.easy_setopt(eh, C_OPT_CAINFO, ca);
        free(ca);
    }
    if (sp->unix_sock_len > 0) {
        char us[PSHD_MAX_SOCK_PATH + 1];
        memcpy(us, sp->unix_sock, sp->unix_sock_len);
        us[sp->unix_sock_len] = '\0';
        curl.easy_setopt(eh, C_OPT_UNIX_SOCKET_PATH, us);
    }
    if (sp->proxy_len > 0) {
        char *px = (char *)malloc(sp->proxy_len + 1);
        if (!px) return -1;
        memcpy(px, sp->proxy, sp->proxy_len);
        px[sp->proxy_len] = '\0';
        curl.easy_setopt(eh, C_OPT_PROXY, px);
        pshd_secure_wipe(px, sp->proxy_len);
        free(px);
    }
    if (sp->noproxy_len > 0) {
        char *np = (char *)malloc(sp->noproxy_len + 1);
        if (!np) return -1;
        memcpy(np, sp->noproxy, sp->noproxy_len);
        np[sp->noproxy_len] = '\0';
        curl.easy_setopt(eh, C_OPT_NOPROXY, np);
        free(np);
    }
    for (uint32_t i = 0; i < sp->hdr_count; i++) {
        char *h = (char *)malloc(sp->hdr_lens[i] + 1);
        if (!h) return -1;
        memcpy(h, sp->hdr_ptrs[i], sp->hdr_lens[i]);
        h[sp->hdr_lens[i]] = '\0';
        struct curl_slist_s *next = curl.slist_append(*out_hdrs, h);
        pshd_secure_wipe(h, sp->hdr_lens[i]);
        free(h);
        if (!next) return -1;
        *out_hdrs = next;
    }
    if (*out_hdrs) curl.easy_setopt(eh, C_OPT_HTTPHEADER, *out_hdrs);
    return 0;
}

void pshd_http_handle_req(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen, int passed_fd) {
    pshd_http_spec_t sp;
    if (pshd_parse_http(pl, plen, &sp) < 0) {
        if (passed_fd >= 0) close(passed_fd);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid http payload", 20);
        return;
    }
    if ((sp.flags & PSHD_HTTP_BODY_MEMFD) && passed_fd < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "missing body memfd", 18);
        return;
    }
    if (!(sp.flags & PSHD_HTTP_BODY_MEMFD) && passed_fd >= 0) {
        close(passed_fd);
        passed_fd = -1;
    }
    if (ensure_curl_loaded() < 0) {
        if (passed_fd >= 0) close(passed_fd);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "libcurl unavailable", 19);
        return;
    }

    int slot = alloc_http_slot();
    if (slot < 0) {
        if (passed_fd >= 0) close(passed_fd);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "http table full", 15);
        return;
    }

    CURL_h *eh = curl.easy_init();
    if (!eh) {
        if (passed_fd >= 0) close(passed_fd);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "curl_easy_init failed", 21);
        return;
    }

    http_req_t *r = (http_req_t *)calloc(1, sizeof(*r));
    if (!r) {
        if (passed_fd >= 0) close(passed_fd);
        curl.easy_cleanup(eh);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    r->slot = slot;
    r->owner = ci;
    r->id = pshd_alloc_id();
    r->flags = sp.flags;
    r->max_bytes = sp.max_bytes;
    r->easy = eh;
    r->in_fd = -1;
    r->out_fd = -1;
    r->credits = sp.max_bytes;
    r->sse_retry = -1;
    hreqs[slot] = r;
    hreqs_count++;

    if (passed_fd >= 0) {
        struct stat st;
        if (fstat(passed_fd, &st) < 0 || lseek(passed_fd, 0, SEEK_SET) < 0) {
            int serr = errno;
            close(passed_fd);
            const char *msg = strerror(serr);
            free_http_req(r);
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
            return;
        }
        r->in_fd = passed_fd;
        curl.easy_setopt(eh, C_OPT_UPLOAD, 1L);
        curl.easy_setopt(eh, C_OPT_READFUNCTION, cb_read_file);
        curl.easy_setopt(eh, C_OPT_READDATA, r);
        curl.easy_setopt(eh, C_OPT_INFILESIZE_LARGE, (long long)st.st_size);
    } else if (sp.in_file_len > 0) {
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

    if (apply_common_tls_and_headers(eh, &sp, &r->req_hdrs) < 0) {
        free_http_req(r);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }

    char method[PSHD_MAX_METHOD_LEN + 1];
    memcpy(method, sp.method, sp.method_len);
    method[sp.method_len] = '\0';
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

    curl.easy_setopt(eh, C_OPT_ERRORBUFFER, r->errbuf);
    curl.easy_setopt(eh, C_OPT_PRIVATE, (void *)r);
    curl.easy_setopt(eh, C_OPT_WRITEFUNCTION, cb_write);
    curl.easy_setopt(eh, C_OPT_WRITEDATA, r);
    curl.easy_setopt(eh, C_OPT_HEADERFUNCTION, cb_header);
    curl.easy_setopt(eh, C_OPT_HEADERDATA, r);
    curl.easy_setopt(eh, C_OPT_ACCEPT_ENCODING, "");

    if (sp.timeout_ms > 0) curl.easy_setopt(eh, C_OPT_TIMEOUT_MS, (long)sp.timeout_ms);
    if (sp.connect_timeout_ms > 0) curl.easy_setopt(eh, C_OPT_CONNECTTIMEOUT_MS, (long)sp.connect_timeout_ms);
    if (sp.flags & PSHD_HTTP_FOLLOW_REDIR) curl.easy_setopt(eh, C_OPT_FOLLOWLOCATION, 1L);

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

    int running = 0;
    curl.multi_socket_action(curl.multi, C_SOCKET_TIMEOUT, 0, &running);
    drain_curl_completions();
}

/* --- WebSocket handlers --- */

void pshd_ws_handle_open(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    pshd_http_spec_t sp;
    if (pshd_parse_http(pl, plen, &sp) < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid ws payload", 18);
        return;
    }
    if (ensure_curl_loaded() < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "libcurl unavailable", 19);
        return;
    }
    if (!curl.has_ws) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "libcurl websocket API unavailable", 33);
        return;
    }

    int slot = alloc_ws_slot();
    if (slot < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "ws table full", 13);
        return;
    }

    CURL_h *eh = curl.easy_init();
    if (!eh) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "curl_easy_init failed", 21);
        return;
    }

    ws_conn_t *ws = (ws_conn_t *)calloc(1, sizeof(*ws));
    if (!ws) {
        curl.easy_cleanup(eh);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    ws->slot = slot;
    ws->owner = ci;
    ws->id = pshd_alloc_id();
    ws->max_bytes = sp.max_bytes;
    ws->easy = eh;
    ws->connecting = 1;
    ws->fd = -1;
    ws->credits = sp.max_bytes;
    wsconns[slot] = ws;
    wsconns_count++;

    if (apply_common_tls_and_headers(eh, &sp, &ws->req_hdrs) < 0) {
        free_ws_conn(ws, 0, 0, NULL);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    curl.easy_setopt(eh, C_OPT_ERRORBUFFER, ws->errbuf);
    curl.easy_setopt(eh, C_OPT_PRIVATE, (void *)((uintptr_t)ws | 1u));
    curl.easy_setopt(eh, C_OPT_CONNECT_ONLY, 2L); /* WebSocket upgrade mode */
    if (sp.timeout_ms > 0) curl.easy_setopt(eh, C_OPT_TIMEOUT_MS, (long)sp.timeout_ms);
    if (sp.connect_timeout_ms > 0) curl.easy_setopt(eh, C_OPT_CONNECTTIMEOUT_MS, (long)sp.connect_timeout_ms);

    if (curl.multi_add_handle(curl.multi, eh) != 0) {
        free_ws_conn(ws, 0, 0, NULL);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "curl_multi_add_handle failed", 28);
        return;
    }
    ws->in_multi = 1;

    uint8_t ack[4];
    pshd_put_u32(ack, ws->id);
    pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);

    int running = 0;
    curl.multi_socket_action(curl.multi, C_SOCKET_TIMEOUT, 0, &running);
    drain_curl_completions();
}

void pshd_ws_handle_send(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    if (plen < 8u) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid ws_send", 15);
        return;
    }
    uint32_t id = pshd_get_u32(pl + 0);
    uint32_t wflags = pshd_get_u32(pl + 4);
    ws_conn_t *ws = NULL;
    for (int i = 0; i < wsconns_cap; i++) {
        if (wsconns[i] && wsconns[i]->id == id && wsconns[i]->owner == ci) {
            ws = wsconns[i];
            break;
        }
    }
    if (!ws) return;
    unsigned int cf = C_WS_TEXT;
    if (wflags & PSHD_WS_BINARY) cf = C_WS_BINARY;
    else if (wflags & PSHD_WS_PING) cf = C_WS_PING;
    else if (wflags & PSHD_WS_PONG) cf = C_WS_PONG;

    if (ws_queue_push(ws, cf, pl + 8, plen - 8u) < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "ws send queue full", 18);
        return;
    }
    if (!ws->connecting) ws_flush_outq(ws);
}

void pshd_ws_handle_close(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    (void)req_id;
    if (plen < 4u) return;
    uint32_t id = pshd_get_u32(pl + 0);
    uint16_t code = (plen >= 6u) ? pshd_get_u16(pl + 4) : 1000u;
    for (int i = 0; i < wsconns_cap; i++) {
        ws_conn_t *ws = wsconns[i];
        if (ws && ws->id == id && ws->owner == ci) {
            if (!ws->connecting && ws->easy && curl.ws_send) {
                size_t dummy = 0;
                uint8_t cbuf[2];
                pshd_put_u16(cbuf, code);
                curl.ws_send(ws->easy, cbuf, 2, &dummy, 0, C_WS_CLOSE);
            }
            free_ws_conn(ws, 0, code, NULL);
            return;
        }
    }
}

/* --- Cancel, credits, cleanup, and event-loop hooks --- */

int pshd_http_cancel(int ci, uint32_t id) {
    for (int i = 0; i < hreqs_cap; i++) {
        if (hreqs[i] && hreqs[i]->id == id && hreqs[i]->owner == ci) {
            emit_http_done(hreqs[i], 0, PSHD_DONE_CANCELLED, "");
            return 1;
        }
    }
    for (int i = 0; i < wsconns_cap; i++) {
        if (wsconns[i] && wsconns[i]->id == id && wsconns[i]->owner == ci) {
            free_ws_conn(wsconns[i], 1, 1000u, "cancelled");
            return 1;
        }
    }
    return 0;
}

int pshd_http_add_credits(int ci, uint32_t id, uint32_t add) {
    for (int i = 0; i < hreqs_cap; i++) {
        http_req_t *r = hreqs[i];
        if (r && r->id == id && r->owner == ci) {
            uint64_t next = (uint64_t)r->credits + (uint64_t)add;
            r->credits = next > PSHD_MAX_FRAME ? (PSHD_MAX_FRAME - 32u) : (uint32_t)next;
            if (r->curl_done) {
                try_finish_http_done(r);
                return 1;
            }
            if (r->flags & PSHD_HTTP_SSE) flush_http_sse(r, 0);
            else if (r->flags & PSHD_HTTP_STREAM_LINES) flush_http_lines(r, 0);
            else if (r->flags & PSHD_HTTP_STREAM_CHUNKS) flush_http_chunks(r, 0);
            if (http_can_unpause(r)) {
                r->paused = 0;
                curl.easy_pause(r->easy, C_PAUSE_CONT);
                int running = 0;
                curl.multi_socket_action(curl.multi, C_SOCKET_TIMEOUT, 0, &running);
                drain_curl_completions();
            }
            return 1;
        }
    }
    for (int i = 0; i < wsconns_cap; i++) {
        ws_conn_t *ws = wsconns[i];
        if (ws && ws->id == id && ws->owner == ci) {
            uint64_t next = (uint64_t)ws->credits + (uint64_t)add;
            ws->credits = next > PSHD_MAX_CAPTURE ? PSHD_MAX_CAPTURE : (uint32_t)next;
            if (!ws->connecting) {
                ws_drain_read(ws);
            }
            return 1;
        }
    }
    return 0;
}

void pshd_http_on_client_drain(int ci) {
    if (!curl.loaded || hreqs_count == 0) return;
    int resumed = 0;
    for (int i = 0; i < hreqs_cap; i++) {
        http_req_t *r = hreqs[i];
        if (!r || r->owner != ci) continue;
        if (r->curl_done) {
            try_finish_http_done(r);
            continue;
        }
        if (!is_streaming(r)) continue;
        if (r->buf_len > 0) {
            if (r->flags & PSHD_HTTP_SSE) flush_http_sse(r, 0);
            else if (r->flags & PSHD_HTTP_STREAM_LINES) flush_http_lines(r, 0);
            else if (r->flags & PSHD_HTTP_STREAM_CHUNKS) flush_http_chunks(r, 0);
        }
        if (http_can_unpause(r)) {
            r->paused = 0;
            curl.easy_pause(r->easy, C_PAUSE_CONT);
            resumed = 1;
        }
    }
    if (resumed) {
        int running = 0;
        curl.multi_socket_action(curl.multi, C_SOCKET_TIMEOUT, 0, &running);
        drain_curl_completions();
    }
}

void pshd_http_close_client(int ci) {
    for (int i = 0; i < hreqs_cap; i++) {
        if (hreqs[i] && hreqs[i]->owner == ci) free_http_req(hreqs[i]);
    }
    for (int i = 0; i < wsconns_cap; i++) {
        if (wsconns[i] && wsconns[i]->owner == ci) free_ws_conn(wsconns[i], 0, 0, NULL);
    }
}

void pshd_http_teardown_all(void) {
    for (int i = 0; i < hreqs_cap; i++) {
        if (hreqs[i]) free_http_req(hreqs[i]);
    }
    free(hreqs); hreqs = NULL; hreqs_cap = 0; hreqs_count = 0;
    for (int i = 0; i < wsconns_cap; i++) {
        if (wsconns[i]) free_ws_conn(wsconns[i], 0, 0, NULL);
    }
    free(wsconns); wsconns = NULL; wsconns_cap = 0; wsconns_count = 0;
    if (curl.loaded) {
        if (curl.multi) curl.multi_cleanup(curl.multi);
        if (curl.global_cleanup) curl.global_cleanup();
        if (curl.dl) dlclose(curl.dl);
        memset(&curl, 0, sizeof(curl));
    }
    curl_timer_at_ms = 0;
}

int pshd_http_active_count(void) { return hreqs_count; }
int pshd_ws_active_count(void)   { return wsconns_count; }

int pshd_http_next_timeout_ms(int64_t now) {
    if (!curl.loaded || curl_timer_at_ms == 0) return -1;
    int64_t d = curl_timer_at_ms - now;
    return d < 0 ? 0 : (int)d;
}

void pshd_http_on_io(int fd, uint32_t revents) {
    if (!curl.loaded) return;
    int ev_bitmask = 0;
    if (revents & (PSHD_IO_IN | PSHD_IO_HUP)) ev_bitmask |= C_CSELECT_IN;
    if (revents & PSHD_IO_OUT) ev_bitmask |= C_CSELECT_OUT;
    if (revents & PSHD_IO_ERR) ev_bitmask |= C_CSELECT_ERR;
    int running = 0;
    curl.multi_socket_action(curl.multi, fd, ev_bitmask, &running);
    drain_curl_completions();
}

void pshd_ws_on_io(uint32_t slot, uint32_t revents) {
    if ((int)slot >= wsconns_cap || !wsconns[slot]) return;
    ws_conn_t *ws = wsconns[slot];
    if (ws->connecting) return;
    if ((revents & PSHD_IO_OUT) && ws->qhead) {
        if (ws_flush_outq(ws)) return;
    }
    if ((int)slot < wsconns_cap && wsconns[slot] == ws &&
        (revents & (PSHD_IO_IN | PSHD_IO_HUP | PSHD_IO_ERR))) {
        ws_drain_read(ws);
    }
}

void pshd_http_tick(int64_t now) {
    if (!curl.loaded) return;
    if (curl_timer_at_ms > 0 && now >= curl_timer_at_ms) {
        curl_timer_at_ms = 0;
        int running = 0;
        curl.multi_socket_action(curl.multi, C_SOCKET_TIMEOUT, 0, &running);
        drain_curl_completions();
    }
}
