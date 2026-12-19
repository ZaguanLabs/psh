/*
 * psh_pshd.c — Unified opt-in psh native client module for pshd (`zmodload psh/pshd`).
 *
 * Single-entry ergonomics:
 *   - If launched via `pshd run <script>`, automatically attaches to PSHD_INHERITED_FD
 *     on first use with zero extra fork/exec/handshake RTT.
 *   - Otherwise, auto-bootstraps the build-paired libexec/pshd (compiled into
 *     PSHD_DEFAULT_BIN / PSHD_DEFAULT_BUILD_ID, overridable via PSHD_BIN / PSHD_BUILD_ID
 *     or explicit `pshd_open <bin> <build_id>`).
 *
 * Builtins:
 *   pshd_open       [-u VAR]... [pshd_bin build_id]
 *   pshd_lease      -> PSHD_LEASE_FD (scoped child socket via SCM_RIGHTS)
 *   pshd_attach     <fd>
 *   pshd_submit     [opts] -- argv...       -> REPLY (job_id)
 *   pshd_stream     [opts] -- argv...       -> REPLY (stream_id, long-lived bidirectional child)
 *   pshd_listen     [-m mode] [-l] [-r] [-c max_chunk] <path> -> REPLY (listener_id)
 *   pshd_connect    [-l] [-c max_chunk] <path>                -> REPLY (conn_id)
 *   pshd_sock_send  <conn_id> [-e] [data]
 *   pshd_sock_close <id>
 *   pshd_http       [opts] <url>            -> REPLY (http_id)
 *   pshd_poll       [-i fd]... [-t timeout_ms]
 *   pshd_send       <id> [-e] [data]
 *   pshd_resize     <id> <rows> <cols>
 *   pshd_credit     <id> <bytes>
 *   pshd_cancel     <id> [-g]
 *   pshd_stats      -> REPLY
 *   pshd_close
 */
#include "zsh.mdh"
#include "../psh_pshd_defaults.h"
#include "../../Pshd/include/pshd_proto.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define CLI_RBUF_SIZE 65536u

typedef struct ev_node {
    uint32_t type;
    uint32_t req_id;
    uint32_t plen;
    uint8_t *pl;
    int memfd;
    struct ev_node *next;
} ev_node_t;

typedef struct {
    uint8_t hdr[PSHD_HDR_LEN];
    size_t hdr_got;
    uint32_t plen;
    uint32_t type;
    uint32_t req_id;
    uint8_t *pl;
    size_t pl_got;
    int pending_fd;
} cli_in_frame_t;

static int client_fd = -1;
static pid_t daemon_pid = 0;
static uint32_t next_req_id = 1;
static ev_node_t *evq_head = NULL;
static ev_node_t *evq_tail = NULL;
static cli_in_frame_t cli_inf = { .pending_fd = -1 };
static uint8_t *cli_rbuf = NULL;
static size_t cli_rbuf_pos = 0;
static size_t cli_rbuf_len = 0;
static int err_param_dirty = 0;

#define CANCEL_RING_SIZE 64u
static uint32_t cancelled_ring[CANCEL_RING_SIZE];
static size_t cancelled_pos = 0;

static void cancelled_clear(void) {
    memset(cancelled_ring, 0, sizeof(cancelled_ring));
    cancelled_pos = 0;
}

static void cancelled_mark(uint32_t id) {
    if (id == 0) return;
    for (size_t i = 0; i < CANCEL_RING_SIZE; i++) {
        if (cancelled_ring[i] == id) return;
    }
    cancelled_ring[cancelled_pos] = id;
    cancelled_pos = (cancelled_pos + 1u) % CANCEL_RING_SIZE;
}

static int cancelled_check(uint32_t id) {
    if (id == 0) return 0;
    for (size_t i = 0; i < CANCEL_RING_SIZE; i++) {
        if (cancelled_ring[i] == id) return 1;
    }
    return 0;
}

static void cancelled_unmark(uint32_t id) {
    if (id == 0) return;
    for (size_t i = 0; i < CANCEL_RING_SIZE; i++) {
        if (cancelled_ring[i] == id) cancelled_ring[i] = 0;
    }
}

static void set_cloexec(int fd);

static int cli_create_memfd(const void *data, size_t len) {
#if defined(__linux__) && defined(SYS_memfd_create)
    int fd = (int)syscall(SYS_memfd_create, "pshd-cli", MFD_CLOEXEC);
    if (fd < 0) return -1;
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        off += (size_t)w;
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    return fd;
#else
    (void)data; (void)len;
    return -1;
#endif
}

static uint8_t *cli_read_memfd(int fd, size_t expected_len, size_t *out_len) {
    *out_len = 0;
    if (fd < 0) return NULL;
    if (lseek(fd, 0, SEEK_SET) < 0) return NULL;
    if (expected_len > PSHD_MAX_MEMFD_CAP) expected_len = PSHD_MAX_MEMFD_CAP;
    uint8_t *buf = (uint8_t *)malloc(expected_len ? expected_len : 1u);
    if (!buf) return NULL;
    size_t got = 0;
    while (got < expected_len) {
        ssize_t r = read(fd, buf + got, expected_len - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            return NULL;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    *out_len = got;
    return buf;
}

static ssize_t cli_recv_with_fd(int fd, void *buf, size_t len, int *out_fd) {
    struct iovec iv = { buf, len };
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } cbuf;
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iv;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf.buf;
    msg.msg_controllen = sizeof(cbuf.buf);
    int flags = 0;
#ifdef MSG_CMSG_CLOEXEC
    flags |= MSG_CMSG_CLOEXEC;
#endif
    ssize_t r = recvmsg(fd, &msg, flags);
    if (r > 0 && out_fd) {
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
                cm->cmsg_len >= CMSG_LEN(sizeof(int))) {
                int rfd = -1;
                memcpy(&rfd, CMSG_DATA(cm), sizeof(int));
                if (*out_fd < 0) { *out_fd = rfd; set_cloexec(rfd); }
                else close(rfd);
            }
        }
    }
    return r;
}

static int is_discardable_on_cancel(uint32_t type) {
    return type == PSHD_MSG_PROGRESS ||
           type == PSHD_MSG_STREAM_DATA ||
           type == PSHD_MSG_HTTP_HEAD ||
           type == PSHD_MSG_HTTP_DATA ||
           type == PSHD_MSG_HTTP_SSE ||
           type == PSHD_MSG_WS_MSG ||
           type == PSHD_MSG_SOCK_DATA ||
           type == PSHD_MSG_TIMER_FIRE ||
           type == PSHD_MSG_WATCH_EV ||
           type == PSHD_MSG_PUB_EV;
}

typedef struct {
    const char *ptr;
    size_t len;
    char *owned;
} raw_slice_t;

static inline raw_slice_t pshd_unmeta_slice(const char *s) {
    raw_slice_t r;
    if (!s || !*s) {
        r.ptr = "";
        r.len = 0;
        r.owned = NULL;
        return r;
    }
    size_t n = strlen(s);
    if (!memchr(s, Meta, n)) {
        r.ptr = s;
        r.len = n;
        r.owned = NULL;
        return r;
    }
    int ulen = 0;
    char *dup = ztrdup(s);
    unmetafy(dup, &ulen);
    r.ptr = dup;
    r.len = (size_t)ulen;
    r.owned = dup;
    return r;
}

static inline void pshd_slice_free(raw_slice_t *r, int wipe) {
    if (r->owned) {
        if (wipe) pshd_secure_wipe(r->owned, r->len);
        zsfree(r->owned);
        r->owned = NULL;
    }
}

static void clear_err_if_dirty(void) {
    if (err_param_dirty) {
        setsparam("PSHD_ERROR", ztrdup(""));
        err_param_dirty = 0;
    }
}

static int64_t cli_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void set_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl >= 0) fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void set_nosigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

static int ensure_fd_ge3(int fd, int cloexec) {
    if (fd < 0 || fd >= 3) {
        if (fd >= 0 && cloexec) set_cloexec(fd);
        return fd;
    }
    int nfd;
#ifdef F_DUPFD_CLOEXEC
    if (cloexec) {
        nfd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    } else {
        nfd = fcntl(fd, F_DUPFD, 3);
    }
#else
    nfd = fcntl(fd, F_DUPFD, 3);
    if (nfd >= 0 && cloexec) set_cloexec(nfd);
#endif
    if (nfd < 0) return -1;
    close(fd);
    return nfd;
}

static int is_async_msg(uint32_t type) {
    return type == PSHD_MSG_DONE ||
           type == PSHD_MSG_PROGRESS ||
           type == PSHD_MSG_STREAM_DATA ||
           type == PSHD_MSG_SOCK_ACCEPT ||
           type == PSHD_MSG_SOCK_DATA ||
           type == PSHD_MSG_SOCK_EOF ||
           type == PSHD_MSG_SOCK_CLOSED ||
           type == PSHD_MSG_HTTP_SRV_REQ ||
           type == PSHD_MSG_HTTP_HEAD ||
           type == PSHD_MSG_HTTP_DATA ||
           type == PSHD_MSG_HTTP_SSE ||
           type == PSHD_MSG_HTTP_DONE ||
           type == PSHD_MSG_TIMER_FIRE ||
           type == PSHD_MSG_WATCH_EV ||
           type == PSHD_MSG_WS_OPENED ||
           type == PSHD_MSG_WS_MSG ||
           type == PSHD_MSG_WS_CLOSED ||
           type == PSHD_MSG_PUB_EV;
}

static int is_terminal_for_id(const ev_node_t *n, uint32_t id) {
    if (!n || n->plen < 4u) return 0;
    if (n->type == PSHD_MSG_DONE ||
        n->type == PSHD_MSG_HTTP_DONE ||
        n->type == PSHD_MSG_SOCK_CLOSED ||
        n->type == PSHD_MSG_WS_CLOSED ||
        n->type == PSHD_MSG_TIMER_FIRE) {
        return pshd_get_u32(n->pl) == id;
    }
    return 0;
}

static int ev_matches_ids(const ev_node_t *n, const uint32_t *ids, int nids) {
    if (nids <= 0) return 1;
    if (!n || !n->pl || n->plen < 4u) return 0;
    uint32_t id1 = pshd_get_u32(n->pl);
    for (int i = 0; i < nids; i++) {
        if (ids[i] == id1) return 1;
    }
    if ((n->type == PSHD_MSG_SOCK_ACCEPT || n->type == PSHD_MSG_HTTP_SRV_REQ) && n->plen >= 8u) {
        uint32_t id2 = pshd_get_u32(n->pl + 4);
        for (int i = 0; i < nids; i++) {
            if (ids[i] == id2) return 1;
        }
    }
    return 0;
}

static void evq_purge_cancelled_id(uint32_t id) {
    ev_node_t *prev = NULL, *cur = evq_head;
    while (cur) {
        ev_node_t *next = cur->next;
        if (is_discardable_on_cancel(cur->type) && cur->pl && cur->plen >= 4u &&
            pshd_get_u32(cur->pl) == id) {
            if (prev) prev->next = next;
            else evq_head = next;
            if (evq_tail == cur) evq_tail = prev;
            if (cur->memfd >= 0) close(cur->memfd);
            free(cur->pl);
            free(cur);
        } else {
            prev = cur;
        }
        cur = next;
    }
}

static void evq_clear(void) {
    while (evq_head) {
        ev_node_t *n = evq_head;
        evq_head = n->next;
        if (n->memfd >= 0) close(n->memfd);
        free(n->pl);
        free(n);
    }
    evq_tail = NULL;
}

static void cli_inf_reset(void) {
    if (cli_inf.pending_fd >= 0) close(cli_inf.pending_fd);
    free(cli_inf.pl);
    memset(&cli_inf, 0, sizeof(cli_inf));
    cli_inf.pending_fd = -1;
    free(cli_rbuf);
    cli_rbuf = NULL;
    cli_rbuf_pos = 0;
    cli_rbuf_len = 0;
}

static void evq_push(uint32_t type, uint32_t req_id, uint8_t *pl, uint32_t plen, int memfd) {
    ev_node_t *n = (ev_node_t *)malloc(sizeof(*n));
    if (!n) {
        if (memfd >= 0) close(memfd);
        free(pl);
        return;
    }
    n->type = type;
    n->req_id = req_id;
    n->plen = plen;
    n->pl = pl;
    n->memfd = memfd;
    n->next = NULL;
    if (evq_tail) evq_tail->next = n;
    else evq_head = n;
    evq_tail = n;
}

static ev_node_t *evq_pop_any(void) {
    ev_node_t *n = evq_head;
    if (!n) return NULL;
    evq_head = n->next;
    if (!evq_head) evq_tail = NULL;
    n->next = NULL;
    return n;
}

static ev_node_t *evq_pop_matching(const uint32_t *ids, int nids) {
    if (nids <= 0) return evq_pop_any();
    ev_node_t *prev = NULL, *cur = evq_head;
    while (cur) {
        if (ev_matches_ids(cur, ids, nids)) {
            if (prev) prev->next = cur->next;
            else evq_head = cur->next;
            if (evq_tail == cur) evq_tail = prev;
            cur->next = NULL;
            return cur;
        }
        prev = cur;
        cur = cur->next;
    }
    return NULL;
}

static ev_node_t *evq_pop_sync_reply(uint32_t want_req) {
    ev_node_t *prev = NULL, *cur = evq_head;
    while (cur) {
        if (!is_async_msg(cur->type) && (cur->req_id == want_req || want_req == 0)) {
            if (prev) prev->next = cur->next;
            else evq_head = cur->next;
            if (evq_tail == cur) evq_tail = prev;
            cur->next = NULL;
            return cur;
        }
        prev = cur;
        cur = cur->next;
    }
    return NULL;
}

static ev_node_t *evq_pop_wait_target(uint32_t want_id) {
    ev_node_t *prev = NULL, *cur = evq_head;
    while (cur) {
        if (is_terminal_for_id(cur, want_id)) {
            if (prev) prev->next = cur->next;
            else evq_head = cur->next;
            if (evq_tail == cur) evq_tail = prev;
            cur->next = NULL;
            return cur;
        }
        prev = cur;
        cur = cur->next;
    }
    return NULL;
}

static void close_daemon(void) {
    evq_clear();
    cancelled_clear();
    cli_inf_reset();
    if (client_fd >= 0) {
        close(client_fd);
        client_fd = -1;
    }
    if (daemon_pid > 0) {
        waitpid(daemon_pid, NULL, 0);
        daemon_pid = 0;
    }
}

static int pump_inbound(void) {
    if (client_fd < 0) return -1;
    if (!cli_rbuf) {
        cli_rbuf = (uint8_t *)malloc(CLI_RBUF_SIZE);
        if (!cli_rbuf) return -1;
        cli_rbuf_pos = 0;
        cli_rbuf_len = 0;
        cli_inf.pending_fd = -1;
    }
    for (;;) {
        if (cli_rbuf_pos >= cli_rbuf_len) {
            cli_rbuf_pos = 0;
            cli_rbuf_len = 0;
            ssize_t r = cli_recv_with_fd(client_fd, cli_rbuf, CLI_RBUF_SIZE, &cli_inf.pending_fd);
            if (r == 0) return -1;
            if (r < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
                return -1;
            }
            cli_rbuf_len = (size_t)r;
        }

        while (cli_rbuf_pos < cli_rbuf_len) {
            size_t avail = cli_rbuf_len - cli_rbuf_pos;
            if (cli_inf.hdr_got < PSHD_HDR_LEN) {
                size_t need = PSHD_HDR_LEN - cli_inf.hdr_got;
                size_t take = avail < need ? avail : need;
                memcpy(cli_inf.hdr + cli_inf.hdr_got, cli_rbuf + cli_rbuf_pos, take);
                cli_inf.hdr_got += take;
                cli_rbuf_pos += take;
                if (cli_inf.hdr_got < PSHD_HDR_LEN) continue;

                cli_inf.plen   = pshd_get_u32(cli_inf.hdr + 0);
                cli_inf.type   = pshd_get_u32(cli_inf.hdr + 4);
                cli_inf.req_id = pshd_get_u32(cli_inf.hdr + 8);
                if (cli_inf.plen > PSHD_MAX_FRAME) return -1;
                cli_inf.pl_got = 0;
                cli_inf.pl = cli_inf.plen ? (uint8_t *)malloc(cli_inf.plen + 1) : NULL;
                if (cli_inf.plen && !cli_inf.pl) return -1;
                avail = cli_rbuf_len - cli_rbuf_pos;
            }
            if (cli_inf.pl_got < cli_inf.plen) {
                if (avail == 0) break;
                size_t need = cli_inf.plen - cli_inf.pl_got;
                size_t take = avail < need ? avail : need;
                memcpy(cli_inf.pl + cli_inf.pl_got, cli_rbuf + cli_rbuf_pos, take);
                cli_inf.pl_got += take;
                cli_rbuf_pos += take;
                if (cli_inf.pl_got < cli_inf.plen) continue;
            }
            if (cli_inf.pl) cli_inf.pl[cli_inf.plen] = '\0';
            int frame_fd = -1;
            if ((cli_inf.type == PSHD_MSG_DONE || cli_inf.type == PSHD_MSG_HTTP_DONE ||
                 cli_inf.type == PSHD_MSG_SEARCH_RESP) &&
                cli_inf.pl && cli_inf.plen >= 12u &&
                (pshd_get_u32(cli_inf.pl + 8) & PSHD_DONE_MEMFD)) {
                frame_fd = cli_inf.pending_fd;
                cli_inf.pending_fd = -1;
            }
            int drop_frame = 0;
            if (is_async_msg(cli_inf.type) && cli_inf.pl && cli_inf.plen >= 4u) {
                uint32_t eid = pshd_get_u32(cli_inf.pl);
                if (cancelled_check(eid)) {
                    if (is_discardable_on_cancel(cli_inf.type)) {
                        drop_frame = 1;
                    } else if (cli_inf.type == PSHD_MSG_DONE ||
                               cli_inf.type == PSHD_MSG_HTTP_DONE ||
                               cli_inf.type == PSHD_MSG_SOCK_CLOSED ||
                               cli_inf.type == PSHD_MSG_WS_CLOSED) {
                        cancelled_unmark(eid);
                    }
                }
            }
            if (drop_frame) {
                if (frame_fd >= 0) close(frame_fd);
                free(cli_inf.pl);
            } else {
                evq_push(cli_inf.type, cli_inf.req_id, cli_inf.pl, cli_inf.plen, frame_fd);
            }
            int keep_pfd = cli_inf.pending_fd;
            cli_inf.pl = NULL;
            memset(&cli_inf, 0, sizeof(cli_inf));
            cli_inf.pending_fd = keep_pfd;
        }
    }
}

