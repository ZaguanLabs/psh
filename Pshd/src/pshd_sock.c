/*
 * pshd_sock.c — Dynamic high-scale AF_UNIX listeners and connections on pshd_io (epoll/poll).
 *
 * Uses a dynamically grown pointer table (0 bytes when idle, up to PSHD_MAX_SOCKS=1024),
 * SO_PEERCRED same-UID enforcement (-U), raw or line-delimited framing, non-blocking
 * coalescing send queues with SHUT_WR half-close + sock_eof, and credit flow control.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pshd_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct {
    int slot;
    int is_listener;
    int owner;
    uint32_t id;
    int fd;
    uint32_t flags;
    uint32_t max_chunk;
    char path[PSHD_MAX_SOCK_PATH + 1];

    int connecting;
    byte_queue_t out_q;
    int eof_after_send;
    int read_eof;
    int write_closed;
    int eof_sent;
    uint32_t credits;

    uint8_t *lbuf;
    size_t llen;
    size_t lcap;
} sock_ent_t;

static sock_ent_t **socks = NULL;
static int socks_cap = 0;
static int socks_count = 0;

void pshd_sock_init(void) {
}

static void sock_sync_io(sock_ent_t *s) {
    if (!s || s->fd < 0) return;
    uint32_t mask = 0;
    if (s->is_listener) {
        mask = PSHD_IO_IN;
    } else {
        if (!s->read_eof && s->credits > 0 &&
            !(s->flags & PSHD_SOCK_LINE_MODE && s->llen >= s->max_chunk)) {
            mask |= PSHD_IO_IN;
        }
        if (s->connecting || pshd_bq_len(&s->out_q) > 0 || s->eof_after_send) {
            mask |= PSHD_IO_OUT;
        }
    }
    pshd_io_set(s->fd, mask, PSHD_IO_SOCK, (uint32_t)s->slot);
}

static int alloc_sock_slot(void) {
    for (int i = 0; i < socks_cap; i++) {
        if (!socks[i]) return i;
    }
    if (socks_cap >= PSHD_MAX_SOCKS) return -1;
    int nc = socks_cap ? socks_cap * 2 : 8;
    if (nc > PSHD_MAX_SOCKS) nc = PSHD_MAX_SOCKS;
    sock_ent_t **ns = (sock_ent_t **)realloc(socks, (size_t)nc * sizeof(*ns));
    if (!ns) return -1;
    memset(ns + socks_cap, 0, (size_t)(nc - socks_cap) * sizeof(*ns));
    int idx = socks_cap;
    socks = ns;
    socks_cap = nc;
    return idx;
}

static sock_ent_t *find_owned_sock(int ci, uint32_t id) {
    for (int i = 0; i < socks_cap; i++) {
        if (socks[i] && socks[i]->id == id && socks[i]->owner == ci) return socks[i];
    }
    return NULL;
}

static void free_sock(sock_ent_t *s, int notify_closed, const char *reason) {
    if (!s) return;
    int slot = s->slot;
    if (slot >= 0 && slot < socks_cap && socks[slot] == s) {
        socks[slot] = NULL;
        if (socks_count > 0) socks_count--;
    }
    if (notify_closed && !s->is_listener && pshd_client_active(s->owner)) {
        size_t rlen = reason ? strlen(reason) : 0;
        uint8_t hdr[8];
        pshd_put_u32(hdr + 0, s->id);
        pshd_put_u32(hdr + 4, (uint32_t)rlen);
        struct iovec iov[2];
        iov[0].iov_base = hdr; iov[0].iov_len = sizeof(hdr);
        int n = 1;
        if (rlen > 0) { iov[1].iov_base = (void *)reason; iov[1].iov_len = rlen; n = 2; }
        pshd_client_push_framev(s->owner, PSHD_MSG_SOCK_CLOSED, s->id, iov, n);
    }
    if (s->fd >= 0) {
        pshd_io_del(s->fd);
        close(s->fd);
    }
    if (s->is_listener && s->path[0]) unlink(s->path);
    pshd_bq_free(&s->out_q);
    free(s->lbuf);
    free(s);
}

#define PSHD_MAX_SOCK_DATA (PSHD_MAX_FRAME - 8u)

static int emit_sock_data(sock_ent_t *s, const uint8_t *data, size_t len) {
    if (len == 0) return 0;
    if (!pshd_client_active(s->owner) || len > PSHD_MAX_SOCK_DATA) return -1;
    uint8_t hdr[8];
    pshd_put_u32(hdr + 0, s->id);
    pshd_put_u32(hdr + 4, (uint32_t)len);
    struct iovec iov[2] = {
        { hdr, sizeof(hdr) },
        { (void *)data, len },
    };
    if (pshd_client_push_framev(s->owner, PSHD_MSG_SOCK_DATA, s->id, iov, 2) < 0)
        return -1;
    s->credits = (len >= s->credits) ? 0 : (s->credits - (uint32_t)len);
    return 0;
}

static void flush_sock_lines(sock_ent_t *s, int force_flush) {
    size_t max_chunk = s->max_chunk;
    if (max_chunk == 0 || max_chunk > PSHD_MAX_SOCK_DATA) max_chunk = PSHD_MAX_SOCK_DATA;
    size_t off = 0;
    while (off < s->llen && s->credits > 0) {
        size_t rem = s->llen - off;
        uint8_t *cur = s->lbuf + off;
        uint8_t *nl = (uint8_t *)memchr(cur, '\n', rem);
        size_t emit = 0;
        if (nl) emit = (size_t)(nl - cur) + 1;
        else if (force_flush || rem >= max_chunk) emit = rem;
        else break;

        int oversized = (!nl && rem >= max_chunk) || (emit > max_chunk);
        if (oversized) {
            if (emit > max_chunk) emit = max_chunk;
            if (emit > s->credits) emit = s->credits;
        } else if (emit > s->credits) {
            if (!force_flush) break;
            emit = s->credits;
        }
        if (emit == 0) break;
        if (emit_sock_data(s, cur, emit) < 0) break;
        off += emit;
    }
    if (off > 0) {
        if (off < s->llen) {
            memmove(s->lbuf, s->lbuf + off, s->llen - off);
            s->llen -= off;
        } else {
            s->llen = 0;
            if (s->lcap > 65536u) {
                free(s->lbuf);
                s->lbuf = NULL;
                s->lcap = 0;
            }
        }
    }
}

/* Returns 1 if s was freed */
static int maybe_finish_sock_eof(sock_ent_t *s) {
    if (!s || !s->read_eof || s->llen > 0) return 0;
    if (s->write_closed && pshd_bq_len(&s->out_q) == 0) {
        free_sock(s, 1, "");
        return 1;
    }
    if (!s->eof_sent && pshd_client_active(s->owner)) {
        s->eof_sent = 1;
        uint8_t msg[4];
        pshd_put_u32(msg, s->id);
        pshd_client_push_frame(s->owner, PSHD_MSG_SOCK_EOF, s->id, msg, 4);
    }
    return 0;
}

