/*
 * pshd.c — Unified per-invocation single-threaded runtime daemon for psh.
 *
 * Handles in ONE single ~45 KiB C process (zero Zsh header dependency):
 *   1. Supervised jobs & PTYs (monotonic debounce, slots, rlimits, head+tail, spill)
 *   2. Long-lived bidirectional child streams (raw or line-delimited, pipe backpressure)
 *   3. AF_UNIX socket listeners & connections (pshd_sock.c)
 *   4. Lazy-dlopen libcurl async HTTP / SSE transfers (pshd_http.c)
 *   5. Scoped child client leases via SCM_RIGHTS
 *   6. Single-entry launcher mode: `pshd run [--psh <bin>] [-u VAR]... [--] <cmd> [args...]`
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pshd_internal.h"
#include "utf8_ansi.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <pty.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#elif defined(__APPLE__)
#include <sys/ptrace.h>
#include <util.h>
#endif

extern char **environ;

#define PRIMARY_FD       3
#define TRACE_RING_SIZE  16
#define SPILL_CAP_BYTES  (64u * 1024u * 1024u)
#define CLIENT_RBUF_SIZE 16384u
#define VFORK_STACK_SIZE 65536u

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

typedef struct {
    uint8_t hdr[PSHD_HDR_LEN];
    size_t hdr_got;
    uint32_t plen;
    uint32_t type;
    uint32_t req_id;
    uint8_t *pl;
    size_t pl_got;
    int pending_fd;
} in_frame_t;

#define CLIENT_OUT_FDS_MAX 16

typedef struct {
    uint64_t seq;
    int fd;
} out_fd_ent_t;

typedef struct {
    int active;
    int is_primary;
    int fd;
    byte_queue_t outq;
    uint64_t out_seq_sent;
    uint64_t out_seq_pushed;
    out_fd_ent_t out_fds[CLIENT_OUT_FDS_MAX];
    int out_fds_count;
    in_frame_t inf;
    uint8_t *rbuf;
    size_t rpos;
    size_t rlen;
} client_t;

typedef struct {
    uint32_t max_bytes;
    uint64_t total_bytes;
    int truncated;
    int spill_enabled;
    int spill_fd;
    uint8_t *head;
    size_t head_len;
    size_t head_cap;
    uint8_t *tail;
    size_t tail_cap;
    size_t tail_len;
    size_t tail_pos;
} capture_t;

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
} line_buf_t;

typedef struct {
    int slot;
    int owner;
    uint32_t id;
    uint32_t flags;
    char slot_name[PSHD_MAX_SLOT_LEN + 1];

    int debouncing;
    int waiting;
    int dep_failed;
    int64_t spawn_at_ms;
    uint8_t *deferred_pl;
    uint32_t deferred_plen;
    int stdin_memfd;
    char pool_name[PSHD_MAX_SLOT_LEN + 1];
    uint32_t pool_limit;
    uint32_t dep_count;
    uint32_t deps[PSHD_MAX_DEPS];

    pid_t pid;
    int pidfd;
    int out_fd;
    int err_fd;
    int in_fd;
    int out_file_fd;
    int is_pty;
    int is_bidir;
    int detached;
    int reaped;
    int exit_code;
    int spawn_err;
    uint64_t utime_us;
    uint64_t stime_us;
    uint64_t maxrss_kb;
    uint32_t duration_ms;

    byte_queue_t stdin_q;
    int stdin_eof_pending;

    int64_t began_ms;
    int64_t deadline_ms;
    int64_t kill_at_ms;
    uint32_t grace_ms;
    int timed_out;
    int cancelled;
    int silent_cancel;
    int terminating;

    uint32_t progress_credits;
    int64_t last_progress_ms;
    uint64_t last_progress_bytes;

    /* Bidirectional stream credit window & optional line accumulators */
    uint32_t stream_credits;
    uint32_t max_chunk;
    line_buf_t out_line;
    line_buf_t err_line;

    capture_t out;
    capture_t err;
    pshd_vterm_t *vterm;
} job_t;

typedef struct {
    uint32_t id;
    char slot[24];
    int64_t duration_ms;
    uint32_t exit_code;
    uint32_t flags;
    uint64_t bytes;
} trace_entry_t;

static client_t **clients = NULL;
static int clients_cap = 0;
static job_t **jobs = NULL;
static int jobs_cap = 0;
static int jobs_count = 0;
static uint32_t next_res_id = 1;
static int sigchld_pipe[2] = {-1, -1};
static int devnull_fd = -1;
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
static uint8_t *vfork_stack = NULL;
#endif
static uint32_t daemon_caps = 0;
static char expected_build_id[128] = "";

static uint64_t stat_submitted = 0;
static uint64_t stat_completed = 0;
static uint64_t stat_cancelled = 0;
static uint64_t stat_timed_out = 0;
static trace_entry_t trace_ring[TRACE_RING_SIZE];
static size_t trace_head = 0;
static size_t trace_count = 0;

#define COMPLETED_RING_SIZE 512
typedef struct {
    uint32_t id;
    int      owner;
    int      ok;
} job_outcome_t;

static job_outcome_t completed_ring[COMPLETED_RING_SIZE];
static size_t completed_head = 0;
static size_t completed_count = 0;

#define POOL_CFG_MAX 64
typedef struct {
    int      used;
    int      owner;
    char     name[PSHD_MAX_SLOT_LEN + 1];
    uint32_t limit;
} pool_cfg_t;

static pool_cfg_t pool_cfgs[POOL_CFG_MAX];
static int in_scheduler = 0;

static int spawn_job_from_spec(job_t *j, const pshd_submit_spec_t *sp);
static void schedule_waiting_jobs(void);

static void record_job_outcome(uint32_t id, int owner, int ok) {
    completed_ring[completed_head].id    = id;
    completed_ring[completed_head].owner = owner;
    completed_ring[completed_head].ok    = ok;
    completed_head = (completed_head + 1u) % COMPLETED_RING_SIZE;
    if (completed_count < COMPLETED_RING_SIZE) completed_count++;
}

static uint32_t pool_set_or_get_limit(int owner, const char *name, uint32_t req_limit) {
    if (!name || !name[0]) return 0;
    int free_idx = -1;
    for (int i = 0; i < POOL_CFG_MAX; i++) {
        if (pool_cfgs[i].used && pool_cfgs[i].owner == owner &&
            strcmp(pool_cfgs[i].name, name) == 0) {
            if (req_limit > 0) pool_cfgs[i].limit = req_limit;
            return pool_cfgs[i].limit;
        }
        if (!pool_cfgs[i].used && free_idx < 0) free_idx = i;
    }
    int slot = free_idx >= 0 ? free_idx : 0;
    pool_cfgs[slot].used  = 1;
    pool_cfgs[slot].owner = owner;
    snprintf(pool_cfgs[slot].name, sizeof(pool_cfgs[slot].name), "%s", name);
    pool_cfgs[slot].limit = req_limit > 0 ? req_limit : 1u;
    return pool_cfgs[slot].limit;
}

static void pool_clear_client(int ci) {
    for (int i = 0; i < POOL_CFG_MAX; i++) {
        if (pool_cfgs[i].used && pool_cfgs[i].owner == ci)
            pool_cfgs[i].used = 0;
    }
}

static uint32_t pool_running_count(int owner, const char *name) {
    if (!name || !name[0]) return 0;
    uint32_t cnt = 0;
    for (int i = 0; i < jobs_cap; i++) {
        job_t *e = jobs[i];
        if (e && e->owner == owner && !e->debouncing && !e->waiting && e->pid > 0 &&
            e->pool_name[0] && strcmp(e->pool_name, name) == 0) {
            cnt++;
        }
    }
    return cnt;
}

/* Returns: 1 = ready, 0 = deps still active, -1 = failed --after-ok dep */
static int job_deps_status(const job_t *j) {
    if (j->dep_count == 0) return 1;
    int after_ok = (j->flags & PSHD_JOB_AFTER_OK) != 0;
    int any_pending = 0;
    for (uint32_t d = 0; d < j->dep_count; d++) {
        uint32_t dep_id = j->deps[d];
        int is_active = 0;
        for (int i = 0; i < jobs_cap; i++) {
            if (jobs[i] && jobs[i]->owner == j->owner && jobs[i]->id == dep_id) {
                is_active = 1;
                break;
            }
        }
        if (is_active) {
            any_pending = 1;
            continue;
        }
        int found = 0, ok = 0;
        for (size_t k = 0; k < completed_count; k++) {
            size_t idx = (completed_head + COMPLETED_RING_SIZE - 1u - k) % COMPLETED_RING_SIZE;
            if (completed_ring[idx].id == dep_id && completed_ring[idx].owner == j->owner) {
                found = 1;
                ok = completed_ring[idx].ok;
                break;
            }
        }
        if (after_ok && (!found || !ok)) {
            return -1;
        }
    }
    return any_pending ? 0 : 1;
}

/* --- Exported internal helpers (declared in pshd_internal.h) --- */

int64_t pshd_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

uint32_t pshd_alloc_id(void) {
    uint32_t id = next_res_id++;
    if (next_res_id == 0) next_res_id = 1;
    return id;
}

void pshd_set_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl >= 0) fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

void pshd_set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

void pshd_set_nosigpipe(int fd) {
#ifdef SO_NOSIGNAL
    (void)fd;
#elif defined(SO_NOSIGPIPE)
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

void pshd_set_cap_bit(uint32_t bit) {
    daemon_caps |= bit;
}

int pshd_has_cap(uint32_t bit) {
    return (daemon_caps & bit) != 0;
}

int pshd_create_memfd(const uint8_t *data, size_t len) {
#if defined(__linux__) && defined(SYS_memfd_create)
    int fd = (int)syscall(SYS_memfd_create, "pshd-buf", MFD_CLOEXEC);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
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

int pshd_client_active(int ci) {
    return ci >= 0 && ci < clients_cap && clients[ci] != NULL;
}

static void client_sync_io(int ci) {
    if (!pshd_client_active(ci) || clients[ci]->fd < 0) return;
    uint32_t mask = PSHD_IO_IN;
    if (pshd_bq_len(&clients[ci]->outq) > 0) mask |= PSHD_IO_OUT;
    pshd_io_set(clients[ci]->fd, mask, PSHD_IO_CLIENT, (uint32_t)ci);
}

#define JOB_FRAMED(j) (((j)->flags & (PSHD_JOB_LINE_MODE | PSHD_JOB_NUL_MODE | PSHD_JOB_CONTENT_LENGTH)) != 0)

static size_t job_buf_limit(const job_t *j) {
    size_t lim = j->max_chunk ? (size_t)j->max_chunk : PSHD_DEFAULT_CHUNK;
    if (j->flags & PSHD_JOB_CONTENT_LENGTH) lim += 16384u;
    return lim;
}

static void job_sync_io(job_t *j) {
    if (!j || j->debouncing) return;
    size_t blim = job_buf_limit(j);
    if (j->out_fd >= 0) {
        uint32_t mask = 0;
        if (!j->is_bidir || j->cancelled ||
            (j->stream_credits > 0 && !(JOB_FRAMED(j) && j->out_line.len >= blim))) {
            mask |= PSHD_IO_IN;
        }
        if (j->is_pty && pshd_bq_len(&j->stdin_q) > 0) mask |= PSHD_IO_OUT;
        pshd_io_set(j->out_fd, mask, PSHD_IO_JOB_OUT, (uint32_t)j->slot);
    }
    if (j->err_fd >= 0) {
        uint32_t mask = 0;
        if (!j->is_bidir || j->cancelled ||
            (j->stream_credits > 0 && !(JOB_FRAMED(j) && j->err_line.len >= blim))) {
            mask |= PSHD_IO_IN;
        }
        pshd_io_set(j->err_fd, mask, PSHD_IO_JOB_ERR, (uint32_t)j->slot);
    }
    if (!j->is_pty && j->in_fd >= 0) {
        uint32_t mask = pshd_bq_len(&j->stdin_q) > 0 ? PSHD_IO_OUT : 0;
        pshd_io_set(j->in_fd, mask, PSHD_IO_JOB_IN, (uint32_t)j->slot);
    }
}

static int alloc_client_slot(int min_idx) {
    for (int i = min_idx; i < clients_cap; i++) {
        if (!clients[i]) return i;
    }
    if (clients_cap >= PSHD_MAX_CLIENTS) return -1;
    int nc = clients_cap ? clients_cap * 2 : 4;
    if (nc <= min_idx) nc = min_idx + 1;
    if (nc > PSHD_MAX_CLIENTS) nc = PSHD_MAX_CLIENTS;
    client_t **arr = (client_t **)realloc(clients, (size_t)nc * sizeof(*arr));
    if (!arr) return -1;
    memset(arr + clients_cap, 0, (size_t)(nc - clients_cap) * sizeof(*arr));
    int idx = clients_cap > min_idx ? clients_cap : min_idx;
    clients = arr;
    clients_cap = nc;
    return idx;
}

static int alloc_job_slot(void) {
    for (int i = 0; i < jobs_cap; i++) {
        if (!jobs[i]) return i;
    }
    if (jobs_cap >= PSHD_MAX_JOBS) return -1;
    int nc = jobs_cap ? jobs_cap * 2 : 8;
    if (nc > PSHD_MAX_JOBS) nc = PSHD_MAX_JOBS;
    job_t **arr = (job_t **)realloc(jobs, (size_t)nc * sizeof(*arr));
    if (!arr) return -1;
    memset(arr + jobs_cap, 0, (size_t)(nc - jobs_cap) * sizeof(*arr));
    int idx = jobs_cap;
    jobs = arr;
    jobs_cap = nc;
    return idx;
}

void pshd_bq_free(byte_queue_t *q) {
    free(q->data);
    q->data = NULL;
    q->head = 0;
    q->tail = 0;
    q->cap  = 0;
}

static int bq_reserve(byte_queue_t *q, size_t add, size_t limit) {
    size_t cur = q->tail - q->head;
    if (add > limit || cur > limit - add) return -1;
    if (q->tail + add <= q->cap) return 0;
    if (q->head > 0) {
        if (cur > 0) memmove(q->data, q->data + q->head, cur);
        q->head = 0;
        q->tail = cur;
        if (q->tail + add <= q->cap) return 0;
    }
    size_t need = cur + add;
    size_t nc = q->cap ? q->cap * 2u : 4096u;
    while (nc < need) nc *= 2u;
    if (nc > limit) nc = need;
    uint8_t *nb = (uint8_t *)realloc(q->data, nc);
    if (!nb) return -1;
    q->data = nb;
    q->cap = nc;
    return 0;
}

int pshd_bq_push(byte_queue_t *q, const void *data, size_t len, size_t limit) {
    if (len == 0) return 0;
    if (bq_reserve(q, len, limit) < 0) return -1;
    memcpy(q->data + q->tail, data, len);
    q->tail += len;
    return 0;
}

void pshd_bq_consume(byte_queue_t *q, size_t n) {
    q->head += n;
    if (q->head >= q->tail) {
        q->head = 0;
        q->tail = 0;
        if (q->cap > 65536u) {
            free(q->data);
            q->data = NULL;
            q->cap = 0;
        }
    } else if (q->head >= 32768u && q->head * 2u >= q->cap) {
        size_t rem = q->tail - q->head;
        memmove(q->data, q->data + q->head, rem);
        q->head = 0;
        q->tail = rem;
    }
}

int pshd_client_push_framev_fd(int ci, uint32_t type, uint32_t req_id,
                               const struct iovec *iov, int iovcnt, int pass_fd) {
    if (!pshd_client_active(ci) || iovcnt < 0 || iovcnt > 8) {
        if (pass_fd >= 0) close(pass_fd);
        return -1;
    }
    size_t plen = 0;
    for (int i = 0; i < iovcnt; i++) plen += iov[i].iov_len;
    if (plen > PSHD_MAX_FRAME) {
        if (pass_fd >= 0) close(pass_fd);
        return -1;
    }
    size_t total = PSHD_HDR_LEN + plen;

    client_t *cl = clients[ci];
    if (pass_fd >= 0 && cl->out_fds_count >= CLIENT_OUT_FDS_MAX) {
        close(pass_fd);
        return -1;
    }
    if (bq_reserve(&cl->outq, total, PSHD_OUTQ_LIMIT) < 0) {
        if (pass_fd >= 0) close(pass_fd);
        return -1;
    }

    uint64_t frame_seq = cl->out_seq_pushed;
    uint8_t *dst = cl->outq.data + cl->outq.tail;
    pshd_put_u32(dst + 0, (uint32_t)plen);
    pshd_put_u32(dst + 4, type);
    pshd_put_u32(dst + 8, req_id);
    dst += PSHD_HDR_LEN;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len > 0) {
            memcpy(dst, iov[i].iov_base, iov[i].iov_len);
            dst += iov[i].iov_len;
        }
    }
    cl->outq.tail += total;
    cl->out_seq_pushed += total;
    if (pass_fd >= 0) {
        cl->out_fds[cl->out_fds_count].seq = frame_seq;
        cl->out_fds[cl->out_fds_count].fd  = pass_fd;
        cl->out_fds_count++;
    }
    return 0;
}

