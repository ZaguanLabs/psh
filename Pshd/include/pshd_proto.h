/*
 * pshd_proto.h — Minimal build-locked binary wire protocol v3 for pshd.
 *
 * Unified single-process runtime protocol covering:
 *   1. Supervised jobs & PTYs (debounce, slots, rlimits, -o file capture, signals)
 *   2. Long-lived bidirectional child streams (raw chunks or line-delimited)
 *   3. AF_UNIX socket listeners & connections (SO_PEERCRED, half-close, line/raw)
 *   4. Lazy-dlopen libcurl async HTTP / SSE / HEAD / file upload & download
 *   5. Native monotonic one-shot/repeating timers & Linux inotify file watchers
 *   6. Scoped child client leases via SCM_RIGHTS
 *
 * Client and daemon are strictly paired via `psh-config --build-id` +
 * PSHD_PROTO_VER during HELLO/READY (or pre-paired via `pshd run`).
 */
#ifndef PSHD_PROTO_H
#define PSHD_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define PSHD_PROTO_VER       5u
#define PSHD_HDR_LEN         12u
#define PSHD_MAX_FRAME       (1024u * 1024u)
#define PSHD_MAX_CAPTURE     (512u * 1024u)
#define PSHD_MAX_MEMFD_CAP   (16u * 1024u * 1024u)
#define PSHD_MAX_ARGC        256u
#define PSHD_MAX_ARG_LEN     (256u * 1024u)
#define PSHD_MAX_ENV_DELTAS  512u
#define PSHD_MAX_ENV_LEN     (32u * 1024u)
#define PSHD_MAX_SLOT_LEN    63u
#define PSHD_MAX_TAG_LEN     255u
#define PSHD_MAX_DEPS        16u
#define PSHD_MAX_LANDLOCK    32u
#define PSHD_MAX_CWD_LEN     4095u
#define PSHD_MAX_SOCK_PATH   255u
#define PSHD_MAX_UNIX_PATH   107u
#define PSHD_MAX_HTTP_HDRS   64u
#define PSHD_MAX_HTTP_HLEN   (16u * 1024u)
#define PSHD_MAX_URL_LEN     (16u * 1024u)
#define PSHD_MAX_METHOD_LEN  31u
#define PSHD_MAX_JOBS        1024
#define PSHD_MAX_SOCKS       1024
#define PSHD_MAX_HTTP        256
#define PSHD_MAX_WS          256
#define PSHD_MAX_TIMERS      1024
#define PSHD_MAX_WATCHES     1024
#define PSHD_MAX_CLIENTS     128
#define PSHD_MAX_POLL_FDS    64
#define PSHD_DEFAULT_GRACE   200u
#define PSHD_DEFAULT_CHUNK   65536u
#define PSHD_OUTQ_LIMIT      (8u * 1024u * 1024u)
#define PSHD_STDINQ_LIMIT    (2u * 1024u * 1024u)

/* Wire message types */
enum pshd_msg_type {
    PSHD_MSG_HELLO        = 1,
    PSHD_MSG_READY        = 2,
    PSHD_MSG_SUBMIT       = 3,   /* Jobs, PTYs, and bidirectional streams */
    PSHD_MSG_ACK          = 4,
    PSHD_MSG_DONE         = 5,   /* [u32 id][u32 code][u32 flags][u64 bytes][u32 olen][out][u32 elen][err] */
    PSHD_MSG_PROGRESS     = 6,
    PSHD_MSG_CREDITS      = 7,   /* Per-resource byte credit replenishment */
    PSHD_MSG_STDIN        = 8,   /* Write bytes/EOF to job or bidirectional stream */
    PSHD_MSG_RESIZE       = 9,
    PSHD_MSG_CANCEL       = 10,  /* Cancel job, stream, HTTP request, timer, or watch */
    PSHD_MSG_STATS        = 11,
    PSHD_MSG_ERROR        = 12,
    PSHD_MSG_ADD_CLIENT   = 13,  /* SCM_RIGHTS child lease */

    /* Bidirectional child stream data & arbitrary signals */
    PSHD_MSG_STREAM_DATA  = 14,  /* [u32 id][u32 stream(0=out,1=err)][u32 len][bytes] */
    PSHD_MSG_SIGNAL       = 15,  /* [u32 id][u32 signo] */

    /* AF_UNIX / TCP sockets & lightweight HTTP/1.1 server */
    PSHD_MSG_SOCK_LISTEN  = 20,
    PSHD_MSG_SOCK_CONNECT = 21,
    PSHD_MSG_SOCK_SEND    = 22,
    PSHD_MSG_SOCK_CLOSE   = 23,
    PSHD_MSG_SOCK_ACCEPT  = 24,  /* [u32 listener_id][u32 conn_id][u32 peer_pid][u32 peer_uid]([u32 alen][addr]) */
    PSHD_MSG_SOCK_DATA    = 25,  /* [u32 conn_id][u32 len][bytes] */
    PSHD_MSG_SOCK_CLOSED  = 26,  /* [u32 conn_id][u32 err_len][err] */
    PSHD_MSG_SOCK_EOF     = 27,  /* [u32 conn_id] (peer SHUT_WR; write side still open) */
    PSHD_MSG_HTTP_SRV_REQ   = 28, /* [u32 conn_id][u32 lid][u32 mlen][m][u32 plen][p][u32 hlen][h][u32 blen][b] */
    PSHD_MSG_HTTP_SRV_REPLY = 29, /* [u32 conn_id][u32 status][u32 flags][u32 hlen][h][u32 blen][b] */

