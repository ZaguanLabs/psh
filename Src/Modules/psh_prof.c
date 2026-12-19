/* SPDX-License-Identifier: Apache-2.0 */
/*
 * psh/prof — Opt-in native profiling & memory footprint module for psh
 * (zero core footprint unless explicitly loaded via `zmodload psh/prof`).
 *
 * Builtins:
 *   psh_memstat [-a assoc_name]
 *     Reads /proc/self/smaps_rollup, /proc/self/statm, and getrusage(RUSAGE_SELF),
 *     populates associative array PSH_MEMSTAT (or -a name), and sets REPLY.
 *
 *   psh_prof start [-t]
 *     Starts O(1) hash-table monotonic-ns FuncWrap profiler (-t enables Chrome trace ring).
 *   psh_prof stop
 *     Stops FuncWrap profiler cleanly (zero call overhead once stopped).
 *   psh_prof reset
 *     Clears collected function metrics, folded stacks, trace ring, and samples.
 *   psh_prof report [-n top] [-s self|total|calls]
 *     Prints sorted function profile table and sets REPLY.
 *   psh_prof flame [-o file]
 *     Exports folded-stack flamegraph lines ("a;b;c <us>") to stdout or file, sets REPLY.
 *   psh_prof trace [-o file]
 *     Exports Chrome Trace Event JSON (chrome://tracing / ui.perfetto.dev).
 *   psh_prof sample start [hz] | stop | report
 *     Low-overhead SIGPROF (ITIMER_PROF) statistical stack sampler.
 */

#include "psh_prof.mdh"
#include "psh_prof.pro"

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* ========================================================================= */
/* 1. psh_memstat (retained 100% compatible)                                 */
/* ========================================================================= */

static void
set_assoc_i(char **kv, int *n, const char *key, long long val)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", val);
    kv[(*n)++] = ztrdup(key);
    kv[(*n)++] = ztrdup(buf);
}

static int
bin_psh_memstat(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *aname = "PSH_MEMSTAT";
    long long pss_kb = -1, pdirty_kb = -1, pclean_kb = -1;
    long long rss_kb = -1, rss_anon_kb = -1, rss_file_kb = -1, swap_kb = -1;
    long long vsize_kb = -1, maxrss_kb = 0;
    long long utime_us = 0, stime_us = 0, minflt = 0, majflt = 0;
    struct rusage ru;
    FILE *fp;
    char line[256];
    char **kv;
    int n = 0;
    char summary[256];

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-a") && args[1]) { aname = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (*args) {
        zwarnnam(nam, "usage: psh_memstat [-a assoc_name]");
        return 1;
    }
    if (!isident((char *)aname)) {
        zwarnnam(nam, "invalid variable name: %s", aname);
        return 1;
    }

    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        maxrss_kb = (long long)ru.ru_maxrss;
        utime_us = (long long)ru.ru_utime.tv_sec * 1000000LL + (long long)ru.ru_utime.tv_usec;
        stime_us = (long long)ru.ru_stime.tv_sec * 1000000LL + (long long)ru.ru_stime.tv_usec;
        minflt = (long long)ru.ru_minflt;
        majflt = (long long)ru.ru_majflt;
    }

    fp = fopen("/proc/self/smaps_rollup", "r");
    if (fp) {
        while (fgets(line, sizeof(line), fp)) {
            long long v = 0;
            if (sscanf(line, "Rss: %lld kB", &v) == 1) rss_kb = v;
            else if (sscanf(line, "Pss: %lld kB", &v) == 1) pss_kb = v;
            else if (sscanf(line, "Private_Dirty: %lld kB", &v) == 1) pdirty_kb = v;
            else if (sscanf(line, "Private_Clean: %lld kB", &v) == 1) pclean_kb = v;
            else if (sscanf(line, "Anonymous: %lld kB", &v) == 1) rss_anon_kb = v;
            else if (sscanf(line, "Swap: %lld kB", &v) == 1) swap_kb = v;
        }
        fclose(fp);
        if (rss_kb >= 0 && rss_anon_kb >= 0)
            rss_file_kb = rss_kb - rss_anon_kb;
    }

    fp = fopen("/proc/self/statm", "r");
    if (fp) {
        long long size_pg = 0, res_pg = 0;
        if (fscanf(fp, "%lld %lld", &size_pg, &res_pg) == 2) {
            long pg_kb = sysconf(_SC_PAGESIZE) / 1024L;
            if (pg_kb > 0) {
                vsize_kb = size_pg * (long long)pg_kb;
                if (rss_kb < 0)
                    rss_kb = res_pg * (long long)pg_kb;
            }
        }
        fclose(fp);
    }

    kv = (char **)zalloc(32 * sizeof(char *));
    set_assoc_i(kv, &n, "pss_kb", pss_kb);
    set_assoc_i(kv, &n, "private_dirty_kb", pdirty_kb);
    set_assoc_i(kv, &n, "private_clean_kb", pclean_kb);
    set_assoc_i(kv, &n, "rss_kb", rss_kb);
    set_assoc_i(kv, &n, "rss_anon_kb", rss_anon_kb);
    set_assoc_i(kv, &n, "rss_file_kb", rss_file_kb);
    set_assoc_i(kv, &n, "swap_kb", swap_kb);
    set_assoc_i(kv, &n, "vsize_kb", vsize_kb);
    set_assoc_i(kv, &n, "maxrss_kb", maxrss_kb);
    set_assoc_i(kv, &n, "utime_us", utime_us);
    set_assoc_i(kv, &n, "stime_us", stime_us);
    set_assoc_i(kv, &n, "minflt", minflt);
    set_assoc_i(kv, &n, "majflt", majflt);
    kv[n] = NULL;
    sethparam((char *)aname, kv);

    snprintf(summary, sizeof(summary),
             "pss=%lldk private_dirty=%lldk rss=%lldk maxrss=%lldk vsize=%lldk",
             pss_kb, pdirty_kb, rss_kb, maxrss_kb, vsize_kb);
    setsparam("REPLY", ztrdup(summary));
    return 0;
}

