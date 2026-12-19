/*
 * pshd_bus.c — Cross-client reactive KV store, Pub/Sub event bus, and
 * lease-scoped locks for pshd (0 bytes allocated when unused, libc-only).
 *
 * All resources automatically clean up on client disconnect (`close_client`):
 * - Subscriptions belonging to `ci` are removed.
 * - Locks held by `ci` are immediately released and handed to the next live waiter.
 * - Pending lock waiters belonging to `ci` are removed.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pshd_internal.h"

#include <stdlib.h>
#include <string.h>

#define PSHD_MAX_KV_ENTRIES 4096
#define PSHD_MAX_SUBS       1024
#define PSHD_MAX_LOCKS      512
#define PSHD_MAX_KV_KEY     255u
#define PSHD_MAX_KV_VAL     (256u * 1024u)
#define PSHD_MAX_TOPIC      255u

typedef struct {
    char    *key;
    size_t   klen;
    uint8_t *val;
    size_t   vlen;
    uint64_t ver;
    int64_t  expire_ms; /* 0 = no expiry */
} kv_ent_t;

typedef struct {
    int      owner;
    uint32_t id;
    char    *pattern;
    size_t   plen;
    int      is_prefix; /* 1 if pattern ended with '*' */
} sub_ent_t;

typedef struct lock_waiter {
    int                 ci;
    uint32_t            req_id;
    int64_t             deadline_ms; /* 0 = wait forever */
    struct lock_waiter *next;
} lock_waiter_t;

typedef struct {
    char          *name;
    size_t         nlen;
    int            owner;   /* client slot holding lock, or -1 if free */
    uint32_t       lock_id;
    lock_waiter_t *whead;
    lock_waiter_t *wtail;
} lock_ent_t;

static kv_ent_t  **kvs = NULL;
static int         kvs_cap = 0;
static int         kvs_count = 0;
static uint64_t    kv_next_ver = 1;

static sub_ent_t **subs = NULL;
static int         subs_cap = 0;
static int         subs_count = 0;

static lock_ent_t **locks = NULL;
static int          locks_cap = 0;
static int          locks_count = 0;

void pshd_bus_init(void) {
}

int pshd_bus_kv_count(void)   { return kvs_count; }
int pshd_bus_sub_count(void)  { return subs_count; }
int pshd_bus_lock_count(void) { return locks_count; }

/* --- Pub/Sub helpers --- */

static int sub_matches(const sub_ent_t *s, const char *topic, size_t tlen) {
    if (s->is_prefix) {
        return tlen >= s->plen && (s->plen == 0 || memcmp(topic, s->pattern, s->plen) == 0);
    }
    return tlen == s->plen && (tlen == 0 || memcmp(topic, s->pattern, tlen) == 0);
}

static uint32_t bus_publish_internal(const char *topic, size_t tlen,
                                     const uint8_t *payload, size_t plen) {
    if (subs_count == 0) return 0;
    if (12u + tlen + plen > PSHD_MAX_FRAME) return 0;
    uint32_t delivered = 0;
    for (int i = 0; i < subs_cap; i++) {
        sub_ent_t *s = subs[i];
        if (!s || !pshd_client_active(s->owner)) continue;
        if (!sub_matches(s, topic, tlen)) continue;
        uint8_t h1[8], h2[4];
        pshd_put_u32(h1 + 0, s->id);
        pshd_put_u32(h1 + 4, (uint32_t)tlen);
        pshd_put_u32(h2 + 0, (uint32_t)plen);
        struct iovec iov[4];
        int n = 0;
        iov[n].iov_base = h1; iov[n].iov_len = sizeof(h1); n++;
        if (tlen > 0) { iov[n].iov_base = (void *)topic; iov[n].iov_len = tlen; n++; }
        iov[n].iov_base = h2; iov[n].iov_len = sizeof(h2); n++;
        if (plen > 0 && payload) { iov[n].iov_base = (void *)payload; iov[n].iov_len = plen; n++; }
        if (pshd_client_push_framev(s->owner, PSHD_MSG_PUB_EV, s->id, iov, n) == 0)
            delivered++;
    }
    return delivered;
}