int pshd_client_push_framev(int ci, uint32_t type, uint32_t req_id,
                            const struct iovec *iov, int iovcnt) {
    return pshd_client_push_framev_fd(ci, type, req_id, iov, iovcnt, -1);
}

int pshd_client_push_frame(int ci, uint32_t type, uint32_t req_id, const void *pl, uint32_t plen) {
    if (plen == 0 || !pl) return pshd_client_push_framev(ci, type, req_id, NULL, 0);
    struct iovec iv = { (void *)pl, (size_t)plen };
    return pshd_client_push_framev(ci, type, req_id, &iv, 1);
}

static void on_sigchld(int sig) {
    (void)sig;
    int saved = errno;
    char b = 1;
    if (sigchld_pipe[1] >= 0) {
        ssize_t r = write(sigchld_pipe[1], &b, 1);
        (void)r;
    }
    errno = saved;
}

static int client_flush_outq(int ci) {
    if (!pshd_client_active(ci)) return -1;
    client_t *cl = clients[ci];
    int drained = 0;
    while (pshd_bq_len(&cl->outq) > 0) {
        size_t avail = pshd_bq_len(&cl->outq);
        ssize_t w;
        if (cl->out_fds_count > 0 && cl->out_seq_sent == cl->out_fds[0].seq) {
            size_t chunk = avail;
            if (cl->out_fds_count > 1 && cl->out_fds[1].seq > cl->out_seq_sent) {
                uint64_t diff = cl->out_fds[1].seq - cl->out_seq_sent;
                if (diff < chunk) chunk = (size_t)diff;
            }
            struct iovec iv = { cl->outq.data + cl->outq.head, chunk };
            union {
                struct cmsghdr align;
                char buf[CMSG_SPACE(sizeof(int))];
            } cbuf;
            memset(&cbuf, 0, sizeof(cbuf));
            struct msghdr msg;
            memset(&msg, 0, sizeof(msg));
            msg.msg_iov = &iv;
            msg.msg_iovlen = 1;
            msg.msg_control = cbuf.buf;
            msg.msg_controllen = sizeof(cbuf.buf);
            struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cm), &cl->out_fds[0].fd, sizeof(int));
            w = sendmsg(cl->fd, &msg, MSG_NOSIGNAL);
            if (w > 0) {
                close(cl->out_fds[0].fd);
                cl->out_fds_count--;
                if (cl->out_fds_count > 0) {
                    memmove(&cl->out_fds[0], &cl->out_fds[1],
                            (size_t)cl->out_fds_count * sizeof(out_fd_ent_t));
                }
            }
        } else {
            size_t chunk = avail;
            if (cl->out_fds_count > 0 && cl->out_fds[0].seq > cl->out_seq_sent) {
                uint64_t diff = cl->out_fds[0].seq - cl->out_seq_sent;
                if (diff < chunk) chunk = (size_t)diff;
            }
            w = send(cl->fd, cl->outq.data + cl->outq.head, chunk, MSG_NOSIGNAL);
        }
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            return -1;
        }
        if (w == 0) return -1;
        cl->out_seq_sent += (uint64_t)w;
        pshd_bq_consume(&cl->outq, (size_t)w);
        drained = 1;
    }
    if (drained) pshd_http_on_client_drain(ci);
    client_sync_io(ci);
    return 0;
}

static void job_flush_stdin(job_t *j) {
    int wfd = j->is_pty ? j->out_fd : j->in_fd;
    if (wfd < 0) {
        pshd_bq_free(&j->stdin_q);
        j->stdin_eof_pending = 0;
        return;
    }
    while (pshd_bq_len(&j->stdin_q) > 0) {
        ssize_t w = write(wfd, j->stdin_q.data + j->stdin_q.head,
                          pshd_bq_len(&j->stdin_q));
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                job_sync_io(j);
                return;
            }
            pshd_bq_free(&j->stdin_q);
            if (!j->is_pty && j->in_fd >= 0) { pshd_io_del(j->in_fd); close(j->in_fd); j->in_fd = -1; }
            j->stdin_eof_pending = 0;
            job_sync_io(j);
            return;
        }
        if (w == 0) { job_sync_io(j); return; }
        pshd_bq_consume(&j->stdin_q, (size_t)w);
    }
    if (j->stdin_eof_pending && !j->is_pty && j->in_fd >= 0) {
        pshd_io_del(j->in_fd);
        close(j->in_fd);
        j->in_fd = -1;
        j->stdin_eof_pending = 0;
    }
    job_sync_io(j);
}

/* --- Capture buffer --- */

static void capture_init(capture_t *c, uint32_t max_bytes, int spill_enabled) {
    memset(c, 0, sizeof(*c));
    c->max_bytes = max_bytes ? max_bytes : PSHD_DEFAULT_CHUNK;
    c->spill_enabled = spill_enabled;
    c->spill_fd = -1;
    /* tail ring is allocated lazily only when output exceeds max_bytes */
}

static void capture_free(capture_t *c) {
    if (c->spill_fd >= 0) close(c->spill_fd);
    free(c->head);
    free(c->tail);
    memset(c, 0, sizeof(*c));
    c->spill_fd = -1;
}

static int open_unlinked_spill(void) {
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir || !*dir) dir = "/tmp";
    char path[256];
    snprintf(path, sizeof(path), "%s/pshd-spill-XXXXXX", dir);
    mode_t old_mask = umask(0077);
    int fd = mkstemp(path);
    umask(old_mask);
    if (fd >= 0) {
        pshd_set_cloexec(fd);
        unlink(path);
    }
    return fd;
}

static void capture_append(capture_t *c, const uint8_t *data, size_t n) {
    c->total_bytes += (uint64_t)n;
    if (c->head_len < c->max_bytes) {
        size_t take = n;
        if (c->head_len + take > c->max_bytes) take = c->max_bytes - c->head_len;
        if (c->head_len + take > c->head_cap) {
            size_t nc = c->head_cap ? c->head_cap * 2 : 2048;
            while (nc < c->head_len + take) nc *= 2;
            if (nc > c->max_bytes) nc = c->max_bytes;
            uint8_t *nb = (uint8_t *)realloc(c->head, nc);
            if (nb) { c->head = nb; c->head_cap = nc; }
        }
        if (c->head && c->head_len + take <= c->head_cap) {
            memcpy(c->head + c->head_len, data, take);
            c->head_len += take;
        }
        data += take;
        n -= take;
    }
    if (n > 0) {
        c->truncated = 1;
        if (!c->tail) {
            size_t tcap = (size_t)(c->max_bytes / 2u) + 256u;
            c->tail = (uint8_t *)malloc(tcap);
            if (c->tail) c->tail_cap = tcap;
        }
        if (c->spill_enabled) {
            if (c->spill_fd < 0) c->spill_fd = open_unlinked_spill();
            if (c->spill_fd >= 0 && c->total_bytes <= SPILL_CAP_BYTES) {
                ssize_t w = write(c->spill_fd, data, n);
                (void)w;
            }
        }
        if (c->tail && c->tail_cap > 0) {
            if (n >= c->tail_cap) {
                memcpy(c->tail, data + (n - c->tail_cap), c->tail_cap);
                c->tail_pos = 0;
                c->tail_len = c->tail_cap;
            } else {
                size_t first = c->tail_cap - c->tail_pos;
                if (first > n) first = n;
                memcpy(c->tail + c->tail_pos, data, first);
                if (n > first) memcpy(c->tail, data + first, n - first);
                c->tail_pos = (c->tail_pos + n) % c->tail_cap;
                c->tail_len += n;
                if (c->tail_len > c->tail_cap) c->tail_len = c->tail_cap;
            }
        }
    }
}

static uint8_t *capture_assemble(const capture_t *c, size_t *out_len) {
    if (!c->truncated) {
        *out_len = c->head_len;
        if (c->head_len == 0) return NULL;
        uint8_t *res = (uint8_t *)malloc(c->head_len);
        if (!res) { *out_len = 0; return NULL; }
        memcpy(res, c->head, c->head_len);
        return res;
    }

    static const char marker[] = "\n[... output omitted ...]\n";
    const size_t mlen = sizeof(marker) - 1;
    size_t half = c->max_bytes > mlen + 64 ? (c->max_bytes - mlen) / 2 : c->max_bytes;
    size_t htake = c->head_len < half ? c->head_len : half;
    htake = pshd_trim_head_safe(c->head, htake);

    size_t raw_t = c->tail_len < half ? c->tail_len : half;
    uint8_t *tlinear = NULL;
    size_t tskip = 0, ttake = 0;
    if (raw_t > 0 && c->tail && c->tail_cap > 0) {
        tlinear = (uint8_t *)malloc(raw_t);
        if (tlinear) {
            size_t start = (c->tail_pos + c->tail_cap - raw_t) % c->tail_cap;
            size_t first = c->tail_cap - start;
            if (first > raw_t) first = raw_t;
            memcpy(tlinear, c->tail + start, first);
            if (raw_t > first) memcpy(tlinear + first, c->tail, raw_t - first);
            tskip = pshd_trim_tail_safe(tlinear, raw_t);
            ttake = raw_t - tskip;
        }
    }

    size_t total = htake + mlen + ttake;
    uint8_t *res = (uint8_t *)malloc(total ? total : 1);
    if (!res) { free(tlinear); *out_len = 0; return NULL; }
    if (htake > 0) memcpy(res, c->head, htake);
    memcpy(res + htake, marker, mlen);
    if (ttake > 0 && tlinear) memcpy(res + htake + mlen, tlinear + tskip, ttake);
    free(tlinear);
    *out_len = total;
    return res;
}

/* --- Bidirectional child stream helpers --- */

#define PSHD_MAX_STREAM_DATA (PSHD_MAX_FRAME - 12u)

static int emit_stream_data_ex(job_t *j, uint32_t stream_idx, const uint8_t *data, size_t len, int allow_empty) {
    if ((len == 0 && !allow_empty) || j->silent_cancel || j->cancelled) return 0;
    if (!pshd_client_active(j->owner) || len > PSHD_MAX_STREAM_DATA) return -1;
    uint8_t hdr[12];
    pshd_put_u32(hdr + 0, j->id);
    pshd_put_u32(hdr + 4, stream_idx);
    pshd_put_u32(hdr + 8, (uint32_t)len);
    struct iovec iov[2];
    iov[0].iov_base = hdr;
    iov[0].iov_len  = sizeof(hdr);
    int n = 1;
    if (len > 0 && data) {
        iov[1].iov_base = (void *)data;
        iov[1].iov_len  = len;
        n = 2;
    }
    if (pshd_client_push_framev(j->owner, PSHD_MSG_STREAM_DATA, j->id, iov, n) < 0)
        return -1;
    size_t cost = len ? len : 1u;
    j->stream_credits = (cost >= j->stream_credits) ? 0 : (j->stream_credits - (uint32_t)cost);
    if (stream_idx == 0) j->out.total_bytes += (uint64_t)len;
    else j->err.total_bytes += (uint64_t)len;
    return 0;
}

