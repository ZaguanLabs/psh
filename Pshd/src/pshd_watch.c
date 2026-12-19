/*
 * pshd_watch.c — Dynamic high-scale monotonic timers and lazy Linux inotify watcher.
 *
 * Uses dynamically grown pointer tables (0 bytes allocated when idle, scaling
 * up to PSHD_MAX_TIMERS / PSHD_MAX_WATCHES = 1024) wired into pshd_io (epoll/poll).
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
    int slot;
    int heap_pos;
    int owner;
    uint32_t id;
    uint32_t flags;
    uint32_t delay_ms;
    int64_t fire_at_ms;
    uint64_t fires;
    char slot_name[PSHD_MAX_SLOT_LEN + 1];
    uint32_t slot_len;
    char tag[PSHD_MAX_TAG_LEN + 1];
    uint32_t tag_len;
} timer_ent_t;

typedef struct {
    int owner;
    uint32_t id;
    int wd;
    uint32_t debounce_ms;
    char *path;
    uint32_t path_len;

    int pending;
    uint32_t pending_mask;
    int64_t flush_at_ms;
    char pending_name[256];
    uint32_t pending_name_len;
} watch_ent_t;

static timer_ent_t **timers = NULL;
static int timers_cap = 0;
static int timers_count = 0;
static timer_ent_t **timer_heap = NULL;
static int timer_heap_len = 0;
static int timer_heap_cap = 0;

static watch_ent_t **watches = NULL;
static int watches_cap = 0;
static int watches_count = 0;
static int watches_pending_count = 0;

static int inotify_fd = -1;

void pshd_tw_init(void) {
    inotify_fd = -1;
}

/* --- Timers (min-heap indexed by fire_at_ms for O(1) peek / O(log N) update) --- */

static void timer_heap_swap(int a, int b) {
    timer_ent_t *ta = timer_heap[a];
    timer_ent_t *tb = timer_heap[b];
    timer_heap[a] = tb;
    timer_heap[b] = ta;
    tb->heap_pos = a;
    ta->heap_pos = b;
}

static void timer_heap_sift_up(int pos) {
    while (pos > 0) {
        int parent = (pos - 1) / 2;
        if (timer_heap[pos]->fire_at_ms >= timer_heap[parent]->fire_at_ms) break;
        timer_heap_swap(pos, parent);
        pos = parent;
    }
}

static void timer_heap_sift_down(int pos) {
    for (;;) {
        int left = 2 * pos + 1;
        int right = left + 1;
        int smallest = pos;
        if (left < timer_heap_len && timer_heap[left]->fire_at_ms < timer_heap[smallest]->fire_at_ms)
            smallest = left;
        if (right < timer_heap_len && timer_heap[right]->fire_at_ms < timer_heap[smallest]->fire_at_ms)
            smallest = right;
        if (smallest == pos) break;
        timer_heap_swap(pos, smallest);
        pos = smallest;
    }
}

static int timer_heap_push(timer_ent_t *t) {
    if (timer_heap_len >= timer_heap_cap) {
        int nc = timer_heap_cap ? timer_heap_cap * 2 : 8;
        if (nc > PSHD_MAX_TIMERS) nc = PSHD_MAX_TIMERS;
        timer_ent_t **nh = (timer_ent_t **)realloc(timer_heap, (size_t)nc * sizeof(*nh));
        if (!nh) return -1;
        timer_heap = nh;
        timer_heap_cap = nc;
    }
    int pos = timer_heap_len++;
    timer_heap[pos] = t;
    t->heap_pos = pos;
    timer_heap_sift_up(pos);
    return 0;
}

static void timer_heap_remove(timer_ent_t *t) {
    int pos = t->heap_pos;
    if (pos < 0 || pos >= timer_heap_len || timer_heap[pos] != t) return;
    int last = --timer_heap_len;
    t->heap_pos = -1;
    if (pos != last) {
        timer_heap[pos] = timer_heap[last];
        timer_heap[pos]->heap_pos = pos;
        timer_heap_sift_up(pos);
        timer_heap_sift_down(timer_heap[pos]->heap_pos);
    }
}