    /* Async HTTP / SSE */
    PSHD_MSG_HTTP_REQ     = 30,
    PSHD_MSG_HTTP_HEAD    = 31,  /* [u32 id][u32 status][u32 hdr_len][hdrs] */
    PSHD_MSG_HTTP_DATA    = 32,  /* [u32 id][u32 len][bytes] */
    PSHD_MSG_HTTP_DONE    = 33,  /* [u32 id][u32 status][u32 flags][u64 bytes][u32 blen][body][u32 hlen][hdrs][u32 elen][err] */
    PSHD_MSG_HTTP_SSE     = 34,  /* [u32 id][i32 retry_ms][u32 elen][ev][u32 ilen][last_id][u32 dlen][data] */

    /* Native monotonic timers */
    PSHD_MSG_TIMER_ADD    = 40,  /* [u32 flags][u32 delay_ms][u32 slot_len][slot][u32 tag_len][tag] */
    PSHD_MSG_TIMER_FIRE   = 41,  /* [u32 timer_id][u64 fires][u32 tag_len][tag] */

    /* Native filesystem watcher (Linux inotify, lazy init) */
    PSHD_MSG_WATCH_ADD    = 45,  /* [u32 flags][u32 debounce_ms][u32 path_len][path] */
    PSHD_MSG_WATCH_DEL    = 46,  /* [u32 watch_id] */
    PSHD_MSG_WATCH_EV     = 47,  /* [u32 watch_id][u32 mask][u32 path_len][path][u32 name_len][name] */

    /* Async WebSockets (lazy-dlopen libcurl curl_ws_*) */
    PSHD_MSG_WS_OPEN      = 50,  /* Same wire spec as pshd_parse_http (method="GET", url=ws/wss) */
    PSHD_MSG_WS_SEND      = 51,  /* [u32 ws_id][u32 ws_flags][bytes] */
    PSHD_MSG_WS_CLOSE     = 52,  /* [u32 ws_id][u16 close_code] */
    PSHD_MSG_WS_OPENED    = 53,  /* [u32 ws_id] */
    PSHD_MSG_WS_MSG       = 54,  /* [u32 ws_id][u32 ws_flags][u32 len][bytes] */
    PSHD_MSG_WS_CLOSED    = 55,  /* [u32 ws_id][u32 close_code][u32 err_len][err] */

    /* Cross-client Reactive KV, Pub/Sub Event Bus, and Lease-Scoped Locks */
    PSHD_MSG_KV_OP        = 60,  /* [u32 op][u32 ttl_ms][u32 klen][k][u32 vlen][v][u32 elen][exp] */
    PSHD_MSG_KV_RESP      = 61,  /* [u32 status][u64 ver][u32 vlen][val] */
    PSHD_MSG_PUB          = 62,  /* [u32 tlen][topic][u32 plen][payload] */
    PSHD_MSG_SUB          = 63,  /* [u32 tlen][pattern] */
    PSHD_MSG_UNSUB        = 64,  /* [u32 sub_id] */
    PSHD_MSG_PUB_EV       = 65,  /* [u32 sub_id][u32 tlen][topic][u32 plen][payload] */
    PSHD_MSG_LOCK_OP      = 66,  /* [u32 op][u32 timeout_ms][u32 nlen][name] */
    PSHD_MSG_LOCK_RESP    = 67,  /* [u32 status][u32 lock_id] */

    /* Headless VT100/ANSI PTY Screen Buffer */
    PSHD_MSG_PTY_SCREEN      = 68, /* [u32 job_id][u32 req_flags] */
    PSHD_MSG_PTY_SCREEN_RESP = 69, /* [u32 jid][u16 r][u16 c][u16 cr][u16 cc][u32 fl][u32 tl][t][u32 dl][d][u32 bl][rows\0...] */

    /* Native Directory Walker & Fast Content Search */
    PSHD_MSG_SEARCH          = 70,
    PSHD_MSG_SEARCH_RESP     = 71, /* [u32 matches][u32 files][u32 flags][u32 dlen][records\0...] */
};

enum pshd_vterm_flags {
    PSHD_VTERM_F_ANSI  = 1u << 0,
    PSHD_VTERM_F_DIRTY = 1u << 1,
};

enum pshd_watch_flags {
    PSHD_WATCH_RECURSIVE = 1u << 0,
    PSHD_WATCH_HAS_IGN   = 1u << 1,
};