static void bus_notify_kv(const char *key, size_t klen, const uint8_t *val, size_t vlen) {
    if (subs_count == 0) return;
    char topic[PSHD_MAX_KV_KEY + 4];
    if (klen + 3u >= sizeof(topic)) return;
    topic[0] = 'k'; topic[1] = 'v'; topic[2] = ':';
    memcpy(topic + 3, key, klen);
    bus_publish_internal(topic, klen + 3u, val, vlen);
}

/* --- KV store --- */

static void kv_free_slot(int idx) {
    kv_ent_t *e = kvs[idx];
    if (!e) return;
    kvs[idx] = NULL;
    if (kvs_count > 0) kvs_count--;
    free(e->key);
    free(e->val);
    free(e);
}

static void kv_expire_all(int64_t now) {
    if (kvs_count == 0) return;
    for (int i = 0; i < kvs_cap; i++) {
        kv_ent_t *e = kvs[i];
        if (e && e->expire_ms > 0 && now >= e->expire_ms) {
            kv_free_slot(i);
        }
    }
}

static int kv_find(const char *key, size_t klen, int64_t now) {
    for (int i = 0; i < kvs_cap; i++) {
        kv_ent_t *e = kvs[i];
        if (!e) continue;
        if (e->expire_ms > 0 && now >= e->expire_ms) {
            kv_free_slot(i);
            continue;
        }
        if (e->klen == klen && (klen == 0 || memcmp(e->key, key, klen) == 0))
            return i;
    }
    return -1;
}

static int kv_alloc_slot(void) {
    for (int i = 0; i < kvs_cap; i++) {
        if (!kvs[i]) return i;
    }
    if (kvs_cap >= PSHD_MAX_KV_ENTRIES) return -1;
    int nc = kvs_cap ? kvs_cap * 2 : 16;
    if (nc > PSHD_MAX_KV_ENTRIES) nc = PSHD_MAX_KV_ENTRIES;
    kv_ent_t **arr = (kv_ent_t **)realloc(kvs, (size_t)nc * sizeof(*arr));
    if (!arr) return -1;
    memset(arr + kvs_cap, 0, (size_t)(nc - kvs_cap) * sizeof(*arr));
    int idx = kvs_cap;
    kvs = arr;
    kvs_cap = nc;
    return idx;
}

static void send_kv_resp(int ci, uint32_t req_id, uint32_t status, uint64_t ver,
                         const uint8_t *val, size_t vlen) {
    uint8_t hdr[16];
    pshd_put_u32(hdr + 0, status);
    pshd_put_u64(hdr + 4, ver);
    pshd_put_u32(hdr + 12, (uint32_t)vlen);
    struct iovec iov[2];
    iov[0].iov_base = hdr; iov[0].iov_len = sizeof(hdr);
    int n = 1;
    if (vlen > 0 && val) {
        iov[1].iov_base = (void *)val;
        iov[1].iov_len = vlen;
        n = 2;
    }
    pshd_client_push_framev(ci, PSHD_MSG_KV_RESP, req_id, iov, n);
}

