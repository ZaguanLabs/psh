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

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

#define WATCH_MAX_SUBS    4096
#define WATCH_MAX_DEPTH   64
#define WATCH_MAX_IGNORES 32

typedef struct {
    int wd;
    char *rel;
    uint32_t rlen;
} watch_sub_t;

typedef struct {
    int owner;
    uint32_t id;
    int wd;
    int recursive;
    uint32_t debounce_ms;
    char *path;
    uint32_t path_len;

    watch_sub_t *subs;
    int subs_len;
    int subs_cap;
    char *ignores[WATCH_MAX_IGNORES];
    int n_ignores;

    int pending;
    uint32_t pending_mask;
    int64_t flush_at_ms;
    char pending_name[512];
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

#if defined(__linux__)
static int watch_wd_used_elsewhere(int wd) {
    for (int i = 0; i < watches_cap; i++) {
        watch_ent_t *o = watches[i];
        if (!o) continue;
        if (o->wd == wd) return 1;
        for (int k = 0; k < o->subs_len; k++) {
            if (o->subs[k].wd == wd) return 1;
        }
    }
    return 0;
}

static int watch_is_ignored(const watch_ent_t *w, const char *name) {
    for (int i = 0; i < w->n_ignores; i++) {
        if (strcmp(w->ignores[i], name) == 0) return 1;
    }
    return 0;
}

static const uint32_t WATCH_IMASK =
    IN_MODIFY | IN_CLOSE_WRITE | IN_CREATE | IN_DELETE |
    IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB |
    IN_DELETE_SELF | IN_MOVE_SELF;

static void watch_add_sub_entry(watch_ent_t *w, int wd, const char *rel, size_t rlen) {
    for (int k = 0; k < w->subs_len; k++) {
        if (w->subs[k].wd == wd) return;
    }
    if (w->subs_len >= WATCH_MAX_SUBS) return;
    if (w->subs_len >= w->subs_cap) {
        int nc = w->subs_cap ? w->subs_cap * 2 : 16;
        if (nc > WATCH_MAX_SUBS) nc = WATCH_MAX_SUBS;
        watch_sub_t *ns = (watch_sub_t *)realloc(w->subs, (size_t)nc * sizeof(*ns));
        if (!ns) return;
        w->subs = ns;
        w->subs_cap = nc;
    }
    char *rcopy = (char *)malloc(rlen + 1u);
    if (!rcopy) return;
    if (rlen > 0) memcpy(rcopy, rel, rlen);
    rcopy[rlen] = '\0';
    w->subs[w->subs_len].wd = wd;
    w->subs[w->subs_len].rel = rcopy;
    w->subs[w->subs_len].rlen = (uint32_t)rlen;
    w->subs_len++;
}

static void watch_walk_dir(watch_ent_t *w, int dirfd, const char *rel, size_t rlen, int depth) {
    if (depth > WATCH_MAX_DEPTH || w->subs_len >= WATCH_MAX_SUBS) return;
    int dupfd = dup(dirfd);
    if (dupfd < 0) return;
    pshd_set_cloexec(dupfd);
    DIR *d = fdopendir(dupfd);
    if (!d) { close(dupfd); return; }

    struct dirent *de;
    char child_rel[PSHD_MAX_CWD_LEN + 2];
    char full_path[PSHD_MAX_CWD_LEN + 2];

    while (w->subs_len < WATCH_MAX_SUBS && (de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
            continue;
        if (watch_is_ignored(w, name)) continue;

        int is_dir = 0;
#ifdef DT_DIR
        if (de->d_type == DT_DIR) is_dir = 1;
        else if (de->d_type == DT_LNK || de->d_type == DT_REG) continue;
        else
#endif
        {
            struct stat st;
            if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) < 0) continue;
            is_dir = S_ISDIR(st.st_mode);
        }
        if (!is_dir) continue;

        size_t nlen = strlen(name);
        size_t clen;
        if (rlen == 0) {
            if (nlen >= sizeof(child_rel)) continue;
            memcpy(child_rel, name, nlen + 1u);
            clen = nlen;
        } else {
            if (rlen + 1u + nlen >= sizeof(child_rel)) continue;
            memcpy(child_rel, rel, rlen);
            child_rel[rlen] = '/';
            memcpy(child_rel + rlen + 1u, name, nlen + 1u);
            clen = rlen + 1u + nlen;
        }
        if (w->path_len + 1u + clen >= sizeof(full_path)) continue;
        memcpy(full_path, w->path, w->path_len);
        full_path[w->path_len] = '/';
        memcpy(full_path + w->path_len + 1u, child_rel, clen + 1u);

        int subfd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (subfd < 0) continue;
        int swd = inotify_add_watch(inotify_fd, full_path, WATCH_IMASK);
        if (swd >= 0) {
            watch_add_sub_entry(w, swd, child_rel, clen);
            watch_walk_dir(w, subfd, child_rel, clen, depth + 1);
        }
        close(subfd);
    }
    closedir(d);
}
#endif