enum pshd_search_flags {
    PSHD_SEARCH_REGEX        = 1u << 0,
    PSHD_SEARCH_ICASE        = 1u << 1,
    PSHD_SEARCH_FILES_ONLY   = 1u << 2,
    PSHD_SEARCH_HIDDEN       = 1u << 3,
    PSHD_SEARCH_NO_GITIGNORE = 1u << 4,
};

enum pshd_kv_op {
    PSHD_KV_GET  = 1,
    PSHD_KV_SET  = 2,
    PSHD_KV_DEL  = 3,
    PSHD_KV_CAS  = 4,
    PSHD_KV_KEYS = 5,
};

enum pshd_lock_op {
    PSHD_LOCK_ACQUIRE = 1,
    PSHD_LOCK_TRY     = 2,
    PSHD_LOCK_RELEASE = 3,
};

enum pshd_landlock_mode {
    PSHD_LL_RO   = 1,
    PSHD_LL_RW   = 2,
    PSHD_LL_EXEC = 3,
};

/* Daemon capability bits reported in MSG_READY & STATS */
enum pshd_caps {
    PSHD_CAP_SUBREAPER   = 1u << 0,
    PSHD_CAP_DUMPABLE    = 1u << 1,
    PSHD_CAP_HTTP_LOADED = 1u << 2,
    PSHD_CAP_WATCH       = 1u << 3,
    PSHD_CAP_EPOLL       = 1u << 4,
    PSHD_CAP_WS          = 1u << 5,
    PSHD_CAP_PIDFD       = 1u << 6,
    PSHD_CAP_MEMFD       = 1u << 7,
    PSHD_CAP_LANDLOCK    = 1u << 8,
    PSHD_CAP_SECCOMP     = 1u << 9,
};

/* Job / stream submission flags */
enum pshd_job_flags {
    PSHD_JOB_PTY             = 1u << 0,
    PSHD_JOB_DETACHED        = 1u << 1,
    PSHD_JOB_SEPARATE_STDERR = 1u << 2,
    PSHD_JOB_STREAM_PROGRESS = 1u << 3,
    PSHD_JOB_STDIN_PIPE      = 1u << 4,
    PSHD_JOB_SPILL_FULL      = 1u << 5,
    PSHD_JOB_STREAM_BIDIR    = 1u << 6,  /* Long-lived bidirectional child stream */
    PSHD_JOB_LINE_MODE       = 1u << 7,  /* Emit complete \n-terminated lines (bounded) */
    PSHD_JOB_CLEAN_ENV       = 1u << 8,  /* Start from empty env; apply only explicit deltas */
    PSHD_JOB_NUL_MODE        = 1u << 9,  /* Emit NUL-delimited records (trailing NUL stripped) */
    PSHD_JOB_CONTENT_LENGTH  = 1u << 10, /* Emit Content-Length: N\r\n\r\n<body> frames */
    PSHD_JOB_STDIN_MEMFD     = 1u << 11, /* Child stdin attached via SCM_RIGHTS memfd */
    PSHD_JOB_HAS_EXT         = 1u << 12, /* Trailing DAG / concurrency pool / sandbox block */
    PSHD_JOB_AFTER_OK        = 1u << 13, /* Cascade-cancel unless all --after deps exited 0 */
    PSHD_JOB_NO_NET          = 1u << 14, /* Seccomp filter blocking AF_INET/AF_INET6/AF_PACKET */
    PSHD_JOB_VTERM           = 1u << 15, /* Maintain headless VT100/ANSI PTY screen buffer */
};

/* Job / HTTP completion flags */
enum pshd_done_flags {
    PSHD_DONE_TIMED_OUT  = 1u << 0,
    PSHD_DONE_TRUNCATED  = 1u << 1,
    PSHD_DONE_CANCELLED  = 1u << 2,
    PSHD_DONE_SPAWN_ERR  = 1u << 3,
    PSHD_DONE_ERR_TRUNC  = 1u << 4,
    PSHD_DONE_HTTP_ERR   = 1u << 5,
    PSHD_DONE_MEMFD      = 1u << 6, /* Output/body delivered zero-copy via SCM_RIGHTS memfd */
    PSHD_DONE_DEP_FAILED = 1u << 7, /* Cascade-cancelled due to failed --after-ok dependency */
};

/* Socket flags */
enum pshd_sock_flags {
    PSHD_SOCK_LINE_MODE      = 1u << 0,
    PSHD_SOCK_UNLINK_STALE   = 1u << 1,
    PSHD_SOCK_SAME_UID       = 1u << 2, /* Reject peers whose SO_PEERCRED UID != daemon euid */
    PSHD_SOCK_CONTENT_LENGTH = 1u << 3, /* Content-Length: N\r\n\r\n<body> framing */
    PSHD_SOCK_NUL_MODE       = 1u << 4, /* NUL-delimited records (trailing NUL stripped) */
    PSHD_SOCK_HTTP_SERVER    = 1u << 5, /* Lightweight HTTP/1.1 request/response framing */
};

