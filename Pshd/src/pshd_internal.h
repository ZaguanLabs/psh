/*
 * pshd_internal.h — Shared internal declarations across Pshd/src/ C modules.
 */
#ifndef PSHD_INTERNAL_H
#define PSHD_INTERNAL_H

#include "pshd_proto.h"

#include <poll.h>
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
int pshd_client_push_frame(int ci, uint32_t type, uint32_t req_id,
                           const void *pl, uint32_t plen);
void pshd_bq_free(byte_queue_t *q);
int pshd_bq_push(byte_queue_t *q, const void *data, size_t len, size_t limit);
void pshd_bq_consume(byte_queue_t *q, size_t n);

/* AF_UNIX socket subsystem (pshd_sock.c) */
void pshd_sock_init(void);
void pshd_sock_handle_listen(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_sock_handle_connect(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_sock_handle_send(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
void pshd_sock_handle_close(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
int  pshd_sock_add_credits(int ci, uint32_t id, uint32_t add);
void pshd_sock_close_client(int ci);
void pshd_sock_teardown_all(void);
int  pshd_sock_active_count(void);
int  pshd_sock_fill_poll(struct pollfd *pfds, int *tags, int max_n);
void pshd_sock_handle_poll(const struct pollfd *pfds, const int *tags, int n);

/* Lazy-dlopen libcurl HTTP/SSE subsystem (pshd_http.c) */
void pshd_http_init(void);
void pshd_http_handle_req(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen);
int  pshd_http_cancel(int ci, uint32_t id);
int  pshd_http_add_credits(int ci, uint32_t id, uint32_t add);
void pshd_http_close_client(int ci);
void pshd_http_teardown_all(void);
int  pshd_http_active_count(void);
int  pshd_http_next_timeout_ms(int64_t now);
int  pshd_http_fill_poll(struct pollfd *pfds, int *tags, int max_n);
void pshd_http_handle_poll(const struct pollfd *pfds, const int *tags, int n, int64_t now);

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
int  pshd_tw_fill_poll(struct pollfd *pfds, int max_n);
void pshd_tw_handle_poll(const struct pollfd *pfds, int n, int64_t now);

#endif /* PSHD_INTERNAL_H */