/* Returns 1 if s was freed */
static int flush_sock_outq(sock_ent_t *s) {
    while (pshd_bq_len(&s->out_q) > 0) {
        ssize_t w = send(s->fd, s->out_q.data + s->out_q.head,
                         pshd_bq_len(&s->out_q), MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                sock_sync_io(s);
                return 0;
            }
            free_sock(s, 1, strerror(errno));
            return 1;
        }
        if (w == 0) {
            sock_sync_io(s);
            return 0;
        }
        pshd_bq_consume(&s->out_q, (size_t)w);
    }
    if (s->eof_after_send && s->fd >= 0) {
        shutdown(s->fd, SHUT_WR);
        s->eof_after_send = 0;
        s->write_closed = 1;
        if (maybe_finish_sock_eof(s)) return 1;
    }
    sock_sync_io(s);
    return 0;
}

void pshd_sock_handle_listen(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    pshd_sock_spec_t sp;
    if (pshd_parse_sock(pl, plen, &sp) < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid listen payload", 22);
        return;
    }
    int slot = alloc_sock_slot();
    if (slot < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "socket table full", 17);
        return;
    }

    char path[PSHD_MAX_SOCK_PATH + 1];
    memcpy(path, sp.path, sp.path_len);
    path[sp.path_len] = '\0';

    if (sp.flags & PSHD_SOCK_UNLINK_STALE) {
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode)) unlink(path);
    }

#if defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
#endif
    if (fd < 0) {
        const char *msg = strerror(errno);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
        return;
    }
#if !(defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC))
    pshd_set_cloexec(fd);
    pshd_set_nonblock(fd);
