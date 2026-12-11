/*
 * pshd_watch.c — Native monotonic timers and lazy Linux inotify filesystem watcher.
 *
 * Both run inside pshd's single poll(2) loop with 0 idle FDs and ~0 idle PSS:
 * - Timers: one-shot or drift-free repeating, optional named debounce slot.
 * - Watchers: lazy inotify_init1(IN_NONBLOCK|IN_CLOEXEC) on first pshd_watch,
 *   optional per-watch event coalescing debounce, shared-wd reference safety,
 *   and scoped client ownership.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pshd_internal.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/inotify.h>
#endif

typedef struct {
    int active;
    int owner;
    uint32_t id;
    uint32_t flags;
    uint32_t delay_ms;
    int64_t fire_at_ms;
    uint64_t fires;
    char slot[PSHD_MAX_SLOT_LEN + 1];
    uint32_t slot_len;
    char tag[PSHD_MAX_TAG_LEN + 1];
    uint32_t tag_len;
} timer_ent_t;

typedef struct {
    int active;
    int owner;
    uint32_t id;
    int wd;
    uint32_t debounce_ms;
    char *path;
    uint32_t path_len;

    /* Coalescing debounce state */
    int pending;
    uint32_t pending_mask;
    int64_t flush_at_ms;
    char pending_name[256];
    uint32_t pending_name_len;
} watch_ent_t;

static timer_ent_t timers[PSHD_MAX_TIMERS];
static watch_ent_t watches[PSHD_MAX_WATCHES];
static int inotify_fd = -1;

void pshd_tw_init(void) {
    /* Static .bss timers[]/watches[] start zeroed (active==0) on shared zero page. */
    inotify_fd = -1;
}

/* --- Timers --- */

static void emit_timer_fire(timer_ent_t *t) {
    if (!pshd_client_active(t->owner)) return;
    uint8_t hdr[16];
    pshd_put_u32(hdr + 0, t->id);
    pshd_put_u64(hdr + 4, t->fires);
    pshd_put_u32(hdr + 12, t->tag_len);
    struct iovec iov[2];
    iov[0].iov_base = hdr;
    iov[0].iov_len = sizeof(hdr);
    int n = 1;
    if (t->tag_len > 0) {
        iov[1].iov_base = t->tag;
        iov[1].iov_len = t->tag_len;
        n = 2;
    }
    pshd_client_push_framev(t->owner, PSHD_MSG_TIMER_FIRE, t->id, iov, n);
}

void pshd_timer_handle_add(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    pshd_timer_spec_t sp;
    if (pshd_parse_timer(pl, plen, &sp) < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid timer payload", 21);
        return;
    }

    /* Supersede existing timer in same slot for this client */
    if (sp.slot_len > 0) {
        for (int i = 0; i < PSHD_MAX_TIMERS; i++) {
            if (timers[i].active && timers[i].owner == ci &&
                timers[i].slot_len == sp.slot_len &&
                memcmp(timers[i].slot, sp.slot, sp.slot_len) == 0) {
                memset(&timers[i], 0, sizeof(timers[i]));
            }
        }
    }

    timer_ent_t *t = NULL;
    for (int i = 0; i < PSHD_MAX_TIMERS; i++) {
        if (!timers[i].active) { t = &timers[i]; break; }
    }
    if (!t) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "timer table full", 16);
        return;
    }

    memset(t, 0, sizeof(*t));
    t->active = 1;
    t->owner = ci;
    t->id = pshd_alloc_id();
    t->flags = sp.flags;
    t->delay_ms = sp.delay_ms;
    t->fire_at_ms = pshd_now_ms() + (int64_t)sp.delay_ms;
    if (sp.slot_len > 0) {
        memcpy(t->slot, sp.slot, sp.slot_len);
        t->slot[sp.slot_len] = '\0';
        t->slot_len = sp.slot_len;
    }
    if (sp.tag_len > 0) {
        memcpy(t->tag, sp.tag, sp.tag_len);
        t->tag[sp.tag_len] = '\0';
        t->tag_len = sp.tag_len;
    }

    uint8_t ack[4];
    pshd_put_u32(ack, t->id);
    pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);
}

/* --- Filesystem Watchers --- */

static void free_watch(watch_ent_t *w) {
    if (!w->active) return;
#if defined(__linux__)
    int wd = w->wd;
    w->active = 0;
    w->wd = -1;
    if (inotify_fd >= 0 && wd >= 0) {
        int shared = 0;
        for (int i = 0; i < PSHD_MAX_WATCHES; i++) {
            if (watches[i].active && watches[i].wd == wd) { shared = 1; break; }
        }
        if (!shared) inotify_rm_watch(inotify_fd, wd);
    }
#else
    w->active = 0;
    w->wd = -1;
#endif
    free(w->path);
    memset(w, 0, sizeof(*w));
    w->wd = -1;
}

