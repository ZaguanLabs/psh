/*
 * pshd_internal.h — Shared internal declarations across Pshd/src/ C modules.
 */
#ifndef PSHD_INTERNAL_H
#define PSHD_INTERNAL_H

#include "pshd_proto.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>

typedef struct {
    uint8_t *data;
    size_t head;
    size_t tail;
    size_t cap;
} byte_queue_t;

static inline size_t pshd_bq_len(const byte_queue_t *q) {
    return q->tail - q->head;
}

/* Portable I/O readiness multiplexer (Linux epoll(7) / POSIX poll(2) fallback) */
#define PSHD_IO_IN   (1u << 0)
#define PSHD_IO_OUT  (1u << 1)
#define PSHD_IO_ERR  (1u << 2)
#define PSHD_IO_HUP  (1u << 3)

enum pshd_io_kind {
    PSHD_IO_NONE = 0,
    PSHD_IO_SIGCHLD,
    PSHD_IO_CLIENT,
    PSHD_IO_JOB_OUT,
    PSHD_IO_JOB_ERR,
    PSHD_IO_JOB_IN,
    PSHD_IO_JOB_PIDFD,
    PSHD_IO_SOCK,
    PSHD_IO_HTTP,
    PSHD_IO_WS,
    PSHD_IO_WATCH,
};

typedef struct {
    int fd;
    uint32_t kind;
    uint32_t idx;
    uint32_t revents;
} pshd_io_ev_t;

void pshd_io_init(void);
void pshd_io_teardown(void);
void pshd_io_set(int fd, uint32_t mask, uint32_t kind, uint32_t idx);
void pshd_io_del(int fd);
int  pshd_io_wait(pshd_io_ev_t *out, int max_out, int timeout_ms);

/* Core daemon helpers exported by pshd.c */
int64_t pshd_now_ms(void);
uint32_t pshd_alloc_id(void);
void pshd_set_cloexec(int fd);
void pshd_set_nonblock(int fd);
void pshd_set_nosigpipe(int fd);
void pshd_set_cap_bit(uint32_t bit);
int pshd_client_active(int ci);
int pshd_client_push_framev(int ci, uint32_t type, uint32_t req_id,
                            const struct iovec *iov, int iovcnt);
int pshd_client_push_framev_fd(int ci, uint32_t type, uint32_t req_id,
                               const struct iovec *iov, int iovcnt, int pass_fd);
int pshd_client_push_frame(int ci, uint32_t type, uint32_t req_id,
                           const void *pl, uint32_t plen);
int pshd_create_memfd(const uint8_t *data, size_t len);
int pshd_has_cap(uint32_t bit);
void pshd_bq_free(byte_queue_t *q);
int pshd_bq_push(byte_queue_t *q, const void *data, size_t len, size_t limit);
void pshd_bq_consume(byte_queue_t *q, size_t n);

/* AF_UNIX socket subsystem (pshd_sock.c) */
void pshd_sock_init(void);
void pshd_sock_handle_listen(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_sock_handle_connect(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_sock_handle_send(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_sock_handle_close(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_sock_handle_http_reply(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
int  pshd_sock_add_credits(int ci, uint32_t id, uint32_t add);
void pshd_sock_close_client(int ci);
void pshd_sock_teardown_all(void);
int  pshd_sock_active_count(void);
void pshd_sock_on_io(uint32_t slot, uint32_t revents);

/* Lazy-dlopen libcurl HTTP/SSE & WebSocket subsystem (pshd_http.c) */
void pshd_http_init(void);
void pshd_http_handle_req(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen, int passed_fd);
void pshd_ws_handle_open(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_ws_handle_send(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_ws_handle_close(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
int  pshd_http_cancel(int ci, uint32_t id);
int  pshd_http_add_credits(int ci, uint32_t id, uint32_t add);
void pshd_http_on_client_drain(int ci);
void pshd_http_close_client(int ci);
void pshd_http_teardown_all(void);
int  pshd_http_active_count(void);
int  pshd_ws_active_count(void);
int  pshd_http_next_timeout_ms(int64_t now);
void pshd_http_on_io(int fd, uint32_t revents);
void pshd_ws_on_io(uint32_t slot, uint32_t revents);
void pshd_http_tick(int64_t now);

/* Native monotonic timers & Linux inotify file watcher subsystem (pshd_watch.c) */
void pshd_tw_init(void);
void pshd_timer_handle_add(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_watch_handle_add(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_watch_handle_del(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
int  pshd_tw_cancel(int ci, uint32_t id);
void pshd_tw_close_client(int ci);
void pshd_tw_teardown_all(void);
int  pshd_timer_active_count(void);
int  pshd_watch_active_count(void);
int  pshd_tw_next_timeout_ms(int64_t now);
void pshd_tw_tick(int64_t now);
void pshd_tw_on_io(int64_t now);

/* Cross-client KV, Pub/Sub & lease-scoped locks (pshd_bus.c) */
void pshd_bus_init(void);
void pshd_bus_handle_kv(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_bus_handle_pub(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_bus_handle_sub(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_bus_handle_unsub(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_bus_handle_lock(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
int  pshd_bus_cancel(int ci, uint32_t id);
int  pshd_bus_next_timeout_ms(int64_t now);
void pshd_bus_tick(int64_t now);
void pshd_bus_close_client(int ci);
void pshd_bus_teardown_all(void);
int  pshd_bus_kv_count(void);
int  pshd_bus_sub_count(void);
int  pshd_bus_lock_count(void);

/* Unprivileged Linux sandboxing & extra rlimits (pshd_sandbox.c) */
uint32_t pshd_sandbox_probe_caps(void);
int      pshd_sandbox_needed(const pshd_submit_spec_t *sp);
int      pshd_sandbox_apply(const pshd_submit_spec_t *sp);

/* Headless VT100/ANSI PTY Screen Buffer (pshd_vterm.c) */
typedef struct pshd_vterm pshd_vterm_t;
typedef void (*pshd_vterm_reply_fn)(void *ctx, const uint8_t *data, size_t len);
pshd_vterm_t *pshd_vterm_new(uint16_t rows, uint16_t cols);
void          pshd_vterm_free(pshd_vterm_t *vt);
void          pshd_vterm_resize(pshd_vterm_t *vt, uint16_t rows, uint16_t cols);
void          pshd_vterm_feed(pshd_vterm_t *vt, const uint8_t *data, size_t len,
                              pshd_vterm_reply_fn reply_cb, void *reply_ctx);
void          pshd_vterm_push_screen(int ci, uint32_t req_id, uint32_t job_id,
                                     pshd_vterm_t *vt, uint32_t req_flags);

/* Native Directory Walker & Fast Content Search (pshd_search.c) */
void pshd_search_handle(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_search_teardown(void);

#endif /* PSHD_INTERNAL_H */