/* ========================================================================= */
/* 2. O(1) Monotonic-ns FuncWrap Profiler + Flamegraph + Chrome Trace        */
/* ========================================================================= */

static Module prof_module = NULL;
static int prof_active = 0;
static int prof_trace_enabled = 0;
static uint64_t prof_origin_ns = 0;

static inline uint64_t
prof_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t
fnv1a_str(const char *s, size_t *out_len)
{
    uint64_t h = 14695981039346656037ULL;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        h ^= (uint64_t)*p++;
        h *= 1099511628211ULL;
    }
    if (out_len) *out_len = (size_t)(p - (const unsigned char *)s);
    return h;
}

typedef struct {
    char *name;
    uint64_t hash;
    uint64_t calls;
    uint64_t self_ns;
    uint64_t total_ns;
    uint64_t min_ns;
    uint64_t max_ns;
    uint32_t active_depth;
} prof_fn_t;

typedef struct {
    int32_t parent;
    uint32_t fn_id;
    uint64_t calls;
    uint64_t self_ns;
} prof_node_t;

typedef struct prof_frame {
    struct prof_frame *prev;
    uint32_t fn_id;
    int32_t node_id;
    uint64_t enter_ns;
    uint64_t child_ns;
    uint32_t depth;
} prof_frame_t;

#define PROF_TRACE_CAP 32768u
typedef struct {
    uint32_t fn_id;
    uint32_t depth;
    uint64_t ts_ns;
    uint64_t dur_ns;
} prof_trace_ev_t;

static prof_fn_t *prof_fns = NULL;
static uint32_t prof_fns_len = 0;
static uint32_t prof_fns_cap = 0;
static int32_t *prof_fn_ht = NULL;
static uint32_t prof_fn_ht_cap = 0;

static prof_node_t *prof_nodes = NULL;
static uint32_t prof_nodes_len = 0;
static uint32_t prof_nodes_cap = 0;
static int32_t *prof_node_ht = NULL;
static uint32_t prof_node_ht_cap = 0;

static prof_frame_t *prof_stack = NULL;

static prof_trace_ev_t *prof_trace_buf = NULL;
static uint32_t prof_trace_len = 0;