enum pshd_http_srv_flags {
    PSHD_HTTP_SRV_CLOSE      = 1u << 0,
};

/* HTTP request flags */
enum pshd_http_flags {
    PSHD_HTTP_STREAM_CHUNKS = 1u << 0,
    PSHD_HTTP_STREAM_LINES  = 1u << 1,
    PSHD_HTTP_INSECURE_TLS  = 1u << 2,
    PSHD_HTTP_FOLLOW_REDIR  = 1u << 3,
    PSHD_HTTP_NOBODY        = 1u << 4, /* HEAD request (CURLOPT_NOBODY=1) */
    PSHD_HTTP_COMPRESSED    = 1u << 5, /* Request & decode compressed responses */
    PSHD_HTTP_SSE           = 1u << 6, /* Native Server-Sent Events coalescing */
    PSHD_HTTP_BODY_MEMFD    = 1u << 7, /* Request body attached via SCM_RIGHTS memfd */
};

/* WebSocket frame/message flags */
enum pshd_ws_flags {
    PSHD_WS_TEXT      = 1u << 0,
    PSHD_WS_BINARY    = 1u << 1,
    PSHD_WS_PING      = 1u << 2,
    PSHD_WS_PONG      = 1u << 3,
    PSHD_WS_TRUNCATED = 1u << 4,
};

/* Timer flags */
enum pshd_timer_flags {
    PSHD_TIMER_REPEAT = 1u << 0,
};

/* Filesystem watch event mask bits (portable) */
enum pshd_watch_mask {
    PSHD_WATCH_MODIFY = 1u << 0,
    PSHD_WATCH_CREATE = 1u << 1,
    PSHD_WATCH_DELETE = 1u << 2,
    PSHD_WATCH_MOVE   = 1u << 3,
    PSHD_WATCH_ATTRIB = 1u << 4,
    PSHD_WATCH_SELF   = 1u << 5,
};

/* STDIN / SOCK_SEND flags */
enum pshd_stdin_flags {
    PSHD_STDIN_EOF = 1u << 0,
};

/* Cancel flags */
enum pshd_cancel_flags {
    PSHD_CANCEL_GRACEFUL = 1u << 0,
};

static inline void pshd_put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v);
}

static inline uint16_t pshd_get_u16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline void pshd_put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}

static inline uint32_t pshd_get_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void pshd_put_u64(uint8_t *p, uint64_t v) {
    pshd_put_u32(p, (uint32_t)(v >> 32));
    pshd_put_u32(p + 4, (uint32_t)(v));
}

static inline uint64_t pshd_get_u64(const uint8_t *p) {
    return ((uint64_t)pshd_get_u32(p) << 32) | (uint64_t)pshd_get_u32(p + 4);
}

static inline void pshd_secure_wipe(void *ptr, size_t len) {
    if (!ptr || len == 0) return;
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) *p++ = 0;
}

static inline int pshd_has_nul(const uint8_t *p, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        if (p[i] == 0) return 1;
    }
    return 0;
}

/* Parse LSP/MCP/ACP "Content-Length: N\r\n...\r\n\r\n" (or \n\n) header block.
 * Returns: 1 = valid header found, 0 = incomplete, -1 = malformed header. */
static inline int pshd_parse_content_length_hdr(const uint8_t *buf, size_t len,
                                                size_t *hdr_total_out,
                                                size_t *body_len_out) {
    size_t scan_max = len < 16384u ? len : 16384u;
    size_t hdr_end = 0;
    size_t delim_len = 0;
    for (size_t i = 0; i < scan_max; i++) {
        if (buf[i] == '\r' && i + 3u < scan_max &&
            buf[i + 1u] == '\n' && buf[i + 2u] == '\r' && buf[i + 3u] == '\n') {
            hdr_end = i;
            delim_len = 4u;
            break;
        }
        if (buf[i] == '\n' && i + 1u < scan_max && buf[i + 1u] == '\n') {
            hdr_end = i;
            delim_len = 2u;
            break;
        }
    }
    if (delim_len == 0) {
        return (len >= 16384u) ? -1 : 0;
    }

    int found = 0;
    uint64_t clen = 0;
    size_t pos = 0;
    while (pos < hdr_end) {
        size_t lstart = pos;
        while (pos < hdr_end && buf[pos] != '\n') pos++;
        size_t lend = pos;
        if (lend > lstart && buf[lend - 1u] == '\r') lend--;
        if (pos < hdr_end && buf[pos] == '\n') pos++;

        size_t llen = lend - lstart;
        if (llen >= 15u) {
            static const char key[] = "content-length:";
            int match = 1;
            for (size_t k = 0; k < 15u; k++) {
                uint8_t c = buf[lstart + k];
                if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + ('a' - 'A'));
                if (c != (uint8_t)key[k]) { match = 0; break; }
            }
            if (match) {
                size_t p = lstart + 15u;
                while (p < lend && (buf[p] == ' ' || buf[p] == '\t')) p++;
                if (p >= lend || buf[p] < '0' || buf[p] > '9') return -1;
                uint64_t val = 0;
                while (p < lend && buf[p] >= '0' && buf[p] <= '9') {
                    val = val * 10u + (uint64_t)(buf[p] - '0');
                    if (val > (uint64_t)PSHD_MAX_FRAME) return -1;
                    p++;
                }
                while (p < lend && (buf[p] == ' ' || buf[p] == '\t')) p++;
                if (p != lend) return -1;
                clen = val;
                found = 1;
            }
        }
    }
    if (!found) return -1;
    *hdr_total_out = hdr_end + delim_len;
    *body_len_out = (size_t)clen;
    return 1;
}