static int send_frame_nb(uint32_t type, uint32_t req_id, const void *pl, uint32_t plen,
                         int pass_fd, int wipe_after) {
    if (client_fd < 0) return -1;
    uint8_t hdr[PSHD_HDR_LEN];
    pshd_put_u32(hdr + 0, plen);
    pshd_put_u32(hdr + 4, type);
    pshd_put_u32(hdr + 8, req_id);

    size_t total = PSHD_HDR_LEN + (size_t)plen;
    size_t sent = 0;
    int fd_to_send = pass_fd;
    int rc = 0;
    int64_t deadline = cli_now_ms() + 10000;

    while (sent < total) {
        struct iovec iov[2];
        int iovcnt = 0;
        if (sent < PSHD_HDR_LEN) {
            iov[iovcnt].iov_base = hdr + sent;
            iov[iovcnt].iov_len  = PSHD_HDR_LEN - sent;
            iovcnt++;
            if (plen > 0 && pl) {
                iov[iovcnt].iov_base = (void *)pl;
                iov[iovcnt].iov_len  = (size_t)plen;
                iovcnt++;
            }
        } else {
            size_t poff = sent - PSHD_HDR_LEN;
            iov[iovcnt].iov_base = (uint8_t *)pl + poff;
            iov[iovcnt].iov_len  = (size_t)plen - poff;
            iovcnt++;
        }

        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = iov;
        msg.msg_iovlen = (size_t)iovcnt;

        union {
            struct cmsghdr align;
            char buf[CMSG_SPACE(sizeof(int))];
        } cbuf;
        if (fd_to_send >= 0) {
            memset(&cbuf, 0, sizeof(cbuf));
            msg.msg_control = cbuf.buf;
            msg.msg_controllen = sizeof(cbuf.buf);
            struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cm), &fd_to_send, sizeof(int));
        }

        ssize_t w = sendmsg(client_fd, &msg, MSG_NOSIGNAL);
        if (w > 0) {
            if (fd_to_send >= 0) fd_to_send = -1;
            sent += (size_t)w;
            continue;
        }
        if (w == 0) { rc = -1; break; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int64_t rem = deadline - cli_now_ms();
            if (rem <= 0) { rc = -1; break; }
            struct pollfd pf = { client_fd, POLLIN | POLLOUT, 0 };
            int pr = poll(&pf, 1, (int)rem);
            if (pr <= 0) {
                if (pr < 0 && errno == EINTR) continue;
                rc = -1;
                break;
            }
            if (pf.revents & (POLLIN | POLLHUP | POLLERR)) {
                if (pump_inbound() < 0) { rc = -1; break; }
            }
            continue;
        }
        rc = -1;
        break;
    }
    if (wipe_after) pshd_secure_wipe(hdr, sizeof(hdr));
    return rc;
}

static int wait_sync_reply_ex(uint32_t want_req, int timeout_ms,
                              uint32_t *out_type, uint8_t **out_pl, uint32_t *out_len, int *out_fd) {
    int64_t deadline = (timeout_ms >= 0) ? (cli_now_ms() + (int64_t)timeout_ms) : -1;
    if (out_fd) *out_fd = -1;
    for (;;) {
        ev_node_t *n = evq_pop_sync_reply(want_req);
        if (n) {
            *out_type = n->type;
            *out_pl   = n->pl;
            *out_len  = n->plen;
            if (out_fd) *out_fd = n->memfd;
            else if (n->memfd >= 0) close(n->memfd);
            free(n);
            return 1;
        }
        int wait_ms = -1;
        if (deadline >= 0) {
            int64_t rem = deadline - cli_now_ms();
            if (rem <= 0) return -1;
            wait_ms = (int)rem;
        }
        struct pollfd pf = { client_fd, POLLIN, 0 };
        int pr = poll(&pf, 1, wait_ms);
        if (pr <= 0) {
            if (pr < 0 && errno == EINTR) {
                if (errflag) return -1;
                continue;
            }
            return -1;
        }
        if (pump_inbound() < 0) return 0;
    }
}

static int wait_sync_reply_timeout(uint32_t want_req, int timeout_ms,
                                   uint32_t *out_type, uint8_t **out_pl, uint32_t *out_len) {
    return wait_sync_reply_ex(want_req, timeout_ms, out_type, out_pl, out_len, NULL);
}

static int wait_sync_reply(uint32_t want_req, uint32_t *out_type, uint8_t **out_pl, uint32_t *out_len) {
    return wait_sync_reply_timeout(want_req, 10000, out_type, out_pl, out_len);
}

static int open_internal(const char *bin_path, const char *build_id,
                         const char **scrub, int nscrub) {
    close_daemon();
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return -1;
    int cfd = ensure_fd_ge3(sv[0], 1);
    if (cfd < 0) { close(sv[0]); close(sv[1]); return -1; }
    sv[0] = cfd;
    set_nonblock(sv[0]);
    set_nosigpipe(sv[0]);

    pid_t pid = fork();
    if (pid < 0) { close(sv[0]); close(sv[1]); return -1; }
    if (pid == 0) {
        close(sv[0]);
        if (sv[1] != 3) { dup2(sv[1], 3); close(sv[1]); }
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 3) close(dn); }
        char *cargv[2 + 64 + 1];
        int ci = 0;
        cargv[ci++] = (char *)bin_path;
        cargv[ci++] = (char *)build_id;
        for (int i = 0; i < nscrub && ci + 2 < (int)(sizeof(cargv) / sizeof(*cargv)); i++) {
            cargv[ci++] = (char *)"-u";
            cargv[ci++] = (char *)scrub[i];
        }
        cargv[ci] = NULL;
        execv(bin_path, cargv);
        _exit(127);
    }
    close(sv[1]);
    client_fd = sv[0];
    daemon_pid = pid;

    char hello[160];
    int hlen = snprintf(hello, sizeof(hello), "%s:%u", build_id, PSHD_PROTO_VER);
    uint32_t req = next_req_id++;
    if (send_frame_nb(PSHD_MSG_HELLO, req, hello, (uint32_t)hlen, -1, 0) < 0) {
        close_daemon();
        return -1;
    }

    uint32_t rtype = 0, rlen = 0;
    uint8_t *rpl = NULL;
    if (wait_sync_reply(req, &rtype, &rpl, &rlen) != 1 || rtype != PSHD_MSG_READY) {
        free(rpl);
        close_daemon();
        return -1;
    }
    unsigned caps = 0;
    if (rpl) {
        char *last = strrchr((char *)rpl, ':');
        if (last) caps = (unsigned)strtoul(last + 1, NULL, 10);
    }
    free(rpl);

    setiparam("PSHD_FD", (zlong)client_fd);
    setiparam("PSHD_PID", (zlong)daemon_pid);
    setiparam("PSHD_CAPS", (zlong)caps);
    return 0;
}

/* Auto-attach to `pshd run` inherited FD, or auto-spawn compiled-in paired pshd. */
static int ensure_connected(void) {
    if (client_fd >= 0) return 0;

    /* 1. Check PSHD_INHERITED_FD from `pshd run` launcher mode (zero handshake RTT!) */
    const char *inh = getenv("PSHD_INHERITED_FD");
    if (inh && *inh) {
        int fd = atoi(inh);
        if (fd >= 3 && fcntl(fd, F_GETFD, 0) >= 0) {
            set_cloexec(fd);
            set_nonblock(fd);
            set_nosigpipe(fd);
            client_fd = fd;
            daemon_pid = 0; /* launched as sibling/child by pshd run; closed on EOF */
            const char *dp = getenv("PSHD_PID");
            zlong dpid = (dp && *dp) ? (zlong)atoll(dp) : 0;
            unsetenv("PSHD_INHERITED_FD");
            setiparam("PSHD_FD", (zlong)client_fd);
            setiparam("PSHD_PID", dpid);
            setiparam("PSHD_CAPS", (zlong)0);
            return 0;
        }
    }

    /* 2. Auto-spawn compiled-in paired pshd (or PSHD_BIN / PSHD_BUILD_ID overrides) */
    const char *bin = getenv("PSHD_BIN");
    if (!bin || !*bin) bin = PSHD_DEFAULT_BIN;
    const char *bid = getenv("PSHD_BUILD_ID");
    if (!bid || !*bid) bid = PSHD_DEFAULT_BUILD_ID;
    if (!bin || !*bin || !bid || !*bid) return -1;
    return open_internal(bin, bid, NULL, 0);
}

static void format_watch_mask(uint32_t mask, char *out, size_t cap) {
    out[0] = '\0';
    static const struct { uint32_t bit; const char *name; } wtab[] = {
        { PSHD_WATCH_MODIFY, "modify" },
        { PSHD_WATCH_CREATE, "create" },
        { PSHD_WATCH_DELETE, "delete" },
        { PSHD_WATCH_MOVE,   "move"   },
        { PSHD_WATCH_ATTRIB, "attrib" },
        { PSHD_WATCH_SELF,   "self"   },
    };
    size_t pos = 0;
    for (size_t i = 0; i < sizeof(wtab) / sizeof(wtab[0]); i++) {
        if (mask & wtab[i].bit) {
            int w = snprintf(out + pos, cap - pos, "%s%s", pos ? "," : "", wtab[i].name);
            if (w > 0 && pos + (size_t)w < cap) pos += (size_t)w;
        }
    }
}