static int alloc_timer_slot(void) {
    for (int i = 0; i < timers_cap; i++) {
        if (!timers[i]) return i;
    }
    if (timers_cap >= PSHD_MAX_TIMERS) return -1;
    int nc = timers_cap ? timers_cap * 2 : 8;
    if (nc > PSHD_MAX_TIMERS) nc = PSHD_MAX_TIMERS;
    timer_ent_t **nt = (timer_ent_t **)realloc(timers, (size_t)nc * sizeof(*nt));
    if (!nt) return -1;
    memset(nt + timers_cap, 0, (size_t)(nc - timers_cap) * sizeof(*nt));
    int idx = timers_cap;
    timers = nt;
    timers_cap = nc;
    return idx;
}

static void free_timer_slot(int i) {
    if (i < 0 || i >= timers_cap || !timers[i]) return;
    timer_heap_remove(timers[i]);
    free(timers[i]);
    timers[i] = NULL;
    if (timers_count > 0) timers_count--;
}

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

    if (sp.slot_len > 0) {
        for (int i = 0; i < timers_cap; i++) {
            timer_ent_t *e = timers[i];
            if (e && e->owner == ci && e->slot_len == sp.slot_len &&
                memcmp(e->slot_name, sp.slot, sp.slot_len) == 0) {
                free_timer_slot(i);
            }
        }
    }

    int slot = alloc_timer_slot();
    if (slot < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "timer table full", 16);
        return;
    }
    timer_ent_t *t = (timer_ent_t *)calloc(1, sizeof(*t));
    if (!t) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    t->slot = slot;
    t->heap_pos = -1;
    t->owner = ci;
    t->id = pshd_alloc_id();
    t->flags = sp.flags;
    t->delay_ms = sp.delay_ms;
    t->fire_at_ms = pshd_now_ms() + (int64_t)sp.delay_ms;
    if (sp.slot_len > 0) {
        memcpy(t->slot_name, sp.slot, sp.slot_len);
        t->slot_name[sp.slot_len] = '\0';
        t->slot_len = sp.slot_len;
    }
    if (sp.tag_len > 0) {
        memcpy(t->tag, sp.tag, sp.tag_len);
        t->tag[sp.tag_len] = '\0';
        t->tag_len = sp.tag_len;
    }
    if (timer_heap_push(t) < 0) {
        free(t);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    timers[slot] = t;
    timers_count++;

    uint8_t ack[4];
    pshd_put_u32(ack, t->id);
    pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);
}

/* --- Filesystem Watchers --- */

static int alloc_watch_slot(void) {
    for (int i = 0; i < watches_cap; i++) {
        if (!watches[i]) return i;
    }
    if (watches_cap >= PSHD_MAX_WATCHES) return -1;
    int nc = watches_cap ? watches_cap * 2 : 8;
    if (nc > PSHD_MAX_WATCHES) nc = PSHD_MAX_WATCHES;
    watch_ent_t **nw = (watch_ent_t **)realloc(watches, (size_t)nc * sizeof(*nw));
    if (!nw) return -1;
    memset(nw + watches_cap, 0, (size_t)(nc - watches_cap) * sizeof(*nw));
    int idx = watches_cap;
    watches = nw;
    watches_cap = nc;
    return idx;
}

static void free_watch_slot(int idx) {
    if (idx < 0 || idx >= watches_cap || !watches[idx]) return;
    watch_ent_t *w = watches[idx];
    if (w->pending && watches_pending_count > 0) watches_pending_count--;
    watches[idx] = NULL;
    if (watches_count > 0) watches_count--;
#if defined(__linux__)
    int wd = w->wd;
    if (inotify_fd >= 0 && wd >= 0) {
        int shared = 0;
        for (int i = 0; i < watches_cap; i++) {
            if (watches[i] && watches[i]->wd == wd) { shared = 1; break; }
        }
        if (!shared) inotify_rm_watch(inotify_fd, wd);
    }
#endif
    free(w->path);
    free(w);
}