static int
prof_fn_ht_rehash(uint32_t new_cap)
{
    int32_t *ht = (int32_t *)malloc((size_t)new_cap * sizeof(int32_t));
    if (!ht) return -1;
    for (uint32_t i = 0; i < new_cap; i++) ht[i] = -1;
    uint32_t mask = new_cap - 1u;
    for (uint32_t id = 0; id < prof_fns_len; id++) {
        uint32_t slot = (uint32_t)prof_fns[id].hash & mask;
        while (ht[slot] >= 0) slot = (slot + 1u) & mask;
        ht[slot] = (int32_t)id;
    }
    free(prof_fn_ht);
    prof_fn_ht = ht;
    prof_fn_ht_cap = new_cap;
    return 0;
}

static uint32_t
prof_intern_fn(const char *name)
{
    size_t nlen = 0;
    uint64_t h = fnv1a_str(name, &nlen);
    if (prof_fn_ht_cap == 0 || (prof_fns_len + 1u) * 2u >= prof_fn_ht_cap) {
        uint32_t nc = prof_fn_ht_cap ? prof_fn_ht_cap * 2u : 128u;
        if (prof_fn_ht_rehash(nc) < 0) return UINT32_MAX;
    }
    uint32_t mask = prof_fn_ht_cap - 1u;
    uint32_t slot = (uint32_t)h & mask;
    while (prof_fn_ht[slot] >= 0) {
        uint32_t id = (uint32_t)prof_fn_ht[slot];
        if (prof_fns[id].hash == h && strcmp(prof_fns[id].name, name) == 0)
            return id;
        slot = (slot + 1u) & mask;
    }
    if (prof_fns_len >= prof_fns_cap) {
        uint32_t nc = prof_fns_cap ? prof_fns_cap * 2u : 64u;
        prof_fn_t *nf = (prof_fn_t *)realloc(prof_fns, (size_t)nc * sizeof(*nf));
        if (!nf) return UINT32_MAX;
        prof_fns = nf;
        prof_fns_cap = nc;
    }
    char *copy = (char *)malloc(nlen + 1u);
    if (!copy) return UINT32_MAX;
    memcpy(copy, name, nlen + 1u);

    uint32_t id = prof_fns_len++;
    memset(&prof_fns[id], 0, sizeof(prof_fns[id]));
    prof_fns[id].name = copy;
    prof_fns[id].hash = h;
    prof_fns[id].min_ns = UINT64_MAX;
    prof_fn_ht[slot] = (int32_t)id;
    return id;
}