static int emit_stream_data(job_t *j, uint32_t stream_idx, const uint8_t *data, size_t len) {
    return emit_stream_data_ex(j, stream_idx, data, len, 0);
}

static void flush_bidir_lines(job_t *j, line_buf_t *lb, uint32_t stream_idx, int force_flush) {
    if (j->cancelled || j->silent_cancel) {
        lb->len = 0;
        return;
    }
    size_t max_chunk = j->max_chunk;
    if (max_chunk == 0 || max_chunk > PSHD_MAX_STREAM_DATA) max_chunk = PSHD_MAX_STREAM_DATA;
    size_t off = 0;

    if (j->flags & PSHD_JOB_CONTENT_LENGTH) {
        while (off < lb->len && (j->stream_credits > 0 || force_flush)) {
            size_t rem = lb->len - off;
            uint8_t *cur = lb->buf + off;
            size_t hdr_total = 0, body_len = 0;
            int hr = pshd_parse_content_length_hdr(cur, rem, &hdr_total, &body_len);
            if (hr == 0) {
                break;
            }
            if (hr < 0 || body_len > max_chunk) {
                /* Skip malformed header line/block to avoid stalling */
                uint8_t *nl = (uint8_t *)memchr(cur, '\n', rem);
                if (nl) off += (size_t)(nl - cur) + 1u;
                else if (force_flush) off = lb->len;
                else break;
                continue;
            }
            if (rem < hdr_total + body_len) {
                break;
            }
            size_t cost = body_len ? body_len : 1u;
            if (!force_flush && cost > j->stream_credits) {
                break;
            }
            if (emit_stream_data_ex(j, stream_idx, cur + hdr_total, body_len, 1) < 0) break;
            off += hdr_total + body_len;
        }
    } else if (j->flags & PSHD_JOB_NUL_MODE) {
        while (off < lb->len && (j->stream_credits > 0 || force_flush)) {
            size_t rem = lb->len - off;
            uint8_t *cur = lb->buf + off;
            uint8_t *nul = (uint8_t *)memchr(cur, '\0', rem);
            if (nul) {
                size_t rec_len = (size_t)(nul - cur);
                if (rec_len <= max_chunk) {
                    size_t cost = rec_len ? rec_len : 1u;
                    if (!force_flush && cost > j->stream_credits) break;
                    if (emit_stream_data_ex(j, stream_idx, cur, rec_len, 1) < 0) break;
                    off += rec_len + 1u;
                } else {
                    size_t emit = max_chunk;
                    if (!force_flush && emit > j->stream_credits) emit = j->stream_credits;
                    if (emit == 0) break;
                    if (emit_stream_data_ex(j, stream_idx, cur, emit, 0) < 0) break;
                    off += emit;
                }
            } else if (force_flush || rem >= max_chunk) {
                size_t emit = rem > max_chunk ? max_chunk : rem;
                if (!force_flush && emit > j->stream_credits) emit = j->stream_credits;
                if (emit == 0) break;
                if (emit_stream_data_ex(j, stream_idx, cur, emit, 0) < 0) break;
                off += emit;
            } else {
                break;
            }
        }
    } else {
        while (off < lb->len && (j->stream_credits > 0 || force_flush)) {
            size_t rem = lb->len - off;
            uint8_t *cur = lb->buf + off;
            uint8_t *nl = (uint8_t *)memchr(cur, '\n', rem);
            size_t emit = 0;
            if (nl) emit = (size_t)(nl - cur) + 1;
            else if (force_flush || rem >= max_chunk) emit = rem;
            else break;

            int oversized = (!nl && rem >= max_chunk) || (emit > max_chunk);
            if (oversized) {
                if (emit > max_chunk) emit = max_chunk;
                if (!force_flush && emit > j->stream_credits) emit = j->stream_credits;
            } else if (!force_flush && emit > j->stream_credits) {
                break;
            }
            if (emit == 0) break;
            if (emit_stream_data(j, stream_idx, cur, emit) < 0) break;
            off += emit;
        }
    }

    if (off > 0) {
        if (off < lb->len) {
            memmove(lb->buf, lb->buf + off, lb->len - off);
            lb->len -= off;
        } else {
            lb->len = 0;
            if (lb->cap > 65536u) {
                free(lb->buf);
                lb->buf = NULL;
                lb->cap = 0;
            }
        }
    }
}

/* --- Subreaper orphan sweeping --- */

#if defined(__linux__)
static void sweep_check_child_pid(pid_t pid, pid_t pgrp, pid_t self_pg, int kill_all_non_detached) {
    int keep = 0;
    for (int i = 0; i < jobs_cap; i++) {
        job_t *j = jobs[i];
        if (!j || j->reaped) continue;
        if (j->pid == pid) {
            if (j->detached || !kill_all_non_detached) keep = 1;
            break;
        }
        if (j->detached && j->pid > 0 && pgrp == j->pid) {
            keep = 1;
            break;
        }
    }
    if (!keep) {
        if (pgrp > 1 && pgrp != self_pg) kill(-pgrp, SIGKILL);
        kill(pid, SIGKILL);
    }
}
#endif

static void sweep_orphan_children(int kill_all_non_detached) {
#if defined(__linux__)
    if (!(daemon_caps & PSHD_CAP_SUBREAPER)) return;
    pid_t self = getpid();
    pid_t self_pg = getpgrp();

    /* Fast path (Linux CONFIG_PROC_CHILDREN): 1 file read lists only direct +
     * subreaper-adopted children, avoiding a full /proc PID scan. */
    char cpath[64];
    snprintf(cpath, sizeof(cpath), "/proc/self/task/%d/children", (int)self);
    int cfd = open(cpath, O_RDONLY | O_CLOEXEC);
    if (cfd >= 0) {
        char cbuf[4096];
        ssize_t nr = read(cfd, cbuf, sizeof(cbuf) - 1);
        close(cfd);
        if (nr > 0) {
            cbuf[nr] = '\0';
            const char *p = cbuf;
            while (*p) {
                while (*p == ' ' || *p == '\t' || *p == '\n') p++;
                if (!*p) break;
                char *endp = NULL;
                long v = strtol(p, &endp, 10);
                if (endp == p) break;
                p = endp;
                if (v > 1 && (pid_t)v != self) {
                    pid_t pid = (pid_t)v;
                    pid_t pg = getpgid(pid);
                    sweep_check_child_pid(pid, pg > 0 ? pg : 0, self_pg, kill_all_non_detached);
                }
            }
        }
        return;
    }

    /* Fallback when CONFIG_PROC_CHILDREN is disabled: use openat + read +
     * lightweight integer parsing (zero fopen/FILE* allocations or sscanf). */
    DIR *d = opendir("/proc");
    if (!d) return;
    int proc_fd = dirfd(d);
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] < '1' || de->d_name[0] > '9') continue;
        char *ep = NULL;
        long pv = strtol(de->d_name, &ep, 10);
        if (!ep || *ep != '\0' || pv <= 1) continue;
        pid_t pid = (pid_t)pv;
        if (pid == self) continue;
        char spath[48];
        snprintf(spath, sizeof(spath), "%d/stat", (int)pid);
        int sfd = openat(proc_fd, spath, O_RDONLY | O_CLOEXEC);
        if (sfd < 0) continue;
        char buf[384];
        ssize_t nr = read(sfd, buf, sizeof(buf) - 1);
        close(sfd);
        if (nr <= 0) continue;
        buf[nr] = '\0';
        char *rp = strrchr(buf, ')');
        if (!rp || rp[1] != ' ' || !rp[2] || rp[3] != ' ') continue;
        const char *q = rp + 4;
        char *q2 = NULL;
        long ppid = strtol(q, &q2, 10);
        if (q2 == q || ppid != (long)self) continue;
        long pgrp = strtol(q2, NULL, 10);
        sweep_check_child_pid(pid, (pid_t)pgrp, self_pg, kill_all_non_detached);
    }
    closedir(d);
#else
    (void)kill_all_non_detached;
#endif
}

/* --- Job lifecycle --- */

static void record_trace(const job_t *j, uint32_t dflags) {
    trace_entry_t *e = &trace_ring[trace_head];
    e->id = j->id;
    snprintf(e->slot, sizeof(e->slot), "%.23s", j->slot_name);
    e->duration_ms = j->began_ms > 0 ? (pshd_now_ms() - j->began_ms) : 0;
    e->exit_code = (uint32_t)(j->timed_out ? 124 : (j->cancelled ? 130 : j->exit_code));
    e->flags = dflags;
    e->bytes = j->out.total_bytes + j->err.total_bytes;
    trace_head = (trace_head + 1) % TRACE_RING_SIZE;
    if (trace_count < TRACE_RING_SIZE) trace_count++;
}

static const uint8_t *capture_view(const capture_t *c, size_t *out_len, uint8_t **owned_out) {
    *owned_out = NULL;
    if (!c->truncated) {
        *out_len = c->head_len;
        return c->head_len ? c->head : NULL;
    }
    uint8_t *buf = capture_assemble(c, out_len);
    *owned_out = buf;
    return buf;
}

static void job_free(job_t *j) {
    if (!j) return;
    int slot = j->slot;
    if (slot >= 0 && slot < jobs_cap && jobs[slot] == j) {
        jobs[slot] = NULL;
        if (jobs_count > 0) jobs_count--;
    }
    if (j->pidfd >= 0) { pshd_io_del(j->pidfd); close(j->pidfd); j->pidfd = -1; }
    if (j->out_fd >= 0) { pshd_io_del(j->out_fd); close(j->out_fd); }
    if (j->err_fd >= 0) { pshd_io_del(j->err_fd); close(j->err_fd); }
    if (j->in_fd >= 0)  { pshd_io_del(j->in_fd);  close(j->in_fd); }
    if (j->out_file_fd >= 0) close(j->out_file_fd);
    if (j->stdin_memfd >= 0) { close(j->stdin_memfd); j->stdin_memfd = -1; }
    free(j->deferred_pl);
    free(j->out_line.buf);
    free(j->err_line.buf);
    pshd_bq_free(&j->stdin_q);
    capture_free(&j->out);
    capture_free(&j->err);
    pshd_vterm_free(j->vterm);
    j->vterm = NULL;
    free(j);
}

static int job_io_closed(const job_t *j) {
    return j->out_fd < 0 && j->err_fd < 0;
}

static void emit_job_done(job_t *j) {
    if (j->is_bidir && !j->silent_cancel) {
        flush_bidir_lines(j, &j->out_line, 0, 1);
        flush_bidir_lines(j, &j->err_line, 1, 1);
    }

    uint32_t dflags = 0;
    if (j->timed_out) dflags |= PSHD_DONE_TIMED_OUT;
    if (j->out.truncated) dflags |= PSHD_DONE_TRUNCATED;
    if (j->err.truncated) dflags |= PSHD_DONE_ERR_TRUNC;
    if (j->cancelled) dflags |= PSHD_DONE_CANCELLED;
    if (j->spawn_err) dflags |= PSHD_DONE_SPAWN_ERR;
    if (j->dep_failed) dflags |= PSHD_DONE_DEP_FAILED;

    int job_ok = (j->exit_code == 0 && !j->timed_out && !j->cancelled &&
                  !j->spawn_err && !j->dep_failed);
    record_job_outcome(j->id, j->owner, job_ok);
    record_trace(j, dflags);
    stat_completed++;
    if (j->timed_out) stat_timed_out++;

    if (!j->silent_cancel && pshd_client_active(j->owner)) {
        size_t olen = 0, elen = 0;
        uint8_t *o_owned = NULL, *e_owned = NULL;
        const uint8_t *obuf = (j->is_bidir || j->out_file_fd >= 0) ? NULL : capture_view(&j->out, &olen, &o_owned);
        const uint8_t *ebuf = j->is_bidir ? NULL : capture_view(&j->err, &elen, &e_owned);

        /* Ensure headers + payloads + 28-byte rusage trailer fit within PSHD_MAX_FRAME,
         * spilling large stdout payloads zero-copy via SCM_RIGHTS memfd when available. */
        size_t max_payloads = PSHD_MAX_FRAME - 56u;
        int out_memfd = -1;
        if (olen > max_payloads && obuf && pshd_has_cap(PSHD_CAP_MEMFD)) {
            out_memfd = pshd_create_memfd(obuf, olen);
            if (out_memfd >= 0) {
                dflags |= PSHD_DONE_MEMFD;
            }
        }
        if (out_memfd < 0) {
            if (olen > max_payloads) olen = max_payloads;
            if (elen > max_payloads - olen) elen = max_payloads - olen;
        } else {
            if (elen > max_payloads) elen = max_payloads;
        }

        uint8_t h1[24], h2[4], ru_buf[28];
        uint32_t code = (uint32_t)(j->timed_out ? 124 : (j->cancelled ? 130 : j->exit_code));
        pshd_put_u32(h1 + 0, j->id);
        pshd_put_u32(h1 + 4, code);
        pshd_put_u32(h1 + 8, dflags);
        pshd_put_u64(h1 + 12, j->out.total_bytes);
        pshd_put_u32(h1 + 20, (uint32_t)olen);
        pshd_put_u32(h2 + 0, (uint32_t)elen);

        pshd_put_u64(ru_buf + 0, j->utime_us);
        pshd_put_u64(ru_buf + 8, j->stime_us);
        pshd_put_u64(ru_buf + 16, j->maxrss_kb);
        pshd_put_u32(ru_buf + 24, j->duration_ms);

        struct iovec iov[5];
        int n = 0;
        iov[n].iov_base = h1; iov[n].iov_len = sizeof(h1); n++;
        if (out_memfd < 0 && olen > 0 && obuf) { iov[n].iov_base = (void *)obuf; iov[n].iov_len = olen; n++; }
        iov[n].iov_base = h2; iov[n].iov_len = sizeof(h2); n++;
        if (elen > 0 && ebuf) { iov[n].iov_base = (void *)ebuf; iov[n].iov_len = elen; n++; }
        iov[n].iov_base = ru_buf; iov[n].iov_len = sizeof(ru_buf); n++;
        pshd_client_push_framev_fd(j->owner, PSHD_MSG_DONE, j->id, iov, n, out_memfd);
        free(o_owned);
        free(e_owned);
    }
    job_free(j);
    if (!in_scheduler) schedule_waiting_jobs();
}