static int deliver_async_event(ev_node_t *ev) {
    uint32_t type = ev->type;
    uint8_t *pl   = ev->pl;
    uint32_t plen = ev->plen;
    int memfd     = ev->memfd;
    free(ev);
    if (type != PSHD_MSG_DONE && type != PSHD_MSG_HTTP_DONE && memfd >= 0) {
        close(memfd);
        memfd = -1;
    }

    if (type == PSHD_MSG_DONE && plen >= 28u) {
        size_t off = 0;
        uint32_t jid    = pshd_get_u32(pl + off); off += 4;
        uint32_t code   = pshd_get_u32(pl + off); off += 4;
        uint32_t dflags = pshd_get_u32(pl + off); off += 4;
        uint64_t bytes  = pshd_get_u64(pl + off); off += 8;
        uint32_t olen   = pshd_get_u32(pl + off); off += 4;
        const char *obuf = NULL;
        uint8_t *memfd_obuf = NULL;
        size_t actual_olen = olen;
        if (dflags & PSHD_DONE_MEMFD) {
            if (off + 4u > plen) { if (memfd >= 0) close(memfd); free(pl); return 1; }
            memfd_obuf = cli_read_memfd(memfd, olen, &actual_olen);
            if (memfd >= 0) { close(memfd); memfd = -1; }
            obuf = memfd_obuf ? (const char *)memfd_obuf : "";
        } else {
            if (off + olen + 4u > plen) { if (memfd >= 0) close(memfd); free(pl); return 1; }
            obuf = (const char *)(pl + off); off += olen;
        }
        uint32_t elen = pshd_get_u32(pl + off); off += 4;
        if (off + elen > plen) { if (memfd >= 0) close(memfd); free(memfd_obuf); free(pl); return 1; }
        const char *ebuf = (const char *)(pl + off); off += elen;

        uint64_t utime_us = 0, stime_us = 0, maxrss_kb = 0;
        uint32_t duration_ms = 0;
        int has_ru = 0;
        if (plen - off >= 28u) {
            utime_us    = pshd_get_u64(pl + off); off += 8;
            stime_us    = pshd_get_u64(pl + off); off += 8;
            maxrss_kb   = pshd_get_u64(pl + off); off += 8;
            duration_ms = pshd_get_u32(pl + off);
            has_ru = 1;
        }

        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("done"));
        setiparam("PSHD_ID", (zlong)jid);
        setiparam("PSHD_JOB_ID", (zlong)jid);
        setiparam("PSHD_EXIT", (zlong)code);
        setiparam("PSHD_BYTES", (zlong)bytes);
        setiparam("PSHD_TIMED_OUT", (zlong)((dflags & PSHD_DONE_TIMED_OUT) ? 1 : 0));
        setiparam("PSHD_TRUNCATED", (zlong)((dflags & PSHD_DONE_TRUNCATED) ? 1 : 0));
        setiparam("PSHD_CANCELLED", (zlong)((dflags & PSHD_DONE_CANCELLED) ? 1 : 0));
        setiparam("PSHD_SPAWN_ERR", (zlong)((dflags & PSHD_DONE_SPAWN_ERR) ? 1 : 0));
        setiparam("PSHD_DEP_FAILED", (zlong)((dflags & PSHD_DONE_DEP_FAILED) ? 1 : 0));
        if (has_ru) {
            setiparam("PSHD_UTIME_US", (zlong)utime_us);
            setiparam("PSHD_STIME_US", (zlong)stime_us);
            setiparam("PSHD_MAXRSS_KB", (zlong)maxrss_kb);
            setiparam("PSHD_DURATION_MS", (zlong)duration_ms);
        }
        setsparam("PSHD_OUTPUT", metafy((char *)obuf, (int)actual_olen, META_DUP));
        setsparam("PSHD_STDERR", metafy((char *)ebuf, (int)elen, META_DUP));
        clear_err_if_dirty();
        unqueue_signals();
        if (memfd >= 0) close(memfd);
        free(memfd_obuf);
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_PROGRESS && plen >= 20u) {
        uint32_t jid    = pshd_get_u32(pl + 0);
        uint32_t pflags = pshd_get_u32(pl + 4);
        uint64_t total  = pshd_get_u64(pl + 8);
        uint32_t slen   = pshd_get_u32(pl + 16);
        if (20u + slen > plen) { free(pl); return 1; }
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("progress"));
        setiparam("PSHD_ID", (zlong)jid);
        setiparam("PSHD_JOB_ID", (zlong)jid);
        setiparam("PSHD_TRUNCATED", (zlong)((pflags & PSHD_DONE_TRUNCATED) ? 1 : 0));
        setiparam("PSHD_TOTAL_BYTES", (zlong)total);
        setiparam("PSHD_BYTES", (zlong)total);
        setsparam("PSHD_OUTPUT", metafy((char *)(pl + 20), (int)slen, META_DUP));
        clear_err_if_dirty();
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_STREAM_DATA && plen >= 12u) {
        uint32_t jid  = pshd_get_u32(pl + 0);
        uint32_t sidx = pshd_get_u32(pl + 4);
        uint32_t dlen = pshd_get_u32(pl + 8);
        if (12u + dlen > plen) { free(pl); return 1; }
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("stream_data"));
        setiparam("PSHD_ID", (zlong)jid);
        setiparam("PSHD_JOB_ID", (zlong)jid);
        setsparam("PSHD_STREAM", ztrdup(sidx == 0 ? "stdout" : "stderr"));
        setsparam("PSHD_OUTPUT", metafy((char *)(pl + 12), (int)dlen, META_DUP));
        clear_err_if_dirty();
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_SOCK_ACCEPT && plen >= 16u) {
        uint32_t lid  = pshd_get_u32(pl + 0);
        uint32_t cid  = pshd_get_u32(pl + 4);
        uint32_t ppid = pshd_get_u32(pl + 8);
        uint32_t puid = pshd_get_u32(pl + 12);
        const char *paddr = "";
        uint32_t palen = 0;
        if (plen >= 20u) {
            uint32_t al = pshd_get_u32(pl + 16);
            if (20u + al <= plen) {
                paddr = (const char *)(pl + 20);
                palen = al;
            }
        }
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("sock_accept"));
        setiparam("PSHD_ID", (zlong)cid);
        setiparam("PSHD_LISTENER_ID", (zlong)lid);
        setiparam("PSHD_CONN_ID", (zlong)cid);
        setiparam("PSHD_PEER_PID", (zlong)ppid);
        setiparam("PSHD_PEER_UID", (zlong)(int32_t)puid);
        setsparam("PSHD_PEER_ADDR", metafy((char *)paddr, (int)palen, META_DUP));
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
        unqueue_signals();
        if (memfd >= 0) close(memfd);
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_HTTP_SRV_REQ && plen >= 24u) {
        size_t off = 0;
        uint32_t cid  = pshd_get_u32(pl + off); off += 4;
        uint32_t lid  = pshd_get_u32(pl + off); off += 4;
        uint32_t mlen = pshd_get_u32(pl + off); off += 4;
        if (off + mlen + 4u > plen) { if (memfd >= 0) close(memfd); free(pl); return 1; }
        const char *mbuf = (const char *)(pl + off); off += mlen;
        uint32_t ptlen = pshd_get_u32(pl + off); off += 4;
        if (off + ptlen + 4u > plen) { if (memfd >= 0) close(memfd); free(pl); return 1; }
        const char *ptbuf = (const char *)(pl + off); off += ptlen;
        uint32_t hlen = pshd_get_u32(pl + off); off += 4;
        if (off + hlen + 4u > plen) { if (memfd >= 0) close(memfd); free(pl); return 1; }
        const char *hbuf = (const char *)(pl + off); off += hlen;
        uint32_t blen = pshd_get_u32(pl + off); off += 4;
        if (off + blen > plen) { if (memfd >= 0) close(memfd); free(pl); return 1; }
        const char *bbuf = (const char *)(pl + off);

        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("http_req"));
        setiparam("PSHD_ID", (zlong)cid);
        setiparam("PSHD_CONN_ID", (zlong)cid);
        setiparam("PSHD_LISTENER_ID", (zlong)lid);
        setsparam("PSHD_HTTP_METHOD", metafy((char *)mbuf, (int)mlen, META_DUP));
        setsparam("PSHD_HTTP_PATH", metafy((char *)ptbuf, (int)ptlen, META_DUP));
        setsparam("PSHD_HTTP_HEADERS", metafy((char *)hbuf, (int)hlen, META_DUP));
        setiparam("PSHD_BYTES", (zlong)blen);
        setsparam("PSHD_OUTPUT", metafy((char *)bbuf, (int)blen, META_DUP));
        clear_err_if_dirty();
        unqueue_signals();
        if (memfd >= 0) close(memfd);
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_SOCK_DATA && plen >= 8u) {
        uint32_t cid  = pshd_get_u32(pl + 0);
        uint32_t dlen = pshd_get_u32(pl + 4);
        if (8u + dlen > plen) { free(pl); return 1; }
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("sock_data"));
        setiparam("PSHD_ID", (zlong)cid);
        setiparam("PSHD_CONN_ID", (zlong)cid);
        setsparam("PSHD_OUTPUT", metafy((char *)(pl + 8), (int)dlen, META_DUP));
        clear_err_if_dirty();
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_SOCK_EOF && plen == 4u) {
        uint32_t cid = pshd_get_u32(pl + 0);
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("sock_eof"));
        setiparam("PSHD_ID", (zlong)cid);
        setiparam("PSHD_CONN_ID", (zlong)cid);
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_SOCK_CLOSED && plen >= 8u) {
        uint32_t cid  = pshd_get_u32(pl + 0);
        uint32_t elen = pshd_get_u32(pl + 4);
        if (8u + elen > plen) { free(pl); return 1; }
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("sock_closed"));
        setiparam("PSHD_ID", (zlong)cid);
        setiparam("PSHD_CONN_ID", (zlong)cid);
        setsparam("PSHD_OUTPUT", ztrdup(""));
        setsparam("PSHD_ERROR", metafy((char *)(pl + 8), (int)elen, META_DUP));
        err_param_dirty = (elen > 0);
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_HTTP_HEAD && plen >= 12u) {
        uint32_t hid    = pshd_get_u32(pl + 0);
        uint32_t status = pshd_get_u32(pl + 4);
        uint32_t hlen   = pshd_get_u32(pl + 8);
        if (12u + hlen > plen) { free(pl); return 1; }
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("http_head"));
        setiparam("PSHD_ID", (zlong)hid);
        setiparam("PSHD_HTTP_ID", (zlong)hid);
        setiparam("PSHD_HTTP_STATUS", (zlong)status);
        setsparam("PSHD_HTTP_HEADERS", metafy((char *)(pl + 12), (int)hlen, META_DUP));
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_HTTP_DATA && plen >= 8u) {
        uint32_t hid  = pshd_get_u32(pl + 0);
        uint32_t dlen = pshd_get_u32(pl + 4);
        if (8u + dlen > plen) { free(pl); return 1; }
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("http_data"));
        setiparam("PSHD_ID", (zlong)hid);
        setiparam("PSHD_HTTP_ID", (zlong)hid);
        setsparam("PSHD_OUTPUT", metafy((char *)(pl + 8), (int)dlen, META_DUP));
        clear_err_if_dirty();
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_HTTP_SSE && plen >= 20u) {
        size_t off = 0;
        uint32_t hid   = pshd_get_u32(pl + off); off += 4;
        int32_t  retry = (int32_t)pshd_get_u32(pl + off); off += 4;
        uint32_t evlen = pshd_get_u32(pl + off); off += 4;
        if (off + evlen + 4u > plen) { if (memfd >= 0) close(memfd); free(pl); return 1; }
        const char *evbuf = (const char *)(pl + off); off += evlen;
        uint32_t idlen = pshd_get_u32(pl + off); off += 4;
        if (off + idlen + 4u > plen) { if (memfd >= 0) close(memfd); free(pl); return 1; }
        const char *idbuf = (const char *)(pl + off); off += idlen;
        uint32_t dlen = pshd_get_u32(pl + off); off += 4;
        if (off + dlen > plen) { if (memfd >= 0) close(memfd); free(pl); return 1; }
        const char *dbuf = (const char *)(pl + off);

        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("http_sse"));
        setiparam("PSHD_ID", (zlong)hid);
        setiparam("PSHD_HTTP_ID", (zlong)hid);
        setsparam("PSHD_SSE_EVENT", evlen > 0 ? metafy((char *)evbuf, (int)evlen, META_DUP) : ztrdup("message"));
        setsparam("PSHD_SSE_ID", metafy((char *)idbuf, (int)idlen, META_DUP));
        setiparam("PSHD_SSE_RETRY", (zlong)retry);
        setiparam("PSHD_BYTES", (zlong)dlen);
        setsparam("PSHD_OUTPUT", metafy((char *)dbuf, (int)dlen, META_DUP));
        clear_err_if_dirty();
        unqueue_signals();
        if (memfd >= 0) close(memfd);
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_HTTP_DONE && plen >= 32u) {
        size_t off = 0;
        uint32_t hid    = pshd_get_u32(pl + off); off += 4;
        uint32_t status = pshd_get_u32(pl + off); off += 4;
        uint32_t dflags = pshd_get_u32(pl + off); off += 4;
        uint64_t bytes  = pshd_get_u64(pl + off); off += 8;
        uint32_t blen   = pshd_get_u32(pl + off); off += 4;
        const char *bbuf = NULL;
        uint8_t *memfd_bbuf = NULL;
        size_t actual_blen = blen;
        if (dflags & PSHD_DONE_MEMFD) {
            if (off + 8u > plen) { if (memfd >= 0) close(memfd); free(pl); return 1; }
            memfd_bbuf = cli_read_memfd(memfd, blen, &actual_blen);
            if (memfd >= 0) { close(memfd); memfd = -1; }
            bbuf = memfd_bbuf ? (const char *)memfd_bbuf : "";
        } else {
            if (off + blen + 8u > plen) { if (memfd >= 0) close(memfd); free(pl); return 1; }
            bbuf = (const char *)(pl + off); off += blen;
        }
        uint32_t hlen = pshd_get_u32(pl + off); off += 4;
        if (off + hlen + 4u > plen) { if (memfd >= 0) close(memfd); free(memfd_bbuf); free(pl); return 1; }
        const char *hbuf = (const char *)(pl + off); off += hlen;
        uint32_t elen = pshd_get_u32(pl + off); off += 4;
        if (off + elen > plen) { if (memfd >= 0) close(memfd); free(memfd_bbuf); free(pl); return 1; }
        const char *ebuf = (const char *)(pl + off);

        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("http_done"));
        setiparam("PSHD_ID", (zlong)hid);
        setiparam("PSHD_HTTP_ID", (zlong)hid);
        setiparam("PSHD_HTTP_STATUS", (zlong)status);
        setiparam("PSHD_BYTES", (zlong)bytes);
        setiparam("PSHD_TIMED_OUT", (zlong)((dflags & PSHD_DONE_TIMED_OUT) ? 1 : 0));
        setiparam("PSHD_TRUNCATED", (zlong)((dflags & PSHD_DONE_TRUNCATED) ? 1 : 0));
        setiparam("PSHD_CANCELLED", (zlong)((dflags & PSHD_DONE_CANCELLED) ? 1 : 0));
        setsparam("PSHD_OUTPUT", metafy((char *)bbuf, (int)actual_blen, META_DUP));
        setsparam("PSHD_HTTP_HEADERS", metafy((char *)hbuf, (int)hlen, META_DUP));
        setsparam("PSHD_ERROR", metafy((char *)ebuf, (int)elen, META_DUP));
        err_param_dirty = (elen > 0);
        unqueue_signals();
        if (memfd >= 0) close(memfd);
        free(memfd_bbuf);
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_TIMER_FIRE && plen >= 16u) {
        uint32_t tid   = pshd_get_u32(pl + 0);
        uint64_t fires = pshd_get_u64(pl + 4);
        uint32_t tlen  = pshd_get_u32(pl + 12);
        if (16u + tlen > plen) { free(pl); return 1; }
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("timer"));
        setiparam("PSHD_ID", (zlong)tid);
        setiparam("PSHD_TIMER_ID", (zlong)tid);
        setiparam("PSHD_TIMER_FIRES", (zlong)fires);
        setsparam("PSHD_TAG", metafy((char *)(pl + 16), (int)tlen, META_DUP));
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_WATCH_EV && plen >= 16u) {
        size_t off = 0;
        uint32_t wid  = pshd_get_u32(pl + off); off += 4;
        uint32_t mask = pshd_get_u32(pl + off); off += 4;
        uint32_t plen_s = pshd_get_u32(pl + off); off += 4;
        if (off + plen_s + 4u > plen) { free(pl); return 1; }
        const char *wpath = (const char *)(pl + off); off += plen_s;
        uint32_t nlen = pshd_get_u32(pl + off); off += 4;
        if (off + nlen > plen) { free(pl); return 1; }
        const char *wname = (const char *)(pl + off);

        char mbuf[64];
        format_watch_mask(mask, mbuf, sizeof(mbuf));
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("watch"));
        setiparam("PSHD_ID", (zlong)wid);
        setiparam("PSHD_WATCH_ID", (zlong)wid);
        setsparam("PSHD_WATCH_PATH", metafy((char *)wpath, (int)plen_s, META_DUP));
        setsparam("PSHD_WATCH_NAME", metafy((char *)wname, (int)nlen, META_DUP));
        setsparam("PSHD_WATCH_MASK", ztrdup(mbuf));
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_WS_OPENED && plen == 4u) {
        uint32_t wid = pshd_get_u32(pl + 0);
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("ws_open"));
        setiparam("PSHD_ID", (zlong)wid);
        setiparam("PSHD_WS_ID", (zlong)wid);
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_WS_MSG && plen >= 12u) {
        uint32_t wid    = pshd_get_u32(pl + 0);
        uint32_t wflags = pshd_get_u32(pl + 4);
        uint32_t dlen   = pshd_get_u32(pl + 8);
        if (12u + dlen > plen) { free(pl); return 1; }
        const char *wtype = (wflags & PSHD_WS_BINARY) ? "binary" :
                            ((wflags & PSHD_WS_PONG) ? "pong" : "text");
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("ws_msg"));
        setiparam("PSHD_ID", (zlong)wid);
        setiparam("PSHD_WS_ID", (zlong)wid);
        setsparam("PSHD_WS_TYPE", ztrdup(wtype));
        setiparam("PSHD_TRUNCATED", (zlong)((wflags & PSHD_WS_TRUNCATED) ? 1 : 0));
        setiparam("PSHD_BYTES", (zlong)dlen);
        setsparam("PSHD_OUTPUT", metafy((char *)(pl + 12), (int)dlen, META_DUP));
        clear_err_if_dirty();
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_WS_CLOSED && plen >= 12u) {
        uint32_t wid  = pshd_get_u32(pl + 0);
        uint32_t code = pshd_get_u32(pl + 4);
        uint32_t elen = pshd_get_u32(pl + 8);
        if (12u + elen > plen) { free(pl); return 1; }
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("ws_closed"));
        setiparam("PSHD_ID", (zlong)wid);
        setiparam("PSHD_WS_ID", (zlong)wid);
        setiparam("PSHD_WS_CODE", (zlong)code);
        setsparam("PSHD_OUTPUT", ztrdup(""));
        setsparam("PSHD_ERROR", metafy((char *)(pl + 12), (int)elen, META_DUP));
        err_param_dirty = (elen > 0);
        unqueue_signals();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_PUB_EV && plen >= 12u) {
        size_t off = 0;
        uint32_t sid  = pshd_get_u32(pl + off); off += 4;
        uint32_t tlen = pshd_get_u32(pl + off); off += 4;
        if (off + tlen + 4u > plen) { free(pl); return 1; }
        const char *tbuf = (const char *)(pl + off); off += tlen;
        uint32_t dlen = pshd_get_u32(pl + off); off += 4;
        if (off + dlen > plen) { free(pl); return 1; }
        const char *dbuf = (const char *)(pl + off);
        queue_signals();
        setsparam("PSHD_EVENT", ztrdup("pub"));
        setiparam("PSHD_ID", (zlong)sid);
        setiparam("PSHD_SUB_ID", (zlong)sid);
        setsparam("PSHD_TOPIC", metafy((char *)tbuf, (int)tlen, META_DUP));
        setiparam("PSHD_BYTES", (zlong)dlen);
        setsparam("PSHD_OUTPUT", metafy((char *)dbuf, (int)dlen, META_DUP));
        clear_err_if_dirty();
        unqueue_signals();
        free(pl);
        return 0;
    }

    queue_signals();
    setsparam("PSHD_EVENT", ztrdup("error"));
    setsparam("PSHD_ERROR", metafy(pl ? (char *)pl : "", (int)plen, META_DUP));
    err_param_dirty = 1;
    unqueue_signals();
    free(pl);
    return 1;
}

/* pshd_open [-u VAR]... [pshd_bin build_id] */
static int bin_pshd_open(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    const char *scrub[32];
    int nscrub = 0;
    while (*args && !strcmp(*args, "-u") && args[1]) {
        if (nscrub < 32) scrub[nscrub++] = args[1];
        args += 2;
    }
    const char *bin_path = NULL;
    const char *build_id = NULL;
    if (!args[0]) {
        /* Zero-arg auto-open (attaches to PSHD_INHERITED_FD if set and no -u scrub requested) */
        if (nscrub == 0 && getenv("PSHD_INHERITED_FD")) {
            return ensure_connected() == 0 ? 0 : 1;
        }
        bin_path = getenv("PSHD_BIN");
        if (!bin_path || !*bin_path) bin_path = PSHD_DEFAULT_BIN;
        build_id = getenv("PSHD_BUILD_ID");
        if (!build_id || !*build_id) build_id = PSHD_DEFAULT_BUILD_ID;
        if (!bin_path || !*bin_path || !build_id || !*build_id) {
            zwarnnam(nam, "no default pshd configured; pass <pshd_bin> <build_id>");
            return 1;
        }
    } else if (args[0] && args[1] && !args[2]) {
        bin_path = args[0];
        build_id = args[1];
    } else {
        zwarnnam(nam, "usage: pshd_open [-u VAR]... [pshd_bin build_id]");
        return 1;
    }
    return open_internal(bin_path, build_id, scrub, nscrub) == 0 ? 0 : 1;
}

static int bin_pshd_lease(UNUSED(char *nam), UNUSED(char **args), UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return 1;
    int lfd = ensure_fd_ge3(sv[0], 0);
    if (lfd < 0) { close(sv[0]); close(sv[1]); return 1; }
    sv[0] = lfd;
    set_cloexec(sv[1]);

    uint32_t req = next_req_id++;
    int sr = send_frame_nb(PSHD_MSG_ADD_CLIENT, req, NULL, 0, sv[1], 0);
    close(sv[1]);
    if (sr < 0) { close(sv[0]); return 2; }

    uint32_t rtype = 0, rlen = 0;
    uint8_t *rpl = NULL;
    int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
    free(rpl);
    if (rr <= 0) { close(sv[0]); return 2; }
    if (rtype != PSHD_MSG_ACK) { close(sv[0]); return 1; }

    setiparam("PSHD_LEASE_FD", (zlong)sv[0]);
    return 0;
}

static int bin_pshd_attach(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (!args[0]) { zwarnnam(nam, "usage: pshd_attach <fd>"); return 1; }
    int fd = atoi(args[0]);
    if (fd < 3 || fcntl(fd, F_GETFD, 0) < 0) {
        zwarnnam(nam, "invalid lease fd: %s", args[0]);
        return 1;
    }
    close_daemon();
    set_cloexec(fd);
    set_nonblock(fd);
    set_nosigpipe(fd);
    client_fd = fd;
    daemon_pid = 0;
    setiparam("PSHD_FD", (zlong)client_fd);
    setiparam("PSHD_PID", 0);
    return 0;
}

static uint64_t parse_size_bytes(const char *s) {
    if (!s || !*s) return 0;
    char *endp = NULL;
    unsigned long long v = strtoull(s, &endp, 10);
    if (endp && *endp) {
        char c = *endp;
        if (c == 'k' || c == 'K') v *= 1024ULL;
        else if (c == 'm' || c == 'M') v *= 1024ULL * 1024ULL;
        else if (c == 'g' || c == 'G') v *= 1024ULL * 1024ULL * 1024ULL;
    }
    return (uint64_t)v;
}