void pshd_bus_handle_kv(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    /* [u32 op][u32 ttl_ms][u32 klen][key][u32 vlen][val][u32 elen][expected] */
    if (plen < 20u) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid kv payload", 18);
        return;
    }
    size_t off = 0;
    uint32_t op     = pshd_get_u32(pl + off); off += 4;
    uint32_t ttl_ms = pshd_get_u32(pl + off); off += 4;
    uint32_t klen   = pshd_get_u32(pl + off); off += 4;
    if (klen > PSHD_MAX_KV_KEY || klen > plen - off) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid kv key", 14);
        return;
    }
    const char *key = (const char *)(pl + off); off += klen;
    if (off + 4u > plen) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid kv payload", 18);
        return;
    }
    uint32_t vlen = pshd_get_u32(pl + off); off += 4;
    if (vlen > PSHD_MAX_KV_VAL || vlen > plen - off) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid kv value", 16);
        return;
    }
    const uint8_t *val = pl + off; off += vlen;
    if (off + 4u > plen) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid kv payload", 18);
        return;
    }
    uint32_t elen = pshd_get_u32(pl + off); off += 4;
    if (elen > plen - off || off + elen != plen) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid kv expected", 19);
        return;
    }
    const uint8_t *exp = pl + off;
    int64_t now = pshd_now_ms();

    if (op == PSHD_KV_GET) {
        int idx = kv_find(key, klen, now);
        if (idx < 0) send_kv_resp(ci, req_id, 1u, 0, NULL, 0);
        else send_kv_resp(ci, req_id, 0u, kvs[idx]->ver, kvs[idx]->val, kvs[idx]->vlen);
        return;
    }
    if (op == PSHD_KV_DEL) {
        int idx = kv_find(key, klen, now);
        if (idx < 0) {
            send_kv_resp(ci, req_id, 1u, 0, NULL, 0);
        } else {
            uint64_t oldv = kvs[idx]->ver;
            kv_free_slot(idx);
            bus_notify_kv(key, klen, NULL, 0);
            send_kv_resp(ci, req_id, 0u, oldv, NULL, 0);
        }
        return;
    }
    if (op == PSHD_KV_KEYS) {
        kv_expire_all(now);
        size_t total = 0;
        for (int i = 0; i < kvs_cap; i++) {
            kv_ent_t *e = kvs[i];
            if (!e) continue;
            if (klen > 0 && (e->klen < klen || memcmp(e->key, key, klen) != 0)) continue;
            if (total + e->klen + 1u <= PSHD_MAX_FRAME - 32u)
                total += e->klen + 1u;
        }
        uint8_t *buf = total ? (uint8_t *)malloc(total) : NULL;
        size_t pos = 0;
        if (buf) {
            for (int i = 0; i < kvs_cap; i++) {
                kv_ent_t *e = kvs[i];
                if (!e) continue;
                if (klen > 0 && (e->klen < klen || memcmp(e->key, key, klen) != 0)) continue;
                if (pos + e->klen + 1u > total) break;
                if (e->klen > 0) memcpy(buf + pos, e->key, e->klen);
                pos += e->klen;
                buf[pos++] = '\0';
            }
        }
        send_kv_resp(ci, req_id, 0u, (uint64_t)kvs_count, buf, pos);
        free(buf);
        return;
    }
    if (op == PSHD_KV_SET || op == PSHD_KV_CAS) {
        int idx = kv_find(key, klen, now);
        if (op == PSHD_KV_CAS) {
            int match = 0;
            if (idx < 0) {
                match = (elen == 0);
            } else {
                match = (kvs[idx]->vlen == elen &&
                         (elen == 0 || memcmp(kvs[idx]->val, exp, elen) == 0));
            }
            if (!match) {
                if (idx < 0) send_kv_resp(ci, req_id, 2u, 0, NULL, 0);
                else send_kv_resp(ci, req_id, 2u, kvs[idx]->ver, kvs[idx]->val, kvs[idx]->vlen);
                return;
            }
        }
        uint8_t *nval = vlen ? (uint8_t *)malloc(vlen) : NULL;
        if (vlen && !nval) {
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
            return;
        }
        if (vlen) memcpy(nval, val, vlen);

        kv_ent_t *e;
        if (idx >= 0) {
            e = kvs[idx];
            free(e->val);
            e->val = nval;
            e->vlen = vlen;
        } else {
            int slot = kv_alloc_slot();
            if (slot < 0) {
                free(nval);
                pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "kv table full", 13);
                return;
            }
            e = (kv_ent_t *)calloc(1, sizeof(*e));
            if (!e) {
                free(nval);
                pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
                return;
            }
            e->key = (char *)malloc(klen + 1u);
            if (!e->key) {
                free(e); free(nval);
                pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
                return;
            }
            if (klen > 0) memcpy(e->key, key, klen);
            e->key[klen] = '\0';
            e->klen = klen;
            e->val = nval;
            e->vlen = vlen;
            kvs[slot] = e;
            kvs_count++;
        }
        e->ver = kv_next_ver++;
        e->expire_ms = ttl_ms > 0 ? (now + (int64_t)ttl_ms) : 0;
        bus_notify_kv(key, klen, val, vlen);
        send_kv_resp(ci, req_id, 0u, e->ver, NULL, 0);
        return;
    }

    pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "unknown kv op", 13);
}