#endif
    pshd_set_nosigpipe(fd);

    struct sockaddr_un su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    memcpy(su.sun_path, path, sp.path_len + 1);

    mode_t old_um = umask(0777 & ~(mode_t)sp.mode);
    int brc = bind(fd, (struct sockaddr *)&su, sizeof(su));
    int berr = errno;
    umask(old_um);
    if (brc < 0) {
        close(fd);
        const char *msg = strerror(berr);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
        return;
    }
    chmod(path, (mode_t)sp.mode);

    if (listen(fd, 128) < 0) {
        int lerr = errno;
        close(fd);
        unlink(path);
        const char *msg = strerror(lerr);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
        return;
    }

    sock_ent_t *s = (sock_ent_t *)calloc(1, sizeof(*s));
    if (!s) {
        close(fd);
        unlink(path);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    s->slot = slot;
    s->is_listener = 1;
    s->owner = ci;
    s->id = pshd_alloc_id();
    s->fd = fd;
    s->flags = sp.flags;
    s->max_chunk = sp.max_chunk;
    memcpy(s->path, path, sp.path_len + 1);
    socks[slot] = s;
    socks_count++;
    sock_sync_io(s);

    uint8_t ack[4];
    pshd_put_u32(ack, s->id);
    pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);
}

void pshd_sock_handle_connect(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    pshd_sock_spec_t sp;
    if (pshd_parse_sock(pl, plen, &sp) < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid connect payload", 23);
        return;
    }
    int slot = alloc_sock_slot();
    if (slot < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "socket table full", 17);
        return;
    }

#if defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
#endif
    if (fd < 0) {
        const char *msg = strerror(errno);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
        return;
    }
#if !(defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC))
    pshd_set_cloexec(fd);
    pshd_set_nonblock(fd);
#endif
    pshd_set_nosigpipe(fd);

    struct sockaddr_un su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    memcpy(su.sun_path, sp.path, sp.path_len);
    su.sun_path[sp.path_len] = '\0';

    int crc = connect(fd, (struct sockaddr *)&su, sizeof(su));
    if (crc < 0 && errno != EINPROGRESS) {
        int cerr = errno;
        close(fd);
        const char *msg = strerror(cerr);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
        return;
    }

    sock_ent_t *s = (sock_ent_t *)calloc(1, sizeof(*s));
    if (!s) {
        close(fd);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    s->slot = slot;
    s->is_listener = 0;
    s->owner = ci;
    s->id = pshd_alloc_id();
    s->fd = fd;
    s->flags = sp.flags;
    s->max_chunk = sp.max_chunk;
    s->connecting = (crc < 0);
    s->credits = sp.max_chunk;
    socks[slot] = s;
    socks_count++;
    sock_sync_io(s);

    uint8_t ack[4];
    pshd_put_u32(ack, s->id);
    pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);
}

void pshd_sock_handle_send(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    if (plen < 8u) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid sock_send", 17);
        return;
    }
    uint32_t id = pshd_get_u32(pl + 0);
    uint32_t sflags = pshd_get_u32(pl + 4);
    sock_ent_t *s = find_owned_sock(ci, id);
    if (!s || s->is_listener) return;
    if (plen > 8u) {
        if (pshd_bq_push(&s->out_q, pl + 8, plen - 8u, PSHD_STDINQ_LIMIT) < 0) {
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "socket send queue full", 22);
            return;
        }
    }
    if (sflags & PSHD_STDIN_EOF) s->eof_after_send = 1;
    if (!s->connecting) flush_sock_outq(s);
    else sock_sync_io(s);
}

void pshd_sock_handle_close(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    (void)req_id;
    if (plen != 4u) return;
    uint32_t id = pshd_get_u32(pl);
    sock_ent_t *s = find_owned_sock(ci, id);
    if (s) free_sock(s, 0, NULL);
}

int pshd_sock_add_credits(int ci, uint32_t id, uint32_t add) {
    sock_ent_t *s = find_owned_sock(ci, id);
    if (!s || s->is_listener) return 0;
    uint64_t next = (uint64_t)s->credits + (uint64_t)add;
    s->credits = next > PSHD_MAX_CAPTURE ? PSHD_MAX_CAPTURE : (uint32_t)next;
    if (s->flags & PSHD_SOCK_LINE_MODE) flush_sock_lines(s, s->read_eof);
    if (!maybe_finish_sock_eof(s)) sock_sync_io(s);
    return 1;
}

void pshd_sock_close_client(int ci) {
    for (int i = 0; i < socks_cap; i++) {
        if (socks[i] && socks[i]->owner == ci) free_sock(socks[i], 0, NULL);
    }
}

void pshd_sock_teardown_all(void) {
    for (int i = 0; i < socks_cap; i++) {
        if (socks[i]) free_sock(socks[i], 0, NULL);
    }
    free(socks);
    socks = NULL;
    socks_cap = 0;
    socks_count = 0;
}

int pshd_sock_active_count(void) { return socks_count; }