static void free_watch_slot(int idx) {
    if (idx < 0 || idx >= watches_cap || !watches[idx]) return;
    watch_ent_t *w = watches[idx];
    if (w->pending && watches_pending_count > 0) watches_pending_count--;
    watches[idx] = NULL;
    if (watches_count > 0) watches_count--;
#if defined(__linux__)
    if (inotify_fd >= 0) {
        if (w->recursive) {
            for (int k = 0; k < w->subs_len; k++) {
                int swd = w->subs[k].wd;
                if (swd >= 0 && !watch_wd_used_elsewhere(swd))
                    inotify_rm_watch(inotify_fd, swd);
            }
        } else if (w->wd >= 0 && !watch_wd_used_elsewhere(w->wd)) {
            inotify_rm_watch(inotify_fd, w->wd);
        }
    }
#endif
    for (int k = 0; k < w->subs_len; k++) free(w->subs[k].rel);
    free(w->subs);
    for (int i = 0; i < w->n_ignores; i++) free(w->ignores[i]);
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

    int wd = inotify_add_watch(inotify_fd, path, WATCH_IMASK);
    if (wd < 0) {
        const char *msg = strerror(errno);
        free(path);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
        return;
    }

    watch_ent_t *w = (watch_ent_t *)calloc(1, sizeof(*w));
    if (!w) {
        if (!watch_wd_used_elsewhere(wd)) inotify_rm_watch(inotify_fd, wd);
        free(path);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    w->owner = ci;
    w->id = pshd_alloc_id();
    w->wd = wd;
    w->recursive = (sp.flags & PSHD_WATCH_RECURSIVE) != 0;
    w->debounce_ms = sp.debounce_ms;
    w->path = path;
    w->path_len = sp.path_len;

    if (sp.ignore_len > 0 && sp.ignore) {
        uint32_t pos = 0;
        while (pos < sp.ignore_len && w->n_ignores < WATCH_MAX_IGNORES) {
            uint32_t start = pos;
            while (pos < sp.ignore_len && sp.ignore[pos] != ',') pos++;
            uint32_t seg = pos - start;
            if (seg > 0) {
                char *s = (char *)malloc(seg + 1u);
                if (s) {
                    memcpy(s, sp.ignore + start, seg);
                    s[seg] = '\0';
                    w->ignores[w->n_ignores++] = s;
                }
            }
            if (pos < sp.ignore_len && sp.ignore[pos] == ',') pos++;
        }
    }

    if (w->recursive) {
        watch_add_sub_entry(w, wd, "", 0);
        int rfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (rfd >= 0) {
            watch_walk_dir(w, rfd, "", 0, 0);
            close(rfd);
        }
    }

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

            if (ev->mask & IN_IGNORED) {
                for (int i = 0; i < watches_cap; i++) {
                    watch_ent_t *w = watches[i];
                    if (!w || !w->recursive) continue;
                    for (int k = 1; k < w->subs_len; k++) {
                        if (w->subs[k].wd == ev->wd) {
                            free(w->subs[k].rel);
                            w->subs[k] = w->subs[w->subs_len - 1];
                            w->subs_len--;
                            break;
                        }
                    }
                }
                continue;
            }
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
                if (!w) continue;
                const char *ev_name = name;
                uint32_t ev_nlen = nlen;
                char rel_buf[PSHD_MAX_CWD_LEN + 2];

                if (w->recursive) {
                    int found = -1;
                    for (int k = 0; k < w->subs_len; k++) {
                        if (w->subs[k].wd == ev->wd) { found = k; break; }
                    }
                    if (found < 0) continue;
                    if (nlen > 0 && watch_is_ignored(w, name)) continue;
                    if (w->subs[found].rlen > 0) {
                        if (nlen > 0) {
                            size_t tl = (size_t)w->subs[found].rlen + 1u + (size_t)nlen;
                            if (tl < sizeof(rel_buf)) {
                                memcpy(rel_buf, w->subs[found].rel, w->subs[found].rlen);
                                rel_buf[w->subs[found].rlen] = '/';
                                memcpy(rel_buf + w->subs[found].rlen + 1u, name, nlen);
                                rel_buf[tl] = '\0';
                                ev_name = rel_buf;
                                ev_nlen = (uint32_t)tl;
                            }
                        } else {
                            ev_name = w->subs[found].rel;
                            ev_nlen = w->subs[found].rlen;
                        }
                    }
                    if ((ev->mask & IN_ISDIR) && (ev->mask & (IN_CREATE | IN_MOVED_TO)) && ev_nlen > 0) {
                        char full_sub[PSHD_MAX_CWD_LEN + 2];
                        if (w->path_len + 1u + ev_nlen < sizeof(full_sub)) {
                            memcpy(full_sub, w->path, w->path_len);
                            full_sub[w->path_len] = '/';
                            memcpy(full_sub + w->path_len + 1u, ev_name, ev_nlen);
                            full_sub[w->path_len + 1u + ev_nlen] = '\0';
                            int swd = inotify_add_watch(inotify_fd, full_sub, WATCH_IMASK);
                            if (swd >= 0) {
                                watch_add_sub_entry(w, swd, ev_name, ev_nlen);
                                int sfd = open(full_sub, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                                if (sfd >= 0) {
                                    watch_walk_dir(w, sfd, ev_name, ev_nlen, 1);
                                    close(sfd);
                                }
                            }
                        }
                    }
                } else {
                    if (w->wd != ev->wd) continue;
                }

                if (w->debounce_ms > 0) {
                    if (!w->pending) {
                        w->pending = 1;
                        watches_pending_count++;
                    }
                    w->pending_mask |= pm;
                    w->flush_at_ms = now + (int64_t)w->debounce_ms;
                    if (ev_nlen > 0) {
                        uint32_t c = ev_nlen < sizeof(w->pending_name) - 1 ? ev_nlen : (uint32_t)(sizeof(w->pending_name) - 1);
                        memcpy(w->pending_name, ev_name, c);
                        w->pending_name[c] = '\0';
                        w->pending_name_len = c;
                    }
                } else {
                    emit_watch_ev(w, pm, ev_name, ev_nlen);
                }
            }
        }
    }
#else
    (void)now;
#endif
}