/* --- Pub/Sub handlers --- */

static int sub_alloc_slot(void) {
    for (int i = 0; i < subs_cap; i++) {
        if (!subs[i]) return i;
    }
    if (subs_cap >= PSHD_MAX_SUBS) return -1;
    int nc = subs_cap ? subs_cap * 2 : 8;
    if (nc > PSHD_MAX_SUBS) nc = PSHD_MAX_SUBS;
    sub_ent_t **arr = (sub_ent_t **)realloc(subs, (size_t)nc * sizeof(*arr));
    if (!arr) return -1;
    memset(arr + subs_cap, 0, (size_t)(nc - subs_cap) * sizeof(*arr));
    int idx = subs_cap;
    subs = arr;
    subs_cap = nc;
    return idx;
}

static void sub_free_slot(int idx) {
    sub_ent_t *s = subs[idx];
    if (!s) return;
    subs[idx] = NULL;
    if (subs_count > 0) subs_count--;
    free(s->pattern);
    free(s);
}

void pshd_bus_handle_pub(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    if (plen < 8u) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid pub payload", 19);
        return;
    }
    uint32_t tlen = pshd_get_u32(pl + 0);
    if (tlen == 0 || tlen > PSHD_MAX_TOPIC || 4u + tlen + 4u > plen) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid topic", 13);
        return;
    }
    const char *topic = (const char *)(pl + 4);
    uint32_t dlen = pshd_get_u32(pl + 4u + tlen);
    if (8u + tlen + dlen != plen) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid pub payload", 19);
        return;
    }
    uint32_t delivered = bus_publish_internal(topic, tlen, pl + 8u + tlen, dlen);
    uint8_t ack[4];
    pshd_put_u32(ack, delivered);
    pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);
}

void pshd_bus_handle_sub(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    if (plen < 4u) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid sub payload", 19);
        return;
    }
    uint32_t tlen = pshd_get_u32(pl + 0);
    if (tlen == 0 || tlen > PSHD_MAX_TOPIC || 4u + tlen != plen) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid sub pattern", 19);
        return;
    }
    int slot = sub_alloc_slot();
    if (slot < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "sub table full", 14);
        return;
    }
    sub_ent_t *s = (sub_ent_t *)calloc(1, sizeof(*s));
    if (!s) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    const char *pat = (const char *)(pl + 4);
    int is_prefix = (pat[tlen - 1u] == '*');
    size_t eff_len = is_prefix ? (tlen - 1u) : tlen;
    s->pattern = (char *)malloc(eff_len + 1u);
    if (!s->pattern) {
        free(s);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    if (eff_len > 0) memcpy(s->pattern, pat, eff_len);
    s->pattern[eff_len] = '\0';
    s->plen = eff_len;
    s->is_prefix = is_prefix;
    s->owner = ci;
    s->id = pshd_alloc_id();
    subs[slot] = s;
    subs_count++;

    uint8_t ack[4];
    pshd_put_u32(ack, s->id);
    pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);
}

void pshd_bus_handle_unsub(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    (void)req_id;
    if (plen != 4u) return;
    uint32_t id = pshd_get_u32(pl);
    for (int i = 0; i < subs_cap; i++) {
        if (subs[i] && subs[i]->id == id && subs[i]->owner == ci) {
            sub_free_slot(i);
            return;
        }
    }
}

int pshd_bus_cancel(int ci, uint32_t id) {
    for (int i = 0; i < subs_cap; i++) {
        if (subs[i] && subs[i]->id == id && subs[i]->owner == ci) {
            sub_free_slot(i);
            return 1;
        }
    }
    return 0;
}