static void finish_silent_job(job_t *j) {
    if (!j) return;
    record_job_outcome(j->id, j->owner, 0);
    job_free(j);
    if (!in_scheduler) schedule_waiting_jobs();
}

static void schedule_waiting_jobs(void) {
    if (in_scheduler || jobs_count == 0) return;
    in_scheduler = 1;
    int progress = 1;
    while (progress) {
        progress = 0;
        /* Pick the lowest-id waiting job that is actionable (FIFO order) */
        job_t *best = NULL;
        int best_act = 0; /* -1 = dep fail cancel, 1 = ready to spawn */
        for (int i = 0; i < jobs_cap; i++) {
            job_t *j = jobs[i];
            if (!j || !j->waiting || j->debouncing) continue;
            int dst = job_deps_status(j);
            if (dst == 0) continue;
            int act = 0;
            if (dst < 0) {
                act = -1;
            } else {
                if (j->pool_name[0]) {
                    uint32_t lim = pool_set_or_get_limit(j->owner, j->pool_name, 0);
                    if (pool_running_count(j->owner, j->pool_name) >= lim) continue;
                }
                act = 1;
            }
            if (!best || j->id < best->id) {
                best = j;
                best_act = act;
            }
        }
        if (!best) break;
        progress = 1;
        best->waiting = 0;
        if (best_act < 0) {
            stat_cancelled++;
            best->cancelled = 1;
            best->dep_failed = 1;
            best->exit_code = 130;
            emit_job_done(best);
        } else {
            uint8_t *dpl = best->deferred_pl;
            uint32_t dplen = best->deferred_plen;
            best->deferred_pl = NULL;
            best->deferred_plen = 0;
            pshd_submit_spec_t sp;
            if (!dpl || pshd_parse_submit(dpl, dplen, &sp) < 0 ||
                spawn_job_from_spec(best, &sp) < 0) {
                free(dpl);
                best->spawn_err = 1;
                best->exit_code = 127;
                emit_job_done(best);
            } else {
                free(dpl);
            }
        }
    }
    in_scheduler = 0;
}

static void maybe_emit_progress(job_t *j, int64_t now) {
    if (j->is_bidir || j->out_file_fd >= 0 || !(j->flags & PSHD_JOB_STREAM_PROGRESS) || j->cancelled || j->reaped) return;
    if (j->progress_credits == 0) return;
    if (j->out.total_bytes == j->last_progress_bytes) return;
    if (now - j->last_progress_ms < 50) return;

    size_t slen = 0;
    uint8_t *s_owned = NULL;
    const uint8_t *sbuf = capture_view(&j->out, &slen, &s_owned);
    if (slen > j->progress_credits) slen = pshd_trim_head_safe(sbuf, j->progress_credits);
    uint8_t hdr[20];
    pshd_put_u32(hdr + 0, j->id);
    pshd_put_u32(hdr + 4, j->out.truncated ? PSHD_DONE_TRUNCATED : 0u);
    pshd_put_u64(hdr + 8, j->out.total_bytes);
    pshd_put_u32(hdr + 16, (uint32_t)slen);
    struct iovec iov[2];
    iov[0].iov_base = hdr; iov[0].iov_len = sizeof(hdr);
    int n = 1;
    if (slen > 0 && sbuf) { iov[1].iov_base = (void *)sbuf; iov[1].iov_len = slen; n = 2; }
    if (pshd_client_push_framev(j->owner, PSHD_MSG_PROGRESS, j->id, iov, n) == 0) {
        j->progress_credits = (slen >= j->progress_credits) ? 0 : (j->progress_credits - (uint32_t)slen);
        j->last_progress_ms = now;
        j->last_progress_bytes = j->out.total_bytes;
    }
    free(s_owned);
}

static void cancel_job(job_t *j, int graceful, int silent) {
    if (!j) return;
    if (silent) j->silent_cancel = 1;
    if (j->debouncing || j->waiting) {
        j->debouncing = 0;
        j->waiting = 0;
        stat_cancelled++;
        j->cancelled = 1;
        j->exit_code = 130;
        if (j->silent_cancel) finish_silent_job(j);
        else emit_job_done(j);
        return;
    }
    if (!j->cancelled) stat_cancelled++;
    j->cancelled = 1;
    if (j->pid > 0 && !j->reaped) {
        if (graceful && !j->terminating) {
            j->terminating = 1;
            kill(-j->pid, SIGTERM);
            j->kill_at_ms = pshd_now_ms() + (int64_t)j->grace_ms;
            job_sync_io(j);
            return;
        }
        kill(-j->pid, SIGKILL);
    }
    pshd_bq_free(&j->stdin_q);
    j->stdin_eof_pending = 0;
    if (j->in_fd >= 0) { pshd_io_del(j->in_fd); close(j->in_fd); j->in_fd = -1; }
    if (j->silent_cancel) {
        if (j->out_fd >= 0) { pshd_io_del(j->out_fd); close(j->out_fd); j->out_fd = -1; }
        if (j->err_fd >= 0) { pshd_io_del(j->err_fd); close(j->err_fd); j->err_fd = -1; }
        if (j->reaped) finish_silent_job(j);
    } else if (j->reaped && job_io_closed(j)) {
        emit_job_done(j);
    } else {
        job_sync_io(j);
    }
    sweep_orphan_children(0);
}

#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
static char **build_child_envp(char **env_strs, uint32_t env_count, int clean_env, int *out_owned) {
    if (!clean_env && env_count == 0) {
        *out_owned = 0;
        return environ;
    }
    size_t base_n = 0;
    if (!clean_env && environ) {
        while (environ[base_n]) base_n++;
    }
    char **envp = (char **)malloc((base_n + env_count + 1u) * sizeof(char *));
    if (!envp) { *out_owned = 0; return NULL; }
    for (size_t i = 0; i < base_n; i++) envp[i] = environ[i];
    size_t n = base_n;

    for (uint32_t i = 0; i < env_count; i++) {
        char *delta = env_strs[i];
        char *eq = strchr(delta, '=');
        size_t klen = eq ? (size_t)(eq - delta) : strlen(delta);
        if (klen == 0) continue;
        size_t found = n;
        for (size_t k = 0; k < n; k++) {
            if (strncmp(envp[k], delta, klen) == 0 && envp[k][klen] == '=') {
                found = k;
                break;
            }
        }
        if (eq) {
            if (found < n) envp[found] = delta;
            else envp[n++] = delta;
        } else if (found < n) {
            envp[found] = envp[--n];
        }
    }
    envp[n] = NULL;
    *out_owned = 1;
    return envp;
}

static char *resolve_exec_path(const char *cmd, char **envp, const char *cwd,
                               int *out_owned, int *out_errno) {
    *out_owned = 0;
    *out_errno = 0;
    if (!cmd || !cmd[0]) {
        *out_errno = ENOENT;
        return NULL;
    }
    if (strchr(cmd, '/') != NULL) {
        return (char *)cmd;
    }
    const char *path = NULL;
    if (envp) {
        for (size_t i = 0; envp[i]; i++) {
            if (strncmp(envp[i], "PATH=", 5) == 0) {
                path = envp[i] + 5;
                break;
            }
        }
    }
    if (!path) path = "/bin:/usr/bin";
    size_t cmdlen = strlen(cmd);
    size_t cwdlen = (cwd && cwd[0]) ? strlen(cwd) : 0;
    int saw_eacces = 0;

    const char *p = path;
    for (;;) {
        const char *colon = strchr(p, ':');
        size_t seglen = colon ? (size_t)(colon - p) : strlen(p);
        size_t dirlen = seglen;
        int need_cwd = 0;
        if (seglen == 0) {
            dirlen = cwdlen ? cwdlen : 1u;
        } else if (p[0] != '/' && cwdlen > 0) {
            need_cwd = 1;
        }
        size_t cand_len = (need_cwd ? cwdlen + 1u : 0u) + dirlen + 1u + cmdlen;
        char *cand = (char *)malloc(cand_len + 1u);
        if (!cand) { *out_errno = ENOMEM; return NULL; }
        size_t pos = 0;
        if (need_cwd) {
            memcpy(cand + pos, cwd, cwdlen); pos += cwdlen;
            cand[pos++] = '/';
        }
        if (seglen == 0) {
            if (cwdlen) { memcpy(cand + pos, cwd, cwdlen); pos += cwdlen; }
            else cand[pos++] = '.';
        } else {
            memcpy(cand + pos, p, seglen); pos += seglen;
        }
        if (pos > 0 && cand[pos - 1] != '/') cand[pos++] = '/';
        memcpy(cand + pos, cmd, cmdlen); pos += cmdlen;
        cand[pos] = '\0';

        struct stat st;
        if (stat(cand, &st) == 0 && !S_ISDIR(st.st_mode)) {
            if (access(cand, X_OK) == 0) {
                *out_owned = 1;
                return cand;
            }
            if (errno == EACCES) saw_eacces = 1;
        }
        free(cand);
        if (!colon) break;
        p = colon + 1;
    }
    *out_errno = saw_eacces ? EACCES : ENOENT;
    return NULL;
}

typedef struct {
    int use_pty;
    int use_in;
    int sep_err;
    int detached;
    int pty_m;
    int pty_s;
    int out_p[2];
    int err_p[2];
    int in_p[2];
    int stdin_file_fd;
    int devnull_fd;
    uint64_t rlimit_fsize;
    const char *cwd;
    const char *exec_path;
    int resolve_errno;
    uint32_t argc;
    char **argv;
    char **envp;
    volatile int child_errno;
} vfork_ctx_t;

static int vfork_child_fn(void *arg) {
    vfork_ctx_t *ctx = (vfork_ctx_t *)arg;

    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
    struct sigaction dsa;
    memset(&dsa, 0, sizeof(dsa));
    dsa.sa_handler = SIG_DFL;
    sigaction(SIGCHLD, &dsa, NULL);
    sigaction(SIGPIPE, &dsa, NULL);
    sigaction(SIGINT, &dsa, NULL);
    sigaction(SIGTERM, &dsa, NULL);
    sigaction(SIGHUP, &dsa, NULL);

    setsid();
#ifdef PR_SET_PDEATHSIG
    if (!ctx->detached) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
    }
#endif

    if (ctx->use_pty) {
        ioctl(ctx->pty_s, TIOCSCTTY, 0);
        dup2(ctx->pty_s, 0);
        dup2(ctx->pty_s, 1);
        dup2(ctx->pty_s, 2);
        if (ctx->pty_s > 2) close(ctx->pty_s);
        close(ctx->pty_m);
    } else {
        if (ctx->stdin_file_fd >= 0) {
            dup2(ctx->stdin_file_fd, 0);
            if (ctx->stdin_file_fd == 0) fcntl(0, F_SETFD, 0);
        } else if (ctx->use_in) {
            dup2(ctx->in_p[0], 0);
            close(ctx->in_p[0]);
            close(ctx->in_p[1]);
        } else if (ctx->devnull_fd >= 0) {
            dup2(ctx->devnull_fd, 0);
            if (ctx->devnull_fd == 0) fcntl(0, F_SETFD, 0);
        }
        dup2(ctx->out_p[1], 1);
        if (ctx->sep_err) {
            dup2(ctx->err_p[1], 2);
            close(ctx->err_p[0]);
            close(ctx->err_p[1]);
        } else {
            dup2(ctx->out_p[1], 2);
        }
        close(ctx->out_p[0]);
        close(ctx->out_p[1]);
    }

    if (ctx->rlimit_fsize > 0) {
        struct rlimit rl;
        rl.rlim_cur = (rlim_t)ctx->rlimit_fsize;
        rl.rlim_max = (rlim_t)ctx->rlimit_fsize;
        setrlimit(RLIMIT_FSIZE, &rl);
    }

    if (ctx->cwd && chdir(ctx->cwd) < 0) {
        ctx->child_errno = errno;
        _exit(125);
    }

    if (!ctx->exec_path) {
        int e = ctx->resolve_errno ? ctx->resolve_errno : ENOENT;
        ctx->child_errno = e;
        _exit(e == ENOENT ? 127 : 126);
    }

    execve(ctx->exec_path, ctx->argv, ctx->envp);
    int e = errno;
    if (e == ENOEXEC) {
        char *sh_argv[PSHD_MAX_ARGC + 2];
        sh_argv[0] = (char *)"/bin/sh";
        sh_argv[1] = (char *)ctx->exec_path;
        for (uint32_t i = 1; i <= ctx->argc; i++) sh_argv[i + 1] = ctx->argv[i];
        execve("/bin/sh", sh_argv, ctx->envp);
        e = errno;
    }
    ctx->child_errno = e;
    _exit(e == ENOENT ? 127 : 126);
    return 127;
}
#endif