static void emit_watch_ev(watch_ent_t *w, uint32_t mask, const char *name, uint32_t nlen) {
    if (!w || !pshd_client_active(w->owner)) return;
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
        pshd_io_set(inotify_fd, PSHD_IO_IN, PSHD_IO_WATCH, 0);
    }

    int slot = alloc_watch_slot();
    if (slot < 0) {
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

    watch_ent_t *w = (watch_ent_t *)calloc(1, sizeof(*w));
    if (!w) {
        int still_used = 0;
        for (int i = 0; i < watches_cap; i++) {
            if (watches[i] && watches[i]->wd == wd) { still_used = 1; break; }
        }
        if (!still_used) inotify_rm_watch(inotify_fd, wd);
        free(path);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    w->owner = ci;
    w->id = pshd_alloc_id();
    w->wd = wd;
    w->debounce_ms = sp.debounce_ms;
    w->path = path;
    w->path_len = sp.path_len;
    watches[slot] = w;
    watches_count++;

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
    for (int i = 0; i < watches_cap; i++) {
        if (watches[i] && watches[i]->id == id && watches[i]->owner == ci) {
            free_watch_slot(i);
            return;
        }
    }
}

int pshd_tw_cancel(int ci, uint32_t id) {
    for (int i = 0; i < timers_cap; i++) {
        if (timers[i] && timers[i]->id == id && timers[i]->owner == ci) {
            free_timer_slot(i);
            return 1;
        }
    }
    for (int i = 0; i < watches_cap; i++) {
        if (watches[i] && watches[i]->id == id && watches[i]->owner == ci) {
            free_watch_slot(i);
            return 1;
        }
    }
    return 0;
}

void pshd_tw_close_client(int ci) {
    for (int i = 0; i < timers_cap; i++) {
        if (timers[i] && timers[i]->owner == ci) free_timer_slot(i);
    }
    for (int i = 0; i < watches_cap; i++) {
        if (watches[i] && watches[i]->owner == ci) free_watch_slot(i);
    }
}

void pshd_tw_teardown_all(void) {
    for (int i = 0; i < timers_cap; i++) free_timer_slot(i);
    free(timers); timers = NULL; timers_cap = 0; timers_count = 0;
    free(timer_heap); timer_heap = NULL; timer_heap_len = 0; timer_heap_cap = 0;
    for (int i = 0; i < watches_cap; i++) free_watch_slot(i);
    free(watches); watches = NULL; watches_cap = 0; watches_count = 0;
    watches_pending_count = 0;
    if (inotify_fd >= 0) {
        pshd_io_del(inotify_fd);
        close(inotify_fd);
        inotify_fd = -1;
    }
}

int pshd_timer_active_count(void) { return timers_count; }
int pshd_watch_active_count(void) { return watches_count; }

int pshd_tw_next_timeout_ms(int64_t now) {
    int best = -1;
    if (timer_heap_len > 0) {
        int64_t d = timer_heap[0]->fire_at_ms - now;
        if (d < 0) d = 0;
        best = (int)d;
    }
    if (watches_pending_count > 0) {
        for (int i = 0; i < watches_cap; i++) {
            watch_ent_t *w = watches[i];
            if (!w || !w->pending) continue;
            int64_t d = w->flush_at_ms - now;
            if (d < 0) d = 0;
            if (best < 0 || d < best) best = (int)d;
        }
    }
    return best;
}

void pshd_tw_tick(int64_t now) {
    while (timer_heap_len > 0 && timer_heap[0]->fire_at_ms <= now) {
        timer_ent_t *t = timer_heap[0];
        t->fires++;
        emit_timer_fire(t);
        if (t->flags & PSHD_TIMER_REPEAT) {
            t->fire_at_ms += (int64_t)t->delay_ms;
            if (t->fire_at_ms <= now) t->fire_at_ms = now + (int64_t)t->delay_ms;
            timer_heap_sift_down(0);
        } else {
            free_timer_slot(t->slot);
        }
    }
    if (watches_pending_count > 0) {
        for (int i = 0; i < watches_cap; i++) {
            watch_ent_t *w = watches[i];
            if (!w || !w->pending || now < w->flush_at_ms) continue;
            uint32_t mask = w->pending_mask;
            w->pending = 0;
            if (watches_pending_count > 0) watches_pending_count--;
            w->pending_mask = 0;
            emit_watch_ev(w, mask, w->pending_name, w->pending_name_len);
            w->pending_name[0] = '\0';
            w->pending_name_len = 0;
        }
    }
}

void pshd_tw_on_io(int64_t now) {
#if defined(__linux__)
    if (inotify_fd < 0) return;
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

            for (int i = 0; i < watches_cap; i++) {
                watch_ent_t *w = watches[i];
                if (!w || w->wd != ev->wd) continue;
                if (w->debounce_ms > 0) {
                    if (!w->pending) {
                        w->pending = 1;
                        watches_pending_count++;
                    }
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
    (void)now;
#endif
}