static void emit_watch_ev(watch_ent_t *w, uint32_t mask, const char *name, uint32_t nlen) {
    if (!w->active || !pshd_client_active(w->owner)) return;
    uint8_t h1[12], h2[4];
    pshd_put_u32(h1 + 0, w->id);
    pshd_put_u32(h1 + 4, mask);
    pshd_put_u32(h1 + 8, w->path_len);
    pshd_put_u32(h2 + 0, nlen);
    struct iovec iov[4];
    int n = 0;
    iov[n].iov_base = h1; iov[n].iov_len = sizeof(h1); n++;
    if (w->path_len > 0) { iov[n].iov_base = w->path; iov[n].iov_len = w->path_len; n++; }
    iov[n].iov_base = h2; iov[n].iov_len = sizeof(h2); n++;
    if (nlen > 0 && name) { iov[n].iov_base = (void *)name; iov[n].iov_len = nlen; n++; }
    pshd_client_push_framev(w->owner, PSHD_MSG_WATCH_EV, w->id, iov, n);
}

void pshd_watch_handle_add(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    pshd_watch_spec_t sp;
    if (pshd_parse_watch(pl, plen, &sp) < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid watch payload", 21);
        return;
    }
#if defined(__linux__)
    if (inotify_fd < 0) {
        inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (inotify_fd < 0) {
            const char *msg = strerror(errno);
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
            return;
        }
        pshd_set_cap_bit(PSHD_CAP_WATCH);
    }

    watch_ent_t *w = NULL;
    for (int i = 0; i < PSHD_MAX_WATCHES; i++) {
        if (!watches[i].active) { w = &watches[i]; break; }
    }
    if (!w) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "watch table full", 16);
        return;
    }

    char *path = (char *)malloc(sp.path_len + 1);
    if (!path) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    memcpy(path, sp.path, sp.path_len);
    path[sp.path_len] = '\0';

    uint32_t imask = IN_MODIFY | IN_CLOSE_WRITE | IN_CREATE | IN_DELETE |
                     IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB |
                     IN_DELETE_SELF | IN_MOVE_SELF;
    int wd = inotify_add_watch(inotify_fd, path, imask);
    if (wd < 0) {
        const char *msg = strerror(errno);
        free(path);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
        return;
    }

    memset(w, 0, sizeof(*w));
    w->active = 1;
    w->owner = ci;
    w->id = pshd_alloc_id();
    w->wd = wd;
    w->debounce_ms = sp.debounce_ms;
    w->path = path;
    w->path_len = sp.path_len;

    uint8_t ack[4];
    pshd_put_u32(ack, w->id);
    pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);
#else
    (void)sp;
    pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "watch unsupported on this OS", 28);
#endif
}

void pshd_watch_handle_del(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    (void)req_id;
    if (plen != 4u) return;
    uint32_t id = pshd_get_u32(pl);
    for (int i = 0; i < PSHD_MAX_WATCHES; i++) {
        if (watches[i].active && watches[i].id == id && watches[i].owner == ci) {
            free_watch(&watches[i]);
            return;
        }
    }
}

int pshd_tw_cancel(int ci, uint32_t id) {
    for (int i = 0; i < PSHD_MAX_TIMERS; i++) {
        if (timers[i].active && timers[i].id == id && timers[i].owner == ci) {
            memset(&timers[i], 0, sizeof(timers[i]));
            return 1;
        }
    }
    for (int i = 0; i < PSHD_MAX_WATCHES; i++) {
        if (watches[i].active && watches[i].id == id && watches[i].owner == ci) {
            free_watch(&watches[i]);
            return 1;
        }
    }
    return 0;
}

void pshd_tw_close_client(int ci) {
    for (int i = 0; i < PSHD_MAX_TIMERS; i++) {
        if (timers[i].active && timers[i].owner == ci) {
            memset(&timers[i], 0, sizeof(timers[i]));
        }
    }
    for (int i = 0; i < PSHD_MAX_WATCHES; i++) {
        if (watches[i].active && watches[i].owner == ci) {
            free_watch(&watches[i]);
        }
    }
}

void pshd_tw_teardown_all(void) {
    memset(timers, 0, sizeof(timers));
    for (int i = 0; i < PSHD_MAX_WATCHES; i++) {
        if (watches[i].active) free_watch(&watches[i]);
    }
    if (inotify_fd >= 0) {
        close(inotify_fd);
        inotify_fd = -1;
    }
}

int pshd_timer_active_count(void) {
    int c = 0;
    for (int i = 0; i < PSHD_MAX_TIMERS; i++) if (timers[i].active) c++;
    return c;
}