static inline uint64_t
hash_edge(int32_t parent, uint32_t fn_id)
{
    uint64_t k = ((uint64_t)(uint32_t)(parent + 1) << 32) | (uint64_t)fn_id;
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

static int
prof_node_ht_rehash(uint32_t new_cap)
{
    int32_t *ht = (int32_t *)malloc((size_t)new_cap * sizeof(int32_t));
    if (!ht) return -1;
    for (uint32_t i = 0; i < new_cap; i++) ht[i] = -1;
    uint32_t mask = new_cap - 1u;
    for (uint32_t id = 0; id < prof_nodes_len; id++) {
        uint32_t slot = (uint32_t)hash_edge(prof_nodes[id].parent, prof_nodes[id].fn_id) & mask;
        while (ht[slot] >= 0) slot = (slot + 1u) & mask;
        ht[slot] = (int32_t)id;
    }
    free(prof_node_ht);
    prof_node_ht = ht;
    prof_node_ht_cap = new_cap;
    return 0;
}

static int32_t
prof_intern_node(int32_t parent, uint32_t fn_id)
{
    if (prof_node_ht_cap == 0 || (prof_nodes_len + 1u) * 2u >= prof_node_ht_cap) {
        uint32_t nc = prof_node_ht_cap ? prof_node_ht_cap * 2u : 256u;
        if (prof_node_ht_rehash(nc) < 0) return -1;
    }
    uint32_t mask = prof_node_ht_cap - 1u;
    uint32_t slot = (uint32_t)hash_edge(parent, fn_id) & mask;
    while (prof_node_ht[slot] >= 0) {
        int32_t id = prof_node_ht[slot];
        if (prof_nodes[id].parent == parent && prof_nodes[id].fn_id == fn_id)
            return id;
        slot = (slot + 1u) & mask;
    }
    if (prof_nodes_len >= prof_nodes_cap) {
        uint32_t nc = prof_nodes_cap ? prof_nodes_cap * 2u : 128u;
        prof_node_t *nn = (prof_node_t *)realloc(prof_nodes, (size_t)nc * sizeof(*nn));
        if (!nn) return -1;
        prof_nodes = nn;
        prof_nodes_cap = nc;
    }
    int32_t id = (int32_t)prof_nodes_len++;
    prof_nodes[id].parent = parent;
    prof_nodes[id].fn_id = fn_id;
    prof_nodes[id].calls = 0;
    prof_nodes[id].self_ns = 0;
    prof_node_ht[slot] = id;
    return id;
}

static int
psh_prof_wrapper(Eprog prog, FuncWrap w, char *name)
{
    if (!prof_active || !prof_module || (prof_module->node.flags & MOD_UNLOAD)) {
        runshfunc(prog, w, name);
        return 0;
    }

    char anon_buf[160];
    const char *lookup = name;
    if (is_anonymous_function_name(name)) {
        snprintf(anon_buf, sizeof(anon_buf), "(anon)[%s:%ld]",
                 (funcstack && funcstack->filename) ? funcstack->filename : "",
                 funcstack ? (long)funcstack->flineno : 0L);
        lookup = anon_buf;
    }

    uint32_t fn_id = prof_intern_fn(lookup);
    if (fn_id == UINT32_MAX) {
        runshfunc(prog, w, name);
        return 0;
    }

    int32_t parent_node = prof_stack ? prof_stack->node_id : -1;
    int32_t node_id = prof_intern_node(parent_node, fn_id);

    prof_frame_t fr;
    fr.prev = prof_stack;
    fr.fn_id = fn_id;
    fr.node_id = node_id;
    fr.child_ns = 0;
    fr.depth = prof_stack ? (prof_stack->depth + 1u) : 0u;
    prof_stack = &fr;

    prof_fns[fn_id].calls++;
    prof_fns[fn_id].active_depth++;
    fr.enter_ns = prof_now_ns();

    runshfunc(prog, w, name);

    uint64_t end_ns = prof_now_ns();
    uint64_t dur_ns = (end_ns >= fr.enter_ns) ? (end_ns - fr.enter_ns) : 0ULL;
    uint64_t self_ns = (dur_ns >= fr.child_ns) ? (dur_ns - fr.child_ns) : 0ULL;

    prof_stack = fr.prev;
    if (prof_stack) prof_stack->child_ns += dur_ns;

    if (fn_id < prof_fns_len) {
        prof_fn_t *f = &prof_fns[fn_id];
        f->self_ns += self_ns;
        if (f->active_depth > 0) f->active_depth--;
        if (f->active_depth == 0) f->total_ns += dur_ns;
        if (dur_ns < f->min_ns) f->min_ns = dur_ns;
        if (dur_ns > f->max_ns) f->max_ns = dur_ns;
    }
    if (node_id >= 0 && (uint32_t)node_id < prof_nodes_len) {
        prof_nodes[node_id].calls++;
        prof_nodes[node_id].self_ns += self_ns;
    }
    if (prof_trace_enabled && prof_trace_buf && prof_trace_len < PROF_TRACE_CAP) {
        prof_trace_ev_t *ev = &prof_trace_buf[prof_trace_len++];
        ev->fn_id = fn_id;
        ev->depth = fr.depth;
        ev->ts_ns = (fr.enter_ns >= prof_origin_ns) ? (fr.enter_ns - prof_origin_ns) : 0ULL;
        ev->dur_ns = dur_ns;
    }
    return 0;
}

static struct funcwrap prof_wrapper[] = {
    WRAPDEF(psh_prof_wrapper),
};

/* ========================================================================= */
/* 3. Optional SIGPROF (ITIMER_PROF) Statistical Sampler                     */
/* ========================================================================= */

#define SAMPLE_RING_CAP   4096u
#define SAMPLE_MAX_FRAMES 16
#define SAMPLE_NAME_MAX   48

typedef struct {
    int depth;
    long lineno;
    char names[SAMPLE_MAX_FRAMES][SAMPLE_NAME_MAX];
} prof_sample_t;

static prof_sample_t *sample_ring = NULL;
static volatile sig_atomic_t sample_active = 0;
static volatile sig_atomic_t sample_reading = 0;
static volatile sig_atomic_t sample_count = 0;
static volatile sig_atomic_t sample_total = 0;
static struct sigaction sample_old_sa;
static int sample_sa_installed = 0;

static void
prof_sigprof_handler(int sig)
{
    (void)sig;
    if (!sample_active || sample_reading || !sample_ring) return;
    int idx = sample_count;
    sample_total++;
    if (idx >= (int)SAMPLE_RING_CAP) return;

    prof_sample_t *s = &sample_ring[idx];
    Funcstack f = funcstack;
    s->lineno = f ? (long)f->lineno : 0L;
    int d = 0;
    while (f && d < SAMPLE_MAX_FRAMES) {
        const char *nm = f->name;
        if (nm) {
            size_t k = 0;
            while (k + 1u < SAMPLE_NAME_MAX && nm[k]) {
                s->names[d][k] = nm[k];
                k++;
            }
            s->names[d][k] = '\0';
        } else {
            s->names[d][0] = '?';
            s->names[d][1] = '\0';
        }
        d++;
        f = f->prev;
    }
    if (d == 0) {
        s->names[0][0] = '<'; s->names[0][1] = 't'; s->names[0][2] = 'o';
        s->names[0][3] = 'p'; s->names[0][4] = '>'; s->names[0][5] = '\0';
        d = 1;
    }
    s->depth = d;
    sample_count = idx + 1;
}

static void
prof_sample_stop_internal(void)
{
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    setitimer(ITIMER_PROF, &it, NULL);
    sample_active = 0;
    if (sample_sa_installed) {
        sigaction(SIGPROF, &sample_old_sa, NULL);
        sample_sa_installed = 0;
    }
}

static void
prof_reset_data(void)
{
    for (uint32_t i = 0; i < prof_fns_len; i++) free(prof_fns[i].name);
    free(prof_fns); prof_fns = NULL; prof_fns_len = 0; prof_fns_cap = 0;
    free(prof_fn_ht); prof_fn_ht = NULL; prof_fn_ht_cap = 0;
    free(prof_nodes); prof_nodes = NULL; prof_nodes_len = 0; prof_nodes_cap = 0;
    free(prof_node_ht); prof_node_ht = NULL; prof_node_ht_cap = 0;
    prof_trace_len = 0;
    sample_reading = 1;
    sample_count = 0;
    sample_total = 0;
    sample_reading = 0;
}

/* ========================================================================= */
/* 4. String builder & report / flame / trace / sample exporters             */
/* ========================================================================= */

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} psb_t;

