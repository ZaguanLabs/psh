/*
 * pshd_io.c — High-scale I/O readiness multiplexer: Linux epoll(7) with POSIX poll(2) fallback.
 *
 * Tracks per-FD registered mask/kind/idx in a compact dynamic array indexed by FD
 * so unchanged masks cost 0 syscalls, closed/reused FDs never collide, and
 * epoll_wait() wakes in O(ready events) even with hundreds of concurrent FDs.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pshd_internal.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/epoll.h>
#endif

typedef struct {
    uint32_t mask;
    uint32_t kind;
    uint32_t idx;
} io_slot_t;

static io_slot_t *io_slots = NULL;
static int io_cap = 0;
static int io_max_fd = -1;

#if defined(__linux__)
static int epfd = -1;
#endif
static struct pollfd *poll_buf = NULL;
static int poll_cap = 0;

static int ensure_fd_cap(int fd) {
    if (fd < 0 || fd > 65535) return -1;
    if (fd < io_cap) return 0;
    int nc = io_cap ? io_cap * 2 : 32;
    while (nc <= fd) nc *= 2;
    io_slot_t *ns = (io_slot_t *)realloc(io_slots, (size_t)nc * sizeof(*ns));
    if (!ns) return -1;
    memset(ns + io_cap, 0, (size_t)(nc - io_cap) * sizeof(*ns));
    io_slots = ns;
    io_cap = nc;
    return 0;
}

void pshd_io_init(void) {
#if defined(__linux__)
    epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd >= 0) {
        pshd_set_cap_bit(PSHD_CAP_EPOLL);
    }
#endif
}

void pshd_io_teardown(void) {
#if defined(__linux__)
    if (epfd >= 0) {
        close(epfd);
        epfd = -1;
    }
#endif
    free(poll_buf);
    poll_buf = NULL;
    poll_cap = 0;
    free(io_slots);
    io_slots = NULL;
    io_cap = 0;
    io_max_fd = -1;
}

void pshd_io_set(int fd, uint32_t mask, uint32_t kind, uint32_t idx) {
    if (fd < 0) return;
    if (mask == 0) {
        pshd_io_del(fd);
        return;
    }
    if (ensure_fd_cap(fd) < 0) return;
    io_slot_t *s = &io_slots[fd];
    if (s->mask == mask && s->kind == kind && s->idx == idx) return;

#if defined(__linux__)
    if (epfd >= 0) {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        if (mask & PSHD_IO_IN)  ev.events |= EPOLLIN;
        if (mask & PSHD_IO_OUT) ev.events |= EPOLLOUT;
        ev.data.u32 = (uint32_t)fd;
        if (s->mask == 0) {
            if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) < 0 && errno == EEXIST) {
                epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev);
            }
        } else {
            if (epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev) < 0 && errno == ENOENT) {
                epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
            }
        }
    }
#endif
    s->mask = mask;
    s->kind = kind;
    s->idx  = idx;
    if (fd > io_max_fd) io_max_fd = fd;
}

void pshd_io_del(int fd) {
    if (fd < 0 || fd >= io_cap) return;
    io_slot_t *s = &io_slots[fd];
    if (s->mask == 0) return;
#if defined(__linux__)
    if (epfd >= 0) {
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
    }
#endif
    s->mask = 0;
    s->kind = PSHD_IO_NONE;
    s->idx  = 0;
    while (io_max_fd >= 0 && io_slots[io_max_fd].mask == 0) io_max_fd--;
}

int pshd_io_wait(pshd_io_ev_t *out, int max_out, int timeout_ms) {
    if (max_out <= 0) return 0;
#if defined(__linux__)
    if (epfd >= 0) {
        struct epoll_event epevs[128];
        int cap = max_out < 128 ? max_out : 128;
        int n = epoll_wait(epfd, epevs, cap, timeout_ms);
        if (n <= 0) return n;
        int got = 0;
        for (int i = 0; i < n; i++) {
            int fd = (int)epevs[i].data.u32;
            if (fd < 0 || fd >= io_cap || io_slots[fd].mask == 0) continue;
            uint32_t rev = 0;
            if (epevs[i].events & EPOLLIN)  rev |= PSHD_IO_IN;
            if (epevs[i].events & EPOLLOUT) rev |= PSHD_IO_OUT;
            if (epevs[i].events & EPOLLERR) rev |= PSHD_IO_ERR;
            if (epevs[i].events & (EPOLLHUP | EPOLLRDHUP)) rev |= PSHD_IO_HUP;
            out[got].fd = fd;
            out[got].kind = io_slots[fd].kind;
            out[got].idx  = io_slots[fd].idx;
            out[got].revents = rev;
            got++;
        }
        return got;
    }
#endif
    int nfds = 0;
    for (int fd = 0; fd <= io_max_fd; fd++) {
        if (io_slots[fd].mask) nfds++;
    }
    if (nfds > poll_cap) {
        int nc = poll_cap ? poll_cap * 2 : 32;
        while (nc < nfds) nc *= 2;
        struct pollfd *nb = (struct pollfd *)realloc(poll_buf, (size_t)nc * sizeof(*nb));
        if (!nb) return -1;
        poll_buf = nb;
        poll_cap = nc;
    }
    int k = 0;
    for (int fd = 0; fd <= io_max_fd; fd++) {
        if (!io_slots[fd].mask) continue;
        poll_buf[k].fd = fd;
        poll_buf[k].events = 0;
        if (io_slots[fd].mask & PSHD_IO_IN)  poll_buf[k].events |= POLLIN;
        if (io_slots[fd].mask & PSHD_IO_OUT) poll_buf[k].events |= POLLOUT;
        poll_buf[k].revents = 0;
        k++;
    }
    int pr = poll(poll_buf, (nfds_t)k, timeout_ms);
    if (pr <= 0) return pr;
    int got = 0;
    for (int i = 0; i < k && got < max_out; i++) {
        short r = poll_buf[i].revents;
        if (!r) continue;
        int fd = poll_buf[i].fd;
        if (fd < 0 || fd >= io_cap || io_slots[fd].mask == 0) continue;
        uint32_t rev = 0;
        if (r & POLLIN)  rev |= PSHD_IO_IN;
        if (r & POLLOUT) rev |= PSHD_IO_OUT;
        if (r & POLLERR) rev |= PSHD_IO_ERR;
        if (r & POLLHUP) rev |= PSHD_IO_HUP;
        out[got].fd = fd;
        out[got].kind = io_slots[fd].kind;
        out[got].idx  = io_slots[fd].idx;
        out[got].revents = rev;
        got++;
    }
    return got;
}