int pshd_watch_active_count(void) {
    int c = 0;
    for (int i = 0; i < PSHD_MAX_WATCHES; i++) if (watches[i].active) c++;
    return c;
}

int pshd_tw_next_timeout_ms(int64_t now) {
    int best = -1;
    for (int i = 0; i < PSHD_MAX_TIMERS; i++) {
        if (!timers[i].active) continue;
        int64_t d = timers[i].fire_at_ms - now;
        if (d < 0) d = 0;
        if (best < 0 || d < best) best = (int)d;
    }
    for (int i = 0; i < PSHD_MAX_WATCHES; i++) {
        if (!watches[i].active || !watches[i].pending) continue;
        int64_t d = watches[i].flush_at_ms - now;
        if (d < 0) d = 0;
        if (best < 0 || d < best) best = (int)d;
    }
    return best;
}

void pshd_tw_tick(int64_t now) {
    for (int i = 0; i < PSHD_MAX_TIMERS; i++) {
        timer_ent_t *t = &timers[i];
        if (!t->active || now < t->fire_at_ms) continue;
        t->fires++;
        emit_timer_fire(t);
        if (t->flags & PSHD_TIMER_REPEAT) {
            t->fire_at_ms += (int64_t)t->delay_ms;
            if (t->fire_at_ms <= now) t->fire_at_ms = now + (int64_t)t->delay_ms;
        } else {
            memset(t, 0, sizeof(*t));
        }
    }
    for (int i = 0; i < PSHD_MAX_WATCHES; i++) {
        watch_ent_t *w = &watches[i];
        if (!w->active || !w->pending || now < w->flush_at_ms) continue;
        uint32_t mask = w->pending_mask;
        w->pending = 0;
        w->pending_mask = 0;
        emit_watch_ev(w, mask, w->pending_name, w->pending_name_len);
        w->pending_name[0] = '\0';
        w->pending_name_len = 0;
    }
}

int pshd_tw_fill_poll(struct pollfd *pfds, int max_n) {
    if (inotify_fd < 0 || max_n <= 0) return 0;
    pfds[0].fd = inotify_fd;
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;
    return 1;
}

void pshd_tw_handle_poll(const struct pollfd *pfds, int n, int64_t now) {
#if defined(__linux__)
    if (n <= 0 || inotify_fd < 0 || !(pfds[0].revents & POLLIN)) return;
    char buf[8192] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        ssize_t len = read(inotify_fd, buf, sizeof(buf));
        if (len <= 0) {
            if (len < 0 && errno == EINTR) continue;
            break;
        }
        size_t off = 0;
        while (off + sizeof(struct inotify_event) <= (size_t)len) {
            const struct inotify_event *ev = (const struct inotify_event *)(buf + off);
            size_t step = sizeof(struct inotify_event) + ev->len;
            if (off + step > (size_t)len) break;
            off += step;

            if (ev->mask & IN_IGNORED) continue;
            uint32_t pm = 0;
            if (ev->mask & (IN_MODIFY | IN_CLOSE_WRITE)) pm |= PSHD_WATCH_MODIFY;
            if (ev->mask & IN_CREATE)                    pm |= PSHD_WATCH_CREATE;
            if (ev->mask & IN_DELETE)                    pm |= PSHD_WATCH_DELETE;
            if (ev->mask & (IN_MOVED_FROM | IN_MOVED_TO)) pm |= PSHD_WATCH_MOVE;
            if (ev->mask & IN_ATTRIB)                    pm |= PSHD_WATCH_ATTRIB;
            if (ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) pm |= PSHD_WATCH_SELF;
            if (pm == 0) continue;

            const char *name = (ev->len > 0) ? ev->name : "";
            uint32_t nlen = (uint32_t)strnlen(name, ev->len);

            for (int i = 0; i < PSHD_MAX_WATCHES; i++) {
                watch_ent_t *w = &watches[i];
                if (!w->active || w->wd != ev->wd) continue;
                if (w->debounce_ms > 0) {
                    w->pending = 1;
                    w->pending_mask |= pm;
                    w->flush_at_ms = now + (int64_t)w->debounce_ms;
                    if (nlen > 0) {
                        uint32_t c = nlen < sizeof(w->pending_name) - 1 ? nlen : (uint32_t)(sizeof(w->pending_name) - 1);
                        memcpy(w->pending_name, name, c);
                        w->pending_name[c] = '\0';
                        w->pending_name_len = c;
                    }
                } else {
                    emit_watch_ev(w, pm, name, nlen);
                }
            }
        }
    }
#else
    (void)pfds; (void)n; (void)now;
#endif
}