/* Shared helper for pshd_submit, pshd_stream, and pshd_exec */
static int submit_common_id(char *nam, char **args, uint32_t base_flags, uint32_t *out_id) {
    if (ensure_connected() < 0) return 2;
    uint32_t flags = base_flags, timeout_ms = 0, grace_ms = PSHD_DEFAULT_GRACE;
    uint32_t debounce_ms = 0, max_bytes = PSHD_DEFAULT_CHUNK;
    uint64_t rlimit_fsize = 0;
    uint16_t pty_rows = 24, pty_cols = 80;
    const char *cwd = "";
    const char *slot = "";
    const char *out_file = "";
    const char *stdin_file = "";
    const char *stdin_data = NULL;
    const char *envs[PSHD_MAX_ENV_DELTAS];
    uint32_t envc = 0;

    /* Optional DAG / pool / sandbox extension fields */
    char pool_buf[PSHD_MAX_SLOT_LEN + 1];
    pool_buf[0] = '\0';
    uint32_t pool_limit = 0;
    uint32_t deps[PSHD_MAX_DEPS];
    uint32_t depc = 0;
    uint64_t rlimit_as = 0;
    uint32_t rlimit_cpu = 0, rlimit_nofile = 0, rlimit_nproc = 0;
    uint32_t ll_modes[PSHD_MAX_LANDLOCK];
    const char *ll_paths[PSHD_MAX_LANDLOCK];
    uint32_t llc = 0;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-c") && args[1]) { cwd = args[1]; args += 2; }
        else if (!strcmp(*args, "-o") && args[1]) { out_file = args[1]; args += 2; }
        else if (!strcmp(*args, "--stdin-file") && args[1]) { stdin_file = args[1]; args += 2; }
        else if (!strcmp(*args, "--stdin") && args[1]) { stdin_data = args[1]; args += 2; }
        else if (!strcmp(*args, "-t") && args[1]) { timeout_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-g") && args[1]) { grace_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-d") && args[1]) { debounce_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-m") && args[1]) { max_bytes = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-f") && args[1]) { rlimit_fsize = parse_size_bytes(args[1]); args += 2; }
        else if (!strcmp(*args, "-s") && args[1]) { slot = args[1]; args += 2; }
        else if (!strcmp(*args, "-q") && args[1]) {
            const char *qs = args[1];
            const char *colon = strchr(qs, ':');
            size_t nlen = colon ? (size_t)(colon - qs) : strlen(qs);
            if (nlen == 0 || nlen > PSHD_MAX_SLOT_LEN) { zwarnnam(nam, "invalid pool: %s", qs); return 1; }
            memcpy(pool_buf, qs, nlen);
            pool_buf[nlen] = '\0';
            if (colon && colon[1]) pool_limit = (uint32_t)strtoul(colon + 1, NULL, 10);
            args += 2;
        } else if ((!strcmp(*args, "--after") || !strcmp(*args, "--after-ok")) && args[1]) {
            if (!strcmp(*args, "--after-ok")) flags |= PSHD_JOB_AFTER_OK;
            const char *p = args[1];
            while (*p) {
                char *ep = NULL;
                unsigned long v = strtoul(p, &ep, 10);
                if (ep == p || v == 0) { zwarnnam(nam, "invalid dep id: %s", args[1]); return 1; }
                if (depc >= PSHD_MAX_DEPS) { zwarnnam(nam, "too many dependencies"); return 1; }
                deps[depc++] = (uint32_t)v;
                if (*ep == ',') p = ep + 1;
                else if (*ep == '\0') break;
                else { zwarnnam(nam, "invalid dep id: %s", args[1]); return 1; }
            }
            args += 2;
        } else if (!strcmp(*args, "--landlock-ro") && args[1]) {
            if (llc >= PSHD_MAX_LANDLOCK) { zwarnnam(nam, "too many landlock rules"); return 1; }
            ll_modes[llc] = PSHD_LL_RO; ll_paths[llc++] = args[1]; args += 2;
        } else if (!strcmp(*args, "--landlock-rw") && args[1]) {
            if (llc >= PSHD_MAX_LANDLOCK) { zwarnnam(nam, "too many landlock rules"); return 1; }
            ll_modes[llc] = PSHD_LL_RW; ll_paths[llc++] = args[1]; args += 2;
        } else if (!strcmp(*args, "--landlock-exec") && args[1]) {
            if (llc >= PSHD_MAX_LANDLOCK) { zwarnnam(nam, "too many landlock rules"); return 1; }
            ll_modes[llc] = PSHD_LL_EXEC; ll_paths[llc++] = args[1]; args += 2;
        } else if (!strcmp(*args, "--no-net")) { flags |= PSHD_JOB_NO_NET; args++; }
        else if (!strcmp(*args, "--mem-max") && args[1]) { rlimit_as = parse_size_bytes(args[1]); args += 2; }
        else if (!strcmp(*args, "--cpu-max") && args[1]) { rlimit_cpu = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "--nofile-max") && args[1]) { rlimit_nofile = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "--nproc-max") && args[1]) { rlimit_nproc = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if ((!strcmp(*args, "-e") || !strcmp(*args, "-u")) && args[1]) {
            if (envc >= PSHD_MAX_ENV_DELTAS) { zwarnnam(nam, "too many env deltas"); return 1; }
            envs[envc++] = args[1];
            args += 2;
        } else if (!strcmp(*args, "-p") && args[1]) {
            flags |= PSHD_JOB_PTY;
            unsigned r = 24, c = 80;
            if (sscanf(args[1], "%ux%u", &r, &c) == 2 && r > 0 && c > 0 && r <= 65535 && c <= 65535) {
                pty_rows = (uint16_t)r; pty_cols = (uint16_t)c;
            }
            args += 2;
        } else if (!strcmp(*args, "-D")) { flags |= PSHD_JOB_DETACHED; args++; }
        else if (!strcmp(*args, "-S")) { flags |= PSHD_JOB_SEPARATE_STDERR; args++; }
        else if (!strcmp(*args, "-P")) { flags |= PSHD_JOB_STREAM_PROGRESS; args++; }
        else if (!strcmp(*args, "-I")) { flags |= PSHD_JOB_STDIN_PIPE; args++; }
        else if (!strcmp(*args, "-F")) { flags |= PSHD_JOB_SPILL_FULL; args++; }
        else if (!strcmp(*args, "-l")) { flags |= PSHD_JOB_LINE_MODE; args++; }
        else if (!strcmp(*args, "-E")) { flags |= PSHD_JOB_CLEAN_ENV; args++; }
        else if (!strcmp(*args, "-0")) { flags |= PSHD_JOB_NUL_MODE; args++; }
        else if (!strcmp(*args, "--content-length")) { flags |= PSHD_JOB_CONTENT_LENGTH; args++; }
        else if (!strcmp(*args, "--vterm")) { flags |= PSHD_JOB_PTY | PSHD_JOB_VTERM; args++; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args) { zwarnnam(nam, "missing command"); return 1; }

    int has_ext = (pool_buf[0] != '\0' || depc > 0 || rlimit_as > 0 ||
                   rlimit_cpu > 0 || rlimit_nofile > 0 || rlimit_nproc > 0 || llc > 0);
    if (has_ext) flags |= PSHD_JOB_HAS_EXT;

    uint32_t argc = 0;
    for (char **a = args; *a; a++) argc++;
    if (argc == 0 || argc > PSHD_MAX_ARGC) { zwarnnam(nam, "invalid argc"); return 1; }

    raw_slice_t slot_s = pshd_unmeta_slice(slot);
    raw_slice_t cwd_s  = pshd_unmeta_slice(cwd);
    raw_slice_t of_s   = pshd_unmeta_slice(out_file);
    raw_slice_t sf_s   = pshd_unmeta_slice(stdin_file);
    raw_slice_t sd_s   = stdin_data ? pshd_unmeta_slice(stdin_data) : (raw_slice_t){"", 0, NULL};
    raw_slice_t pool_s = pool_buf[0] ? pshd_unmeta_slice(pool_buf) : (raw_slice_t){"", 0, NULL};
    raw_slice_t env_stack[64];
    raw_slice_t *env_s = envc <= 64 ? env_stack : (raw_slice_t *)malloc(envc * sizeof(raw_slice_t));
    raw_slice_t arg_s[PSHD_MAX_ARGC];
    raw_slice_t ll_s[PSHD_MAX_LANDLOCK];
    if (envc > 64 && !env_s) {
        pshd_slice_free(&slot_s, 0); pshd_slice_free(&cwd_s, 0);
        pshd_slice_free(&of_s, 0); pshd_slice_free(&sf_s, 0);
        pshd_slice_free(&sd_s, 0); pshd_slice_free(&pool_s, 0);
        return 1;
    }

    size_t total_base = 32u + 4u + slot_s.len + 4u + cwd_s.len + 4u + of_s.len +
                        4u + sf_s.len + 4u + 4u + 4u;
    for (uint32_t i = 0; i < envc; i++) {
        env_s[i] = pshd_unmeta_slice(envs[i]);
        total_base += 4u + env_s[i].len;
    }
    for (uint32_t i = 0; i < argc; i++) {
        arg_s[i] = pshd_unmeta_slice(args[i]);
        total_base += 4u + arg_s[i].len;
    }
    for (uint32_t i = 0; i < llc; i++) {
        ll_s[i] = pshd_unmeta_slice(ll_paths[i]);
    }
    if (has_ext) {
        total_base += 8u + pool_s.len + 4u + (size_t)depc * 4u + 24u;
        for (uint32_t i = 0; i < llc; i++) total_base += 8u + ll_s[i].len;
    }

    int stdin_memfd = -1;
    size_t inline_sd_len = sd_s.len;
    if (sd_s.len > 0 && (total_base + sd_s.len > PSHD_MAX_FRAME || sd_s.len > 512u * 1024u)) {
        stdin_memfd = cli_create_memfd(sd_s.ptr, sd_s.len);
        if (stdin_memfd >= 0) {
            flags |= PSHD_JOB_STDIN_MEMFD;
            inline_sd_len = 0;
        }
    }
    size_t total = total_base + inline_sd_len;

    int rc = 1;
    if (total <= PSHD_MAX_FRAME) {
        uint8_t stack_buf[4096];
        uint8_t *heap_buf = NULL;
        uint8_t *buf = (total <= sizeof(stack_buf)) ? stack_buf : (heap_buf = (uint8_t *)malloc(total));
        if (buf) {
            size_t off = 0;
            pshd_put_u32(buf + off, flags);        off += 4;
            pshd_put_u32(buf + off, timeout_ms);   off += 4;
            pshd_put_u32(buf + off, grace_ms);     off += 4;
            pshd_put_u32(buf + off, debounce_ms);  off += 4;
            pshd_put_u32(buf + off, max_bytes);    off += 4;
            pshd_put_u64(buf + off, rlimit_fsize); off += 8;
            pshd_put_u16(buf + off, pty_rows);     off += 2;
            pshd_put_u16(buf + off, pty_cols);     off += 2;

            pshd_put_u32(buf + off, (uint32_t)slot_s.len); off += 4;
            if (slot_s.len > 0) { memcpy(buf + off, slot_s.ptr, slot_s.len); off += slot_s.len; }
            pshd_put_u32(buf + off, (uint32_t)cwd_s.len); off += 4;
            if (cwd_s.len > 0) { memcpy(buf + off, cwd_s.ptr, cwd_s.len); off += cwd_s.len; }
            pshd_put_u32(buf + off, (uint32_t)of_s.len); off += 4;
            if (of_s.len > 0) { memcpy(buf + off, of_s.ptr, of_s.len); off += of_s.len; }
            pshd_put_u32(buf + off, (uint32_t)sf_s.len); off += 4;
            if (sf_s.len > 0) { memcpy(buf + off, sf_s.ptr, sf_s.len); off += sf_s.len; }
            pshd_put_u32(buf + off, (uint32_t)inline_sd_len); off += 4;
            if (inline_sd_len > 0) { memcpy(buf + off, sd_s.ptr, inline_sd_len); off += inline_sd_len; }

            pshd_put_u32(buf + off, envc); off += 4;
            for (uint32_t i = 0; i < envc; i++) {
                pshd_put_u32(buf + off, (uint32_t)env_s[i].len); off += 4;
                if (env_s[i].len > 0) { memcpy(buf + off, env_s[i].ptr, env_s[i].len); off += env_s[i].len; }
            }
            pshd_put_u32(buf + off, argc); off += 4;
            for (uint32_t i = 0; i < argc; i++) {
                pshd_put_u32(buf + off, (uint32_t)arg_s[i].len); off += 4;
                if (arg_s[i].len > 0) { memcpy(buf + off, arg_s[i].ptr, arg_s[i].len); off += arg_s[i].len; }
            }
            if (has_ext) {
                pshd_put_u32(buf + off, pool_limit); off += 4;
                pshd_put_u32(buf + off, (uint32_t)pool_s.len); off += 4;
                if (pool_s.len > 0) { memcpy(buf + off, pool_s.ptr, pool_s.len); off += pool_s.len; }
                pshd_put_u32(buf + off, depc); off += 4;
                for (uint32_t i = 0; i < depc; i++) { pshd_put_u32(buf + off, deps[i]); off += 4; }
                pshd_put_u64(buf + off, rlimit_as);     off += 8;
                pshd_put_u32(buf + off, rlimit_cpu);    off += 4;
                pshd_put_u32(buf + off, rlimit_nofile); off += 4;
                pshd_put_u32(buf + off, rlimit_nproc);  off += 4;
                pshd_put_u32(buf + off, llc);           off += 4;
                for (uint32_t i = 0; i < llc; i++) {
                    pshd_put_u32(buf + off, ll_modes[i]); off += 4;
                    pshd_put_u32(buf + off, (uint32_t)ll_s[i].len); off += 4;
                    if (ll_s[i].len > 0) { memcpy(buf + off, ll_s[i].ptr, ll_s[i].len); off += ll_s[i].len; }
                }
            }

            uint32_t req = next_req_id++;
            int sr = send_frame_nb(PSHD_MSG_SUBMIT, req, buf, (uint32_t)off, stdin_memfd, 0);
            if (stdin_memfd >= 0) { close(stdin_memfd); stdin_memfd = -1; }
            if (sr < 0) {
                rc = 2;
            } else {
                uint32_t rtype = 0, rlen = 0;
                uint8_t *rpl = NULL;
                int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
                if (rr <= 0) rc = 2;
                else if (rtype == PSHD_MSG_ACK && rlen == 4u) {
                    uint32_t jid = pshd_get_u32(rpl);
                    if (out_id) {
                        *out_id = jid;
                    } else {
                        char idbuf[32];
                        snprintf(idbuf, sizeof(idbuf), "%u", jid);
                        setsparam("REPLY", ztrdup(idbuf));
                    }
                    rc = 0;
                } else {
                    setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
                    err_param_dirty = 1;
                    rc = 1;
                }
                free(rpl);
            }
            free(heap_buf);
        }
    }

    if (stdin_memfd >= 0) close(stdin_memfd);
    pshd_slice_free(&slot_s, 0);
    pshd_slice_free(&cwd_s, 0);
    pshd_slice_free(&of_s, 0);
    pshd_slice_free(&sf_s, 0);
    pshd_slice_free(&sd_s, 0);
    pshd_slice_free(&pool_s, 0);
    for (uint32_t i = 0; i < envc; i++) pshd_slice_free(&env_s[i], 0);
    if (env_s != env_stack) free(env_s);
    for (uint32_t i = 0; i < argc; i++) pshd_slice_free(&arg_s[i], 0);
    for (uint32_t i = 0; i < llc; i++) pshd_slice_free(&ll_s[i], 0);
    return rc;
}

static int bin_pshd_submit(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    return submit_common_id(nam, args, 0u, NULL);
}

static int bin_pshd_stream(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    return submit_common_id(nam, args, PSHD_JOB_STREAM_BIDIR | PSHD_JOB_STDIN_PIPE, NULL);
}

/* pshd_listen [-m mode] [-l] [-r] [-c max_chunk] <path> */
static int bin_pshd_listen(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    uint32_t flags = 0, mode = 0600u, max_chunk = PSHD_DEFAULT_CHUNK;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-m") && args[1]) { mode = (uint32_t)strtoul(args[1], NULL, 8); args += 2; }
        else if (!strcmp(*args, "-c") && args[1]) { max_chunk = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-l")) { flags |= PSHD_SOCK_LINE_MODE; args++; }
        else if (!strcmp(*args, "-0")) { flags |= PSHD_SOCK_NUL_MODE; args++; }
        else if (!strcmp(*args, "--content-length")) { flags |= PSHD_SOCK_CONTENT_LENGTH; args++; }
        else if (!strcmp(*args, "--http")) { flags |= PSHD_SOCK_HTTP_SERVER; args++; }
        else if (!strcmp(*args, "-r")) { flags |= PSHD_SOCK_UNLINK_STALE; args++; }
        else if (!strcmp(*args, "-U")) { flags |= PSHD_SOCK_SAME_UID; args++; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args) { zwarnnam(nam, "missing socket path"); return 1; }

    int plen_i = 0;
    char *path_u = ztrdup(*args); unmetafy(path_u, &plen_i);
    if (plen_i <= 0 || plen_i > (int)PSHD_MAX_SOCK_PATH) { zsfree(path_u); return 1; }

    size_t total = 16u + (size_t)plen_i;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) { zsfree(path_u); return 1; }
    pshd_put_u32(buf + 0, flags);
    pshd_put_u32(buf + 4, mode);
    pshd_put_u32(buf + 8, max_chunk);
    pshd_put_u32(buf + 12, (uint32_t)plen_i);
    memcpy(buf + 16, path_u, (size_t)plen_i);
    zsfree(path_u);

    uint32_t req = next_req_id++;
    int sr = send_frame_nb(PSHD_MSG_SOCK_LISTEN, req, buf, (uint32_t)total, -1, 0);
    free(buf);
    if (sr < 0) return 2;

    uint32_t rtype = 0, rlen = 0;
    uint8_t *rpl = NULL;
    int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
    int rc = 1;
    if (rr <= 0) rc = 2;
    else if (rtype == PSHD_MSG_ACK && (rlen == 4u || rlen == 6u)) {
        char idbuf[32];
        snprintf(idbuf, sizeof(idbuf), "%u", pshd_get_u32(rpl));
        setsparam("REPLY", ztrdup(idbuf));
        if (rlen == 6u) {
            setiparam("PSHD_LISTEN_PORT", (zlong)pshd_get_u16(rpl + 4));
        }
        rc = 0;
    } else {
        setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
        err_param_dirty = 1;
    }
    free(rpl);
    return rc;
}