/* --- Lease-scoped locks --- */

static void send_lock_resp(int ci, uint32_t req_id, uint32_t status, uint32_t lock_id) {
    if (!pshd_client_active(ci)) return;
    uint8_t msg[8];
    pshd_put_u32(msg + 0, status);
    pshd_put_u32(msg + 4, lock_id);
    pshd_client_push_frame(ci, PSHD_MSG_LOCK_RESP, req_id, msg, 8);
}

static int lock_find(const char *name, size_t nlen) {
    for (int i = 0; i < locks_cap; i++) {
        if (locks[i] && locks[i]->nlen == nlen &&
            (nlen == 0 || memcmp(locks[i]->name, name, nlen) == 0))
            return i;
    }
    return -1;
}

static int lock_alloc_slot(void) {
    for (int i = 0; i < locks_cap; i++) {
        if (!locks[i]) return i;
    }
    if (locks_cap >= PSHD_MAX_LOCKS) return -1;
    int nc = locks_cap ? locks_cap * 2 : 8;
    if (nc > PSHD_MAX_LOCKS) nc = PSHD_MAX_LOCKS;
    lock_ent_t **arr = (lock_ent_t **)realloc(locks, (size_t)nc * sizeof(*arr));
    if (!arr) return -1;
    memset(arr + locks_cap, 0, (size_t)(nc - locks_cap) * sizeof(*arr));
    int idx = locks_cap;
    locks = arr;
    locks_cap = nc;
    return idx;
}

static void lock_free_slot(int idx) {
    lock_ent_t *lk = locks[idx];
    if (!lk) return;
    locks[idx] = NULL;
    if (locks_count > 0) locks_count--;
    while (lk->whead) {
        lock_waiter_t *w = lk->whead;
        lk->whead = w->next;
        free(w);
    }
    free(lk->name);
    free(lk);
}

static void lock_handoff_or_free(int idx) {
    lock_ent_t *lk = locks[idx];
    if (!lk) return;
    while (lk->whead) {
        lock_waiter_t *w = lk->whead;
        lk->whead = w->next;
        if (!lk->whead) lk->wtail = NULL;
        int wci = w->ci;
        uint32_t wreq = w->req_id;
        free(w);
        if (pshd_client_active(wci)) {
            lk->owner = wci;
            lk->lock_id = pshd_alloc_id();
            send_lock_resp(wci, wreq, 0u, lk->lock_id);
            return;
        }
    }
    lock_free_slot(idx);
}

void pshd_bus_handle_lock(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    /* [u32 op][u32 timeout_ms][u32 nlen][name] */
    if (plen < 12u) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid lock payload", 20);
        return;
    }
    uint32_t op         = pshd_get_u32(pl + 0);
    uint32_t timeout_ms = pshd_get_u32(pl + 4);
    uint32_t nlen       = pshd_get_u32(pl + 8);
    if (nlen == 0 || nlen > PSHD_MAX_KV_KEY || 12u + nlen != plen) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid lock name", 17);
        return;
    }
    const char *name = (const char *)(pl + 12);

    if (op == PSHD_LOCK_RELEASE) {
        int idx = lock_find(name, nlen);
        if (idx < 0 || locks[idx]->owner != ci) {
            send_lock_resp(ci, req_id, 3u, 0);
            return;
        }
        send_lock_resp(ci, req_id, 0u, locks[idx]->lock_id);
        lock_handoff_or_free(idx);
        return;
    }

    if (op == PSHD_LOCK_ACQUIRE || op == PSHD_LOCK_TRY) {
        int idx = lock_find(name, nlen);
        if (idx < 0) {
            int slot = lock_alloc_slot();
            if (slot < 0) {
                pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "lock table full", 15);
                return;
            }
            lock_ent_t *lk = (lock_ent_t *)calloc(1, sizeof(*lk));
            if (!lk) {
                pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
                return;
            }
            lk->name = (char *)malloc(nlen + 1u);
            if (!lk->name) {
                free(lk);
                pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
                return;
            }
            memcpy(lk->name, name, nlen);
            lk->name[nlen] = '\0';
            lk->nlen = nlen;
            lk->owner = ci;
            lk->lock_id = pshd_alloc_id();
            locks[slot] = lk;
            locks_count++;
            send_lock_resp(ci, req_id, 0u, lk->lock_id);
            return;
        }
        /* Lock is currently held */
        if (op == PSHD_LOCK_TRY || locks[idx]->owner == ci) {
            send_lock_resp(ci, req_id, 1u, 0);
            return;
        }
        lock_waiter_t *w = (lock_waiter_t *)calloc(1, sizeof(*w));
        if (!w) {
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
            return;
        }
        w->ci = ci;
        w->req_id = req_id;
        w->deadline_ms = timeout_ms > 0 ? (pshd_now_ms() + (int64_t)timeout_ms) : 0;
        if (locks[idx]->wtail) locks[idx]->wtail->next = w;
        else locks[idx]->whead = w;
        locks[idx]->wtail = w;
        return;
    }

    pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "unknown lock op", 15);
}