static void
psb_put(psb_t *s, const char *p, size_t n)
{
    if (n == 0) return;
    if (s->len + n + 1u > s->cap) {
        size_t nc = s->cap ? s->cap * 2u : 1024u;
        while (nc < s->len + n + 1u) nc *= 2u;
        char *nb = (char *)realloc(s->buf, nc);
        if (!nb) return;
        s->buf = nb;
        s->cap = nc;
    }
    memcpy(s->buf + s->len, p, n);
    s->len += n;
    s->buf[s->len] = '\0';
}

static void
psb_puts(psb_t *s, const char *str)
{
    psb_put(s, str, strlen(str));
}

static void
psb_json_str(psb_t *s, const char *str)
{
    psb_put(s, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)str; *p; p++) {
        if (*p == '"' || *p == '\\') {
            char esc[2] = { '\\', (char)*p };
            psb_put(s, esc, 2);
        } else if (*p < 0x20u) {
            char u[7];
            snprintf(u, sizeof(u), "\\u%04x", (unsigned)*p);
            psb_put(s, u, 6);
        } else {
            psb_put(s, (const char *)p, 1);
        }
    }
    psb_put(s, "\"", 1);
}

static int
write_output_or_stdout(const char *out_path, const char *data, size_t len, char *nam)
{
    if (out_path && *out_path) {
        FILE *fp = fopen(out_path, "wb");
        if (!fp) {
            zwarnnam(nam, "cannot open %s: %s", out_path, strerror(errno));
            return 1;
        }
        if (len > 0) (void)fwrite(data, 1, len, fp);
        fclose(fp);
    } else if (len > 0) {
        (void)fwrite(data, 1, len, stdout);
        fflush(stdout);
    }
    return 0;
}

static int sort_mode = 0; /* 0 = self, 1 = total, 2 = calls */