/* --- Zero-copy allocation-free parsers (shared directly with fuzz_proto.c) --- */

typedef struct {
    uint32_t flags;
    uint32_t timeout_ms;
    uint32_t grace_ms;
    uint32_t debounce_ms;
    uint32_t max_bytes;
    uint64_t rlimit_fsize;
    uint16_t pty_rows;
    uint16_t pty_cols;
    const uint8_t *slot;
    uint32_t slot_len;
    const uint8_t *cwd;
    uint32_t cwd_len;
    const uint8_t *out_file;
    uint32_t out_file_len;
    const uint8_t *stdin_file;
    uint32_t stdin_file_len;
    const uint8_t *stdin_data;
    uint32_t stdin_data_len;
    uint32_t env_count;
    const uint8_t *env_ptrs[PSHD_MAX_ENV_DELTAS];
    uint32_t env_lens[PSHD_MAX_ENV_DELTAS];
    uint32_t argc;
    const uint8_t *argv_ptrs[PSHD_MAX_ARGC];
    uint32_t argv_lens[PSHD_MAX_ARGC];
    /* Optional extension fields (present when flags & PSHD_JOB_HAS_EXT) */
    uint32_t pool_limit;
    const uint8_t *pool;
    uint32_t pool_len;
    uint32_t dep_count;
    uint32_t deps[PSHD_MAX_DEPS];
    uint64_t rlimit_as;
    uint32_t rlimit_cpu;
    uint32_t rlimit_nofile;
    uint32_t rlimit_nproc;
    uint32_t landlock_count;
    uint32_t landlock_modes[PSHD_MAX_LANDLOCK];
    const uint8_t *landlock_ptrs[PSHD_MAX_LANDLOCK];
    uint32_t landlock_lens[PSHD_MAX_LANDLOCK];
} pshd_submit_spec_t;