/* --- Event-loop timeout / tick & client teardown --- */

int pshd_bus_next_timeout_ms(int64_t now) {
    int best = -1;
    if (locks_count > 0) {
        for (int i = 0; i < locks_cap; i++) {
            lock_ent_t *lk = locks[i];
            if (!lk) continue;
            for (lock_waiter_t *w = lk->whead; w; w = w->next) {
                if (w->deadline_ms > 0) {
                    int64_t d = w->deadline_ms - now;
                    int ms = d <= 0 ? 0 : (int)d;
                    if (best < 0 || ms < best) best = ms;
                }
            }
        }
    }
    return best;
}

void pshd_bus_tick(int64_t now) {
    if (locks_count > 0) {
        for (int i = 0; i < locks_cap; i++) {
            lock_ent_t *lk = locks[i];
            if (!lk) continue;
            lock_waiter_t *prev = NULL, *cur = lk->whead;
            while (cur) {
                lock_waiter_t *next = cur->next;
                if (cur->deadline_ms > 0 && now >= cur->deadline_ms) {
                    if (prev) prev->next = next;
                    else lk->whead = next;
                    if (lk->wtail == cur) lk->wtail = prev;
                    send_lock_resp(cur->ci, cur->req_id, 2u, 0);
                    free(cur);
                } else {
                    prev = cur;
                }
                cur = next;
            }
        }
    }
}

void pshd_bus_close_client(int ci) {
    for (int i = 0; i < subs_cap; i++) {
        if (subs[i] && subs[i]->owner == ci)
            sub_free_slot(i);
    }
    for (int i = 0; i < locks_cap; i++) {
        lock_ent_t *lk = locks[i];
        if (!lk) continue;
        /* Remove any pending waiters for this client */
        lock_waiter_t *prev = NULL, *cur = lk->whead;
        while (cur) {
            lock_waiter_t *next = cur->next;
            if (cur->ci == ci) {
                if (prev) prev->next = next;
                else lk->whead = next;
                if (lk->wtail == cur) lk->wtail = prev;
                free(cur);
            } else {
                prev = cur;
            }
            cur = next;
        }
        /* If this client owned the lock, immediately hand off or free! */
        if (lk->owner == ci) {
            lock_handoff_or_free(i);
        }
    }
}

void pshd_bus_teardown_all(void) {
    for (int i = 0; i < kvs_cap; i++) kv_free_slot(i);
    free(kvs); kvs = NULL; kvs_cap = 0; kvs_count = 0;
    for (int i = 0; i < subs_cap; i++) sub_free_slot(i);
    free(subs); subs = NULL; subs_cap = 0; subs_count = 0;
    for (int i = 0; i < locks_cap; i++) lock_free_slot(i);
    free(locks); locks = NULL; locks_cap = 0; locks_count = 0;
}