/* pshd_connect [-l] [-c max_chunk] <path> */
static int bin_pshd_connect(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    uint32_t flags = 0, max_chunk = PSHD_DEFAULT_CHUNK;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-c") && args[1]) { max_chunk = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-l")) { flags |= PSHD_SOCK_LINE_MODE; args++; }
        else if (!strcmp(*args, "-0")) { flags |= PSHD_SOCK_NUL_MODE; args++; }
        else if (!strcmp(*args, "--content-length")) { flags |= PSHD_SOCK_CONTENT_LENGTH; args++; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args) { zwarnnam(nam, "missing socket path"); return 1; }

    int plen_i = 0;
    char *path_u = ztrdup(*args); unmetafy(path_u, &plen_i);
    if (plen_i <= 0 || plen_i > (int)PSHD_MAX_SOCK_PATH) { zsfree(path_u); return 1; }

    size_t total = 16u + (size_t)plen_i;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) { zsfree(path_u); return 1; }
    pshd_put_u32(buf + 0, flags);
    pshd_put_u32(buf + 4, 0600u);
    pshd_put_u32(buf + 8, max_chunk);
    pshd_put_u32(buf + 12, (uint32_t)plen_i);
    memcpy(buf + 16, path_u, (size_t)plen_i);
    zsfree(path_u);

    uint32_t req = next_req_id++;
    int sr = send_frame_nb(PSHD_MSG_SOCK_CONNECT, req, buf, (uint32_t)total, -1, 0);
    free(buf);
    if (sr < 0) return 2;

    uint32_t rtype = 0, rlen = 0;
    uint8_t *rpl = NULL;
    int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
    int rc = 1;
    if (rr <= 0) rc = 2;
    else if (rtype == PSHD_MSG_ACK && (rlen == 4u || rlen == 6u)) {
        char idbuf[32];
        snprintf(idbuf, sizeof(idbuf), "%u", pshd_get_u32(rpl));
        setsparam("REPLY", ztrdup(idbuf));
        if (rlen == 6u) {
            setiparam("PSHD_LISTEN_PORT", (zlong)pshd_get_u16(rpl + 4));
        }
        rc = 0;
    } else {
        setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
        err_param_dirty = 1;
    }
    free(rpl);
    return rc;
}

static int send_data_common(char *nam, char **args, uint32_t msg_type, const char *usage) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: %s", usage); return 1; }
    uint32_t cid = (uint32_t)strtoul(args[0], NULL, 10);
    args++;
    uint32_t sflags = 0;
    int wrap_cl = 0;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-e")) { sflags |= PSHD_STDIN_EOF; args++; }
        else if (!strcmp(*args, "-L") || !strcmp(*args, "--content-length")) { wrap_cl = 1; args++; }
        else break;
    }
    raw_slice_t data_s = *args ? pshd_unmeta_slice(*args) : (raw_slice_t){"", 0, NULL};
    char cl_hdr[48];
    size_t cl_len = 0;
    if (wrap_cl) {
        int n = snprintf(cl_hdr, sizeof(cl_hdr), "Content-Length: %zu\r\n\r\n", data_s.len);
        if (n > 0) cl_len = (size_t)n;
    }
    size_t plen = 8u + cl_len + data_s.len;
    if (plen > PSHD_MAX_FRAME) { pshd_slice_free(&data_s, 0); return 1; }
    uint8_t stack_pl[4096];
    uint8_t *heap_pl = NULL;
    uint8_t *pl = (plen <= sizeof(stack_pl)) ? stack_pl : (heap_pl = (uint8_t *)malloc(plen));
    if (!pl) { pshd_slice_free(&data_s, 0); return 1; }
    pshd_put_u32(pl + 0, cid);
    pshd_put_u32(pl + 4, sflags);
    if (cl_len > 0) memcpy(pl + 8, cl_hdr, cl_len);
    if (data_s.len > 0) memcpy(pl + 8 + cl_len, data_s.ptr, data_s.len);
    int sr = send_frame_nb(msg_type, next_req_id++, pl, (uint32_t)plen, -1, 0);
    free(heap_pl);
    pshd_slice_free(&data_s, 0);
    return sr < 0 ? 2 : 0;
}

static int bin_pshd_sock_send(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    return send_data_common(nam, args, PSHD_MSG_SOCK_SEND, "pshd_sock_send <conn_id> [-L|--content-length] [-e] [data]");
}

static int bin_pshd_sock_close(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: pshd_sock_close <id>"); return 1; }
    uint8_t pl[4];
    pshd_put_u32(pl, (uint32_t)strtoul(args[0], NULL, 10));
    return send_frame_nb(PSHD_MSG_SOCK_CLOSE, next_req_id++, pl, 4u, -1, 0) < 0 ? 2 : 0;
}

/* pshd_http_reply <conn_id> [-s status] [-H "Name: Val"]... [-c] [body] */
static int bin_pshd_http_reply(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) {
        zwarnnam(nam, "usage: pshd_http_reply <conn_id> [-s status] [-H hdr]... [-c] [body]");
        return 1;
    }
    uint32_t cid = (uint32_t)strtoul(args[0], NULL, 10);
    args++;
    uint32_t status = 200u, rflags = 0u;
    const char *hdrs[PSHD_MAX_HTTP_HDRS];
    uint32_t hc = 0;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-s") && args[1]) { status = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-H") && args[1]) {
            if (hc >= PSHD_MAX_HTTP_HDRS) { zwarnnam(nam, "too many headers"); return 1; }
            hdrs[hc++] = args[1]; args += 2;
        } else if (!strcmp(*args, "-c")) { rflags |= PSHD_HTTP_SRV_CLOSE; args++; }
        else break;
    }
    raw_slice_t body_s = *args ? pshd_unmeta_slice(*args) : (raw_slice_t){"", 0, NULL};
    raw_slice_t hdr_s[PSHD_MAX_HTTP_HDRS];
    size_t htotal = 0;
    for (uint32_t i = 0; i < hc; i++) {
        hdr_s[i] = pshd_unmeta_slice(hdrs[i]);
        htotal += hdr_s[i].len + 2u; /* +\r\n */
    }
    size_t plen = 20u + htotal + body_s.len;
    int rc = 1;
    if (plen <= PSHD_MAX_FRAME) {
        uint8_t stack_pl[4096];
        uint8_t *heap_pl = NULL;
        uint8_t *pl = (plen <= sizeof(stack_pl)) ? stack_pl : (heap_pl = (uint8_t *)malloc(plen));
        if (pl) {
            size_t off = 0;
            pshd_put_u32(pl + off, cid); off += 4;
            pshd_put_u32(pl + off, status); off += 4;
            pshd_put_u32(pl + off, rflags); off += 4;
            pshd_put_u32(pl + off, (uint32_t)htotal); off += 4;
            for (uint32_t i = 0; i < hc; i++) {
                if (hdr_s[i].len > 0) { memcpy(pl + off, hdr_s[i].ptr, hdr_s[i].len); off += hdr_s[i].len; }
                pl[off++] = '\r'; pl[off++] = '\n';
            }
            pshd_put_u32(pl + off, (uint32_t)body_s.len); off += 4;
            if (body_s.len > 0) { memcpy(pl + off, body_s.ptr, body_s.len); off += body_s.len; }
            rc = send_frame_nb(PSHD_MSG_HTTP_SRV_REPLY, next_req_id++, pl, (uint32_t)off, -1, 0) < 0 ? 2 : 0;
            free(heap_pl);
        }
    }
    pshd_slice_free(&body_s, 0);
    for (uint32_t i = 0; i < hc; i++) pshd_slice_free(&hdr_s[i], 0);
    return rc;
}

/* Shared HTTP / WebSocket request serializer (msg_type = PSHD_MSG_HTTP_REQ or PSHD_MSG_WS_OPEN) */
static int http_or_ws_common(char *nam, char **args, uint32_t msg_type) {
    if (ensure_connected() < 0) return 2;
    uint32_t flags = 0, timeout_ms = 0, conn_timeout_ms = 0, max_bytes = PSHD_DEFAULT_CHUNK;
    const char *method = NULL;
    const char *cainfo = "";
    const char *unix_sock = "";
    const char *in_file = "";
    const char *out_file = "";
    const char *proxy = "";
    const char *noproxy = "";
    const char *body = NULL;
    const char *hdrs[PSHD_MAX_HTTP_HDRS];
    uint32_t hc = 0;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-X") && args[1]) { method = args[1]; args += 2; }
        else if (!strcmp(*args, "-H") && args[1]) {
            if (hc >= PSHD_MAX_HTTP_HDRS) { zwarnnam(nam, "too many headers"); return 1; }
            hdrs[hc++] = args[1]; args += 2;
        } else if (!strcmp(*args, "-d") && args[1]) { body = args[1]; args += 2; }
        else if ((!strcmp(*args, "-f") || !strcmp(*args, "--data-file")) && args[1]) { in_file = args[1]; args += 2; }
        else if (!strcmp(*args, "-o") && args[1]) { out_file = args[1]; args += 2; }
        else if (!strcmp(*args, "-t") && args[1]) { timeout_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "--connect-timeout") && args[1]) { conn_timeout_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-m") && args[1]) { max_bytes = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "--cacert") && args[1]) { cainfo = args[1]; args += 2; }
        else if (!strcmp(*args, "--unix-socket") && args[1]) { unix_sock = args[1]; args += 2; }
        else if (!strcmp(*args, "--proxy") && args[1]) { proxy = args[1]; args += 2; }
        else if (!strcmp(*args, "--noproxy") && args[1]) { noproxy = args[1]; args += 2; }
        else if (!strcmp(*args, "--compressed")) { flags |= PSHD_HTTP_COMPRESSED; args++; }
        else if (!strcmp(*args, "--sse")) { flags |= PSHD_HTTP_SSE; args++; }
        else if (!strcmp(*args, "-s")) { flags |= PSHD_HTTP_STREAM_CHUNKS; args++; }
        else if (!strcmp(*args, "-l")) { flags |= PSHD_HTTP_STREAM_LINES; args++; }
        else if (!strcmp(*args, "-I")) { flags |= PSHD_HTTP_NOBODY; args++; }
        else if (!strcmp(*args, "-k")) { flags |= PSHD_HTTP_INSECURE_TLS; args++; }
        else if (!strcmp(*args, "-L")) { flags |= PSHD_HTTP_FOLLOW_REDIR; args++; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args) { zwarnnam(nam, "missing url"); return 1; }
    if (!method) {
        if (flags & PSHD_HTTP_NOBODY) method = "HEAD";
        else if (in_file[0] || body) method = "POST";
        else method = "GET";
    }

    int mlen = 0, ulen = 0, calen = 0, uslen = 0, iflen = 0, oflen = 0, pxlen = 0, nplen = 0, blen = 0;
    char *method_u = ztrdup(method); unmetafy(method_u, &mlen);
    char *url_u    = ztrdup(*args);  unmetafy(url_u, &ulen);
    char *ca_u     = ztrdup(cainfo); unmetafy(ca_u, &calen);
    char *us_u     = ztrdup(unix_sock); unmetafy(us_u, &uslen);
    char *if_u     = ztrdup(in_file); unmetafy(if_u, &iflen);
    char *of_u     = ztrdup(out_file); unmetafy(of_u, &oflen);
    char *px_u     = ztrdup(proxy); unmetafy(px_u, &pxlen);
    char *np_u     = ztrdup(noproxy); unmetafy(np_u, &nplen);
    char *body_u   = body ? ztrdup(body) : NULL;
    if (body_u) unmetafy(body_u, &blen);

    char *hdr_u[PSHD_MAX_HTTP_HDRS]; int hdr_l[PSHD_MAX_HTTP_HDRS];
    size_t total_base = 16u + 4u + (size_t)mlen + 4u + (size_t)ulen + 4u + (size_t)calen +
                        4u + (size_t)uslen + 4u + (size_t)iflen + 4u + (size_t)oflen +
                        4u + (size_t)pxlen + 4u + (size_t)nplen + 4u + 4u;
    for (uint32_t i = 0; i < hc; i++) {
        hdr_u[i] = ztrdup(hdrs[i]); unmetafy(hdr_u[i], &hdr_l[i]);
        total_base += 4u + (size_t)hdr_l[i];
    }

    int body_memfd = -1;
    size_t inline_blen = (size_t)blen;
    if (msg_type == PSHD_MSG_HTTP_REQ && body_u && blen > 0 &&
        (total_base + (size_t)blen > PSHD_MAX_FRAME || (size_t)blen > 512u * 1024u)) {
        body_memfd = cli_create_memfd(body_u, (size_t)blen);
        if (body_memfd >= 0) {
            flags |= PSHD_HTTP_BODY_MEMFD;
            inline_blen = 0;
        }
    }
    size_t total = total_base + inline_blen;

    int rc = 1;
    if (total <= PSHD_MAX_FRAME) {
        uint8_t *buf = (uint8_t *)malloc(total);
        if (buf) {
            size_t off = 0;
            pshd_put_u32(buf + off, flags);           off += 4;
            pshd_put_u32(buf + off, timeout_ms);      off += 4;
            pshd_put_u32(buf + off, conn_timeout_ms); off += 4;
            pshd_put_u32(buf + off, max_bytes);       off += 4;

            pshd_put_u32(buf + off, (uint32_t)mlen); off += 4;
            memcpy(buf + off, method_u, (size_t)mlen); off += (size_t)mlen;
            pshd_put_u32(buf + off, (uint32_t)ulen); off += 4;
            memcpy(buf + off, url_u, (size_t)ulen); off += (size_t)ulen;
            pshd_put_u32(buf + off, (uint32_t)calen); off += 4;
            if (calen > 0) { memcpy(buf + off, ca_u, (size_t)calen); off += (size_t)calen; }
            pshd_put_u32(buf + off, (uint32_t)uslen); off += 4;
            if (uslen > 0) { memcpy(buf + off, us_u, (size_t)uslen); off += (size_t)uslen; }
            pshd_put_u32(buf + off, (uint32_t)iflen); off += 4;
            if (iflen > 0) { memcpy(buf + off, if_u, (size_t)iflen); off += (size_t)iflen; }
            pshd_put_u32(buf + off, (uint32_t)oflen); off += 4;
            if (oflen > 0) { memcpy(buf + off, of_u, (size_t)oflen); off += (size_t)oflen; }
            pshd_put_u32(buf + off, (uint32_t)pxlen); off += 4;
            if (pxlen > 0) { memcpy(buf + off, px_u, (size_t)pxlen); off += (size_t)pxlen; }
            pshd_put_u32(buf + off, (uint32_t)nplen); off += 4;
            if (nplen > 0) { memcpy(buf + off, np_u, (size_t)nplen); off += (size_t)nplen; }

            pshd_put_u32(buf + off, hc); off += 4;
            for (uint32_t i = 0; i < hc; i++) {
                pshd_put_u32(buf + off, (uint32_t)hdr_l[i]); off += 4;
                memcpy(buf + off, hdr_u[i], (size_t)hdr_l[i]); off += (size_t)hdr_l[i];
            }
            pshd_put_u32(buf + off, (uint32_t)inline_blen); off += 4;
            if (inline_blen > 0 && body_u) { memcpy(buf + off, body_u, inline_blen); off += inline_blen; }

            uint32_t req = next_req_id++;
            int sr = send_frame_nb(msg_type, req, buf, (uint32_t)off, body_memfd, 1);
            if (body_memfd >= 0) { close(body_memfd); body_memfd = -1; }
            pshd_secure_wipe(buf, total);
            free(buf);
            if (sr < 0) {
                rc = 2;
            } else {
                uint32_t rtype = 0, rlen = 0;
                uint8_t *rpl = NULL;
                int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
                if (rr <= 0) rc = 2;
                else if (rtype == PSHD_MSG_ACK && rlen == 4u) {
                    char idbuf[32];
                    snprintf(idbuf, sizeof(idbuf), "%u", pshd_get_u32(rpl));
                    setsparam("REPLY", ztrdup(idbuf));
                    rc = 0;
                } else {
                    setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
                    err_param_dirty = 1;
                }
                free(rpl);
            }
        }
    }

    if (body_memfd >= 0) close(body_memfd);
    zsfree(method_u); zsfree(url_u); zsfree(ca_u); zsfree(us_u); zsfree(if_u); zsfree(of_u);
    if (px_u) { pshd_secure_wipe(px_u, (size_t)pxlen); zsfree(px_u); }
    zsfree(np_u);
    if (body_u) { pshd_secure_wipe(body_u, (size_t)blen); zsfree(body_u); }
    for (uint32_t i = 0; i < hc; i++) { pshd_secure_wipe(hdr_u[i], (size_t)hdr_l[i]); zsfree(hdr_u[i]); }
    return rc;
}

static int bin_pshd_http(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    return http_or_ws_common(nam, args, PSHD_MSG_HTTP_REQ);
}

static int bin_pshd_ws_open(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    return http_or_ws_common(nam, args, PSHD_MSG_WS_OPEN);
}