static inline int pshd_parse_submit(const uint8_t *pl, uint32_t plen, pshd_submit_spec_t *out) {
    if (!pl || !out || plen < 32u) return -1;
    uint32_t off = 0;
    out->flags        = pshd_get_u32(pl + off); off += 4;
    out->timeout_ms   = pshd_get_u32(pl + off); off += 4;
    out->grace_ms     = pshd_get_u32(pl + off); off += 4;
    out->debounce_ms  = pshd_get_u32(pl + off); off += 4;
    out->max_bytes    = pshd_get_u32(pl + off); off += 4;
    out->rlimit_fsize = pshd_get_u64(pl + off); off += 8;
    out->pty_rows     = pshd_get_u16(pl + off); off += 2;
    out->pty_cols     = pshd_get_u16(pl + off); off += 2;

    uint32_t max_allowed = (out->flags & PSHD_JOB_STREAM_BIDIR) ? (PSHD_MAX_FRAME - 32u) : PSHD_MAX_MEMFD_CAP;
    if (out->max_bytes == 0 || out->max_bytes > max_allowed)
        out->max_bytes = PSHD_DEFAULT_CHUNK;
    if (out->grace_ms == 0 || out->grace_ms > 30000u)
        out->grace_ms = PSHD_DEFAULT_GRACE;

    if (off + 4u > plen) return -1;
    uint32_t slen = pshd_get_u32(pl + off); off += 4;
    if (slen > PSHD_MAX_SLOT_LEN || slen > plen - off) return -1;
    if (pshd_has_nul(pl + off, slen)) return -1;
    out->slot = pl + off;
    out->slot_len = slen;
    off += slen;

    if (off + 4u > plen) return -1;
    uint32_t clen = pshd_get_u32(pl + off); off += 4;
    if (clen > PSHD_MAX_CWD_LEN || clen > plen - off) return -1;
    if (pshd_has_nul(pl + off, clen)) return -1;
    out->cwd = pl + off;
    out->cwd_len = clen;
    off += clen;

    if (off + 4u > plen) return -1;
    uint32_t oflen = pshd_get_u32(pl + off); off += 4;
    if (oflen > PSHD_MAX_CWD_LEN || oflen > plen - off) return -1;
    if (pshd_has_nul(pl + off, oflen)) return -1;
    out->out_file = pl + off;
    out->out_file_len = oflen;
    off += oflen;

    if (off + 4u > plen) return -1;
    uint32_t sflen = pshd_get_u32(pl + off); off += 4;
    if (sflen > PSHD_MAX_CWD_LEN || sflen > plen - off) return -1;
    if (pshd_has_nul(pl + off, sflen)) return -1;
    out->stdin_file = pl + off;
    out->stdin_file_len = sflen;
    off += sflen;

    if (off + 4u > plen) return -1;
    uint32_t sdlen = pshd_get_u32(pl + off); off += 4;
    if (sdlen > plen - off) return -1;
    out->stdin_data = pl + off;
    out->stdin_data_len = sdlen;
    off += sdlen;

    if (off + 4u > plen) return -1;
    uint32_t envc = pshd_get_u32(pl + off); off += 4;
    if (envc > PSHD_MAX_ENV_DELTAS) return -1;
    out->env_count = envc;
    for (uint32_t i = 0; i < envc; i++) {
        if (off + 4u > plen) return -1;
        uint32_t elen = pshd_get_u32(pl + off); off += 4;
        if (elen == 0 || elen > PSHD_MAX_ENV_LEN || elen > plen - off) return -1;
        if (pshd_has_nul(pl + off, elen)) return -1;
        out->env_ptrs[i] = pl + off;
        out->env_lens[i] = elen;
        off += elen;
    }

    if (off + 4u > plen) return -1;
    uint32_t argc = pshd_get_u32(pl + off); off += 4;
    if (argc == 0 || argc > PSHD_MAX_ARGC) return -1;
    out->argc = argc;
    for (uint32_t i = 0; i < argc; i++) {
        if (off + 4u > plen) return -1;
        uint32_t alen = pshd_get_u32(pl + off); off += 4;
        if (alen > PSHD_MAX_ARG_LEN || alen > plen - off) return -1;
        if (pshd_has_nul(pl + off, alen)) return -1;
        out->argv_ptrs[i] = pl + off;
        out->argv_lens[i] = alen;
        off += alen;
    }

    out->pool_limit = 0;
    out->pool = NULL;
    out->pool_len = 0;
    out->dep_count = 0;
    out->rlimit_as = 0;
    out->rlimit_cpu = 0;
    out->rlimit_nofile = 0;
    out->rlimit_nproc = 0;
    out->landlock_count = 0;

    if (out->flags & PSHD_JOB_HAS_EXT) {
        if (off + 8u > plen) return -1;
        out->pool_limit = pshd_get_u32(pl + off); off += 4;
        uint32_t pln = pshd_get_u32(pl + off); off += 4;
        if (pln > PSHD_MAX_SLOT_LEN || pln > plen - off) return -1;
        if (pshd_has_nul(pl + off, pln)) return -1;
        out->pool = pl + off;
        out->pool_len = pln;
        off += pln;

        if (off + 4u > plen) return -1;
        uint32_t dc = pshd_get_u32(pl + off); off += 4;
        if (dc > PSHD_MAX_DEPS || dc * 4u > plen - off) return -1;
        out->dep_count = dc;
        for (uint32_t i = 0; i < dc; i++) {
            out->deps[i] = pshd_get_u32(pl + off); off += 4;
        }

        if (off + 24u > plen) return -1;
        out->rlimit_as     = pshd_get_u64(pl + off); off += 8;
        out->rlimit_cpu    = pshd_get_u32(pl + off); off += 4;
        out->rlimit_nofile = pshd_get_u32(pl + off); off += 4;
        out->rlimit_nproc  = pshd_get_u32(pl + off); off += 4;
        uint32_t llc       = pshd_get_u32(pl + off); off += 4;
        if (llc > PSHD_MAX_LANDLOCK) return -1;
        out->landlock_count = llc;
        for (uint32_t i = 0; i < llc; i++) {
            if (off + 8u > plen) return -1;
            uint32_t mode = pshd_get_u32(pl + off); off += 4;
            uint32_t lp_len = pshd_get_u32(pl + off); off += 4;
            if (mode < PSHD_LL_RO || mode > PSHD_LL_EXEC) return -1;
            if (lp_len == 0 || lp_len > PSHD_MAX_CWD_LEN || lp_len > plen - off) return -1;
            if (pshd_has_nul(pl + off, lp_len)) return -1;
            out->landlock_modes[i] = mode;
            out->landlock_ptrs[i] = pl + off;
            out->landlock_lens[i] = lp_len;
            off += lp_len;
        }
    }

    if (off != plen) return -1;
    return 0;
}

/* AF_UNIX listen / connect spec: [u32 flags][u32 mode][u32 max_chunk][u32 path_len][path] */
typedef struct {
    uint32_t flags;
    uint32_t mode;
    uint32_t max_chunk;
    const uint8_t *path;
    uint32_t path_len;
} pshd_sock_spec_t;