static int
cmp_fn_idx(const void *a, const void *b)
{
    uint32_t ia = *(const uint32_t *)a;
    uint32_t ib = *(const uint32_t *)b;
    const prof_fn_t *fa = &prof_fns[ia];
    const prof_fn_t *fb = &prof_fns[ib];
    uint64_t va = (sort_mode == 1) ? fa->total_ns : (sort_mode == 2 ? fa->calls : fa->self_ns);
    uint64_t vb = (sort_mode == 1) ? fb->total_ns : (sort_mode == 2 ? fb->calls : fb->self_ns);
    if (va > vb) return -1;
    if (va < vb) return 1;
    return strcmp(fa->name, fb->name);
}

static int
cmd_prof_report(char *nam, char **args)
{
    uint32_t top_n = 50u;
    sort_mode = 0;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-n") && args[1]) { top_n = (uint32_t)strtoul(args[1], NULL, 10); args += 2; }
        else if (!strcmp(*args, "-s") && args[1]) {
            if (!strcmp(args[1], "self")) sort_mode = 0;
            else if (!strcmp(args[1], "total")) sort_mode = 1;
            else if (!strcmp(args[1], "calls")) sort_mode = 2;
            else { zwarnnam(nam, "invalid sort key: %s", args[1]); return 1; }
            args += 2;
        } else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }

    psb_t out = {0};
    char hdr[160];
    snprintf(hdr, sizeof(hdr), "%-6s %10s %10s %10s %7s  %s\n",
             "rank", "calls", "self_ms", "total_ms", "self%", "function");
    psb_puts(&out, hdr);

    uint64_t grand_self = 0;
    for (uint32_t i = 0; i < prof_fns_len; i++) grand_self += prof_fns[i].self_ns;

    if (prof_fns_len > 0) {
        uint32_t *order = (uint32_t *)malloc((size_t)prof_fns_len * sizeof(uint32_t));
        if (order) {
            for (uint32_t i = 0; i < prof_fns_len; i++) order[i] = i;
            qsort(order, prof_fns_len, sizeof(uint32_t), cmp_fn_idx);
            uint32_t lim = (top_n > 0 && top_n < prof_fns_len) ? top_n : prof_fns_len;
            for (uint32_t i = 0; i < lim; i++) {
                const prof_fn_t *f = &prof_fns[order[i]];
                double self_ms = (double)f->self_ns / 1e6;
                double tot_ms  = (double)f->total_ns / 1e6;
                double pct = grand_self ? (100.0 * (double)f->self_ns / (double)grand_self) : 0.0;
                char row[320];
                snprintf(row, sizeof(row), "%-6u %10llu %10.3f %10.3f %6.2f%%  %s\n",
                         i + 1u, (unsigned long long)f->calls, self_ms, tot_ms, pct, f->name);
                psb_puts(&out, row);
            }
            free(order);
        }
    }
    setsparam("REPLY", out.buf ? metafy(out.buf, (int)out.len, META_DUP) : ztrdup(""));
    if (out.buf && out.len > 0) {
        (void)fwrite(out.buf, 1, out.len, stdout);
        fflush(stdout);
    }
    free(out.buf);
    return 0;
}

static int
cmd_prof_flame(char *nam, char **args)
{
    const char *out_path = NULL;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-o") && args[1]) { out_path = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }

    psb_t out = {0};
    int32_t chain[128];
    for (uint32_t i = 0; i < prof_nodes_len; i++) {
        uint64_t us = prof_nodes[i].self_ns / 1000ULL;
        if (us == 0 && prof_nodes[i].self_ns > 0) us = 1;
        if (us == 0) continue;
        int d = 0;
        int32_t cur = (int32_t)i;
        while (cur >= 0 && d < 128) {
            chain[d++] = cur;
            cur = prof_nodes[cur].parent;
        }
        for (int k = d - 1; k >= 0; k--) {
            if (k < d - 1) psb_put(&out, ";", 1);
            uint32_t fid = prof_nodes[chain[k]].fn_id;
            if (fid < prof_fns_len) psb_puts(&out, prof_fns[fid].name);
        }
        char tail[32];
        int tl = snprintf(tail, sizeof(tail), " %llu\n", (unsigned long long)us);
        if (tl > 0) psb_put(&out, tail, (size_t)tl);
    }

    setsparam("REPLY", out.buf ? metafy(out.buf, (int)out.len, META_DUP) : ztrdup(""));
    int rc = write_output_or_stdout(out_path, out.buf ? out.buf : "", out.len, nam);
    free(out.buf);
    return rc;
}