static int spawn_job_from_spec(job_t *j, const pshd_submit_spec_t *sp) {
    char *cwd = NULL;
    char *env_strs[PSHD_MAX_ENV_DELTAS];
    char *argv[PSHD_MAX_ARGC + 1];
    memset(env_strs, 0, sizeof(env_strs));
    memset(argv, 0, sizeof(argv));

    if (sp->cwd_len > 0) {
        cwd = (char *)malloc(sp->cwd_len + 1);
        if (!cwd) goto fail_alloc;
        memcpy(cwd, sp->cwd, sp->cwd_len);
        cwd[sp->cwd_len] = '\0';
    }
    for (uint32_t i = 0; i < sp->env_count; i++) {
        env_strs[i] = (char *)malloc(sp->env_lens[i] + 1);
        if (!env_strs[i]) goto fail_alloc;
        memcpy(env_strs[i], sp->env_ptrs[i], sp->env_lens[i]);
        env_strs[i][sp->env_lens[i]] = '\0';
    }
    for (uint32_t i = 0; i < sp->argc; i++) {
        argv[i] = (char *)malloc(sp->argv_lens[i] + 1);
        if (!argv[i]) goto fail_alloc;
        memcpy(argv[i], sp->argv_ptrs[i], sp->argv_lens[i]);
        argv[i][sp->argv_lens[i]] = '\0';
    }

    int use_pty = (sp->flags & PSHD_JOB_PTY) != 0;
    int bidir   = (sp->flags & PSHD_JOB_STREAM_BIDIR) != 0;
    int sep_err = (sp->flags & PSHD_JOB_SEPARATE_STDERR) != 0 && !use_pty;
    int has_stdin_memfd = ((sp->flags & PSHD_JOB_STDIN_MEMFD) != 0 && j->stdin_memfd >= 0 && !use_pty);
    int has_stdin_file  = (sp->stdin_file_len > 0) && !use_pty && !has_stdin_memfd;
    int has_stdin_data  = (sp->stdin_data_len > 0) && !use_pty && !has_stdin_file && !has_stdin_memfd;
    int use_in  = (((sp->flags & PSHD_JOB_STDIN_PIPE) != 0 || bidir || has_stdin_data) &&
                   !use_pty && !has_stdin_file && !has_stdin_memfd);

    int out_p[2] = {-1, -1}, err_p[2] = {-1, -1}, in_p[2] = {-1, -1};
    int pty_m = -1, pty_s = -1;
    int ofd = -1, ifd = -1;

    if (sp->out_file_len > 0 && !use_pty && !bidir) {
        char *ofp = (char *)malloc(sp->out_file_len + 1);
        if (!ofp) goto fail_fds;
        memcpy(ofp, sp->out_file, sp->out_file_len);
        ofp[sp->out_file_len] = '\0';
        ofd = open(ofp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        free(ofp);
        if (ofd < 0) goto fail_fds;
    }

    if (has_stdin_memfd) {
        ifd = j->stdin_memfd;
        j->stdin_memfd = -1;
        lseek(ifd, 0, SEEK_SET);
    } else if (has_stdin_file) {
        char *ifp = (char *)malloc(sp->stdin_file_len + 1);
        if (!ifp) goto fail_fds;
        memcpy(ifp, sp->stdin_file, sp->stdin_file_len);
        ifp[sp->stdin_file_len] = '\0';
        ifd = open(ifp, O_RDONLY | O_CLOEXEC);
        free(ifp);
        if (ifd < 0) goto fail_fds;
    }

    if (use_pty) {
        struct winsize ws;
        memset(&ws, 0, sizeof(ws));
        ws.ws_row = sp->pty_rows ? sp->pty_rows : 24;
        ws.ws_col = sp->pty_cols ? sp->pty_cols : 80;
        if (openpty(&pty_m, &pty_s, NULL, NULL, &ws) < 0) goto fail_fds;
        pshd_set_cloexec(pty_m); pshd_set_nonblock(pty_m);
        pshd_set_cloexec(pty_s);
    } else {
#if defined(__linux__)
        if (pipe2(out_p, O_CLOEXEC) < 0) goto fail_fds;
        pshd_set_nonblock(out_p[0]);
        if (sep_err) {
            if (pipe2(err_p, O_CLOEXEC) < 0) goto fail_fds;
            pshd_set_nonblock(err_p[0]);
        }
        if (use_in) {
            if (pipe2(in_p, O_CLOEXEC) < 0) goto fail_fds;
            pshd_set_nonblock(in_p[1]);
        }
#else
        if (pipe(out_p) < 0) goto fail_fds;
        pshd_set_cloexec(out_p[0]); pshd_set_nonblock(out_p[0]);
        pshd_set_cloexec(out_p[1]);
        if (sep_err) {
            if (pipe(err_p) < 0) goto fail_fds;
            pshd_set_cloexec(err_p[0]); pshd_set_nonblock(err_p[0]);
            pshd_set_cloexec(err_p[1]);
        }
        if (use_in) {
            if (pipe(in_p) < 0) goto fail_fds;
            pshd_set_cloexec(in_p[0]);
            pshd_set_cloexec(in_p[1]); pshd_set_nonblock(in_p[1]);
        }
#endif
    }

    pid_t pid = -1;
    int child_errno = 0;
    int need_sandbox = pshd_sandbox_needed(sp);
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
    if (!need_sandbox && !vfork_stack) {
        vfork_stack = (uint8_t *)malloc(VFORK_STACK_SIZE);
    }
    if (!need_sandbox && vfork_stack) {
        int env_owned = 0, path_owned = 0, resolve_errno = 0;
        int clean_env = (sp->flags & PSHD_JOB_CLEAN_ENV) != 0;
        char **child_envp = build_child_envp(env_strs, sp->env_count, clean_env, &env_owned);
        if (!child_envp && (sp->env_count > 0 || clean_env)) goto fail_fds;
        char *exec_path = resolve_exec_path(argv[0], child_envp, cwd, &path_owned, &resolve_errno);

        vfork_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.use_pty = use_pty;
        ctx.use_in = use_in;
        ctx.sep_err = sep_err;
        ctx.detached = (sp->flags & PSHD_JOB_DETACHED) != 0;
        ctx.pty_m = pty_m;
        ctx.pty_s = pty_s;
        ctx.out_p[0] = out_p[0]; ctx.out_p[1] = out_p[1];
        ctx.err_p[0] = err_p[0]; ctx.err_p[1] = err_p[1];
        ctx.in_p[0]  = in_p[0];  ctx.in_p[1]  = in_p[1];
        ctx.stdin_file_fd = ifd;
        ctx.devnull_fd = devnull_fd;
        ctx.rlimit_fsize = sp->rlimit_fsize;
        ctx.cwd = cwd;
        ctx.exec_path = exec_path;
        ctx.resolve_errno = resolve_errno;
        ctx.argc = sp->argc;
        ctx.argv = argv;
        ctx.envp = child_envp;
        ctx.child_errno = 0;

        /* Align top of downward-growing stack to 16 bytes */
        void *stack_top = (void *)(((uintptr_t)(vfork_stack + VFORK_STACK_SIZE)) & ~(uintptr_t)15u);
        pid = clone(vfork_child_fn, stack_top, CLONE_VM | CLONE_VFORK | SIGCHLD, &ctx);
        child_errno = ctx.child_errno;
        if (path_owned) free(exec_path);
        if (env_owned) free(child_envp);
        if (pid < 0 && errno != ENOSYS && errno != EPERM) goto fail_fds;
    }
#endif

    if (pid < 0) {
        int exec_err_p[2] = {-1, -1};
#if defined(__linux__)
        if (pipe2(exec_err_p, O_CLOEXEC) < 0) goto fail_fds;
#else
        if (pipe(exec_err_p) < 0) goto fail_fds;
        pshd_set_cloexec(exec_err_p[0]);
        pshd_set_cloexec(exec_err_p[1]);
#endif
        pid = fork();
        if (pid < 0) {
            close(exec_err_p[0]); close(exec_err_p[1]);
            goto fail_fds;
        }
        if (pid == 0) {
            sigset_t empty;
            sigemptyset(&empty);
            sigprocmask(SIG_SETMASK, &empty, NULL);
            signal(SIGCHLD, SIG_DFL);
            signal(SIGPIPE, SIG_DFL);
            signal(SIGINT, SIG_DFL);
            signal(SIGTERM, SIG_DFL);
            signal(SIGHUP, SIG_DFL);

            setsid();
#ifdef PR_SET_PDEATHSIG
            if (!(sp->flags & PSHD_JOB_DETACHED)) {
                prctl(PR_SET_PDEATHSIG, SIGKILL);
            }
#endif
            if (use_pty) {
                ioctl(pty_s, TIOCSCTTY, 0);
                dup2(pty_s, 0); dup2(pty_s, 1); dup2(pty_s, 2);
                if (pty_s > 2) close(pty_s);
                close(pty_m);
            } else {
                if (ifd >= 0) {
                    dup2(ifd, 0);
                    if (ifd == 0) fcntl(0, F_SETFD, 0);
                } else if (use_in) {
                    dup2(in_p[0], 0);
                    close(in_p[0]); close(in_p[1]);
                } else if (devnull_fd >= 0) {
                    dup2(devnull_fd, 0);
                } else {
                    int dn = open("/dev/null", O_RDONLY);
                    if (dn >= 0) { dup2(dn, 0); if (dn > 2) close(dn); }
                }
                dup2(out_p[1], 1);
                if (sep_err) {
                    dup2(err_p[1], 2);
                    close(err_p[0]); close(err_p[1]);
                } else {
                    dup2(out_p[1], 2);
                }
                close(out_p[0]); close(out_p[1]);
            }
            close(exec_err_p[0]);

            if (sp->flags & PSHD_JOB_CLEAN_ENV) {
                static char *empty_env[1] = { NULL };
                environ = empty_env;
            }
            for (uint32_t i = 0; i < sp->env_count; i++) {
                char *eq = strchr(env_strs[i], '=');
                if (eq) { *eq = '\0'; setenv(env_strs[i], eq + 1, 1); }
                else { unsetenv(env_strs[i]); }
            }

            if (sp->rlimit_fsize > 0) {
                struct rlimit rl;
                rl.rlim_cur = (rlim_t)sp->rlimit_fsize;
                rl.rlim_max = (rlim_t)sp->rlimit_fsize;
                setrlimit(RLIMIT_FSIZE, &rl);
            }

            if (cwd && chdir(cwd) < 0) {
                int e = errno;
                ssize_t w = write(exec_err_p[1], &e, sizeof(e));
                (void)w;
                _exit(125);
            }

            if (need_sandbox && pshd_sandbox_apply(sp) < 0) {
                int e = errno;
                ssize_t w = write(exec_err_p[1], &e, sizeof(e));
                (void)w;
                _exit(125);
            }

            execvp(argv[0], argv);
            int e = errno;
            ssize_t w = write(exec_err_p[1], &e, sizeof(e));
            (void)w;
            _exit(e == ENOENT ? 127 : 126);
        }
        close(exec_err_p[1]);
        int ce = 0;
        ssize_t er = read(exec_err_p[0], &ce, sizeof(ce));
        close(exec_err_p[0]);
        if (er == (ssize_t)sizeof(ce)) child_errno = ce;
    }

    if (ifd >= 0) { close(ifd); ifd = -1; }
    if (use_pty) {
        close(pty_s);
        j->out_fd = pty_m;
        j->is_pty = 1;
        if (sp->flags & PSHD_JOB_VTERM) {
            j->vterm = pshd_vterm_new(sp->pty_rows ? sp->pty_rows : 24,
                                      sp->pty_cols ? sp->pty_cols : 80);
        }
    } else {
        close(out_p[1]);
        j->out_fd = out_p[0];
        if (sep_err) { close(err_p[1]); j->err_fd = err_p[0]; }
        if (use_in)  { close(in_p[0]);  j->in_fd  = in_p[1]; }
    }

    if (child_errno != 0) j->spawn_err = 1;

    j->pid = pid;
#if defined(__linux__) && defined(SYS_pidfd_open)
    if (daemon_caps & PSHD_CAP_PIDFD) {
        int pfd = (int)syscall(SYS_pidfd_open, pid, 0u);
        if (pfd >= 0) {
            pshd_set_cloexec(pfd);
            pshd_set_nonblock(pfd);
            j->pidfd = pfd;
            pshd_io_set(pfd, PSHD_IO_IN, PSHD_IO_JOB_PIDFD, (uint32_t)j->slot);
        }
    }
#endif
    j->out_file_fd = ofd;
    j->is_bidir = bidir;
    j->debouncing = 0;
    j->began_ms = pshd_now_ms();
    j->grace_ms = sp->grace_ms;
    j->detached = (sp->flags & PSHD_JOB_DETACHED) != 0;
    j->deadline_ms = sp->timeout_ms > 0 ? j->began_ms + (int64_t)sp->timeout_ms : 0;
    j->max_chunk = sp->max_bytes;
    if (bidir) {
        j->stream_credits = sp->max_bytes;
    } else if (sp->flags & PSHD_JOB_STREAM_PROGRESS) {
        j->progress_credits = sp->max_bytes;
    }

    for (uint32_t i = 0; i < sp->env_count; i++) free(env_strs[i]);
    for (uint32_t i = 0; i < sp->argc; i++) free(argv[i]);
    free(cwd);
    if (has_stdin_data && j->in_fd >= 0) {
        if (pshd_bq_push(&j->stdin_q, sp->stdin_data, sp->stdin_data_len, PSHD_STDINQ_LIMIT) == 0) {
            if (!(sp->flags & PSHD_JOB_STDIN_PIPE) && !bidir)
                j->stdin_eof_pending = 1;
            job_flush_stdin(j);
        }
    }
    job_sync_io(j);
    return 0;

fail_fds:
    if (ifd >= 0) close(ifd);
    if (ofd >= 0) close(ofd);
    if (pty_m >= 0) close(pty_m);
    if (pty_s >= 0) close(pty_s);
    if (out_p[0] >= 0) close(out_p[0]);
    if (out_p[1] >= 0) close(out_p[1]);
    if (err_p[0] >= 0) close(err_p[0]);
    if (err_p[1] >= 0) close(err_p[1]);
    if (in_p[0] >= 0) close(in_p[0]);
    if (in_p[1] >= 0) close(in_p[1]);
fail_alloc:
    for (uint32_t i = 0; i < sp->env_count; i++) free(env_strs[i]);
    for (uint32_t i = 0; i < sp->argc; i++) free(argv[i]);
    free(cwd);
    return -1;
}

static void finish_reaped_job(job_t *matched, int st, const struct rusage *ru) {
    if (matched->pidfd >= 0) {
        pshd_io_del(matched->pidfd);
        close(matched->pidfd);
        matched->pidfd = -1;
    }
    matched->reaped = 1;
    if (WIFEXITED(st)) matched->exit_code = WEXITSTATUS(st);
    else if (WIFSIGNALED(st)) matched->exit_code = 128 + WTERMSIG(st);
    else matched->exit_code = 1;
    if (ru) {
        matched->utime_us = (uint64_t)ru->ru_utime.tv_sec * 1000000ULL + (uint64_t)ru->ru_utime.tv_usec;
        matched->stime_us = (uint64_t)ru->ru_stime.tv_sec * 1000000ULL + (uint64_t)ru->ru_stime.tv_usec;
#if defined(__APPLE__)
        matched->maxrss_kb = (uint64_t)ru->ru_maxrss / 1024ULL;
#else
        matched->maxrss_kb = (uint64_t)ru->ru_maxrss;
#endif
    }
    int64_t elapsed = matched->began_ms > 0 ? (pshd_now_ms() - matched->began_ms) : 0;
    matched->duration_ms = elapsed > 0 ? (uint32_t)elapsed : 0u;
    pshd_bq_free(&matched->stdin_q);
    matched->stdin_eof_pending = 0;
    if (matched->in_fd >= 0) { pshd_io_del(matched->in_fd); close(matched->in_fd); matched->in_fd = -1; }
    if (job_io_closed(matched)) {
        if (matched->silent_cancel) finish_silent_job(matched);
        else emit_job_done(matched);
    }
}

static void reap_job_by_pidfd(job_t *j) {
    if (!j || j->reaped || j->pid <= 0) return;
    if (!j->detached) {
        kill(-j->pid, SIGKILL);
    }
    int st = 0;
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    pid_t r = wait4(j->pid, &st, WNOHANG, &ru);
    if (r == j->pid) {
        finish_reaped_job(j, st, &ru);
    } else if (r < 0 && errno == ECHILD) {
        if (j->pidfd >= 0) { pshd_io_del(j->pidfd); close(j->pidfd); j->pidfd = -1; }
    }
}

static void drain_sigchld_and_reap(void) {
    char drain[64];
    while (read(sigchld_pipe[0], drain, sizeof(drain)) > 0) {}

    for (;;) {
        siginfo_t si;
        memset(&si, 0, sizeof(si));
        if (waitid(P_ALL, 0, &si, WEXITED | WNOHANG | WNOWAIT) < 0 || si.si_pid <= 0) break;
        pid_t pid = si.si_pid;
        job_t *matched = NULL;
        for (int i = 0; i < jobs_cap; i++) {
            if (jobs[i] && !jobs[i]->debouncing && !jobs[i]->waiting && jobs[i]->pid == pid) {
                matched = jobs[i];
                break;
            }
        }
        if (matched && !matched->detached) {
            kill(-pid, SIGKILL);
        }
        int st = 0;
        struct rusage ru;
        memset(&ru, 0, sizeof(ru));
        if (wait4(pid, &st, WNOHANG, &ru) <= 0) break;

        if (matched) {
            finish_reaped_job(matched, st, &ru);
        }
    }
}

static job_t *find_owned_job(int ci, uint32_t jid) {
    for (int i = 0; i < jobs_cap; i++) {
        if (jobs[i] && jobs[i]->id == jid && jobs[i]->owner == ci) return jobs[i];
    }
    return NULL;
}

static void close_client(int ci) {
    if (!pshd_client_active(ci)) return;
    client_t *cl = clients[ci];
    clients[ci] = NULL;
    for (int i = 0; i < jobs_cap; i++) {
        if (jobs[i] && jobs[i]->owner == ci) {
            if (!jobs[i]->detached) cancel_job(jobs[i], 0, 1);
            else jobs[i]->owner = -1;
        }
    }
    pshd_sock_close_client(ci);
    pshd_http_close_client(ci);
    pshd_tw_close_client(ci);
    pshd_bus_close_client(ci);
    pool_clear_client(ci);
    if (cl->inf.pending_fd >= 0) close(cl->inf.pending_fd);
    for (int i = 0; i < cl->out_fds_count; i++) {
        if (cl->out_fds[i].fd >= 0) close(cl->out_fds[i].fd);
    }
    cl->out_fds_count = 0;
    free(cl->inf.pl);
    free(cl->rbuf);
    pshd_bq_free(&cl->outq);
    if (cl->fd >= 0) { pshd_io_del(cl->fd); close(cl->fd); }
    free(cl);
}

static void handle_submit(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen, int passed_fd) {
    pshd_submit_spec_t sp;
    if (pshd_parse_submit(pl, plen, &sp) < 0) {
        if (passed_fd >= 0) close(passed_fd);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid submit payload", 22);
        return;
    }
    if ((sp.flags & PSHD_JOB_STDIN_MEMFD) && passed_fd < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "missing stdin memfd", 19);
        return;
    }
    if (!(sp.flags & PSHD_JOB_STDIN_MEMFD) && passed_fd >= 0) {
        close(passed_fd);
        passed_fd = -1;
    }

    if (sp.slot_len > 0) {
        for (int i = 0; i < jobs_cap; i++) {
            job_t *e = jobs[i];
            if (e && e->owner == ci && !e->cancelled &&
                strlen(e->slot_name) == sp.slot_len &&
                memcmp(e->slot_name, sp.slot, sp.slot_len) == 0) {
                cancel_job(e, 0, 1);
            }
        }
    }

    int idx = alloc_job_slot();
    if (idx < 0) {
        if (passed_fd >= 0) close(passed_fd);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "job table full", 14);
        return;
    }

    job_t *j = (job_t *)calloc(1, sizeof(*j));
    if (!j) {
        if (passed_fd >= 0) close(passed_fd);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "out of memory", 13);
        return;
    }
    j->slot = idx;
    j->owner = ci;
    j->id = pshd_alloc_id();
    j->flags = sp.flags;
    j->pidfd  = -1;
    j->out_fd = -1;
    j->err_fd = -1;
    j->in_fd  = -1;
    j->out_file_fd = -1;
    j->stdin_memfd = passed_fd;
    jobs[idx] = j;
    jobs_count++;
    if (sp.slot_len > 0) {
        memcpy(j->slot_name, sp.slot, sp.slot_len);
        j->slot_name[sp.slot_len] = '\0';
    }
    if (sp.pool_len > 0) {
        memcpy(j->pool_name, sp.pool, sp.pool_len);
        j->pool_name[sp.pool_len] = '\0';
        j->pool_limit = pool_set_or_get_limit(ci, j->pool_name, sp.pool_limit);
    }
    j->dep_count = sp.dep_count;
    for (uint32_t d = 0; d < sp.dep_count; d++) j->deps[d] = sp.deps[d];

    if (!(sp.flags & PSHD_JOB_STREAM_BIDIR)) {
        int spill = (sp.flags & PSHD_JOB_SPILL_FULL) != 0;
        capture_init(&j->out, sp.max_bytes, spill);
        if ((sp.flags & PSHD_JOB_SEPARATE_STDERR) && !(sp.flags & PSHD_JOB_PTY)) {
            capture_init(&j->err, sp.max_bytes, spill);
        } else {
            j->err.spill_fd = -1;
        }
    } else {
        j->out.spill_fd = -1;
        j->err.spill_fd = -1;
    }

    int trigger_sched = 0;
    if (sp.debounce_ms > 0) {
        j->deferred_pl = (uint8_t *)malloc(plen);
        if (!j->deferred_pl) {
            job_free(j);
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "out of memory", 13);
            return;
        }
        memcpy(j->deferred_pl, pl, plen);
        j->deferred_plen = plen;
        j->debouncing = 1;
        j->spawn_at_ms = pshd_now_ms() + (int64_t)sp.debounce_ms;
    } else if (j->dep_count > 0 || j->pool_name[0]) {
        int dst = job_deps_status(j);
        int pool_ok = (!j->pool_name[0] ||
                       pool_running_count(ci, j->pool_name) < j->pool_limit);
        if (dst == 1 && pool_ok) {
            if (spawn_job_from_spec(j, &sp) < 0) {
                job_free(j);
                pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "spawn failed", 12);
                return;
            }
        } else {
            j->deferred_pl = (uint8_t *)malloc(plen);
            if (!j->deferred_pl) {
                job_free(j);
                pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "out of memory", 13);
                return;
            }
            memcpy(j->deferred_pl, pl, plen);
            j->deferred_plen = plen;
            j->waiting = 1;
            if (dst < 0) trigger_sched = 1;
        }
    } else {
        if (spawn_job_from_spec(j, &sp) < 0) {
            job_free(j);
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "spawn failed", 12);
            return;
        }
    }

    stat_submitted++;
    uint8_t ack[4];
    pshd_put_u32(ack, j->id);
    pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);
    if (trigger_sched) schedule_waiting_jobs();
}