static inline int pshd_parse_sock(const uint8_t *pl, uint32_t plen, pshd_sock_spec_t *out) {
    if (!pl || !out || plen < 16u) return -1;
    out->flags     = pshd_get_u32(pl + 0);
    out->mode      = pshd_get_u32(pl + 4);
    out->max_chunk = pshd_get_u32(pl + 8);
    uint32_t pathl = pshd_get_u32(pl + 12);
    if (pathl == 0 || pathl > PSHD_MAX_SOCK_PATH || 16u + pathl != plen) return -1;
    if (pshd_has_nul(pl + 16, pathl)) return -1;
    if (out->max_chunk == 0 || out->max_chunk > (PSHD_MAX_FRAME - 32u))
        out->max_chunk = PSHD_DEFAULT_CHUNK;
    if (out->mode == 0 || out->mode > 0777u)
        out->mode = 0600u;
    out->path = pl + 16;
    out->path_len = pathl;
    return 0;
}

/* HTTP request spec */
typedef struct {
    uint32_t flags;
    uint32_t timeout_ms;
    uint32_t connect_timeout_ms;
    uint32_t max_bytes;
    const uint8_t *method;
    uint32_t method_len;
    const uint8_t *url;
    uint32_t url_len;
    const uint8_t *cainfo;
    uint32_t cainfo_len;
    const uint8_t *unix_sock;
    uint32_t unix_sock_len;
    const uint8_t *in_file;
    uint32_t in_file_len;
    const uint8_t *out_file;
    uint32_t out_file_len;
    const uint8_t *proxy;
    uint32_t proxy_len;
    const uint8_t *noproxy;
    uint32_t noproxy_len;
    uint32_t hdr_count;
    const uint8_t *hdr_ptrs[PSHD_MAX_HTTP_HDRS];
    uint32_t hdr_lens[PSHD_MAX_HTTP_HDRS];
    const uint8_t *body;
    uint32_t body_len;
} pshd_http_spec_t;

static inline int pshd_parse_http(const uint8_t *pl, uint32_t plen, pshd_http_spec_t *out) {
    if (!pl || !out || plen < 20u) return -1;
    uint32_t off = 0;
    out->flags              = pshd_get_u32(pl + off); off += 4;
    out->timeout_ms         = pshd_get_u32(pl + off); off += 4;
    out->connect_timeout_ms = pshd_get_u32(pl + off); off += 4;
    out->max_bytes          = pshd_get_u32(pl + off); off += 4;
    uint32_t max_http_cap = (out->flags & (PSHD_HTTP_STREAM_CHUNKS | PSHD_HTTP_STREAM_LINES | PSHD_HTTP_SSE))
                                ? (PSHD_MAX_FRAME - 32u)
                                : PSHD_MAX_MEMFD_CAP;
    if (out->max_bytes == 0 || out->max_bytes > max_http_cap)
        out->max_bytes = PSHD_DEFAULT_CHUNK;

    /* method */
    if (off + 4u > plen) return -1;
    uint32_t mlen = pshd_get_u32(pl + off); off += 4;
    if (mlen == 0 || mlen > PSHD_MAX_METHOD_LEN || mlen > plen - off) return -1;
    if (pshd_has_nul(pl + off, mlen)) return -1;
    out->method = pl + off; out->method_len = mlen; off += mlen;

    /* url */
    if (off + 4u > plen) return -1;
    uint32_t ulen = pshd_get_u32(pl + off); off += 4;
    if (ulen == 0 || ulen > PSHD_MAX_URL_LEN || ulen > plen - off) return -1;
    if (pshd_has_nul(pl + off, ulen)) return -1;
    out->url = pl + off; out->url_len = ulen; off += ulen;

    /* cainfo (optional) */
    if (off + 4u > plen) return -1;
    uint32_t calen = pshd_get_u32(pl + off); off += 4;
    if (calen > PSHD_MAX_CWD_LEN || calen > plen - off) return -1;
    if (pshd_has_nul(pl + off, calen)) return -1;
    out->cainfo = pl + off; out->cainfo_len = calen; off += calen;

    /* unix_sock (optional) */
    if (off + 4u > plen) return -1;
    uint32_t uslen = pshd_get_u32(pl + off); off += 4;
    if (uslen > PSHD_MAX_SOCK_PATH || uslen > plen - off) return -1;
    if (pshd_has_nul(pl + off, uslen)) return -1;
    out->unix_sock = pl + off; out->unix_sock_len = uslen; off += uslen;

    /* in_file (optional upload file path) */
    if (off + 4u > plen) return -1;
    uint32_t iflen = pshd_get_u32(pl + off); off += 4;
    if (iflen > PSHD_MAX_CWD_LEN || iflen > plen - off) return -1;
    if (pshd_has_nul(pl + off, iflen)) return -1;
    out->in_file = pl + off; out->in_file_len = iflen; off += iflen;

    /* out_file (optional download file path) */
    if (off + 4u > plen) return -1;
    uint32_t oflen = pshd_get_u32(pl + off); off += 4;
    if (oflen > PSHD_MAX_CWD_LEN || oflen > plen - off) return -1;
    if (pshd_has_nul(pl + off, oflen)) return -1;
    out->out_file = pl + off; out->out_file_len = oflen; off += oflen;

    /* proxy (optional proxy URL) */
    if (off + 4u > plen) return -1;
    uint32_t pxlen = pshd_get_u32(pl + off); off += 4;
    if (pxlen > PSHD_MAX_URL_LEN || pxlen > plen - off) return -1;
    if (pshd_has_nul(pl + off, pxlen)) return -1;
    out->proxy = pl + off; out->proxy_len = pxlen; off += pxlen;

    /* noproxy (optional comma-separated host list) */
    if (off + 4u > plen) return -1;
    uint32_t nplen = pshd_get_u32(pl + off); off += 4;
    if (nplen > PSHD_MAX_URL_LEN || nplen > plen - off) return -1;
    if (pshd_has_nul(pl + off, nplen)) return -1;
    out->noproxy = pl + off; out->noproxy_len = nplen; off += nplen;

    /* headers */
    if (off + 4u > plen) return -1;
    uint32_t hc = pshd_get_u32(pl + off); off += 4;
    if (hc > PSHD_MAX_HTTP_HDRS) return -1;
    out->hdr_count = hc;
    for (uint32_t i = 0; i < hc; i++) {
        if (off + 4u > plen) return -1;
        uint32_t hl = pshd_get_u32(pl + off); off += 4;
        if (hl == 0 || hl > PSHD_MAX_HTTP_HLEN || hl > plen - off) return -1;
        if (pshd_has_nul(pl + off, hl)) return -1;
        out->hdr_ptrs[i] = pl + off;
        out->hdr_lens[i] = hl;
        off += hl;
    }

    /* body (binary-safe, may contain NULs) */
    if (off + 4u > plen) return -1;
    uint32_t blen = pshd_get_u32(pl + off); off += 4;
    if (blen > plen - off) return -1;
    out->body = pl + off;
    out->body_len = blen;
    off += blen;

    if (off != plen) return -1;
    return 0;
}