static int
cmd_prof_trace(char *nam, char **args)
{
    const char *out_path = NULL;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-o") && args[1]) { out_path = args[1]; args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }

    psb_t out = {0};
    pid_t pid = getpid();
    psb_puts(&out, "{\"traceEvents\":[\n");
    for (uint32_t i = 0; i < prof_trace_len; i++) {
        const prof_trace_ev_t *ev = &prof_trace_buf[i];
        const char *nm = (ev->fn_id < prof_fns_len) ? prof_fns[ev->fn_id].name : "?";
        if (i > 0) psb_puts(&out, ",\n");
        psb_puts(&out, "{\"name\":");
        psb_json_str(&out, nm);
        char tail[128];
        snprintf(tail, sizeof(tail), ",\"cat\":\"func\",\"ph\":\"X\",\"ts\":%.3f,\"dur\":%.3f,\"pid\":%d,\"tid\":1}",
                 (double)ev->ts_ns / 1000.0, (double)ev->dur_ns / 1000.0, (int)pid);
        psb_puts(&out, tail);
    }
    psb_puts(&out, "\n]}\n");

    setsparam("REPLY", out.buf ? metafy(out.buf, (int)out.len, META_DUP) : ztrdup(""));
    int rc = write_output_or_stdout(out_path, out.buf ? out.buf : "", out.len, nam);
    free(out.buf);
    return rc;
}

typedef struct {
    char *stack;
    uint32_t hits;
} samp_agg_t;

static int
cmp_samp_agg(const void *a, const void *b)
{
    const samp_agg_t *sa = (const samp_agg_t *)a;
    const samp_agg_t *sb = (const samp_agg_t *)b;
    if (sa->hits > sb->hits) return -1;
    if (sa->hits < sb->hits) return 1;
    return strcmp(sa->stack, sb->stack);
}

static int
cmd_prof_sample(char *nam, char **args)
{
    if (!args[0]) {
        zwarnnam(nam, "usage: psh_prof sample start [hz] | stop | report [-o file]");
        return 1;
    }
    if (!strcmp(args[0], "start")) {
        int hz = args[1] ? atoi(args[1]) : 99;
        if (hz < 10) hz = 10;
        if (hz > 1000) hz = 1000;
        if (!sample_ring) {
            sample_ring = (prof_sample_t *)calloc(SAMPLE_RING_CAP, sizeof(prof_sample_t));
            if (!sample_ring) return 1;
        }
        prof_sample_stop_internal();
        sample_count = 0;
        sample_total = 0;
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = prof_sigprof_handler;
        sa.sa_flags = SA_RESTART;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGPROF, &sa, &sample_old_sa) < 0) return 1;
        sample_sa_installed = 1;
        sample_active = 1;
        struct itimerval it;
        long usec = 1000000L / (long)hz;
        it.it_interval.tv_sec = usec / 1000000L;
        it.it_interval.tv_usec = usec % 1000000L;
        it.it_value = it.it_interval;
        if (setitimer(ITIMER_PROF, &it, NULL) < 0) {
            prof_sample_stop_internal();
            return 1;
        }
        return 0;
    }
    if (!strcmp(args[0], "stop")) {
        prof_sample_stop_internal();
        setiparam("PSH_PROF_SAMPLES", (zlong)sample_count);
        return 0;
    }
    if (!strcmp(args[0], "report")) {
        const char *out_path = NULL;
        args++;
        while (*args && **args == '-') {
            if (!strcmp(*args, "-o") && args[1]) { out_path = args[1]; args += 2; }
            else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
        }
        sample_reading = 1;
        int n = sample_count;
        samp_agg_t *aggs = n > 0 ? (samp_agg_t *)calloc((size_t)n, sizeof(samp_agg_t)) : NULL;
        int naggs = 0;
        char sbuf[SAMPLE_MAX_FRAMES * (SAMPLE_NAME_MAX + 1) + 16];
        for (int i = 0; i < n && aggs; i++) {
            const prof_sample_t *s = &sample_ring[i];
            size_t pos = 0;
            for (int k = s->depth - 1; k >= 0; k--) {
                if (k < s->depth - 1 && pos + 1u < sizeof(sbuf)) sbuf[pos++] = ';';
                size_t nl = strlen(s->names[k]);
                if (pos + nl >= sizeof(sbuf)) break;
                memcpy(sbuf + pos, s->names[k], nl);
                pos += nl;
            }
            sbuf[pos] = '\0';
            int found = -1;
            for (int j = 0; j < naggs; j++) {
                if (strcmp(aggs[j].stack, sbuf) == 0) { found = j; break; }
            }
            if (found >= 0) aggs[found].hits++;
            else {
                aggs[naggs].stack = strdup(sbuf);
                aggs[naggs].hits = 1;
                if (aggs[naggs].stack) naggs++;
            }
        }
        sample_reading = 0;

        if (naggs > 1) qsort(aggs, (size_t)naggs, sizeof(samp_agg_t), cmp_samp_agg);
        psb_t out = {0};
        for (int i = 0; i < naggs; i++) {
            psb_puts(&out, aggs[i].stack);
            char tail[32];
            snprintf(tail, sizeof(tail), " %u\n", aggs[i].hits);
            psb_puts(&out, tail);
            free(aggs[i].stack);
        }
        free(aggs);
        setiparam("PSH_PROF_SAMPLES", (zlong)n);
        setsparam("REPLY", out.buf ? metafy(out.buf, (int)out.len, META_DUP) : ztrdup(""));
        int rc = write_output_or_stdout(out_path, out.buf ? out.buf : "", out.len, nam);
        free(out.buf);
        return rc;
    }
    zwarnnam(nam, "unknown sample subcommand: %s", args[0]);
    return 1;
}