/* pshd_ws_send <ws_id> [-b] [-p] [data] */
static int bin_pshd_ws_send(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: pshd_ws_send <ws_id> [-b] [-p] [data]"); return 1; }
    uint32_t wid = (uint32_t)strtoul(args[0], NULL, 10);
    args++;
    uint32_t wflags = PSHD_WS_TEXT;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-b")) { wflags = PSHD_WS_BINARY; args++; }
        else if (!strcmp(*args, "-p")) { wflags = PSHD_WS_PING; args++; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    raw_slice_t data_s = *args ? pshd_unmeta_slice(*args) : (raw_slice_t){"", 0, NULL};
    size_t plen = 8u + data_s.len;
    if (plen > PSHD_MAX_FRAME) { pshd_slice_free(&data_s, 0); return 1; }
    uint8_t stack_pl[4096];
    uint8_t *heap_pl = NULL;
    uint8_t *pl = (plen <= sizeof(stack_pl)) ? stack_pl : (heap_pl = (uint8_t *)malloc(plen));
    if (!pl) { pshd_slice_free(&data_s, 0); return 1; }
    pshd_put_u32(pl + 0, wid);
    pshd_put_u32(pl + 4, wflags);
    if (data_s.len > 0) memcpy(pl + 8, data_s.ptr, data_s.len);
    int sr = send_frame_nb(PSHD_MSG_WS_SEND, next_req_id++, pl, (uint32_t)plen, -1, 0);
    free(heap_pl);
    pshd_slice_free(&data_s, 0);
    return sr < 0 ? 2 : 0;
}

/* pshd_ws_close <ws_id> [code] */
static int bin_pshd_ws_close(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: pshd_ws_close <ws_id> [code]"); return 1; }
    uint32_t wid = (uint32_t)strtoul(args[0], NULL, 10);
    uint16_t code = args[1] ? (uint16_t)strtoul(args[1], NULL, 10) : 1000u;
    uint8_t pl[6];
    pshd_put_u32(pl + 0, wid);
    pshd_put_u16(pl + 4, code);
    return send_frame_nb(PSHD_MSG_WS_CLOSE, next_req_id++, pl, 6u, -1, 0) < 0 ? 2 : 0;
}

static int batch_extract_data(const ev_node_t *ev, uint32_t *out_id, uint32_t *out_sub,
                              const char **out_data, uint32_t *out_len) {
    if (!ev || !ev->pl) return 0;
    if (ev->type == PSHD_MSG_STREAM_DATA && ev->plen >= 12u) {
        uint32_t dlen = pshd_get_u32(ev->pl + 8);
        if (12u + dlen > ev->plen) return 0;
        *out_id = pshd_get_u32(ev->pl + 0);
        *out_sub = pshd_get_u32(ev->pl + 4);
        *out_data = (const char *)(ev->pl + 12);
        *out_len = dlen;
        return 1;
    }
    if ((ev->type == PSHD_MSG_SOCK_DATA || ev->type == PSHD_MSG_HTTP_DATA) && ev->plen >= 8u) {
        uint32_t dlen = pshd_get_u32(ev->pl + 4);
        if (8u + dlen > ev->plen) return 0;
        *out_id = pshd_get_u32(ev->pl + 0);
        *out_sub = 0;
        *out_data = (const char *)(ev->pl + 8);
        *out_len = dlen;
        return 1;
    }
    if (ev->type == PSHD_MSG_WS_MSG && ev->plen >= 12u) {
        uint32_t dlen = pshd_get_u32(ev->pl + 8);
        if (12u + dlen > ev->plen) return 0;
        *out_id = pshd_get_u32(ev->pl + 0);
        *out_sub = pshd_get_u32(ev->pl + 4);
        *out_data = (const char *)(ev->pl + 12);
        *out_len = dlen;
        return 1;
    }
    return 0;
}

static int deliver_batch_event(ev_node_t *first, char *batch_var, int batch_max) {
    uint32_t id = 0, sub = 0, dlen = 0;
    const char *dptr = NULL;
    if (!batch_extract_data(first, &id, &sub, &dptr, &dlen)) {
        queue_signals();
        setiparam("PSHD_BATCH_COUNT", 0);
        setaparam(batch_var, mkarray(NULL));
        unqueue_signals();
        return deliver_async_event(first);
    }

    /* Pull any already-buffered socket bytes without blocking to maximize coalescing */
    (void)pump_inbound();

    int cap = 16;
    if (cap > batch_max) cap = batch_max;
    char **items = (char **)zalloc((size_t)(cap + 1) * sizeof(char *));
    int count = 0;
    uint32_t type = first->type;
    size_t total_bytes = dlen;

    items[count++] = metafy((char *)dptr, (int)dlen, META_DUP);
    if (first->memfd >= 0) close(first->memfd);
    free(first->pl);
    free(first);

    ev_node_t *prev = NULL, *cur = evq_head;
    while (count < batch_max && cur) {
        ev_node_t *next = cur->next;
        uint32_t nid = 0, nsub = 0, nlen = 0;
        const char *nptr = NULL;
        if (cur->type == type && batch_extract_data(cur, &nid, &nsub, &nptr, &nlen) &&
            nid == id && nsub == sub) {
            if (prev) prev->next = next;
            else evq_head = next;
            if (evq_tail == cur) evq_tail = prev;
            if (count >= cap) {
                int nc = cap * 2;
                if (nc > batch_max) nc = batch_max;
                items = (char **)zrealloc(items, (size_t)(nc + 1) * sizeof(char *));
                cap = nc;
            }
            items[count++] = metafy((char *)nptr, (int)nlen, META_DUP);
            total_bytes += nlen;
            if (cur->memfd >= 0) close(cur->memfd);
            free(cur->pl);
            free(cur);
            cur = next;
            continue;
        }
        /* Stop coalescing past another event belonging to the SAME id (e.g. DONE or stderr) */
        if (cur->pl && cur->plen >= 4u && pshd_get_u32(cur->pl) == id) {
            break;
        }
        prev = cur;
        cur = next;
    }
    items[count] = NULL;

    queue_signals();
    if (type == PSHD_MSG_STREAM_DATA) {
        setsparam("PSHD_EVENT", ztrdup("stream_data"));
        setiparam("PSHD_ID", (zlong)id);
        setiparam("PSHD_JOB_ID", (zlong)id);
        setsparam("PSHD_STREAM", ztrdup(sub == 0 ? "stdout" : "stderr"));
    } else if (type == PSHD_MSG_SOCK_DATA) {
        setsparam("PSHD_EVENT", ztrdup("sock_data"));
        setiparam("PSHD_ID", (zlong)id);
        setiparam("PSHD_CONN_ID", (zlong)id);
    } else if (type == PSHD_MSG_HTTP_DATA) {
        setsparam("PSHD_EVENT", ztrdup("http_data"));
        setiparam("PSHD_ID", (zlong)id);
        setiparam("PSHD_HTTP_ID", (zlong)id);
    } else {
        const char *wtype = (sub & PSHD_WS_BINARY) ? "binary" :
                            ((sub & PSHD_WS_PONG) ? "pong" : "text");
        setsparam("PSHD_EVENT", ztrdup("ws_msg"));
        setiparam("PSHD_ID", (zlong)id);
        setiparam("PSHD_WS_ID", (zlong)id);
        setsparam("PSHD_WS_TYPE", ztrdup(wtype));
        setiparam("PSHD_TRUNCATED", (zlong)((sub & PSHD_WS_TRUNCATED) ? 1 : 0));
    }
    setiparam("PSHD_BYTES", (zlong)total_bytes);
    setiparam("PSHD_BATCH_COUNT", (zlong)count);
    setsparam("PSHD_OUTPUT", ztrdup(items[0] ? items[0] : ""));
    setaparam(batch_var, items);
    clear_err_if_dirty();
    unqueue_signals();
    return 0;
}

static int bin_pshd_poll(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (client_fd < 0) {
        if (ensure_connected() < 0) {
            setsparam("PSHD_EVENT", ztrdup("dead"));
            return 2;
        }
    }
    int ext_fds[PSHD_MAX_POLL_FDS];
    int next_fds = 0;
    uint32_t filter_ids[PSHD_MAX_POLL_FDS];
    int nfilter_ids = 0;
    int timeout_ms = -1;
    char *batch_var = NULL;
    int batch_max = 64;
    while (*args && **args == '-') {
        if (!strcmp(*args, "-i") && args[1]) {
            if (next_fds >= PSHD_MAX_POLL_FDS) { zwarnnam(nam, "too many -i descriptors"); return 1; }
            ext_fds[next_fds++] = atoi(args[1]);
            args += 2;
        } else if (!strcmp(*args, "-I") && args[1]) {
            const char *p = args[1];
            while (*p) {
                char *endp = NULL;
                unsigned long v = strtoul(p, &endp, 10);
                if (endp == p || v == 0) { zwarnnam(nam, "invalid -I id: %s", args[1]); return 1; }
                if (nfilter_ids >= PSHD_MAX_POLL_FDS) { zwarnnam(nam, "too many -I ids"); return 1; }
                filter_ids[nfilter_ids++] = (uint32_t)v;
                if (*endp == ',') p = endp + 1;
                else if (*endp == '\0') break;
                else { zwarnnam(nam, "invalid -I id: %s", args[1]); return 1; }
            }
            args += 2;
        } else if (!strcmp(*args, "-t") && args[1]) {
            timeout_ms = atoi(args[1]);
            args += 2;
        } else if (!strcmp(*args, "-b") && args[1]) {
            batch_var = args[1];
            args += 2;
        } else if (!strcmp(*args, "-n") && args[1]) {
            batch_max = atoi(args[1]);
            if (batch_max < 1) batch_max = 1;
            if (batch_max > 4096) batch_max = 4096;
            args += 2;
        } else {
            zwarnnam(nam, "unknown option: %s", *args);
            return 1;
        }
    }

    ev_node_t *queued = evq_pop_matching(nfilter_ids ? filter_ids : NULL, nfilter_ids);
    if (queued) {
        return batch_var ? deliver_batch_event(queued, batch_var, batch_max)
                         : deliver_async_event(queued);
    }

    int64_t deadline = (timeout_ms >= 0) ? (cli_now_ms() + (int64_t)timeout_ms) : -1;

    for (;;) {
        int wait_ms = -1;
        if (deadline >= 0) {
            int64_t rem = deadline - cli_now_ms();
            if (rem < 0) rem = 0;
            wait_ms = (int)rem;
        }
        struct pollfd pfds[1 + PSHD_MAX_POLL_FDS];
        pfds[0].fd = client_fd;
        pfds[0].events = POLLIN;
        for (int i = 0; i < next_fds; i++) {
            pfds[1 + i].fd = ext_fds[i];
            pfds[1 + i].events = POLLIN;
        }

        int pr = poll(pfds, (nfds_t)(1 + next_fds), wait_ms);
        if (pr == 0) { setsparam("PSHD_EVENT", ztrdup("timeout")); return 4; }
        if (pr < 0) {
            if (errno == EINTR) { setsparam("PSHD_EVENT", ztrdup("timeout")); return 4; }
            setsparam("PSHD_EVENT", ztrdup("dead"));
            return 2;
        }

        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (pump_inbound() < 0) { setsparam("PSHD_EVENT", ztrdup("dead")); return 2; }
            queued = evq_pop_matching(nfilter_ids ? filter_ids : NULL, nfilter_ids);
            if (queued) {
                return batch_var ? deliver_batch_event(queued, batch_var, batch_max)
                                 : deliver_async_event(queued);
            }
        }

        int ready_count = 0, first_ready = -1;
        for (int i = 0; i < next_fds; i++) {
            if (pfds[1 + i].revents & (POLLIN | POLLHUP | POLLERR)) {
                if (first_ready < 0) first_ready = ext_fds[i];
                ready_count++;
            }
        }
        if (ready_count > 0) {
            char **arr = (char **)zalloc(((size_t)ready_count + 1) * sizeof(char *));
            int pos = 0;
            for (int i = 0; i < next_fds; i++) {
                if (pfds[1 + i].revents & (POLLIN | POLLHUP | POLLERR)) {
                    char fbuf[32];
                    snprintf(fbuf, sizeof(fbuf), "%d", ext_fds[i]);
                    arr[pos++] = ztrdup(fbuf);
                }
            }
            arr[pos] = NULL;
            setsparam("PSHD_EVENT", ztrdup("fd"));
            setiparam("PSHD_READY_FD", (zlong)first_ready);
            setaparam("PSHD_READY_FDS", arr);
            return 3;
        }
        if (deadline >= 0 && cli_now_ms() >= deadline) {
            setsparam("PSHD_EVENT", ztrdup("timeout"));
            return 4;
        }
    }
}

/* Wait for terminal event of want_id, preserving other queued events. */
static int wait_for_id(uint32_t want_id, int timeout_ms) {
    ev_node_t *hit = evq_pop_wait_target(want_id);
    if (hit) return deliver_async_event(hit);

    int64_t deadline = (timeout_ms >= 0) ? (cli_now_ms() + (int64_t)timeout_ms) : -1;
    for (;;) {
        int wait_ms = -1;
        if (deadline >= 0) {
            int64_t rem = deadline - cli_now_ms();
            if (rem <= 0) { setsparam("PSHD_EVENT", ztrdup("timeout")); return 4; }
            wait_ms = (int)rem;
        }
        struct pollfd pf = { client_fd, POLLIN, 0 };
        int pr = poll(&pf, 1, wait_ms);
        if (pr == 0) { setsparam("PSHD_EVENT", ztrdup("timeout")); return 4; }
        if (pr < 0) {
            if (errno == EINTR) { setsparam("PSHD_EVENT", ztrdup("timeout")); return 4; }
            setsparam("PSHD_EVENT", ztrdup("dead"));
            return 2;
        }
        if (pump_inbound() < 0) { setsparam("PSHD_EVENT", ztrdup("dead")); return 2; }
        hit = evq_pop_wait_target(want_id);
        if (hit) return deliver_async_event(hit);
    }
}

/* pshd_wait <id> [-t timeout_ms] — wait for terminal event of <id>, preserving other queued events */
static int bin_pshd_wait(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) {
        setsparam("PSHD_EVENT", ztrdup("dead"));
        return 2;
    }
    if (!args[0]) { zwarnnam(nam, "usage: pshd_wait <id> [-t timeout_ms]"); return 1; }
    uint32_t want_id = (uint32_t)strtoul(args[0], NULL, 10);
    args++;
    int timeout_ms = -1;
    while (*args && **args == '-') {
        if (!strcmp(*args, "-t") && args[1]) { timeout_ms = atoi(args[1]); args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    return wait_for_id(want_id, timeout_ms);
}

/* pshd_exec [pshd_submit options] -- argv... — one-shot submit + wait; sets REPLY=$PSHD_OUTPUT */
static int bin_pshd_exec(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    uint32_t jid = 0;
    int sr = submit_common_id(nam, args, 0u, &jid);
    if (sr != 0)
        return sr;
    int wr = wait_for_id(jid, -1);
    if (wr != 0) {
        setsparam("REPLY", ztrdup(""));
        return wr == 4 ? 124 : wr;
    }
    char *out = getsparam("PSHD_OUTPUT");
    setsparam("REPLY", ztrdup(out ? out : ""));
    char *ev = getsparam("PSHD_EVENT");
    if (ev && strcmp(ev, "done") == 0) {
        zlong ex = getiparam("PSHD_EXIT");
        zlong timed_out = getiparam("PSHD_TIMED_OUT");
        if (ex != 0)
            return (int)(ex & 0xff);
        return timed_out ? 124 : 0;
    }
    return 1;
}

static int parse_signo(const char *s) {
    if (!s || !*s) return -1;
    if (s[0] >= '0' && s[0] <= '9') {
        int n = atoi(s);
        return (n > 0 && n < 64) ? n : -1;
    }
    if (strncmp(s, "SIG", 3) == 0 || strncmp(s, "sig", 3) == 0) s += 3;
    static const struct { const char *name; int sig; } sigs[] = {
        { "HUP",   SIGHUP  }, { "INT",   SIGINT  }, { "QUIT",  SIGQUIT },
        { "KILL",  SIGKILL }, { "USR1",  SIGUSR1 }, { "USR2",  SIGUSR2 },
        { "PIPE",  SIGPIPE }, { "ALRM",  SIGALRM }, { "TERM",  SIGTERM },
        { "STOP",  SIGSTOP }, { "TSTP",  SIGTSTP }, { "CONT",  SIGCONT },
#ifdef SIGWINCH
        { "WINCH", SIGWINCH },
#endif
    };
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        if (strcasecmp(s, sigs[i].name) == 0) return sigs[i].sig;
    }
    return -1;
}

static int bin_pshd_signal(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0] || !args[1]) { zwarnnam(nam, "usage: pshd_signal <id> <SIG>"); return 1; }
    uint32_t id = (uint32_t)strtoul(args[0], NULL, 10);
    int signo = parse_signo(args[1]);
    if (signo <= 0) { zwarnnam(nam, "unknown signal: %s", args[1]); return 1; }
    uint8_t pl[8];
    pshd_put_u32(pl + 0, id);
    pshd_put_u32(pl + 4, (uint32_t)signo);
    return send_frame_nb(PSHD_MSG_SIGNAL, next_req_id++, pl, 8u, -1, 0) < 0 ? 2 : 0;
}

/* pshd_timer [-r] [-s slot] <delay_ms> [tag] */
static int bin_pshd_timer(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    uint32_t flags = 0;
    const char *slot = "";
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-r")) { flags |= PSHD_TIMER_REPEAT; args++; }
        else if (!strcmp(*args, "-s") && args[1]) { slot = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!args[0]) { zwarnnam(nam, "usage: pshd_timer [-r] [-s slot] <delay_ms> [tag]"); return 1; }
    uint32_t delay_ms = (uint32_t)strtoul(args[0], NULL, 10);
    const char *tag = args[1] ? args[1] : "";

    int slen = 0, tlen = 0;
    char *slot_u = ztrdup(slot); unmetafy(slot_u, &slen);
    char *tag_u  = ztrdup(tag);  unmetafy(tag_u, &tlen);
    size_t total = 16u + (size_t)slen + (size_t)tlen;
    int rc = 1;
    if (slen <= (int)PSHD_MAX_SLOT_LEN && tlen <= (int)PSHD_MAX_TAG_LEN && total <= PSHD_MAX_FRAME) {
        uint8_t *buf = (uint8_t *)malloc(total);
        if (buf) {
            size_t off = 0;
            pshd_put_u32(buf + off, flags);    off += 4;
            pshd_put_u32(buf + off, delay_ms); off += 4;
            pshd_put_u32(buf + off, (uint32_t)slen); off += 4;
            if (slen > 0) { memcpy(buf + off, slot_u, (size_t)slen); off += (size_t)slen; }
            pshd_put_u32(buf + off, (uint32_t)tlen); off += 4;
            if (tlen > 0) { memcpy(buf + off, tag_u, (size_t)tlen); off += (size_t)tlen; }

            uint32_t req = next_req_id++;
            int sr = send_frame_nb(PSHD_MSG_TIMER_ADD, req, buf, (uint32_t)off, -1, 0);
            free(buf);
            if (sr < 0) rc = 2;
            else {
                uint32_t rtype = 0, rlen = 0;
                uint8_t *rpl = NULL;
                int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
                if (rr <= 0) rc = 2;
                else if (rtype == PSHD_MSG_ACK && rlen == 4u) {
                    char idbuf[32];
                    snprintf(idbuf, sizeof(idbuf), "%u", pshd_get_u32(rpl));
                    setsparam("REPLY", ztrdup(idbuf));
                    rc = 0;
                } else {
                    setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
                    err_param_dirty = 1;
                }
                free(rpl);
            }
        }
    }
    zsfree(slot_u); zsfree(tag_u);
    return rc;
}