static void handle_add_client(int ci, uint32_t req_id, int new_fd) {
    if (!pshd_client_active(ci) || !clients[ci]->is_primary || new_fd < 0) {
        if (new_fd >= 0) close(new_fd);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "lease denied", 12);
        return;
    }
    int slot = alloc_client_slot(1);
    if (slot < 0) {
        close(new_fd);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "client table full", 17);
        return;
    }
    client_t *cl = (client_t *)calloc(1, sizeof(*cl));
    if (!cl) {
        close(new_fd);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "out of memory", 13);
        return;
    }
    pshd_set_cloexec(new_fd);
    pshd_set_nonblock(new_fd);
    pshd_set_nosigpipe(new_fd);
    cl->active = 1;
    cl->is_primary = 0;
    cl->fd = new_fd;
    cl->inf.pending_fd = -1;
    clients[slot] = cl;
    client_sync_io(slot);

    uint8_t ack[4];
    pshd_put_u32(ack, (uint32_t)slot);
    pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);
}

static void handle_stats(int ci, uint32_t req_id) {
    int active = 0, debouncing = 0, active_clients = 0;
    for (int i = 0; i < jobs_cap; i++) {
        if (jobs[i]) {
            active++;
            if (jobs[i]->debouncing) debouncing++;
        }
    }
    for (int i = 0; i < clients_cap; i++) {
        if (clients[i]) active_clients++;
    }
    long pss_kb = 0, priv_dirty_kb = 0;
#if defined(__linux__)
    FILE *f = fopen("/proc/self/smaps_rollup", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "Pss:", 4) == 0) pss_kb = atol(line + 4);
            else if (strncmp(line, "Private_Dirty:", 14) == 0) priv_dirty_kb = atol(line + 14);
        }
        fclose(f);
    }
#endif
    int open_fds = 0;
    DIR *fdd = opendir("/proc/self/fd");
    if (fdd) {
        struct dirent *de;
        while ((de = readdir(fdd)) != NULL) {
            if (de->d_name[0] >= '0' && de->d_name[0] <= '9') open_fds++;
        }
        closedir(fdd);
        if (open_fds > 0) open_fds--;
    }

    char buf[2048];
    int n = snprintf(
        buf, sizeof(buf),
        "pid=%d clients=%d active=%d debouncing=%d socks=%d http=%d ws=%d timers=%d watches=%d open_fds=%d caps=%u "
        "submitted=%llu completed=%llu cancelled=%llu timed_out=%llu "
        "pss_kb=%ld priv_dirty_kb=%ld",
        (int)getpid(), active_clients, active, debouncing,
        pshd_sock_active_count(), pshd_http_active_count(), pshd_ws_active_count(),
        pshd_timer_active_count(), pshd_watch_active_count(),
        open_fds, daemon_caps,
        (unsigned long long)stat_submitted, (unsigned long long)stat_completed,
        (unsigned long long)stat_cancelled, (unsigned long long)stat_timed_out,
        pss_kb, priv_dirty_kb
    );
    if (pshd_client_active(ci) && clients[ci]->is_primary && trace_count > 0 && n > 0 && (size_t)n < sizeof(buf) - 64) {
        size_t start = (trace_head + TRACE_RING_SIZE - trace_count) % TRACE_RING_SIZE;
        for (size_t k = 0; k < trace_count; k++) {
            const trace_entry_t *e = &trace_ring[(start + k) % TRACE_RING_SIZE];
            int w = snprintf(
                buf + n, sizeof(buf) - (size_t)n,
                "\ntrace id=%u slot=%s ms=%lld exit=%u flags=%u bytes=%llu",
                e->id, e->slot[0] ? e->slot : "-",
                (long long)e->duration_ms, e->exit_code, e->flags,
                (unsigned long long)e->bytes
            );
            if (w <= 0 || (size_t)(n + w) >= sizeof(buf)) break;
            n += w;
        }
    }
    pshd_client_push_frame(ci, PSHD_MSG_STATS, req_id, buf, (uint32_t)n);
}