static int
bin_psh_prof(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    if (!args[0]) {
        zwarnnam(nam, "usage: psh_prof start [-t] | stop | reset | report | flame | trace | sample ...");
        return 1;
    }
    const char *sub = args[0];
    args++;

    if (!strcmp(sub, "start")) {
        int trace = 0;
        while (*args && **args == '-') {
            if (!strcmp(*args, "-t")) { trace = 1; args++; }
            else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
        }
        if (trace && !prof_trace_buf) {
            prof_trace_buf = (prof_trace_ev_t *)malloc(PROF_TRACE_CAP * sizeof(prof_trace_ev_t));
        }
        prof_trace_enabled = trace && (prof_trace_buf != NULL);
        if (!prof_active) {
            prof_origin_ns = prof_now_ns();
            if (addwrapper(prof_module, prof_wrapper) != 0) {
                zwarnnam(nam, "failed to register function wrapper");
                return 1;
            }
            prof_active = 1;
        }
        return 0;
    }
    if (!strcmp(sub, "stop")) {
        if (prof_active) {
            prof_active = 0;
            deletewrapper(prof_module, prof_wrapper);
        }
        return 0;
    }
    if (!strcmp(sub, "reset")) {
        prof_reset_data();
        prof_origin_ns = prof_now_ns();
        return 0;
    }
    if (!strcmp(sub, "report")) return cmd_prof_report(nam, args);
    if (!strcmp(sub, "flame"))  return cmd_prof_flame(nam, args);
    if (!strcmp(sub, "trace"))  return cmd_prof_trace(nam, args);
    if (!strcmp(sub, "sample")) return cmd_prof_sample(nam, args);

    zwarnnam(nam, "unknown subcommand: %s", sub);
    return 1;
}

static struct builtin bintab[] = {
    BUILTIN("psh_memstat", BINF_HANDLES_OPTS, bin_psh_memstat, 0, -1, 0, NULL, NULL),
    BUILTIN("psh_prof",    BINF_HANDLES_OPTS, bin_psh_prof,    1, -1, 0, NULL, NULL),
};

static struct features module_features = {
    bintab, sizeof(bintab) / sizeof(*bintab),
    NULL, 0, NULL, 0, NULL, 0, 0
};

/**/
int
setup_(Module m)
{
    psh_scope_module_ack(m);
    prof_module = m;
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
    prof_sample_stop_internal();
    if (prof_active) {
        prof_active = 0;
        deletewrapper(m, prof_wrapper);
    }
    prof_reset_data();
    free(prof_trace_buf); prof_trace_buf = NULL;
    free(sample_ring); sample_ring = NULL;
    return setfeatureenables(m, &module_features, NULL);
}

/**/
int
finish_(UNUSED(Module m))
{
    return 0;
}
