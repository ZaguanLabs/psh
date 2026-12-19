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

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define CLI_RBUF_SIZE 65536u

typedef struct ev_node {
    uint32_t type;
    uint32_t req_id;
    uint32_t plen;
    uint8_t *pl;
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
} cli_in_frame_t;

static int client_fd = -1;
static pid_t daemon_pid = 0;
static uint32_t next_req_id = 1;
static ev_node_t *evq_head = NULL;
static ev_node_t *evq_tail = NULL;
static cli_in_frame_t cli_inf;
static uint8_t *cli_rbuf = NULL;
static size_t cli_rbuf_pos = 0;
static size_t cli_rbuf_len = 0;
static int err_param_dirty = 0;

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

static int is_async_msg(uint32_t type) {
    return type == PSHD_MSG_DONE ||
           type == PSHD_MSG_PROGRESS ||
           type == PSHD_MSG_STREAM_DATA ||
           type == PSHD_MSG_SOCK_ACCEPT ||
           type == PSHD_MSG_SOCK_DATA ||
           type == PSHD_MSG_SOCK_EOF ||
           type == PSHD_MSG_SOCK_CLOSED ||
           type == PSHD_MSG_HTTP_HEAD ||
           type == PSHD_MSG_HTTP_DATA ||
           type == PSHD_MSG_HTTP_DONE ||
           type == PSHD_MSG_TIMER_FIRE ||
           type == PSHD_MSG_WATCH_EV ||
           type == PSHD_MSG_WS_OPENED ||
           type == PSHD_MSG_WS_MSG ||
           type == PSHD_MSG_WS_CLOSED;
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

static void evq_clear(void) {
    while (evq_head) {
        ev_node_t *n = evq_head;
        evq_head = n->next;
        free(n->pl);
        free(n);
    }
    evq_tail = NULL;
}

static void cli_inf_reset(void) {
    free(cli_inf.pl);
    memset(&cli_inf, 0, sizeof(cli_inf));
    free(cli_rbuf);
    cli_rbuf = NULL;
    cli_rbuf_pos = 0;
    cli_rbuf_len = 0;
}

static void evq_push(uint32_t type, uint32_t req_id, uint8_t *pl, uint32_t plen) {
    ev_node_t *n = (ev_node_t *)malloc(sizeof(*n));
    if (!n) { free(pl); return; }
    n->type = type;
    n->req_id = req_id;
    n->plen = plen;
    n->pl = pl;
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
    }
    for (;;) {
        if (cli_rbuf_pos >= cli_rbuf_len) {
            cli_rbuf_pos = 0;
            cli_rbuf_len = 0;
            ssize_t r = recv(client_fd, cli_rbuf, CLI_RBUF_SIZE, 0);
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
            evq_push(cli_inf.type, cli_inf.req_id, cli_inf.pl, cli_inf.plen);
            cli_inf.pl = NULL;
            memset(&cli_inf, 0, sizeof(cli_inf));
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

static int wait_sync_reply(uint32_t want_req, uint32_t *out_type, uint8_t **out_pl, uint32_t *out_len) {
    int64_t deadline = cli_now_ms() + 10000;
    for (;;) {
        ev_node_t *n = evq_pop_sync_reply(want_req);
        if (n) {
            *out_type = n->type;
            *out_pl   = n->pl;
            *out_len  = n->plen;
            free(n);
            return 1;
        }
        int64_t rem = deadline - cli_now_ms();
        if (rem <= 0) return -1;
        struct pollfd pf = { client_fd, POLLIN, 0 };
        int pr = poll(&pf, 1, (int)rem);
        if (pr <= 0) {
            if (pr < 0 && errno == EINTR) continue;
            return -1;
        }
        if (pump_inbound() < 0) return 0;
    }
}

static int open_internal(const char *bin_path, const char *build_id,
                         const char **scrub, int nscrub) {
    close_daemon();
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return -1;
    set_cloexec(sv[0]);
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
    free(ev);

    if (type == PSHD_MSG_DONE && plen >= 28u) {
        size_t off = 0;
        uint32_t jid    = pshd_get_u32(pl + off); off += 4;
        uint32_t code   = pshd_get_u32(pl + off); off += 4;
        uint32_t dflags = pshd_get_u32(pl + off); off += 4;
        uint64_t bytes  = pshd_get_u64(pl + off); off += 8;
        uint32_t olen   = pshd_get_u32(pl + off); off += 4;
        if (off + olen + 4u > plen) { free(pl); return 1; }
        const char *obuf = (const char *)(pl + off); off += olen;
        uint32_t elen = pshd_get_u32(pl + off); off += 4;
        if (off + elen > plen) { free(pl); return 1; }
        const char *ebuf = (const char *)(pl + off);

        setsparam("PSHD_EVENT", ztrdup("done"));
        setiparam("PSHD_ID", (zlong)jid);
        setiparam("PSHD_JOB_ID", (zlong)jid);
        setiparam("PSHD_EXIT", (zlong)code);
        setiparam("PSHD_BYTES", (zlong)bytes);
        setiparam("PSHD_TIMED_OUT", (zlong)((dflags & PSHD_DONE_TIMED_OUT) ? 1 : 0));
        setiparam("PSHD_TRUNCATED", (zlong)((dflags & PSHD_DONE_TRUNCATED) ? 1 : 0));
        setiparam("PSHD_CANCELLED", (zlong)((dflags & PSHD_DONE_CANCELLED) ? 1 : 0));
        setiparam("PSHD_SPAWN_ERR", (zlong)((dflags & PSHD_DONE_SPAWN_ERR) ? 1 : 0));
        setsparam("PSHD_OUTPUT", metafy((char *)obuf, (int)olen, META_DUP));
        setsparam("PSHD_STDERR", metafy((char *)ebuf, (int)elen, META_DUP));
        clear_err_if_dirty();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_PROGRESS && plen >= 20u) {
        uint32_t jid    = pshd_get_u32(pl + 0);
        uint32_t pflags = pshd_get_u32(pl + 4);
        uint64_t total  = pshd_get_u64(pl + 8);
        uint32_t slen   = pshd_get_u32(pl + 16);
        if (20u + slen > plen) { free(pl); return 1; }
        setsparam("PSHD_EVENT", ztrdup("progress"));
        setiparam("PSHD_ID", (zlong)jid);
        setiparam("PSHD_JOB_ID", (zlong)jid);
        setiparam("PSHD_TRUNCATED", (zlong)((pflags & PSHD_DONE_TRUNCATED) ? 1 : 0));
        setiparam("PSHD_TOTAL_BYTES", (zlong)total);
        setiparam("PSHD_BYTES", (zlong)total);
        setsparam("PSHD_OUTPUT", metafy((char *)(pl + 20), (int)slen, META_DUP));
        clear_err_if_dirty();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_STREAM_DATA && plen >= 12u) {
        uint32_t jid  = pshd_get_u32(pl + 0);
        uint32_t sidx = pshd_get_u32(pl + 4);
        uint32_t dlen = pshd_get_u32(pl + 8);
        if (12u + dlen > plen) { free(pl); return 1; }
        setsparam("PSHD_EVENT", ztrdup("stream_data"));
        setiparam("PSHD_ID", (zlong)jid);
        setiparam("PSHD_JOB_ID", (zlong)jid);
        setsparam("PSHD_STREAM", ztrdup(sidx == 0 ? "stdout" : "stderr"));
        setsparam("PSHD_OUTPUT", metafy((char *)(pl + 12), (int)dlen, META_DUP));
        clear_err_if_dirty();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_SOCK_ACCEPT && plen == 16u) {
        uint32_t lid  = pshd_get_u32(pl + 0);
        uint32_t cid  = pshd_get_u32(pl + 4);
        uint32_t ppid = pshd_get_u32(pl + 8);
        uint32_t puid = pshd_get_u32(pl + 12);
        setsparam("PSHD_EVENT", ztrdup("sock_accept"));
        setiparam("PSHD_ID", (zlong)cid);
        setiparam("PSHD_LISTENER_ID", (zlong)lid);
        setiparam("PSHD_CONN_ID", (zlong)cid);
        setiparam("PSHD_PEER_PID", (zlong)ppid);
        setiparam("PSHD_PEER_UID", (zlong)(int32_t)puid);
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_SOCK_DATA && plen >= 8u) {
        uint32_t cid  = pshd_get_u32(pl + 0);
        uint32_t dlen = pshd_get_u32(pl + 4);
        if (8u + dlen > plen) { free(pl); return 1; }
        setsparam("PSHD_EVENT", ztrdup("sock_data"));
        setiparam("PSHD_ID", (zlong)cid);
        setiparam("PSHD_CONN_ID", (zlong)cid);
        setsparam("PSHD_OUTPUT", metafy((char *)(pl + 8), (int)dlen, META_DUP));
        clear_err_if_dirty();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_SOCK_EOF && plen == 4u) {
        uint32_t cid = pshd_get_u32(pl + 0);
        setsparam("PSHD_EVENT", ztrdup("sock_eof"));
        setiparam("PSHD_ID", (zlong)cid);
        setiparam("PSHD_CONN_ID", (zlong)cid);
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_SOCK_CLOSED && plen >= 8u) {
        uint32_t cid  = pshd_get_u32(pl + 0);
        uint32_t elen = pshd_get_u32(pl + 4);
        if (8u + elen > plen) { free(pl); return 1; }
        setsparam("PSHD_EVENT", ztrdup("sock_closed"));
        setiparam("PSHD_ID", (zlong)cid);
        setiparam("PSHD_CONN_ID", (zlong)cid);
        setsparam("PSHD_OUTPUT", ztrdup(""));
        setsparam("PSHD_ERROR", metafy((char *)(pl + 8), (int)elen, META_DUP));
        err_param_dirty = (elen > 0);
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_HTTP_HEAD && plen >= 12u) {
        uint32_t hid    = pshd_get_u32(pl + 0);
        uint32_t status = pshd_get_u32(pl + 4);
        uint32_t hlen   = pshd_get_u32(pl + 8);
        if (12u + hlen > plen) { free(pl); return 1; }
        setsparam("PSHD_EVENT", ztrdup("http_head"));
        setiparam("PSHD_ID", (zlong)hid);
        setiparam("PSHD_HTTP_ID", (zlong)hid);
        setiparam("PSHD_HTTP_STATUS", (zlong)status);
        setsparam("PSHD_HTTP_HEADERS", metafy((char *)(pl + 12), (int)hlen, META_DUP));
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_HTTP_DATA && plen >= 8u) {
        uint32_t hid  = pshd_get_u32(pl + 0);
        uint32_t dlen = pshd_get_u32(pl + 4);
        if (8u + dlen > plen) { free(pl); return 1; }
        setsparam("PSHD_EVENT", ztrdup("http_data"));
        setiparam("PSHD_ID", (zlong)hid);
        setiparam("PSHD_HTTP_ID", (zlong)hid);
        setsparam("PSHD_OUTPUT", metafy((char *)(pl + 8), (int)dlen, META_DUP));
        clear_err_if_dirty();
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
        if (off + blen + 8u > plen) { free(pl); return 1; }
        const char *bbuf = (const char *)(pl + off); off += blen;
        uint32_t hlen = pshd_get_u32(pl + off); off += 4;
        if (off + hlen + 4u > plen) { free(pl); return 1; }
        const char *hbuf = (const char *)(pl + off); off += hlen;
        uint32_t elen = pshd_get_u32(pl + off); off += 4;
        if (off + elen > plen) { free(pl); return 1; }
        const char *ebuf = (const char *)(pl + off);

        setsparam("PSHD_EVENT", ztrdup("http_done"));
        setiparam("PSHD_ID", (zlong)hid);
        setiparam("PSHD_HTTP_ID", (zlong)hid);
        setiparam("PSHD_HTTP_STATUS", (zlong)status);
        setiparam("PSHD_BYTES", (zlong)bytes);
        setiparam("PSHD_TIMED_OUT", (zlong)((dflags & PSHD_DONE_TIMED_OUT) ? 1 : 0));
        setiparam("PSHD_TRUNCATED", (zlong)((dflags & PSHD_DONE_TRUNCATED) ? 1 : 0));
        setiparam("PSHD_CANCELLED", (zlong)((dflags & PSHD_DONE_CANCELLED) ? 1 : 0));
        setsparam("PSHD_OUTPUT", metafy((char *)bbuf, (int)blen, META_DUP));
        setsparam("PSHD_HTTP_HEADERS", metafy((char *)hbuf, (int)hlen, META_DUP));
        setsparam("PSHD_ERROR", metafy((char *)ebuf, (int)elen, META_DUP));
        err_param_dirty = (elen > 0);
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_TIMER_FIRE && plen >= 16u) {
        uint32_t tid   = pshd_get_u32(pl + 0);
        uint64_t fires = pshd_get_u64(pl + 4);
        uint32_t tlen  = pshd_get_u32(pl + 12);
        if (16u + tlen > plen) { free(pl); return 1; }
        setsparam("PSHD_EVENT", ztrdup("timer"));
        setiparam("PSHD_ID", (zlong)tid);
        setiparam("PSHD_TIMER_ID", (zlong)tid);
        setiparam("PSHD_TIMER_FIRES", (zlong)fires);
        setsparam("PSHD_TAG", metafy((char *)(pl + 16), (int)tlen, META_DUP));
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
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
        setsparam("PSHD_EVENT", ztrdup("watch"));
        setiparam("PSHD_ID", (zlong)wid);
        setiparam("PSHD_WATCH_ID", (zlong)wid);
        setsparam("PSHD_WATCH_PATH", metafy((char *)wpath, (int)plen_s, META_DUP));
        setsparam("PSHD_WATCH_NAME", metafy((char *)wname, (int)nlen, META_DUP));
        setsparam("PSHD_WATCH_MASK", ztrdup(mbuf));
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_WS_OPENED && plen == 4u) {
        uint32_t wid = pshd_get_u32(pl + 0);
        setsparam("PSHD_EVENT", ztrdup("ws_open"));
        setiparam("PSHD_ID", (zlong)wid);
        setiparam("PSHD_WS_ID", (zlong)wid);
        setsparam("PSHD_OUTPUT", ztrdup(""));
        clear_err_if_dirty();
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
        setsparam("PSHD_EVENT", ztrdup("ws_msg"));
        setiparam("PSHD_ID", (zlong)wid);
        setiparam("PSHD_WS_ID", (zlong)wid);
        setsparam("PSHD_WS_TYPE", ztrdup(wtype));
        setiparam("PSHD_TRUNCATED", (zlong)((wflags & PSHD_WS_TRUNCATED) ? 1 : 0));
        setiparam("PSHD_BYTES", (zlong)dlen);
        setsparam("PSHD_OUTPUT", metafy((char *)(pl + 12), (int)dlen, META_DUP));
        clear_err_if_dirty();
        free(pl);
        return 0;
    }
    if (type == PSHD_MSG_WS_CLOSED && plen >= 12u) {
        uint32_t wid  = pshd_get_u32(pl + 0);
        uint32_t code = pshd_get_u32(pl + 4);
        uint32_t elen = pshd_get_u32(pl + 8);
        if (12u + elen > plen) { free(pl); return 1; }
        setsparam("PSHD_EVENT", ztrdup("ws_closed"));
        setiparam("PSHD_ID", (zlong)wid);
        setiparam("PSHD_WS_ID", (zlong)wid);
        setiparam("PSHD_WS_CODE", (zlong)code);
        setsparam("PSHD_OUTPUT", ztrdup(""));
        setsparam("PSHD_ERROR", metafy((char *)(pl + 12), (int)elen, META_DUP));
        err_param_dirty = (elen > 0);
        free(pl);
        return 0;
    }

    setsparam("PSHD_EVENT", ztrdup("error"));
    setsparam("PSHD_ERROR", metafy(pl ? (char *)pl : "", (int)plen, META_DUP));
    err_param_dirty = 1;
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
    const char *envs[PSHD_MAX_ENV_DELTAS];
    uint32_t envc = 0;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-c") && args[1]) { cwd = args[1]; args += 2; }
        else if (!strcmp(*args, "-o") && args[1]) { out_file = args[1]; args += 2; }
        else if (!strcmp(*args, "-t") && args[1]) { timeout_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-g") && args[1]) { grace_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-d") && args[1]) { debounce_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-m") && args[1]) { max_bytes = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-f") && args[1]) { rlimit_fsize = (uint64_t)strtoull(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-s") && args[1]) { slot = args[1]; args += 2; }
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
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!*args) { zwarnnam(nam, "missing command"); return 1; }

    uint32_t argc = 0;
    for (char **a = args; *a; a++) argc++;
    if (argc == 0 || argc > PSHD_MAX_ARGC) { zwarnnam(nam, "invalid argc"); return 1; }

    int slen_i = 0, clen_i = 0, oflen_i = 0;
    char *slot_u = ztrdup(slot); unmetafy(slot_u, &slen_i);
    char *cwd_u  = ztrdup(cwd);  unmetafy(cwd_u, &clen_i);
    char *of_u   = ztrdup(out_file); unmetafy(of_u, &oflen_i);
    char *env_u[PSHD_MAX_ENV_DELTAS]; int env_l[PSHD_MAX_ENV_DELTAS];
    char *arg_u[PSHD_MAX_ARGC];       int arg_l[PSHD_MAX_ARGC];

    size_t total = 32u + 4u + (size_t)slen_i + 4u + (size_t)clen_i + 4u + (size_t)oflen_i + 4u + 4u;
    for (uint32_t i = 0; i < envc; i++) {
        env_u[i] = ztrdup(envs[i]); unmetafy(env_u[i], &env_l[i]);
        total += 4u + (size_t)env_l[i];
    }
    for (uint32_t i = 0; i < argc; i++) {
        arg_u[i] = ztrdup(args[i]); unmetafy(arg_u[i], &arg_l[i]);
        total += 4u + (size_t)arg_l[i];
    }

    int rc = 1;
    if (total <= PSHD_MAX_FRAME) {
        uint8_t *buf = (uint8_t *)malloc(total);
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

            pshd_put_u32(buf + off, (uint32_t)slen_i); off += 4;
            if (slen_i > 0) { memcpy(buf + off, slot_u, (size_t)slen_i); off += (size_t)slen_i; }
            pshd_put_u32(buf + off, (uint32_t)clen_i); off += 4;
            if (clen_i > 0) { memcpy(buf + off, cwd_u, (size_t)clen_i); off += (size_t)clen_i; }
            pshd_put_u32(buf + off, (uint32_t)oflen_i); off += 4;
            if (oflen_i > 0) { memcpy(buf + off, of_u, (size_t)oflen_i); off += (size_t)oflen_i; }

            pshd_put_u32(buf + off, envc); off += 4;
            for (uint32_t i = 0; i < envc; i++) {
                pshd_put_u32(buf + off, (uint32_t)env_l[i]); off += 4;
                if (env_l[i] > 0) { memcpy(buf + off, env_u[i], (size_t)env_l[i]); off += (size_t)env_l[i]; }
            }
            pshd_put_u32(buf + off, argc); off += 4;
            for (uint32_t i = 0; i < argc; i++) {
                pshd_put_u32(buf + off, (uint32_t)arg_l[i]); off += 4;
                if (arg_l[i] > 0) { memcpy(buf + off, arg_u[i], (size_t)arg_l[i]); off += (size_t)arg_l[i]; }
            }

            uint32_t req = next_req_id++;
            if (send_frame_nb(PSHD_MSG_SUBMIT, req, buf, (uint32_t)off, -1, 0) < 0) {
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
            free(buf);
        }
    }

    zsfree(slot_u); zsfree(cwd_u); zsfree(of_u);
    for (uint32_t i = 0; i < envc; i++) zsfree(env_u[i]);
    for (uint32_t i = 0; i < argc; i++) zsfree(arg_u[i]);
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
    return rc;
}

static int bin_pshd_sock_send(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: pshd_sock_send <conn_id> [-e] [data]"); return 1; }
    uint32_t cid = (uint32_t)strtoul(args[0], NULL, 10);
    args++;
    uint32_t sflags = 0;
    if (*args && !strcmp(*args, "-e")) { sflags |= PSHD_STDIN_EOF; args++; }
    int dlen_i = 0;
    char *data_u = NULL;
    if (*args) { data_u = ztrdup(*args); unmetafy(data_u, &dlen_i); }
    size_t plen = 8u + (size_t)dlen_i;
    if (plen > PSHD_MAX_FRAME) { if (data_u) zsfree(data_u); return 1; }
    uint8_t *pl = (uint8_t *)malloc(plen);
    if (!pl) { if (data_u) zsfree(data_u); return 1; }
    pshd_put_u32(pl + 0, cid);
    pshd_put_u32(pl + 4, sflags);
    if (dlen_i > 0) memcpy(pl + 8, data_u, (size_t)dlen_i);
    int sr = send_frame_nb(PSHD_MSG_SOCK_SEND, next_req_id++, pl, (uint32_t)plen, -1, 0);
    free(pl);
    if (data_u) zsfree(data_u);
    return sr < 0 ? 2 : 0;
}

static int bin_pshd_sock_close(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: pshd_sock_close <id>"); return 1; }
    uint8_t pl[4];
    pshd_put_u32(pl, (uint32_t)strtoul(args[0], NULL, 10));
    return send_frame_nb(PSHD_MSG_SOCK_CLOSE, next_req_id++, pl, 4u, -1, 0) < 0 ? 2 : 0;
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

    int mlen = 0, ulen = 0, calen = 0, uslen = 0, iflen = 0, oflen = 0, blen = 0;
    char *method_u = ztrdup(method); unmetafy(method_u, &mlen);
    char *url_u    = ztrdup(*args);  unmetafy(url_u, &ulen);
    char *ca_u     = ztrdup(cainfo); unmetafy(ca_u, &calen);
    char *us_u     = ztrdup(unix_sock); unmetafy(us_u, &uslen);
    char *if_u     = ztrdup(in_file); unmetafy(if_u, &iflen);
    char *of_u     = ztrdup(out_file); unmetafy(of_u, &oflen);
    char *body_u   = body ? ztrdup(body) : NULL;
    if (body_u) unmetafy(body_u, &blen);

    char *hdr_u[PSHD_MAX_HTTP_HDRS]; int hdr_l[PSHD_MAX_HTTP_HDRS];
    size_t total = 16u + 4u + (size_t)mlen + 4u + (size_t)ulen + 4u + (size_t)calen +
                   4u + (size_t)uslen + 4u + (size_t)iflen + 4u + (size_t)oflen +
                   4u + 4u + (size_t)blen;
    for (uint32_t i = 0; i < hc; i++) {
        hdr_u[i] = ztrdup(hdrs[i]); unmetafy(hdr_u[i], &hdr_l[i]);
        total += 4u + (size_t)hdr_l[i];
    }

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

            pshd_put_u32(buf + off, hc); off += 4;
            for (uint32_t i = 0; i < hc; i++) {
                pshd_put_u32(buf + off, (uint32_t)hdr_l[i]); off += 4;
                memcpy(buf + off, hdr_u[i], (size_t)hdr_l[i]); off += (size_t)hdr_l[i];
            }
            pshd_put_u32(buf + off, (uint32_t)blen); off += 4;
            if (blen > 0 && body_u) { memcpy(buf + off, body_u, (size_t)blen); off += (size_t)blen; }

            uint32_t req = next_req_id++;
            int sr = send_frame_nb(msg_type, req, buf, (uint32_t)off, -1, 1);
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

    zsfree(method_u); zsfree(url_u); zsfree(ca_u); zsfree(us_u); zsfree(if_u); zsfree(of_u);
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
    int dlen_i = 0;
    char *data_u = NULL;
    if (*args) { data_u = ztrdup(*args); unmetafy(data_u, &dlen_i); }
    size_t plen = 8u + (size_t)dlen_i;
    if (plen > PSHD_MAX_FRAME) { if (data_u) zsfree(data_u); return 1; }
    uint8_t *pl = (uint8_t *)malloc(plen);
    if (!pl) { if (data_u) zsfree(data_u); return 1; }
    pshd_put_u32(pl + 0, wid);
    pshd_put_u32(pl + 4, wflags);
    if (dlen_i > 0) memcpy(pl + 8, data_u, (size_t)dlen_i);
    int sr = send_frame_nb(PSHD_MSG_WS_SEND, next_req_id++, pl, (uint32_t)plen, -1, 0);
    free(pl);
    if (data_u) zsfree(data_u);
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

static int bin_pshd_poll(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (client_fd < 0) {
        if (ensure_connected() < 0) {
            setsparam("PSHD_EVENT", ztrdup("dead"));
            return 2;
        }
    }
    int ext_fds[PSHD_MAX_POLL_FDS];
    int next_fds = 0;
    int timeout_ms = -1;
    while (*args && **args == '-') {
        if (!strcmp(*args, "-i") && args[1]) {
            if (next_fds >= PSHD_MAX_POLL_FDS) { zwarnnam(nam, "too many -i descriptors"); return 1; }
            ext_fds[next_fds++] = atoi(args[1]);
            args += 2;
        } else if (!strcmp(*args, "-t") && args[1]) {
            timeout_ms = atoi(args[1]);
            args += 2;
        } else {
            zwarnnam(nam, "unknown option: %s", *args);
            return 1;
        }
    }

    ev_node_t *queued = evq_pop_any();
    if (queued) return deliver_async_event(queued);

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
            queued = evq_pop_any();
            if (queued) return deliver_async_event(queued);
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

/* pshd_watch [-d debounce_ms] <path> */
static int bin_pshd_watch(char *nam, char **args, UNUSED(Options ops), UNUSED(int func)) {
    if (ensure_connected() < 0) return 2;
    uint32_t flags = 0, debounce_ms = 0;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-d") && args[1]) { debounce_ms = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!args[0]) { zwarnnam(nam, "usage: pshd_watch [-d debounce_ms] <path>"); return 1; }

    int plen = 0;
    char *path_u = ztrdup(args[0]); unmetafy(path_u, &plen);
    int rc = 1;
    if (plen > 0 && plen <= (int)PSHD_MAX_CWD_LEN) {
        size_t total = 12u + (size_t)plen;
        uint8_t *buf = (uint8_t *)malloc(total);
        if (buf) {
            pshd_put_u32(buf + 0, flags);
            pshd_put_u32(buf + 4, debounce_ms);
            pshd_put_u32(buf + 8, (uint32_t)plen);
            memcpy(buf + 12, path_u, (size_t)plen);
            uint32_t req = next_req_id++;
            int sr = send_frame_nb(PSHD_MSG_WATCH_ADD, req, buf, (uint32_t)total, -1, 0);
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
    zsfree(path_u);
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
    if (ensure_connected() < 0) return 2;
    if (!args[0]) { zwarnnam(nam, "usage: pshd_send <id> [-e] [data]"); return 1; }
    uint32_t jid = (uint32_t)strtoul(args[0], NULL, 10);
    args++;
    uint32_t sflags = 0;
    if (*args && !strcmp(*args, "-e")) { sflags |= PSHD_STDIN_EOF; args++; }
    int dlen_i = 0;
    char *data_u = NULL;
    if (*args) { data_u = ztrdup(*args); unmetafy(data_u, &dlen_i); }
    size_t plen = 8u + (size_t)dlen_i;
    if (plen > PSHD_MAX_FRAME) { if (data_u) zsfree(data_u); return 1; }
    uint8_t *pl = (uint8_t *)malloc(plen);
    if (!pl) { if (data_u) zsfree(data_u); return 1; }
    pshd_put_u32(pl + 0, jid);
    pshd_put_u32(pl + 4, sflags);
    if (dlen_i > 0) memcpy(pl + 8, data_u, (size_t)dlen_i);
    int sr = send_frame_nb(PSHD_MSG_STDIN, next_req_id++, pl, (uint32_t)plen, -1, 0);
    free(pl);
    if (data_u) zsfree(data_u);
    return sr < 0 ? 2 : 0;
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
    BUILTIN("pshd_sock_send",  BINF_HANDLES_OPTS, bin_pshd_sock_send,  1,  3, 0, NULL, NULL),
    BUILTIN("pshd_sock_close", 0,                 bin_pshd_sock_close, 1,  1, 0, NULL, NULL),
    BUILTIN("pshd_http",       BINF_HANDLES_OPTS, bin_pshd_http,       1, -1, 0, NULL, NULL),
    BUILTIN("pshd_ws_open",    BINF_HANDLES_OPTS, bin_pshd_ws_open,    1, -1, 0, NULL, NULL),
    BUILTIN("pshd_ws_send",    BINF_HANDLES_OPTS, bin_pshd_ws_send,    1,  4, 0, NULL, NULL),
    BUILTIN("pshd_ws_close",   0,                 bin_pshd_ws_close,   1,  2, 0, NULL, NULL),
    BUILTIN("pshd_timer",      BINF_HANDLES_OPTS, bin_pshd_timer,      1, -1, 0, NULL, NULL),
    BUILTIN("pshd_watch",      BINF_HANDLES_OPTS, bin_pshd_watch,      1, -1, 0, NULL, NULL),
    BUILTIN("pshd_unwatch",    0,                 bin_pshd_unwatch,    1,  1, 0, NULL, NULL),
    BUILTIN("pshd_poll",       BINF_HANDLES_OPTS, bin_pshd_poll,       0, -1, 0, NULL, NULL),
    BUILTIN("pshd_wait",       BINF_HANDLES_OPTS, bin_pshd_wait,       1,  3, 0, NULL, NULL),
    BUILTIN("pshd_send",       BINF_HANDLES_OPTS, bin_pshd_send,       1,  3, 0, NULL, NULL),
    BUILTIN("pshd_signal",     0,                 bin_pshd_signal,     2,  2, 0, NULL, NULL),
    BUILTIN("pshd_resize",     0,                 bin_pshd_resize,     3,  3, 0, NULL, NULL),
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