static void dispatch_frame(int ci, uint32_t type, uint32_t req_id,
                           uint8_t *pl, uint32_t plen, int passed_fd) {
    if (type == PSHD_MSG_ADD_CLIENT) {
        handle_add_client(ci, req_id, passed_fd);
        return;
    }
    if (type == PSHD_MSG_SUBMIT) {
        handle_submit(ci, req_id, pl, plen, passed_fd);
        return;
    }
    if (type == PSHD_MSG_HTTP_REQ) {
        pshd_http_handle_req(ci, req_id, pl, plen, passed_fd);
        pshd_secure_wipe(pl, plen);
        return;
    }
    if (passed_fd >= 0) close(passed_fd);

    switch (type) {
    case PSHD_MSG_CANCEL:
        if (plen == 8u) {
            uint32_t id = pshd_get_u32(pl);
            uint32_t cflags = pshd_get_u32(pl + 4);
            job_t *j = find_owned_job(ci, id);
            if (j) cancel_job(j, (cflags & PSHD_CANCEL_GRACEFUL) != 0, 0);
            else if (!pshd_http_cancel(ci, id) && !pshd_tw_cancel(ci, id))
                pshd_bus_cancel(ci, id);
        }
        break;
    case PSHD_MSG_SIGNAL:
        if (plen == 8u) {
            uint32_t id = pshd_get_u32(pl);
            uint32_t signo = pshd_get_u32(pl + 4);
            job_t *j = find_owned_job(ci, id);
            if (j && !j->debouncing && !j->waiting && !j->reaped && j->pid > 0 && signo > 0 && signo < 64u) {
                kill(-j->pid, (int)signo);
            }
        }
        break;
    case PSHD_MSG_CREDITS:
        if (plen == 8u) {
            uint32_t id = pshd_get_u32(pl);
            uint32_t add = pshd_get_u32(pl + 4);
            job_t *j = find_owned_job(ci, id);
            if (j) {
                if (j->is_bidir) {
                    uint64_t next = (uint64_t)j->stream_credits + (uint64_t)add;
                    j->stream_credits = next > PSHD_MAX_FRAME ? (PSHD_MAX_FRAME - 32u) : (uint32_t)next;
                    if (JOB_FRAMED(j)) {
                        flush_bidir_lines(j, &j->out_line, 0, 0);
                        flush_bidir_lines(j, &j->err_line, 1, 0);
                    }
                    job_sync_io(j);
                } else {
                    uint64_t next = (uint64_t)j->progress_credits + (uint64_t)add;
                    j->progress_credits = next > PSHD_MAX_CAPTURE ? PSHD_MAX_CAPTURE : (uint32_t)next;
                    maybe_emit_progress(j, pshd_now_ms());
                }
            } else if (!pshd_sock_add_credits(ci, id, add)) {
                pshd_http_add_credits(ci, id, add);
            }
        }
        break;
    case PSHD_MSG_RESIZE:
        if (plen == 8u) {
            uint32_t jid = pshd_get_u32(pl);
            uint16_t rows = pshd_get_u16(pl + 4);
            uint16_t cols = pshd_get_u16(pl + 6);
            job_t *j = find_owned_job(ci, jid);
            if (j && j->is_pty && j->out_fd >= 0 && rows > 0 && cols > 0) {
                struct winsize ws;
                memset(&ws, 0, sizeof(ws));
                ws.ws_row = rows;
                ws.ws_col = cols;
                ioctl(j->out_fd, TIOCSWINSZ, &ws);
                if (j->vterm) pshd_vterm_resize(j->vterm, rows, cols);
            }
        }
        break;
    case PSHD_MSG_PTY_SCREEN:
        if (plen == 8u) {
            uint32_t jid = pshd_get_u32(pl);
            uint32_t rflags = pshd_get_u32(pl + 4);
            job_t *j = find_owned_job(ci, jid);
            if (!j) {
                pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "job not found", 13);
            } else {
                pshd_vterm_push_screen(ci, req_id, jid, j->vterm, rflags);
            }
        }
        break;
    case PSHD_MSG_STDIN:
        if (plen >= 8u) {
            uint32_t jid = pshd_get_u32(pl);
            uint32_t sflags = pshd_get_u32(pl + 4);
            job_t *j = find_owned_job(ci, jid);
            if (j) {
                if (plen > 8u) {
                    if (pshd_bq_push(&j->stdin_q, pl + 8, plen - 8u, PSHD_STDINQ_LIMIT) < 0) {
                        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "stdin queue full", 16);
                        break;
                    }
                }
                if (sflags & PSHD_STDIN_EOF) j->stdin_eof_pending = 1;
                job_flush_stdin(j);
            }
        }
        break;
    case PSHD_MSG_SOCK_LISTEN:
        pshd_sock_handle_listen(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_SOCK_CONNECT:
        pshd_sock_handle_connect(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_SOCK_SEND:
        pshd_sock_handle_send(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_SOCK_CLOSE:
        pshd_sock_handle_close(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_HTTP_SRV_REPLY:
        pshd_sock_handle_http_reply(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_WS_OPEN:
        pshd_ws_handle_open(ci, req_id, pl, plen);
        pshd_secure_wipe(pl, plen);
        break;
    case PSHD_MSG_WS_SEND:
        pshd_ws_handle_send(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_WS_CLOSE:
        pshd_ws_handle_close(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_TIMER_ADD:
        pshd_timer_handle_add(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_WATCH_ADD:
        pshd_watch_handle_add(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_WATCH_DEL:
        pshd_watch_handle_del(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_KV_OP:
        pshd_bus_handle_kv(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_PUB:
        pshd_bus_handle_pub(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_SUB:
        pshd_bus_handle_sub(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_UNSUB:
        pshd_bus_handle_unsub(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_LOCK_OP:
        pshd_bus_handle_lock(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_SEARCH:
        pshd_search_handle(ci, req_id, pl, plen);
        break;
    case PSHD_MSG_STATS:
        handle_stats(ci, req_id);
        break;
    default:
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "unknown or malformed message", 28);
        break;
    }
}

static ssize_t recv_with_fd(int fd, void *buf, size_t len, int *out_fd) {
    struct iovec iov = { buf, len };
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } cbuf;
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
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
                if (*out_fd < 0) { *out_fd = rfd; pshd_set_cloexec(rfd); }
                else close(rfd);
            }
        }
    }
    return r;
}

static int pump_client_read(int ci) {
    if (!pshd_client_active(ci)) return -1;
    client_t *cl = clients[ci];
    in_frame_t *f = &cl->inf;
    if (!cl->rbuf) {
        cl->rbuf = (uint8_t *)malloc(CLIENT_RBUF_SIZE);
        if (!cl->rbuf) return -1;
        cl->rpos = 0;
        cl->rlen = 0;
    }
    for (;;) {
        if (cl->rpos >= cl->rlen) {
            cl->rpos = 0;
            cl->rlen = 0;
            ssize_t r = recv_with_fd(cl->fd, cl->rbuf, CLIENT_RBUF_SIZE, &f->pending_fd);
            if (r == 0) return -1;
            if (r < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
                return -1;
            }
            cl->rlen = (size_t)r;
        }

        while (cl->rpos < cl->rlen) {
            size_t avail = cl->rlen - cl->rpos;
            /* Zero-copy fast path when a complete frame sits inside rbuf */
            if (f->hdr_got == 0 && avail >= PSHD_HDR_LEN) {
                const uint8_t *h = cl->rbuf + cl->rpos;
                uint32_t plen   = pshd_get_u32(h + 0);
                uint32_t type   = pshd_get_u32(h + 4);
                uint32_t req_id = pshd_get_u32(h + 8);
                if (plen > PSHD_MAX_FRAME) return -1;
                if (avail >= PSHD_HDR_LEN + (size_t)plen) {
                    uint8_t *payload = cl->rbuf + cl->rpos + PSHD_HDR_LEN;
                    cl->rpos += PSHD_HDR_LEN + (size_t)plen;
                    int pfd = f->pending_fd;
                    f->pending_fd = -1;
                    dispatch_frame(ci, type, req_id, payload, plen, pfd);
                    if (!pshd_client_active(ci)) return 0;
                    cl = clients[ci];
                    f = &cl->inf;
                    continue;
                }
            }

            if (f->hdr_got < PSHD_HDR_LEN) {
                size_t need = PSHD_HDR_LEN - f->hdr_got;
                size_t take = avail < need ? avail : need;
                memcpy(f->hdr + f->hdr_got, cl->rbuf + cl->rpos, take);
                f->hdr_got += take;
                cl->rpos += take;
                if (f->hdr_got < PSHD_HDR_LEN) continue;
                f->plen   = pshd_get_u32(f->hdr + 0);
                f->type   = pshd_get_u32(f->hdr + 4);
                f->req_id = pshd_get_u32(f->hdr + 8);
                if (f->plen > PSHD_MAX_FRAME) return -1;
                f->pl_got = 0;
                f->pl = f->plen ? (uint8_t *)malloc(f->plen) : NULL;
                if (f->plen && !f->pl) return -1;
                avail = cl->rlen - cl->rpos;
            }
            if (f->pl_got < f->plen) {
                if (avail == 0) break;
                size_t need = f->plen - f->pl_got;
                size_t take = avail < need ? avail : need;
                memcpy(f->pl + f->pl_got, cl->rbuf + cl->rpos, take);
                f->pl_got += take;
                cl->rpos += take;
                if (f->pl_got < f->plen) continue;
            }
            int pfd = f->pending_fd;
            f->pending_fd = -1;
            dispatch_frame(ci, f->type, f->req_id, f->pl, f->plen, pfd);
            if (!pshd_client_active(ci)) return 0;
            cl = clients[ci];
            f = &cl->inf;
            free(f->pl);
            memset(f, 0, sizeof(*f));
            f->pending_fd = -1;
        }
    }
}

static void teardown_all_and_exit(void) {
    for (int i = 0; i < jobs_cap; i++) {
        job_t *j = jobs[i];
        if (j && !j->debouncing && !j->waiting && !j->detached && j->pid > 0 && !j->reaped) {
            kill(-j->pid, SIGKILL);
        }
    }
    sweep_orphan_children(1);
    for (int i = 0; i < jobs_cap; i++) {
        if (jobs[i]) job_free(jobs[i]);
    }
    free(jobs); jobs = NULL; jobs_cap = 0; jobs_count = 0;
    pshd_sock_teardown_all();
    pshd_http_teardown_all();
    pshd_tw_teardown_all();
    pshd_bus_teardown_all();
    pshd_search_teardown();
    for (int i = 0; i < clients_cap; i++) {
        if (clients[i]) close_client(i);
    }
    free(clients); clients = NULL; clients_cap = 0;
    if (sigchld_pipe[0] >= 0) { pshd_io_del(sigchld_pipe[0]); close(sigchld_pipe[0]); }
    if (sigchld_pipe[1] >= 0) close(sigchld_pipe[1]);
    if (devnull_fd >= 0) { close(devnull_fd); devnull_fd = -1; }
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
    free(vfork_stack);
    vfork_stack = NULL;
#endif
    pshd_io_teardown();
    _exit(0);
}

static int perform_handshake(void) {
    struct pollfd pf = {PRIMARY_FD, POLLIN, 0};
    uint8_t hdr[PSHD_HDR_LEN];
    size_t got = 0;
    int64_t deadline = pshd_now_ms() + 5000;
    while (got < PSHD_HDR_LEN) {
        int64_t rem = deadline - pshd_now_ms();
        if (rem <= 0 || poll(&pf, 1, (int)rem) <= 0) return -1;
        ssize_t r = recv(PRIMARY_FD, hdr + got, PSHD_HDR_LEN - got, 0);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    uint32_t plen   = pshd_get_u32(hdr + 0);
    uint32_t type   = pshd_get_u32(hdr + 4);
    uint32_t req_id = pshd_get_u32(hdr + 8);
    if (type != PSHD_MSG_HELLO || plen > 256u) return -1;

    char hello[257];
    got = 0;
    while (got < plen) {
        int64_t rem = deadline - pshd_now_ms();
        if (rem <= 0 || poll(&pf, 1, (int)rem) <= 0) return -1;
        ssize_t r = recv(PRIMARY_FD, hello + got, plen - got, 0);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    hello[plen] = '\0';

    char expected[160];
    snprintf(expected, sizeof(expected), "%s:%u", expected_build_id, PSHD_PROTO_VER);
    if (strcmp(hello, expected) != 0) {
        pshd_client_push_frame(0, PSHD_MSG_ERROR, req_id, "build-id mismatch", 17);
        client_flush_outq(0);
        return -1;
    }

    char ready[192];
    int rlen = snprintf(ready, sizeof(ready), "%s:%u:%d:%u",
                        expected_build_id, PSHD_PROTO_VER, (int)getpid(), daemon_caps);
    if (pshd_client_push_frame(0, PSHD_MSG_READY, req_id, ready, (uint32_t)rlen) < 0) return -1;
    if (client_flush_outq(0) < 0) return -1;
    return 0;
}

static void vterm_reply_cb(void *ctx, const uint8_t *data, size_t len) {
    job_t *j = (job_t *)ctx;
    if (!j || !j->is_pty || j->out_fd < 0 || len == 0) return;
    if (pshd_bq_push(&j->stdin_q, data, len, PSHD_STDINQ_LIMIT) == 0) {
        job_flush_stdin(j);
    }
}

static void drain_job_fd(job_t *j, int *fd_ptr, capture_t *cap, line_buf_t *lb,
                         uint32_t stream_idx, int64_t now) {
    uint8_t tmp[32768];
    size_t blim = job_buf_limit(j);
    for (;;) {
        size_t want = sizeof(tmp);
        if (j->is_bidir && !j->cancelled) {
            if (j->stream_credits == 0) break;
            if (JOB_FRAMED(j)) {
                if (lb->len >= blim) break;
                if (want > blim - lb->len) want = blim - lb->len;
            } else {
                if (want > j->stream_credits) want = j->stream_credits;
                if (want > j->max_chunk) want = j->max_chunk;
            }
        }
        ssize_t r = read(*fd_ptr, tmp, want);
        if (r > 0) {
            if (j->vterm && stream_idx == 0) {
                pshd_vterm_feed(j->vterm, tmp, (size_t)r, vterm_reply_cb, j);
            }
            if (j->is_bidir) {
                if (j->cancelled) {
                    continue;
                }
                if (JOB_FRAMED(j)) {
                    if (lb->len + (size_t)r > lb->cap) {
                        size_t nc = lb->cap ? lb->cap * 2 : 4096;
                        while (nc < lb->len + (size_t)r) nc *= 2;
                        uint8_t *nb = (uint8_t *)realloc(lb->buf, nc);
                        if (nb) { lb->buf = nb; lb->cap = nc; }
                    }
                    if (lb->buf && lb->len + (size_t)r <= lb->cap) {
                        memcpy(lb->buf + lb->len, tmp, (size_t)r);
                        lb->len += (size_t)r;
                    }
                    flush_bidir_lines(j, lb, stream_idx, 0);
                } else {
                    emit_stream_data(j, stream_idx, tmp, (size_t)r);
                }
            } else if (stream_idx == 0 && j->out_file_fd >= 0) {
                size_t off = 0;
                while (off < (size_t)r) {
                    ssize_t w = write(j->out_file_fd, tmp + off, (size_t)r - off);
                    if (w < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    off += (size_t)w;
                }
                j->out.total_bytes += (uint64_t)r;
            } else {
                capture_append(cap, tmp, (size_t)r);
                if (stream_idx == 0) maybe_emit_progress(j, now);
            }
        } else if (r == 0) {
            if (j->is_bidir && JOB_FRAMED(j)) {
                flush_bidir_lines(j, lb, stream_idx, 1);
            }
            pshd_io_del(*fd_ptr);
            close(*fd_ptr);
            *fd_ptr = -1;
            break;
        } else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            pshd_io_del(*fd_ptr);
            close(*fd_ptr);
            *fd_ptr = -1;
            break;
        }
    }
    if (j->reaped && job_io_closed(j)) {
        if (j->silent_cancel) finish_silent_job(j);
        else emit_job_done(j);
    } else {
        job_sync_io(j);
    }
}

static void init_daemon_runtime(int primary_fd, int extra_scrub_argc, char **extra_scrub_argv) {
    setpgid(0, 0);
    {
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, NULL);
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, SIG_IGN);

#if defined(__linux__) && defined(PR_SET_DUMPABLE)
    if (prctl(PR_SET_DUMPABLE, 0) == 0) daemon_caps |= PSHD_CAP_DUMPABLE;
#elif defined(__APPLE__) && defined(PT_DENY_ATTACH)
    ptrace(PT_DENY_ATTACH, 0, 0, 0);
    { struct rlimit rl = {0, 0}; setrlimit(RLIMIT_CORE, &rl); }
    daemon_caps |= PSHD_CAP_DUMPABLE;
#endif
#if defined(__linux__) && defined(PR_SET_CHILD_SUBREAPER)
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) == 0) daemon_caps |= PSHD_CAP_SUBREAPER;
#endif
#if defined(__linux__) && defined(SYS_pidfd_open)
    {
        int test_pfd = (int)syscall(SYS_pidfd_open, getpid(), 0u);
        if (test_pfd >= 0) {
            close(test_pfd);
            daemon_caps |= PSHD_CAP_PIDFD;
        }
    }
#endif
#if defined(__linux__) && defined(SYS_memfd_create)
    {
        int test_mfd = (int)syscall(SYS_memfd_create, "pshd-probe", MFD_CLOEXEC);
        if (test_mfd >= 0) {
            close(test_mfd);
            daemon_caps |= PSHD_CAP_MEMFD;
        }
    }
#endif
    daemon_caps |= pshd_sandbox_probe_caps();
    devnull_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);

    static const char *const scrub_vars[] = {
        "CODEX_API_KEY", "CODEX_ACCESS_TOKEN", "OPENAI_API_KEY",
        "ANTHROPIC_API_KEY", "AWS_SECRET_ACCESS_KEY", "AWS_SESSION_TOKEN",
    };
    for (size_t i = 0; i < sizeof(scrub_vars) / sizeof(scrub_vars[0]); i++) {
        unsetenv(scrub_vars[i]);
    }
    for (int i = 0; i < extra_scrub_argc; i++) {
        if (strcmp(extra_scrub_argv[i], "-u") == 0 && i + 1 < extra_scrub_argc) {
            unsetenv(extra_scrub_argv[++i]);
        }
    }

    /* Move primary_fd to PRIMARY_FD BEFORE creating epoll/pipes so FD 3 is never clobbered. */
    if (primary_fd != PRIMARY_FD) {
        if (dup2(primary_fd, PRIMARY_FD) < 0) _exit(1);
        close(primary_fd);
    }
    pshd_set_cloexec(PRIMARY_FD);
    pshd_set_nonblock(PRIMARY_FD);
    pshd_set_nosigpipe(PRIMARY_FD);

    pshd_io_init();
    pshd_sock_init();
    pshd_http_init();
    pshd_tw_init();
    pshd_bus_init();

    if (alloc_client_slot(0) != 0) _exit(1);
    clients[0] = (client_t *)calloc(1, sizeof(client_t));
    if (!clients[0]) _exit(1);
    clients[0]->active = 1;
    clients[0]->is_primary = 1;
    clients[0]->fd = PRIMARY_FD;
    clients[0]->inf.pending_fd = -1;
    client_sync_io(0);

    if (pipe(sigchld_pipe) < 0) _exit(1);
    pshd_set_cloexec(sigchld_pipe[0]); pshd_set_nonblock(sigchld_pipe[0]);
    pshd_set_cloexec(sigchld_pipe[1]); pshd_set_nonblock(sigchld_pipe[1]);
    pshd_io_set(sigchld_pipe[0], PSHD_IO_IN, PSHD_IO_SIGCHLD, 0);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigchld;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);
}

static void run_event_loop(void) {
    pshd_io_ev_t evs[128];
    for (;;) {
        int64_t now = pshd_now_ms();
        pshd_tw_tick(now);
        pshd_http_tick(now);
        pshd_bus_tick(now);
        int timeout_ms = pshd_http_next_timeout_ms(now);
        int tw_to = pshd_tw_next_timeout_ms(now);
        if (tw_to >= 0 && (timeout_ms < 0 || tw_to < timeout_ms)) timeout_ms = tw_to;
        int bus_to = pshd_bus_next_timeout_ms(now);
        if (bus_to >= 0 && (timeout_ms < 0 || bus_to < timeout_ms)) timeout_ms = bus_to;

        if (jobs_count > 0) {
            for (int i = 0; i < jobs_cap; i++) {
                job_t *j = jobs[i];
                if (!j) continue;

                if (j->debouncing) {
                    if (now >= j->spawn_at_ms) {
                        j->debouncing = 0;
                        if (j->dep_count > 0 || j->pool_name[0]) {
                            j->waiting = 1;
                            schedule_waiting_jobs();
                            continue;
                        }
                        pshd_submit_spec_t sp;
                        uint8_t *dpl = j->deferred_pl;
                        uint32_t dplen = j->deferred_plen;
                        j->deferred_pl = NULL;
                        j->deferred_plen = 0;
                        if (pshd_parse_submit(dpl, dplen, &sp) < 0 || spawn_job_from_spec(j, &sp) < 0) {
                            free(dpl);
                            j->spawn_err = 1;
                            j->exit_code = 127;
                            emit_job_done(j);
                            continue;
                        }
                        free(dpl);
                    } else {
                        int64_t d = j->spawn_at_ms - now;
                        if (timeout_ms < 0 || d < timeout_ms) timeout_ms = (int)d;
                        continue;
                    }
                }
                if (j->waiting) continue;

                if (!j->reaped) {
                    if (j->kill_at_ms > 0) {
                        if (now >= j->kill_at_ms) {
                            kill(-j->pid, SIGKILL);
                            sweep_orphan_children(0);
                            j->kill_at_ms = 0;
                        } else {
                            int64_t d = j->kill_at_ms - now;
                            if (timeout_ms < 0 || d < timeout_ms) timeout_ms = (int)d;
                        }
                    } else if (j->deadline_ms > 0 && !j->timed_out) {
                        if (now >= j->deadline_ms) {
                            j->timed_out = 1;
                            kill(-j->pid, SIGTERM);
                            j->kill_at_ms = now + (int64_t)j->grace_ms;
                            int64_t d = j->kill_at_ms - now;
                            if (timeout_ms < 0 || d < timeout_ms) timeout_ms = (int)d;
                        } else {
                            int64_t d = j->deadline_ms - now;
                            if (timeout_ms < 0 || d < timeout_ms) timeout_ms = (int)d;
                        }
                    }
                }
            }
        }

        /* Flush any pending outbound frames (e.g. timer/timeout notifications) before sleeping */
        for (int i = 0; i < clients_cap; i++) {
            if (clients[i] && pshd_bq_len(&clients[i]->outq) > 0) {
                if (client_flush_outq(i) < 0) {
                    if (clients[i]->is_primary) teardown_all_and_exit();
                    close_client(i);
                }
            }
        }

        int nev = pshd_io_wait(evs, 128, timeout_ms);
        if (nev < 0) {
            if (errno == EINTR) continue;
            teardown_all_and_exit();
        }

        now = pshd_now_ms();

        for (int k = 0; k < nev; k++) {
            uint32_t rev = evs[k].revents;
            uint32_t idx = evs[k].idx;
            switch (evs[k].kind) {
            case PSHD_IO_SIGCHLD:
                drain_sigchld_and_reap();
                break;
            case PSHD_IO_JOB_PIDFD:
                if ((int)idx < jobs_cap && jobs[idx] && jobs[idx]->pidfd == evs[k].fd) {
                    reap_job_by_pidfd(jobs[idx]);
                }
                break;
            case PSHD_IO_JOB_OUT:
                if ((int)idx < jobs_cap && jobs[idx]) {
                    job_t *j = jobs[idx];
                    if ((rev & PSHD_IO_OUT) && j->is_pty && pshd_bq_len(&j->stdin_q) > 0) {
                        job_flush_stdin(j);
                    }
                    if ((int)idx < jobs_cap && jobs[idx] == j &&
                        (rev & (PSHD_IO_IN | PSHD_IO_HUP | PSHD_IO_ERR)) && j->out_fd >= 0) {
                        drain_job_fd(j, &j->out_fd, &j->out, &j->out_line, 0, now);
                    }
                }
                break;
            case PSHD_IO_JOB_ERR:
                if ((int)idx < jobs_cap && jobs[idx] && jobs[idx]->err_fd >= 0) {
                    drain_job_fd(jobs[idx], &jobs[idx]->err_fd, &jobs[idx]->err, &jobs[idx]->err_line, 1, now);
                }
                break;
            case PSHD_IO_JOB_IN:
                if ((int)idx < jobs_cap && jobs[idx]) job_flush_stdin(jobs[idx]);
                break;
            case PSHD_IO_CLIENT: {
                int ci = (int)idx;
                if (!pshd_client_active(ci)) break;
                if (rev & (PSHD_IO_IN | PSHD_IO_HUP | PSHD_IO_ERR)) {
                    if (pump_client_read(ci) < 0) {
                        if (clients[ci]->is_primary) teardown_all_and_exit();
                        close_client(ci);
                        break;
                    }
                }
                if (pshd_client_active(ci) && pshd_bq_len(&clients[ci]->outq) > 0) {
                    if (client_flush_outq(ci) < 0) {
                        if (clients[ci]->is_primary) teardown_all_and_exit();
                        close_client(ci);
                    }
                }
                break;
            }
            case PSHD_IO_SOCK:
                pshd_sock_on_io(idx, rev);
                break;
            case PSHD_IO_HTTP:
                pshd_http_on_io(evs[k].fd, rev);
                break;
            case PSHD_IO_WS:
                pshd_ws_on_io(idx, rev);
                break;
            case PSHD_IO_WATCH:
                pshd_tw_on_io(now);
                break;
            default:
                break;
            }
        }

        pshd_http_tick(now);
        pshd_tw_tick(now);

        for (int i = 0; i < clients_cap; i++) {
            if (clients[i] && pshd_bq_len(&clients[i]->outq) > 0) {
                if (client_flush_outq(i) < 0) {
                    if (clients[i]->is_primary) teardown_all_and_exit();
                    close_client(i);
                }
            }
        }
    }
}

/*
 * Single-entry launcher mode:
 *   pshd run [--psh <bin>] [-u VAR]... [--] <script_or_cmd> [args...]
 *
 * Forks the daemon child with pre-connected clients[0] (zero handshake RTT),
 * exports PSHD_INHERITED_FD and PSHD_PID, and execs the target in the
 * foreground process so terminal PGID, signals, and exit code stay native.
 */
static int run_launcher_mode(int argc, char **argv) {
    const char *psh_bin = NULL;
    char *scrub_args[64];
    int nscrub = 0;
    int i = 2;
    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (strcmp(argv[i], "--psh") == 0 && i + 1 < argc) {
            psh_bin = argv[i + 1];
            i += 2;
        } else if (strcmp(argv[i], "-u") == 0 && i + 1 < argc) {
            if (nscrub + 2 <= 64) {
                scrub_args[nscrub++] = argv[i];
                scrub_args[nscrub++] = argv[i + 1];
            }
            i += 2;
        } else {
            fprintf(stderr, "pshd run: unknown option: %s\n", argv[i]);
            return 2;
        }
    }
    if (i >= argc) {
        fprintf(stderr, "usage: pshd run [--psh <psh_bin>] [-u VAR]... [--] <command|script> [args...]\n");
        return 2;
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        perror("pshd run: socketpair");
        return 1;
    }
    pshd_set_cloexec(sv[1]);

    pid_t dpid = fork();
    if (dpid < 0) {
        perror("pshd run: fork");
        close(sv[0]); close(sv[1]);
        return 1;
    }

    if (dpid == 0) {
        /* Daemon child: detach stdio to /dev/null and enter event loop directly */
        close(sv[0]);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, 0); dup2(dn, 1); dup2(dn, 2);
            if (dn > 2) close(dn);
        }
        init_daemon_runtime(sv[1], nscrub, scrub_args);
        run_event_loop();
        _exit(0);
    }

    /* Foreground process: keep controlling terminal & stdio untouched, exec script/cmd */
    close(sv[1]);
    char fdbuf[32], pidbuf[32];
    snprintf(fdbuf, sizeof(fdbuf), "%d", sv[0]);
    snprintf(pidbuf, sizeof(pidbuf), "%d", (int)dpid);
    setenv("PSHD_INHERITED_FD", fdbuf, 1);
    setenv("PSHD_PID", pidbuf, 1);

    if (psh_bin) {
        int rem = argc - i;
        char **nargv = (char **)malloc(((size_t)rem + 2) * sizeof(char *));
        if (!nargv) _exit(127);
        nargv[0] = (char *)psh_bin;
        for (int k = 0; k < rem; k++) nargv[k + 1] = argv[i + k];
        nargv[rem + 1] = NULL;
        execvp(psh_bin, nargv);
    } else {
        execvp(argv[i], argv + i);
    }
    perror("pshd run: exec");
    close(sv[0]);
    _exit(errno == ENOENT ? 127 : 126);
}

int main(int argc, char **argv) {
    if (argc >= 2 && (strcmp(argv[1], "run") == 0 || strcmp(argv[1], "--run") == 0)) {
        return run_launcher_mode(argc, argv);
    }
    if (argc >= 2) {
        snprintf(expected_build_id, sizeof(expected_build_id), "%s", argv[1]);
    }
    init_daemon_runtime(PRIMARY_FD, argc > 2 ? argc - 2 : 0, argc > 2 ? argv + 2 : NULL);
    if (perform_handshake() < 0) return 1;
    run_event_loop();
    return 0;
}