/* pshd_watch [-R] [--ignore a,b] [-d debounce_ms] <path> */
static int bin_pshd_watch(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    uint32_t flags = 0, debounce_ms = 0;
    const char *ignore = NULL;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-d") && args[1]) { debounce_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-R")) { flags |= PSHD_WATCH_RECURSIVE; args++; }
        else if (!strcmp(*args, "--ignore") && args[1]) { ignore = args[1]; flags |= PSHD_WATCH_HAS_IGN; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!args[0]) { zwarnnam(nam, "usage: pshd_watch [-R] [--ignore a,b] [-d debounce_ms] <path>"); return 1; }

    raw_slice_t path_s = pshd_unmeta_slice(args[0]);
    raw_slice_t ign_s  = ignore ? pshd_unmeta_slice(ignore) : (raw_slice_t){"", 0, NULL};
    int rc = 1;
    if (path_s.len > 0 && path_s.len <= PSHD_MAX_CWD_LEN && ign_s.len <= 1024u) {
        size_t total = 12u + path_s.len + ((flags & PSHD_WATCH_HAS_IGN) ? (4u + ign_s.len) : 0u);
        uint8_t *buf = (uint8_t *)malloc(total);
        if (buf) {
            size_t off = 0;
            pshd_put_u32(buf + off, flags); off += 4;
            pshd_put_u32(buf + off, debounce_ms); off += 4;
            pshd_put_u32(buf + off, (uint32_t)path_s.len); off += 4;
            memcpy(buf + off, path_s.ptr, path_s.len); off += path_s.len;
            if (flags & PSHD_WATCH_HAS_IGN) {
                pshd_put_u32(buf + off, (uint32_t)ign_s.len); off += 4;
                if (ign_s.len > 0) { memcpy(buf + off, ign_s.ptr, ign_s.len); off += ign_s.len; }
            }
            uint32_t req = next_req_id++;
            int sr = send_frame_nb(PSHD_MSG_WATCH_ADD, req, buf, (uint32_t)off, -1, 0);
            free(buf);
            if (sr < 0) rc = 2;
            else {
                uint32_t rtype = 0, rlen = 0;
                uint8_t *rpl = NULL;
                int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
                if (rr <= 0) rc = 2;
                else if (rtype == PSHD_MSG_ACK && rlen == 4u) {
                    char idbuf[32];
                    snprintf(idbuf, sizeof(idbuf), "%u", pshd_get_u32(rpl));
                    setsparam("REPLY", ztrdup(idbuf));
                    rc = 0;
                } else {
                    setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
                    err_param_dirty = 1;
                }
                free(rpl);
            }
        }
    }
    pshd_slice_free(&path_s, 0);
    pshd_slice_free(&ign_s, 0);
    return rc;
}

/* pshd_search [-r] [-i] [-l] [-g glob] [-m max] [--ignore a,b] [--hidden] [--no-gitignore] [--max-depth n] <root> [pattern] */
static int bin_pshd_search(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    uint32_t flags = 0, max_matches = 1000u, max_depth = 0;
    char globs_buf[1025];
    size_t globs_len = 0;
    globs_buf[0] = '\0';
    char ign_buf[1025];
    size_t ign_len = 0;
    ign_buf[0] = '\0';

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-r")) { flags |= PSHD_SEARCH_REGEX; args++; }
        else if (!strcmp(*args, "-i")) { flags |= PSHD_SEARCH_ICASE; args++; }
        else if (!strcmp(*args, "-l")) { flags |= PSHD_SEARCH_FILES_ONLY; args++; }
        else if (!strcmp(*args, "--hidden")) { flags |= PSHD_SEARCH_HIDDEN; args++; }
        else if (!strcmp(*args, "--no-gitignore")) { flags |= PSHD_SEARCH_NO_GITIGNORE; args++; }
        else if (!strcmp(*args, "-m") && args[1]) { max_matches = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "--max-depth") && args[1]) { max_depth = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-g") && args[1]) {
            raw_slice_t gs = pshd_unmeta_slice(args[1]);
            if (globs_len + (globs_len ? 1u : 0u) + gs.len < sizeof(globs_buf)) {
                if (globs_len) globs_buf[globs_len++] = ',';
                memcpy(globs_buf + globs_len, gs.ptr, gs.len);
                globs_len += gs.len;
                globs_buf[globs_len] = '\0';
            }
            pshd_slice_free(&gs, 0);
            args += 2;
        } else if (!strcmp(*args, "--ignore") && args[1]) {
            raw_slice_t is = pshd_unmeta_slice(args[1]);
            if (ign_len + (ign_len ? 1u : 0u) + is.len < sizeof(ign_buf)) {
                if (ign_len) ign_buf[ign_len++] = ',';
                memcpy(ign_buf + ign_len, is.ptr, is.len);
                ign_len += is.len;
                ign_buf[ign_len] = '\0';
            }
            pshd_slice_free(&is, 0);
            args += 2;
        } else {
            zwarnnam(nam, "unknown option: %s", *args);
            return 2;
        }
    }
    if (!args[0]) {
        zwarnnam(nam, "usage: pshd_search [-r] [-i] [-l] [-g glob] [-m max] [--ignore a,b] <root> [pattern]");
        return 2;
    }

    raw_slice_t root_s = pshd_unmeta_slice(args[0]);
    raw_slice_t pat_s  = args[1] ? pshd_unmeta_slice(args[1]) : (raw_slice_t){"", 0, NULL};
    size_t total = 28u + root_s.len + pat_s.len + globs_len + ign_len;
    int rc = 2;
    if (root_s.len > 0 && root_s.len <= PSHD_MAX_CWD_LEN && pat_s.len <= 4096u && total <= PSHD_MAX_FRAME) {
        uint8_t *buf = (uint8_t *)malloc(total);
        if (buf) {
            size_t off = 0;
            pshd_put_u32(buf + off, flags); off += 4;
            pshd_put_u32(buf + off, max_matches); off += 4;
            pshd_put_u32(buf + off, max_depth); off += 4;
            pshd_put_u32(buf + off, (uint32_t)root_s.len); off += 4;
            memcpy(buf + off, root_s.ptr, root_s.len); off += root_s.len;
            pshd_put_u32(buf + off, (uint32_t)pat_s.len); off += 4;
            if (pat_s.len > 0) { memcpy(buf + off, pat_s.ptr, pat_s.len); off += pat_s.len; }
            pshd_put_u32(buf + off, (uint32_t)globs_len); off += 4;
            if (globs_len > 0) { memcpy(buf + off, globs_buf, globs_len); off += globs_len; }
            pshd_put_u32(buf + off, (uint32_t)ign_len); off += 4;
            if (ign_len > 0) { memcpy(buf + off, ign_buf, ign_len); off += ign_len; }

            uint32_t req = next_req_id++;
            int sr = send_frame_nb(PSHD_MSG_SEARCH, req, buf, (uint32_t)off, -1, 0);
            free(buf);
            if (sr >= 0) {
                uint32_t rtype = 0, rlen = 0;
                uint8_t *rpl = NULL;
                int mfd = -1;
                int rr = wait_sync_reply_ex(req, 30000, &rtype, &rpl, &rlen, &mfd);
                if (rr > 0 && rtype == PSHD_MSG_SEARCH_RESP && rlen >= 16u) {
                    uint32_t matches = pshd_get_u32(rpl + 0);
                    uint32_t files   = pshd_get_u32(rpl + 4);
                    uint32_t rflags  = pshd_get_u32(rpl + 8);
                    uint32_t dlen    = pshd_get_u32(rpl + 12);
                    const char *dptr = NULL;
                    size_t actual_len = 0;
                    uint8_t *mfd_buf = NULL;
                    if (rflags & PSHD_DONE_MEMFD) {
                        mfd_buf = cli_read_memfd(mfd, dlen, &actual_len);
                        if (mfd >= 0) { close(mfd); mfd = -1; }
                        dptr = mfd_buf ? (const char *)mfd_buf : "";
                    } else if (16u + dlen <= rlen) {
                        dptr = (const char *)(rpl + 16);
                        actual_len = dlen;
                    }
                    int cnt = 0;
                    for (size_t i = 0; i < actual_len; i++) if (dptr[i] == '\0') cnt++;
                    char **arr = (char **)zalloc(((size_t)cnt + 1u) * sizeof(char *));
                    int ai = 0;
                    size_t start = 0;
                    for (size_t i = 0; i < actual_len; i++) {
                        if (dptr[i] == '\0') {
                            arr[ai++] = metafy((char *)(dptr + start), (int)(i - start), META_DUP);
                            start = i + 1u;
                        }
                    }
                    arr[ai] = NULL;
                    queue_signals();
                    setaparam("reply", arr);
                    setiparam("PSHD_SEARCH_MATCHES", (zlong)matches);
                    setiparam("PSHD_SEARCH_FILES", (zlong)files);
                    setiparam("PSHD_TRUNCATED", (zlong)((rflags & PSHD_DONE_TRUNCATED) ? 1 : 0));
                    clear_err_if_dirty();
                    unqueue_signals();
                    free(mfd_buf);
                    rc = (matches > 0) ? 0 : 1;
                } else {
                    setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
                    err_param_dirty = 1;
                    rc = 2;
                }
                if (mfd >= 0) close(mfd);
                free(rpl);
            }
        }
    }
    pshd_slice_free(&root_s, 0);
    pshd_slice_free(&pat_s, 0);
    return rc;
}

static int bin_pshd_unwatch(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: pshd_unwatch <watch_id>"); return 1; }
    uint8_t pl[4];
    pshd_put_u32(pl, (uint32_t)strtoul(args[0], NULL, 10));
    return send_frame_nb(PSHD_MSG_WATCH_DEL, next_req_id++, pl, 4u, -1, 0) < 0 ? 2 : 0;
}

static int bin_pshd_send(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    return send_data_common(nam, args, PSHD_MSG_STDIN, "pshd_send <id> [-L|--content-length] [-e] [data]");
}

static int bin_pshd_resize(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0] || !args[1] || !args[2]) { zwarnnam(nam, "usage: pshd_resize <id> <rows> <cols>"); return 1; }
    uint8_t pl[8];
    pshd_put_u32(pl + 0, (uint32_t)strtoul(args[0], NULL, 10));
    pshd_put_u16(pl + 4, (uint16_t)strtoul(args[1], NULL, 10));
    pshd_put_u16(pl + 6, (uint16_t)strtoul(args[2], NULL, 10));
    return send_frame_nb(PSHD_MSG_RESIZE, next_req_id++, pl, 8u, -1, 0) < 0 ? 2 : 0;
}

/* pshd_pty_screen [-a] [-d] <job_id> */
static int bin_pshd_pty_screen(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    uint32_t rflags = 0;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-a")) { rflags |= PSHD_VTERM_F_ANSI; args++; }
        else if (!strcmp(*args, "-d")) { rflags |= PSHD_VTERM_F_DIRTY; args++; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!args[0]) { zwarnnam(nam, "usage: pshd_pty_screen [-a] [-d] <job_id>"); return 1; }
    uint32_t jid = (uint32_t)strtoul(args[0], NULL, 10);
    uint8_t pl[8];
    pshd_put_u32(pl + 0, jid);
    pshd_put_u32(pl + 4, rflags);
    uint32_t req = next_req_id++;
    if (send_frame_nb(PSHD_MSG_PTY_SCREEN, req, pl, 8u, -1, 0) < 0) return 2;

    uint32_t rtype = 0, rlen = 0;
    uint8_t *rpl = NULL;
    int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
    if (rr <= 0) { free(rpl); return 2; }
    if (rtype != PSHD_MSG_PTY_SCREEN_RESP || rlen < 28u) {
        setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
        err_param_dirty = 1;
        free(rpl);
        return 1;
    }

    size_t off = 0;
    (void)pshd_get_u32(rpl + off); off += 4; /* job_id */
    uint16_t rows  = pshd_get_u16(rpl + off); off += 2;
    uint16_t cols  = pshd_get_u16(rpl + off); off += 2;
    uint16_t crow  = pshd_get_u16(rpl + off); off += 2;
    uint16_t ccol  = pshd_get_u16(rpl + off); off += 2;
    uint32_t vfl   = pshd_get_u32(rpl + off); off += 4;
    uint32_t tlen  = pshd_get_u32(rpl + off); off += 4;
    if (off + tlen + 4u > rlen) { free(rpl); return 1; }
    const char *tptr = (const char *)(rpl + off); off += tlen;
    uint32_t dlen  = pshd_get_u32(rpl + off); off += 4;
    if (off + dlen + 4u > rlen) { free(rpl); return 1; }
    const char *dptr = (const char *)(rpl + off); off += dlen;
    uint32_t blen  = pshd_get_u32(rpl + off); off += 4;
    if (off + blen > rlen) { free(rpl); return 1; }
    const char *bptr = (const char *)(rpl + off);

    int nrows = 0;
    for (uint32_t i = 0; i < blen; i++) if (bptr[i] == '\0') nrows++;
    char **arr = (char **)zalloc(((size_t)nrows + 1u) * sizeof(char *));
    char *joined = blen ? (char *)malloc(blen) : NULL;
    size_t jlen = 0;
    int ai = 0;
    uint32_t start = 0;
    for (uint32_t i = 0; i < blen; i++) {
        if (bptr[i] == '\0') {
            uint32_t seg = i - start;
            arr[ai++] = metafy((char *)(bptr + start), (int)seg, META_DUP);
            if (joined) {
                if (jlen > 0 || ai > 1) joined[jlen++] = '\n';
                if (seg > 0) { memcpy(joined + jlen, bptr + start, seg); jlen += seg; }
            }
            start = i + 1u;
        }
    }
    arr[ai] = NULL;

    queue_signals();
    setaparam("reply", arr);
    setsparam("REPLY", joined ? metafy(joined, (int)jlen, META_DUP) : ztrdup(""));
    setiparam("PSHD_VTERM_ROWS", (zlong)rows);
    setiparam("PSHD_VTERM_COLS", (zlong)cols);
    setiparam("PSHD_VTERM_ROW", (zlong)crow);
    setiparam("PSHD_VTERM_COL", (zlong)ccol);
    setiparam("PSHD_VTERM_ALT", (zlong)((vfl & 1u) ? 1 : 0));
    setiparam("PSHD_VTERM_CURSOR_VISIBLE", (zlong)((vfl & 2u) ? 1 : 0));
    setsparam("PSHD_VTERM_TITLE", metafy((char *)tptr, (int)tlen, META_DUP));
    setsparam("PSHD_VTERM_DIRTY", metafy((char *)dptr, (int)dlen, META_DUP));
    clear_err_if_dirty();
    unqueue_signals();

    free(joined);
    free(rpl);
    return 0;
}

static int bin_pshd_credit(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0] || !args[1]) { zwarnnam(nam, "usage: pshd_credit <id> <bytes>"); return 1; }
    uint8_t pl[8];
    pshd_put_u32(pl + 0, (uint32_t)strtoul(args[0], NULL, 10));
    pshd_put_u32(pl + 4, (uint32_t)strtoul(args[1], NULL, 10));
    return send_frame_nb(PSHD_MSG_CREDITS, next_req_id++, pl, 8u, -1, 0) < 0 ? 2 : 0;
}

static int bin_pshd_cancel(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: pshd_cancel <id> [-g]"); return 1; }
    uint32_t id = (uint32_t)strtoul(args[0], NULL, 10);
    uint32_t cflags = (args[1] && !strcmp(args[1], "-g")) ? PSHD_CANCEL_GRACEFUL : 0u;
    evq_purge_cancelled_id(id);
    cancelled_mark(id);
    uint8_t pl[8];
    pshd_put_u32(pl + 0, id);
    pshd_put_u32(pl + 4, cflags);
    return send_frame_nb(PSHD_MSG_CANCEL, next_req_id++, pl, 8u, -1, 0) < 0 ? 2 : 0;
}