static void handle_listener_accept(sock_ent_t *lst) {
    for (;;) {
#if defined(__linux__) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
        int cfd = accept4(lst->fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
        int cfd = accept(lst->fd, NULL, NULL);
#endif
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
#if !(defined(__linux__) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC))
        pshd_set_cloexec(cfd);
        pshd_set_nonblock(cfd);
#endif
        pshd_set_nosigpipe(cfd);

        uint32_t peer_pid = 0;
        uint32_t peer_uid = (uint32_t)-1;
#if defined(__linux__) && defined(SO_PEERCRED)
        struct ucred uc;
        socklen_t ucl = sizeof(uc);
        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &uc, &ucl) == 0) {
            peer_pid = (uint32_t)uc.pid;
            peer_uid = (uint32_t)uc.uid;
        }
#elif defined(__APPLE__)
        uid_t euid = 0; gid_t egid = 0;
        if (getpeereid(cfd, &euid, &egid) == 0) peer_uid = (uint32_t)euid;
#endif
        if ((lst->flags & PSHD_SOCK_SAME_UID) && peer_uid != (uint32_t)geteuid()) {
            close(cfd);
            continue;
        }

        int slot = alloc_sock_slot();
        if (slot < 0) {
            close(cfd);
            break;
        }
        sock_ent_t *c = (sock_ent_t *)calloc(1, sizeof(*c));
        if (!c) {
            close(cfd);
            break;
        }
        c->slot = slot;
        c->is_listener = 0;
        c->owner = lst->owner;
        c->id = pshd_alloc_id();
        c->fd = cfd;
        c->flags = lst->flags;
        c->max_chunk = lst->max_chunk;
        c->credits = lst->max_chunk;
        socks[slot] = c;
        socks_count++;
        sock_sync_io(c);

        uint8_t msg[16];
        pshd_put_u32(msg + 0, lst->id);
        pshd_put_u32(msg + 4, c->id);
        pshd_put_u32(msg + 8, peer_pid);
        pshd_put_u32(msg + 12, peer_uid);
        pshd_client_push_frame(lst->owner, PSHD_MSG_SOCK_ACCEPT, c->id, msg, 16);
    }
}

static void handle_conn_read(sock_ent_t *s) {
    uint8_t tmp[32768];
    while (s->credits > 0) {
        size_t want = sizeof(tmp);
        if (s->flags & PSHD_SOCK_LINE_MODE) {
            if (s->llen >= s->max_chunk) break;
            if (want > s->max_chunk - s->llen) want = s->max_chunk - s->llen;
        } else {
            if (want > s->credits) want = s->credits;
            if (want > s->max_chunk) want = s->max_chunk;
        }
        ssize_t r = recv(s->fd, tmp, want, 0);
        if (r > 0) {
            if (s->flags & PSHD_SOCK_LINE_MODE) {
                if (s->llen + (size_t)r > s->lcap) {
                    size_t nc = s->lcap ? s->lcap * 2 : 4096;
                    while (nc < s->llen + (size_t)r) nc *= 2;
                    uint8_t *nb = (uint8_t *)realloc(s->lbuf, nc);
                    if (!nb) { free_sock(s, 1, "oom"); return; }
                    s->lbuf = nb;
                    s->lcap = nc;
                }
                memcpy(s->lbuf + s->llen, tmp, (size_t)r);
                s->llen += (size_t)r;
                flush_sock_lines(s, 0);
            } else {
                emit_sock_data(s, tmp, (size_t)r);
            }
        } else if (r == 0) {
            s->read_eof = 1;
            if (s->flags & PSHD_SOCK_LINE_MODE) flush_sock_lines(s, 1);
            if (!maybe_finish_sock_eof(s)) sock_sync_io(s);
            return;
        } else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                sock_sync_io(s);
                return;
            }
            free_sock(s, 1, strerror(errno));
            return;
        }
    }
    sock_sync_io(s);
}

void pshd_sock_on_io(uint32_t slot, uint32_t revents) {
    if ((int)slot >= socks_cap || !socks[slot]) return;
    sock_ent_t *s = socks[slot];
    if (s->is_listener) {
        if (revents & PSHD_IO_IN) handle_listener_accept(s);
        return;
    }
    if (s->connecting && (revents & (PSHD_IO_OUT | PSHD_IO_ERR | PSHD_IO_HUP))) {
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0 || soerr != 0) {
            free_sock(s, 1, soerr ? strerror(soerr) : "connect failed");
            return;
        }
        s->connecting = 0;
        sock_sync_io(s);
    }
    if ((revents & PSHD_IO_OUT) && (pshd_bq_len(&s->out_q) > 0 || s->eof_after_send)) {
        if (flush_sock_outq(s)) return;
    }
    if (revents & (PSHD_IO_IN | PSHD_IO_HUP | PSHD_IO_ERR)) {
        handle_conn_read(s);
    }
}