/* Timer add spec: [u32 flags][u32 delay_ms][u32 slot_len][slot][u32 tag_len][tag] */
typedef struct {
    uint32_t flags;
    uint32_t delay_ms;
    const uint8_t *slot;
    uint32_t slot_len;
    const uint8_t *tag;
    uint32_t tag_len;
} pshd_timer_spec_t;

static inline int pshd_parse_timer(const uint8_t *pl, uint32_t plen, pshd_timer_spec_t *out) {
    if (!pl || !out || plen < 16u) return -1;
    uint32_t off = 0;
    out->flags    = pshd_get_u32(pl + off); off += 4;
    out->delay_ms = pshd_get_u32(pl + off); off += 4;
    if (out->delay_ms == 0 && (out->flags & PSHD_TIMER_REPEAT)) return -1;

    uint32_t slen = pshd_get_u32(pl + off); off += 4;
    if (slen > PSHD_MAX_SLOT_LEN || slen > plen - off) return -1;
    if (pshd_has_nul(pl + off, slen)) return -1;
    out->slot = pl + off; out->slot_len = slen; off += slen;

    if (off + 4u > plen) return -1;
    uint32_t tlen = pshd_get_u32(pl + off); off += 4;
    if (tlen > PSHD_MAX_TAG_LEN || tlen > plen - off) return -1;
    if (pshd_has_nul(pl + off, tlen)) return -1;
    out->tag = pl + off; out->tag_len = tlen; off += tlen;

    if (off != plen) return -1;
    return 0;
}

/* Watch add spec: [u32 flags][u32 debounce_ms][u32 path_len][path]([u32 ign_len][ign]) */
typedef struct {
    uint32_t flags;
    uint32_t debounce_ms;
    const uint8_t *path;
    uint32_t path_len;
    const uint8_t *ignore;
    uint32_t ignore_len;
} pshd_watch_spec_t;

static inline int pshd_parse_watch(const uint8_t *pl, uint32_t plen, pshd_watch_spec_t *out) {
    if (!pl || !out || plen < 12u) return -1;
    out->flags       = pshd_get_u32(pl + 0);
    out->debounce_ms = pshd_get_u32(pl + 4);
    uint32_t pathl   = pshd_get_u32(pl + 8);
    if (pathl == 0 || pathl > PSHD_MAX_CWD_LEN || pathl > plen - 12u) return -1;
    if (pshd_has_nul(pl + 12, pathl)) return -1;
    out->path = pl + 12;
    out->path_len = pathl;
    out->ignore = NULL;
    out->ignore_len = 0;
    uint32_t off = 12u + pathl;
    if (out->flags & PSHD_WATCH_HAS_IGN) {
        if (off + 4u > plen) return -1;
        uint32_t ilen = pshd_get_u32(pl + off); off += 4;
        if (ilen > 1024u || ilen > plen - off) return -1;
        if (pshd_has_nul(pl + off, ilen)) return -1;
        out->ignore = pl + off;
        out->ignore_len = ilen;
        off += ilen;
    }
    if (off != plen) return -1;
    return 0;
}

#endif /* PSHD_PROTO_H */