static int bin_pshd_stats(UNUSED(char *nam), UNUSED(char **args), UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    uint32_t req = next_req_id++;
    if (send_frame_nb(PSHD_MSG_STATS, req, NULL, 0, -1, 0) < 0) return 2;
    uint32_t rtype = 0, rlen = 0;
    uint8_t *rpl = NULL;
    int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
    if (rr <= 0) { free(rpl); return 2; }
    if (rtype != PSHD_MSG_STATS) { free(rpl); return 1; }
    if (rpl && rlen > 0) {
        char *tmp = (char *)malloc((size_t)rlen + 1);
        if (tmp) {
            memcpy(tmp, rpl, (size_t)rlen);
            tmp[rlen] = '\0';
            const char *cp = strstr(tmp, "caps=");
            if (cp) setiparam("PSHD_CAPS", (zlong)strtoul(cp + 5, NULL, 10));
            free(tmp);
        }
    }
    setsparam("REPLY", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
    free(rpl);
    return 0;
}

/* pshd_kv get|set|del|cas|keys ... */
static int bin_pshd_kv(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) {
        zwarnnam(nam, "usage: pshd_kv get|set|del|cas|keys ...");
        return 1;
    }
    const char *sub = args[0];
    args++;
    uint32_t op = 0, ttl_ms = 0;
    if (!strcmp(sub, "get")) op = PSHD_KV_GET;
    else if (!strcmp(sub, "set")) op = PSHD_KV_SET;
    else if (!strcmp(sub, "del")) op = PSHD_KV_DEL;
    else if (!strcmp(sub, "cas")) op = PSHD_KV_CAS;
    else if (!strcmp(sub, "keys")) op = PSHD_KV_KEYS;
    else { zwarnnam(nam, "unknown kv subcommand: %s", sub); return 1; }

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-t") && args[1]) { ttl_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }

    const char *key = "";
    const char *val = "";
    const char *exp = "";
    if (op == PSHD_KV_GET || op == PSHD_KV_DEL) {
        if (!args[0]) { zwarnnam(nam, "usage: pshd_kv %s <key>", sub); return 1; }
        key = args[0];
    } else if (op == PSHD_KV_SET) {
        if (!args[0] || !args[1]) { zwarnnam(nam, "usage: pshd_kv set [-t ms] <key> <val>"); return 1; }
        key = args[0]; val = args[1];
    } else if (op == PSHD_KV_CAS) {
        if (!args[0] || !args[1] || !args[2]) { zwarnnam(nam, "usage: pshd_kv cas [-t ms] <key> <expected> <newval>"); return 1; }
        key = args[0]; exp = args[1]; val = args[2];
    } else if (op == PSHD_KV_KEYS) {
        if (args[0]) key = args[0];
    }

    raw_slice_t ks = pshd_unmeta_slice(key);
    raw_slice_t vs = pshd_unmeta_slice(val);
    raw_slice_t es = pshd_unmeta_slice(exp);
    size_t total = 20u + ks.len + vs.len + es.len;
    int rc = 1;
    if (total <= PSHD_MAX_FRAME) {
        uint8_t stack_buf[1024];
        uint8_t *heap_buf = NULL;
        uint8_t *buf = (total <= sizeof(stack_buf)) ? stack_buf : (heap_buf = (uint8_t *)malloc(total));
        if (buf) {
            size_t off = 0;
            pshd_put_u32(buf + off, op);     off += 4;
            pshd_put_u32(buf + off, ttl_ms); off += 4;
            pshd_put_u32(buf + off, (uint32_t)ks.len); off += 4;
            if (ks.len) { memcpy(buf + off, ks.ptr, ks.len); off += ks.len; }
            pshd_put_u32(buf + off, (uint32_t)vs.len); off += 4;
            if (vs.len) { memcpy(buf + off, vs.ptr, vs.len); off += vs.len; }
            pshd_put_u32(buf + off, (uint32_t)es.len); off += 4;
            if (es.len) { memcpy(buf + off, es.ptr, es.len); off += es.len; }
            uint32_t req = next_req_id++;
            int sr = send_frame_nb(PSHD_MSG_KV_OP, req, buf, (uint32_t)off, -1, 0);
            free(heap_buf);
            if (sr < 0) rc = 2;
            else {
                uint32_t rtype = 0, rlen = 0;
                uint8_t *rpl = NULL;
                int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
                if (rr <= 0) rc = 2;
                else if (rtype == PSHD_MSG_KV_RESP && rlen >= 16u) {
                    uint32_t st  = pshd_get_u32(rpl + 0);
                    uint64_t ver = pshd_get_u64(rpl + 4);
                    uint32_t dlen = pshd_get_u32(rpl + 12);
                    if (16u + dlen <= rlen) {
                        const char *dptr = (const char *)(rpl + 16);
                        queue_signals();
                        if (op == PSHD_KV_KEYS) {
                            int cnt = 0;
                            for (uint32_t i = 0; i < dlen; i++) if (dptr[i] == '\0') cnt++;
                            char **arr = (char **)zalloc(((size_t)cnt + 1u) * sizeof(char *));
                            int ai = 0;
                            uint32_t start = 0;
                            for (uint32_t i = 0; i < dlen; i++) {
                                if (dptr[i] == '\0') {
                                    arr[ai++] = metafy((char *)(dptr + start), (int)(i - start), META_DUP);
                                    start = i + 1;
                                }
                            }
                            arr[ai] = NULL;
                            setaparam("reply", arr);
                            setiparam("PSHD_KV_COUNT", (zlong)ai);
                            rc = (st == 0u) ? 0 : 1;
                        } else if (op == PSHD_KV_GET) {
                            setiparam("PSHD_KV_VER", (zlong)ver);
                            setsparam("REPLY", st == 0u ? metafy((char *)dptr, (int)dlen, META_DUP) : ztrdup(""));
                            rc = (st == 0u) ? 0 : 1;
                        } else if (op == PSHD_KV_CAS) {
                            setiparam("PSHD_KV_VER", (zlong)ver);
                            if (st == 0u) {
                                char vbuf[32];
                                snprintf(vbuf, sizeof(vbuf), "%llu", (unsigned long long)ver);
                                setsparam("REPLY", ztrdup(vbuf));
                                rc = 0;
                            } else {
                                setsparam("REPLY", metafy((char *)dptr, (int)dlen, META_DUP));
                                rc = 1;
                            }
                        } else {
                            setiparam("PSHD_KV_VER", (zlong)ver);
                            char vbuf[32];
                            snprintf(vbuf, sizeof(vbuf), "%llu", (unsigned long long)ver);
                            setsparam("REPLY", ztrdup(vbuf));
                            rc = (st == 0u) ? 0 : 1;
                        }
                        clear_err_if_dirty();
                        unqueue_signals();
                    }
                } else {
                    setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
                    err_param_dirty = 1;
                }
                free(rpl);
            }
        }
    }
    pshd_slice_free(&ks, 0);
    pshd_slice_free(&vs, 0);
    pshd_slice_free(&es, 0);
    return rc;
}

/* pshd_pub <topic> [payload] */
static int bin_pshd_pub(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: pshd_pub <topic> [payload]"); return 1; }
    raw_slice_t ts = pshd_unmeta_slice(args[0]);
    raw_slice_t ps = args[1] ? pshd_unmeta_slice(args[1]) : (raw_slice_t){"", 0, NULL};
    size_t total = 8u + ts.len + ps.len;
    int rc = 1;
    if (ts.len > 0 && total <= PSHD_MAX_FRAME) {
        uint8_t stack_buf[1024];
        uint8_t *heap_buf = NULL;
        uint8_t *buf = (total <= sizeof(stack_buf)) ? stack_buf : (heap_buf = (uint8_t *)malloc(total));
        if (buf) {
            size_t off = 0;
            pshd_put_u32(buf + off, (uint32_t)ts.len); off += 4;
            memcpy(buf + off, ts.ptr, ts.len); off += ts.len;
            pshd_put_u32(buf + off, (uint32_t)ps.len); off += 4;
            if (ps.len) { memcpy(buf + off, ps.ptr, ps.len); off += ps.len; }
            uint32_t req = next_req_id++;
            int sr = send_frame_nb(PSHD_MSG_PUB, req, buf, (uint32_t)off, -1, 0);
            free(heap_buf);
            if (sr < 0) rc = 2;
            else {
                uint32_t rtype = 0, rlen = 0;
                uint8_t *rpl = NULL;
                int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
                if (rr <= 0) rc = 2;
                else if (rtype == PSHD_MSG_ACK && rlen == 4u) {
                    char cbuf[32];
                    snprintf(cbuf, sizeof(cbuf), "%u", pshd_get_u32(rpl));
                    setsparam("REPLY", ztrdup(cbuf));
                    rc = 0;
                } else {
                    setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
                    err_param_dirty = 1;
                }
                free(rpl);
            }
        }
    }
    pshd_slice_free(&ts, 0);
    pshd_slice_free(&ps, 0);
    return rc;
}

/* pshd_sub <pattern> */
static int bin_pshd_sub(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: pshd_sub <pattern>"); return 1; }
    raw_slice_t ts = pshd_unmeta_slice(args[0]);
    size_t total = 4u + ts.len;
    int rc = 1;
    if (ts.len > 0 && total <= PSHD_MAX_FRAME) {
        uint8_t stack_buf[512];
        uint8_t *heap_buf = NULL;
        uint8_t *buf = (total <= sizeof(stack_buf)) ? stack_buf : (heap_buf = (uint8_t *)malloc(total));
        if (buf) {
            pshd_put_u32(buf + 0, (uint32_t)ts.len);
            memcpy(buf + 4, ts.ptr, ts.len);
            uint32_t req = next_req_id++;
            int sr = send_frame_nb(PSHD_MSG_SUB, req, buf, (uint32_t)total, -1, 0);
            free(heap_buf);
            if (sr < 0) rc = 2;
            else {
                uint32_t rtype = 0, rlen = 0;
                uint8_t *rpl = NULL;
                int rr = wait_sync_reply(req, &rtype, &rpl, &rlen);
                if (rr <= 0) rc = 2;
                else if (rtype == PSHD_MSG_ACK && rlen == 4u) {
                    char idbuf[32];
                    snprintf(idbuf, sizeof(idbuf), "%u", pshd_get_u32(rpl));
                    setsparam("REPLY", ztrdup(idbuf));
                    rc = 0;
                } else {
                    setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
                    err_param_dirty = 1;
                }
                free(rpl);
            }
        }
    }
    pshd_slice_free(&ts, 0);
    return rc;
}

/* pshd_unsub <sub_id> */
static int bin_pshd_unsub(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: pshd_unsub <sub_id>"); return 1; }
    uint32_t sid = (uint32_t)strtoul(args[0], NULL, 10);
    evq_purge_cancelled_id(sid);
    uint8_t pl[4];
    pshd_put_u32(pl, sid);
    return send_frame_nb(PSHD_MSG_UNSUB, next_req_id++, pl, 4u, -1, 0) < 0 ? 2 : 0;
}

/* pshd_lock acquire [-t ms] <name> | try <name> | release <name> */
static int bin_pshd_lock(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) {
        zwarnnam(nam, "usage: pshd_lock acquire [-t ms] <name> | try <name> | release <name>");
        return 1;
    }
    const char *sub = args[0];
    args++;
    uint32_t op = 0, timeout_ms = 0;
    if (!strcmp(sub, "acquire")) op = PSHD_LOCK_ACQUIRE;
    else if (!strcmp(sub, "try")) op = PSHD_LOCK_TRY;
    else if (!strcmp(sub, "release")) op = PSHD_LOCK_RELEASE;
    else { zwarnnam(nam, "unknown lock subcommand: %s", sub); return 1; }

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-t") && args[1]) { timeout_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!args[0]) { zwarnnam(nam, "usage: pshd_lock %s <name>", sub); return 1; }
    raw_slice_t ns = pshd_unmeta_slice(args[0]);
    size_t total = 12u + ns.len;
    int rc = 1;
    if (ns.len > 0 && total <= PSHD_MAX_FRAME) {
        uint8_t buf[512];
        if (total <= sizeof(buf)) {
            pshd_put_u32(buf + 0, op);
            pshd_put_u32(buf + 4, timeout_ms);
            pshd_put_u32(buf + 8, (uint32_t)ns.len);
            memcpy(buf + 12, ns.ptr, ns.len);
            uint32_t req = next_req_id++;
            int sr = send_frame_nb(PSHD_MSG_LOCK_OP, req, buf, (uint32_t)total, -1, 0);
            if (sr < 0) rc = 2;
            else {
                int wait_ms = (op == PSHD_LOCK_ACQUIRE) ? (timeout_ms > 0 ? (int)timeout_ms + 5000 : -1) : 10000;
                uint32_t rtype = 0, rlen = 0;
                uint8_t *rpl = NULL;
                int rr = wait_sync_reply_timeout(req, wait_ms, &rtype, &rpl, &rlen);
                if (rr <= 0) rc = 2;
                else if (rtype == PSHD_MSG_LOCK_RESP && rlen == 8u) {
                    uint32_t st  = pshd_get_u32(rpl + 0);
                    uint32_t lid = pshd_get_u32(rpl + 4);
                    queue_signals();
                    setiparam("PSHD_LOCK_ID", (zlong)lid);
                    setiparam("PSHD_TIMED_OUT", (zlong)(st == 2u ? 1 : 0));
                    if (st == 0u) {
                        char idbuf[32];
                        snprintf(idbuf, sizeof(idbuf), "%u", lid);
                        setsparam("REPLY", ztrdup(idbuf));
                        rc = 0;
                    } else {
                        setsparam("REPLY", ztrdup(""));
                        rc = 1;
                    }
                    clear_err_if_dirty();
                    unqueue_signals();
                } else {
                    setsparam("PSHD_ERROR", metafy(rpl ? (char *)rpl : "", (int)rlen, META_DUP));
                    err_param_dirty = 1;
                }
                free(rpl);
            }
        }
    }
    pshd_slice_free(&ns, 0);
    return rc;
}

static int bin_pshd_close(UNUSED(char *nam), UNUSED(char **args), UNUSED(Options ops), UNUSED(int func)) {
    close_daemon();
    setiparam("PSHD_FD", (zlong)-1);
    setiparam("PSHD_PID", (zlong)0);
    return 0;
}

static struct builtin bintab[] = {
    BUILTIN("pshd_open",       BINF_HANDLES_OPTS, bin_pshd_open,       0, -1, 0, NULL, NULL),
    BUILTIN("pshd_lease",      0,                 bin_pshd_lease,      0,  0, 0, NULL, NULL),
    BUILTIN("pshd_attach",     0,                 bin_pshd_attach,     1,  1, 0, NULL, NULL),
    BUILTIN("pshd_submit",     BINF_HANDLES_OPTS, bin_pshd_submit,     1, -1, 0, NULL, NULL),
    BUILTIN("pshd_exec",       BINF_HANDLES_OPTS, bin_pshd_exec,       1, -1, 0, NULL, NULL),
    BUILTIN("pshd_stream",     BINF_HANDLES_OPTS, bin_pshd_stream,     1, -1, 0, NULL, NULL),
    BUILTIN("pshd_listen",     BINF_HANDLES_OPTS, bin_pshd_listen,     1, -1, 0, NULL, NULL),
    BUILTIN("pshd_connect",    BINF_HANDLES_OPTS, bin_pshd_connect,    1, -1, 0, NULL, NULL),
    BUILTIN("pshd_sock_send",  BINF_HANDLES_OPTS, bin_pshd_sock_send,  1,  5, 0, NULL, NULL),
    BUILTIN("pshd_sock_close", 0,                 bin_pshd_sock_close, 1,  1, 0, NULL, NULL),
    BUILTIN("pshd_http_reply", BINF_HANDLES_OPTS, bin_pshd_http_reply, 1, -1, 0, NULL, NULL),
    BUILTIN("pshd_http",       BINF_HANDLES_OPTS, bin_pshd_http,       1, -1, 0, NULL, NULL),
    BUILTIN("pshd_ws_open",    BINF_HANDLES_OPTS, bin_pshd_ws_open,    1, -1, 0, NULL, NULL),
    BUILTIN("pshd_ws_send",    BINF_HANDLES_OPTS, bin_pshd_ws_send,    1,  4, 0, NULL, NULL),
    BUILTIN("pshd_ws_close",   0,                 bin_pshd_ws_close,   1,  2, 0, NULL, NULL),
    BUILTIN("pshd_timer",      BINF_HANDLES_OPTS, bin_pshd_timer,      1, -1, 0, NULL, NULL),
    BUILTIN("pshd_watch",      BINF_HANDLES_OPTS, bin_pshd_watch,      1, -1, 0, NULL, NULL),
    BUILTIN("pshd_unwatch",    0,                 bin_pshd_unwatch,    1,  1, 0, NULL, NULL),
    BUILTIN("pshd_search",     BINF_HANDLES_OPTS, bin_pshd_search,     1, -1, 0, NULL, NULL),
    BUILTIN("pshd_kv",         BINF_HANDLES_OPTS, bin_pshd_kv,         1, -1, 0, NULL, NULL),
    BUILTIN("pshd_pub",        0,                 bin_pshd_pub,        1,  2, 0, NULL, NULL),
    BUILTIN("pshd_sub",        0,                 bin_pshd_sub,        1,  1, 0, NULL, NULL),
    BUILTIN("pshd_unsub",      0,                 bin_pshd_unsub,      1,  1, 0, NULL, NULL),
    BUILTIN("pshd_lock",       BINF_HANDLES_OPTS, bin_pshd_lock,       1, -1, 0, NULL, NULL),
    BUILTIN("pshd_poll",       BINF_HANDLES_OPTS, bin_pshd_poll,       0, -1, 0, NULL, NULL),
    BUILTIN("pshd_wait",       BINF_HANDLES_OPTS, bin_pshd_wait,       1,  3, 0, NULL, NULL),
    BUILTIN("pshd_send",       BINF_HANDLES_OPTS, bin_pshd_send,       1,  5, 0, NULL, NULL),
    BUILTIN("pshd_signal",     0,                 bin_pshd_signal,     2,  2, 0, NULL, NULL),
    BUILTIN("pshd_resize",     0,                 bin_pshd_resize,     3,  3, 0, NULL, NULL),
    BUILTIN("pshd_pty_screen", BINF_HANDLES_OPTS, bin_pshd_pty_screen, 1,  4, 0, NULL, NULL),
    BUILTIN("pshd_credit",     0,                 bin_pshd_credit,     2,  2, 0, NULL, NULL),
    BUILTIN("pshd_cancel",     BINF_HANDLES_OPTS, bin_pshd_cancel,     1,  2, 0, NULL, NULL),
    BUILTIN("pshd_stats",      0,                 bin_pshd_stats,      0,  0, 0, NULL, NULL),
    BUILTIN("pshd_close",      0,                 bin_pshd_close,      0,  0, 0, NULL, NULL),
};

static struct features module_features = {
    bintab, sizeof(bintab) / sizeof(*bintab), NULL, 0, NULL, 0, NULL, 0, 0
};

/**/
int
setup_(Module m)
{
#ifdef PSH_SCOPE_INDEX_VERSION
    psh_scope_module_ack(m);
#else
    (void)m;
#endif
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
    close_daemon();
    return setfeatureenables(m, &module_features, NULL);
}

/**/
int
finish_(UNUSED(Module m))
{
    return 0;
}
