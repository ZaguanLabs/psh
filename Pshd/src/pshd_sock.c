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

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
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
    int is_tcp;
    int owner;
    uint32_t id;
    uint32_t listener_id;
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
    int http_close_default;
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

#define SOCK_FRAMED(s) (((s)->flags & (PSHD_SOCK_LINE_MODE | PSHD_SOCK_NUL_MODE | PSHD_SOCK_CONTENT_LENGTH | PSHD_SOCK_HTTP_SERVER)) != 0)

static size_t sock_buf_limit(const sock_ent_t *s) {
    size_t lim = s->max_chunk ? (size_t)s->max_chunk : PSHD_DEFAULT_CHUNK;
    if (s->flags & PSHD_SOCK_HTTP_SERVER) lim += 32768u;
    else if (s->flags & PSHD_SOCK_CONTENT_LENGTH) lim += 16384u;
    return lim;
}

static void sock_sync_io(sock_ent_t *s) {
    if (!s || s->fd < 0) return;
    uint32_t mask = 0;
    if (s->is_listener) {
        mask = PSHD_IO_IN;
    } else {
        if (!s->read_eof && s->credits > 0 &&
            !(SOCK_FRAMED(s) && s->llen >= sock_buf_limit(s))) {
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
    if (s->is_listener && !s->is_tcp && s->path[0]) unlink(s->path);
    pshd_bq_free(&s->out_q);
    free(s->lbuf);
    free(s);
}

#define PSHD_MAX_SOCK_DATA (PSHD_MAX_FRAME - 8u)

static int emit_sock_data_ex(sock_ent_t *s, const uint8_t *data, size_t len, int allow_empty) {
    if (len == 0 && !allow_empty) return 0;
    if (!pshd_client_active(s->owner) || len > PSHD_MAX_SOCK_DATA) return -1;
    uint8_t hdr[8];
    pshd_put_u32(hdr + 0, s->id);
    pshd_put_u32(hdr + 4, (uint32_t)len);
    struct iovec iov[2];
    iov[0].iov_base = hdr;
    iov[0].iov_len  = sizeof(hdr);
    int n = 1;
    if (len > 0 && data) {
        iov[1].iov_base = (void *)data;
        iov[1].iov_len  = len;
        n = 2;
    }
    if (pshd_client_push_framev(s->owner, PSHD_MSG_SOCK_DATA, s->id, iov, n) < 0)
        return -1;
    size_t cost = len ? len : 1u;
    s->credits = (cost >= s->credits) ? 0 : (s->credits - (uint32_t)cost);
    return 0;
}

static int emit_sock_data(sock_ent_t *s, const uint8_t *data, size_t len) {
    return emit_sock_data_ex(s, data, len, 0);
}

static int has_ci_header(const uint8_t *hdrs, size_t hlen, const char *name_colon) {
    size_t nlen = strlen(name_colon);
    size_t pos = 0;
    while (pos < hlen) {
        size_t lstart = pos;
        while (pos < hlen && hdrs[pos] != '\n') pos++;
        size_t lend = pos;
        if (lend > lstart && hdrs[lend - 1u] == '\r') lend--;
        if (pos < hlen && hdrs[pos] == '\n') pos++;
        if (lend - lstart >= nlen) {
            int ok = 1;
            for (size_t k = 0; k < nlen; k++) {
                uint8_t c = hdrs[lstart + k];
                if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + ('a' - 'A'));
                if (c != (uint8_t)name_colon[k]) { ok = 0; break; }
            }
            if (ok) return 1;
        }
    }
    return 0;
}

static int parse_tcp_spec(const char *spec, int is_listen,
                          struct sockaddr_storage *ss, socklen_t *slen, int *family) {
    if (strncmp(spec, "tcp://", 6) != 0) return 0;
    const char *hp = spec + 6;
    char host[256];
    const char *port_s = NULL;
    if (hp[0] == '[') {
        const char *rb = strchr(hp + 1, ']');
        if (!rb || rb[1] != ':') return -1;
        size_t hl = (size_t)(rb - (hp + 1));
        if (hl == 0 || hl >= sizeof(host)) return -1;
        memcpy(host, hp + 1, hl);
        host[hl] = '\0';
        port_s = rb + 2;
    } else {
        const char *colon = strrchr(hp, ':');
        if (!colon || colon == hp) return -1;
        size_t hl = (size_t)(colon - hp);
        if (hl >= sizeof(host)) return -1;
        memcpy(host, hp, hl);
        host[hl] = '\0';
        port_s = colon + 1;
    }
    if (!port_s || !*port_s) return -1;
    char *ep = NULL;
    unsigned long port = strtoul(port_s, &ep, 10);
    if (!ep || *ep != '\0' || port > 65535ul) return -1;
    if (!is_listen && port == 0) return -1;

    memset(ss, 0, sizeof(*ss));
    struct sockaddr_in *sin4 = (struct sockaddr_in *)ss;
    if (inet_pton(AF_INET, host, &sin4->sin_addr) == 1) {
        sin4->sin_family = AF_INET;
        sin4->sin_port = htons((uint16_t)port);
        *slen = (socklen_t)sizeof(*sin4);
        *family = AF_INET;
        return 1;
    }
    struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)ss;
    if (inet_pton(AF_INET6, host, &sin6->sin6_addr) == 1) {
        sin6->sin6_family = AF_INET6;
        sin6->sin6_port = htons((uint16_t)port);
        *slen = (socklen_t)sizeof(*sin6);
        *family = AF_INET6;
        return 1;
    }
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res) return -1;
    if (res->ai_addrlen > sizeof(*ss)) { freeaddrinfo(res); return -1; }
    memcpy(ss, res->ai_addr, res->ai_addrlen);
    *slen = res->ai_addrlen;
    *family = res->ai_family;
    freeaddrinfo(res);
    return 1;
}

static const char *http_status_reason(uint32_t code) {
    switch (code) {
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    default:  return "OK";
    }
}

static void flush_sock_http_server(sock_ent_t *s, int force_flush) {
    size_t max_chunk = s->max_chunk;
    if (max_chunk == 0 || max_chunk > PSHD_MAX_FRAME - 4096u) max_chunk = PSHD_MAX_FRAME - 4096u;
    size_t off = 0;
    while (off < s->llen && s->credits > 0) {
        size_t rem = s->llen - off;
        uint8_t *cur = s->lbuf + off;
        size_t scan_max = rem < 32768u ? rem : 32768u;
        size_t hdr_end = 0;
        size_t delim_len = 0;
        for (size_t i = 0; i + 3u < scan_max; i++) {
            if (cur[i] == '\r' && cur[i + 1u] == '\n' &&
                cur[i + 2u] == '\r' && cur[i + 3u] == '\n') {
                hdr_end = i;
                delim_len = 4u;
                break;
            }
        }
        if (delim_len == 0) {
            if (rem >= 32768u || force_flush) {
                if (rem >= 32768u) { free_sock(s, 1, "http headers too large"); return; }
                off = s->llen;
            }
            break;
        }
        /* Parse request line: METHOD SP PATH SP HTTP/1.x */
        uint8_t *rl_end = (uint8_t *)memchr(cur, '\n', hdr_end);
        size_t rllen = rl_end ? (size_t)(rl_end - cur) : hdr_end;
        if (rllen > 0 && cur[rllen - 1u] == '\r') rllen--;
        uint8_t *sp1 = (uint8_t *)memchr(cur, ' ', rllen);
        if (!sp1 || sp1 == cur) { free_sock(s, 1, "malformed http request"); return; }
        size_t mlen = (size_t)(sp1 - cur);
        uint8_t *pstart = sp1 + 1u;
        size_t prem = rllen - mlen - 1u;
        uint8_t *sp2 = (uint8_t *)memchr(pstart, ' ', prem);
        if (!sp2 || sp2 == pstart) { free_sock(s, 1, "malformed http request"); return; }
        size_t plen = (size_t)(sp2 - pstart);
        uint8_t *vstart = sp2 + 1u;
        size_t vlen = (size_t)((cur + rllen) - vstart);
        int is_http10 = (vlen >= 8u && memcmp(vstart, "HTTP/1.0", 8) == 0);

        size_t hstart = rl_end ? (size_t)((rl_end - cur) + 1u) : hdr_end;
        size_t hlen = (hdr_end > hstart) ? (hdr_end - hstart) : 0u;
        const uint8_t *hptr = cur + hstart;

        /* Scan headers for Content-Length and Connection */
        uint64_t body_len = 0;
        int want_close = is_http10;
        size_t pos = 0;
        while (pos < hlen) {
            size_t ls = pos;
            while (pos < hlen && hptr[pos] != '\n') pos++;
            size_t le = pos;
            if (le > ls && hptr[le - 1u] == '\r') le--;
            if (pos < hlen && hptr[pos] == '\n') pos++;
            size_t ll = le - ls;
            if (ll >= 15u) {
                static const char cl_k[] = "content-length:";
                int m = 1;
                for (size_t k = 0; k < 15u; k++) {
                    uint8_t c = hptr[ls + k];
                    if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + ('a' - 'A'));
                    if (c != (uint8_t)cl_k[k]) { m = 0; break; }
                }
                if (m) {
                    size_t q = ls + 15u;
                    while (q < le && (hptr[q] == ' ' || hptr[q] == '\t')) q++;
                    uint64_t v = 0;
                    while (q < le && hptr[q] >= '0' && hptr[q] <= '9') {
                        v = v * 10u + (uint64_t)(hptr[q] - '0');
                        if (v > (uint64_t)PSHD_MAX_FRAME) { free_sock(s, 1, "http body too large"); return; }
                        q++;
                    }
                    body_len = v;
                }
            }
            if (ll >= 11u) {
                static const char cn_k[] = "connection:";
                int m = 1;
                for (size_t k = 0; k < 11u; k++) {
                    uint8_t c = hptr[ls + k];
                    if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + ('a' - 'A'));
                    if (c != (uint8_t)cn_k[k]) { m = 0; break; }
                }
                if (m) {
                    size_t q = ls + 11u;
                    while (q < le && (hptr[q] == ' ' || hptr[q] == '\t')) q++;
                    if (le - q >= 5u && strncasecmp((const char *)(hptr + q), "close", 5) == 0)
                        want_close = 1;
                    else if (le - q >= 10u && strncasecmp((const char *)(hptr + q), "keep-alive", 10) == 0)
                        want_close = 0;
                }
            }
        }
        if (body_len > max_chunk) {
            free_sock(s, 1, "http body exceeds max_chunk");
            return;
        }
        size_t hdr_total = hdr_end + delim_len;
        if (rem < hdr_total + (size_t)body_len) {
            if (force_flush) off = s->llen;
            break;
        }
        size_t total_wire = 24u + mlen + plen + hlen + (size_t)body_len;
        if (total_wire > PSHD_MAX_FRAME) {
            free_sock(s, 1, "http request exceeds max frame");
            return;
        }

        s->http_close_default = want_close;
        uint8_t h1[12], h2[4], h3[4], h4[4];
        pshd_put_u32(h1 + 0, s->id);
        pshd_put_u32(h1 + 4, s->listener_id);
        pshd_put_u32(h1 + 8, (uint32_t)mlen);
        pshd_put_u32(h2 + 0, (uint32_t)plen);
        pshd_put_u32(h3 + 0, (uint32_t)hlen);
        pshd_put_u32(h4 + 0, (uint32_t)body_len);
        struct iovec iov[8];
        int n = 0;
        iov[n].iov_base = h1; iov[n].iov_len = sizeof(h1); n++;
        iov[n].iov_base = (void *)cur; iov[n].iov_len = mlen; n++;
        iov[n].iov_base = h2; iov[n].iov_len = sizeof(h2); n++;
        iov[n].iov_base = (void *)pstart; iov[n].iov_len = plen; n++;
        iov[n].iov_base = h3; iov[n].iov_len = sizeof(h3); n++;
        if (hlen > 0) { iov[n].iov_base = (void *)hptr; iov[n].iov_len = hlen; n++; }
        iov[n].iov_base = h4; iov[n].iov_len = sizeof(h4); n++;
        if (body_len > 0) { iov[n].iov_base = (void *)(cur + hdr_total); iov[n].iov_len = (size_t)body_len; n++; }

        if (pshd_client_push_framev(s->owner, PSHD_MSG_HTTP_SRV_REQ, s->id, iov, n) < 0)
            break;
        size_t cost = body_len ? (size_t)body_len : 1u;
        s->credits = (cost >= s->credits) ? 0 : (s->credits - (uint32_t)cost);
        off += hdr_total + (size_t)body_len;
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

static void flush_sock_lines(sock_ent_t *s, int force_flush) {
    if (s->flags & PSHD_SOCK_HTTP_SERVER) {
        flush_sock_http_server(s, force_flush);
        return;
    }
    size_t max_chunk = s->max_chunk;
    if (max_chunk == 0 || max_chunk > PSHD_MAX_SOCK_DATA) max_chunk = PSHD_MAX_SOCK_DATA;
    size_t off = 0;

    if (s->flags & PSHD_SOCK_CONTENT_LENGTH) {
        while (off < s->llen && s->credits > 0) {
            size_t rem = s->llen - off;
            uint8_t *cur = s->lbuf + off;
            size_t hdr_total = 0, body_len = 0;
            int hr = pshd_parse_content_length_hdr(cur, rem, &hdr_total, &body_len);
            if (hr == 0) {
                if (force_flush) off = s->llen;
                break;
            }
            if (hr < 0 || body_len > max_chunk) {
                uint8_t *nl = (uint8_t *)memchr(cur, '\n', rem);
                if (nl) off += (size_t)(nl - cur) + 1u;
                else if (force_flush) off = s->llen;
                else break;
                continue;
            }
            if (rem < hdr_total + body_len) {
                if (force_flush) off = s->llen;
                break;
            }
            size_t cost = body_len ? body_len : 1u;
            if (cost > s->credits) break;
            if (emit_sock_data_ex(s, cur + hdr_total, body_len, 1) < 0) break;
            off += hdr_total + body_len;
        }
    } else if (s->flags & PSHD_SOCK_NUL_MODE) {
        while (off < s->llen && s->credits > 0) {
            size_t rem = s->llen - off;
            uint8_t *cur = s->lbuf + off;
            uint8_t *nul = (uint8_t *)memchr(cur, '\0', rem);
            if (nul) {
                size_t rec_len = (size_t)(nul - cur);
                if (rec_len <= max_chunk) {
                    size_t cost = rec_len ? rec_len : 1u;
                    if (cost > s->credits) break;
                    if (emit_sock_data_ex(s, cur, rec_len, 1) < 0) break;
                    off += rec_len + 1u;
                } else {
                    size_t emit = max_chunk;
                    if (emit > s->credits) emit = s->credits;
                    if (emit == 0) break;
                    if (emit_sock_data_ex(s, cur, emit, 0) < 0) break;
                    off += emit;
                }
            } else if (force_flush || rem >= max_chunk) {
                size_t emit = rem > max_chunk ? max_chunk : rem;
                if (emit > s->credits) emit = s->credits;
                if (emit == 0) break;
                if (emit_sock_data_ex(s, cur, emit, 0) < 0) break;
                off += emit;
            } else {
                break;
            }
        }
    } else {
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
    if ((s->flags & PSHD_SOCK_HTTP_SERVER) && pshd_bq_len(&s->out_q) == 0) {
        free_sock(s, 0, NULL);
        return 1;
    }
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
        if (s->flags & PSHD_SOCK_HTTP_SERVER) {
            free_sock(s, 0, NULL);
            return 1;
        }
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

    struct sockaddr_storage ss;
    socklen_t sslen = 0;
    int family = AF_UNIX;
    int is_tcp = parse_tcp_spec(path, 1, &ss, &sslen, &family);
    if (is_tcp < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid tcp address", 19);
        return;
    }
    if (!is_tcp && sp.path_len > PSHD_MAX_UNIX_PATH) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "unix socket path too long", 25);
        return;
    }

    if (!is_tcp && (sp.flags & PSHD_SOCK_UNLINK_STALE)) {
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode)) unlink(path);
    }

#if defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    int fd = socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int fd = socket(family, SOCK_STREAM, 0);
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

    uint16_t bound_port = 0;
    if (is_tcp) {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, (struct sockaddr *)&ss, sslen) < 0) {
            int berr = errno;
            close(fd);
            const char *msg = strerror(berr);
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
            return;
        }
        struct sockaddr_storage actual;
        socklen_t alen = sizeof(actual);
        if (getsockname(fd, (struct sockaddr *)&actual, &alen) == 0) {
            if (actual.ss_family == AF_INET)
                bound_port = ntohs(((struct sockaddr_in *)&actual)->sin_port);
            else if (actual.ss_family == AF_INET6)
                bound_port = ntohs(((struct sockaddr_in6 *)&actual)->sin6_port);
        }
    } else {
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
    }

    if (listen(fd, 128) < 0) {
        int lerr = errno;
        close(fd);
        if (!is_tcp) unlink(path);
        const char *msg = strerror(lerr);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
        return;
    }

    sock_ent_t *s = (sock_ent_t *)calloc(1, sizeof(*s));
    if (!s) {
        close(fd);
        if (!is_tcp) unlink(path);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "oom", 3);
        return;
    }
    s->slot = slot;
    s->is_listener = 1;
    s->is_tcp = is_tcp;
    s->owner = ci;
    s->id = pshd_alloc_id();
    s->fd = fd;
    s->flags = sp.flags;
    s->max_chunk = sp.max_chunk;
    memcpy(s->path, path, sp.path_len + 1);
    socks[slot] = s;
    socks_count++;
    sock_sync_io(s);

    if (is_tcp) {
        uint8_t ack[6];
        pshd_put_u32(ack + 0, s->id);
        pshd_put_u16(ack + 4, bound_port);
        pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 6);
    } else {
        uint8_t ack[4];
        pshd_put_u32(ack, s->id);
        pshd_client_push_frame(ci, PSHD_MSG_ACK, req_id, ack, 4);
    }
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

    char path[PSHD_MAX_SOCK_PATH + 1];
    memcpy(path, sp.path, sp.path_len);
    path[sp.path_len] = '\0';

    struct sockaddr_storage ss;
    socklen_t sslen = 0;
    int family = AF_UNIX;
    int is_tcp = parse_tcp_spec(path, 0, &ss, &sslen, &family);
    if (is_tcp < 0) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid tcp address", 19);
        return;
    }
    if (!is_tcp && sp.path_len > PSHD_MAX_UNIX_PATH) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "unix socket path too long", 25);
        return;
    }

#if defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    int fd = socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int fd = socket(family, SOCK_STREAM, 0);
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

    int crc;
    if (is_tcp) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        crc = connect(fd, (struct sockaddr *)&ss, sslen);
    } else {
        struct sockaddr_un su;
        memset(&su, 0, sizeof(su));
        su.sun_family = AF_UNIX;
        memcpy(su.sun_path, path, sp.path_len + 1);
        crc = connect(fd, (struct sockaddr *)&su, sizeof(su));
    }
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
    s->is_tcp = is_tcp;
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

void pshd_sock_handle_http_reply(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    if (plen < 20u) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid http_reply", 18);
        return;
    }
    size_t off = 0;
    uint32_t cid    = pshd_get_u32(pl + off); off += 4;
    uint32_t status = pshd_get_u32(pl + off); off += 4;
    uint32_t rflags = pshd_get_u32(pl + off); off += 4;
    uint32_t hlen   = pshd_get_u32(pl + off); off += 4;
    if (hlen > plen - off) return;
    const uint8_t *hptr = pl + off; off += hlen;
    if (off + 4u > plen) return;
    uint32_t blen = pshd_get_u32(pl + off); off += 4;
    if (blen > plen - off) return;
    const uint8_t *bptr = pl + off;

    sock_ent_t *s = find_owned_sock(ci, cid);
    if (!s || s->is_listener) return;

    int do_close = ((rflags & PSHD_HTTP_SRV_CLOSE) != 0) || s->http_close_default;
    int has_cl = has_ci_header(hptr, hlen, "content-length:");
    int has_cn = has_ci_header(hptr, hlen, "connection:");

    char head[256];
    int n = snprintf(head, sizeof(head), "HTTP/1.1 %u %s\r\n", status, http_status_reason(status));
    if (n <= 0 || (size_t)n >= sizeof(head)) return;
    if (!has_cl) {
        int w = snprintf(head + n, sizeof(head) - (size_t)n, "Content-Length: %u\r\n", blen);
        if (w > 0 && (size_t)(n + w) < sizeof(head)) n += w;
    }
    if (!has_cn) {
        int w = snprintf(head + n, sizeof(head) - (size_t)n, "Connection: %s\r\n",
                         do_close ? "close" : "keep-alive");
        if (w > 0 && (size_t)(n + w) < sizeof(head)) n += w;
    }

    if (pshd_bq_push(&s->out_q, head, (size_t)n, PSHD_STDINQ_LIMIT) < 0 ||
        (hlen > 0 && pshd_bq_push(&s->out_q, hptr, hlen, PSHD_STDINQ_LIMIT) < 0) ||
        pshd_bq_push(&s->out_q, "\r\n", 2u, PSHD_STDINQ_LIMIT) < 0 ||
        (blen > 0 && pshd_bq_push(&s->out_q, bptr, blen, PSHD_STDINQ_LIMIT) < 0)) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "http reply queue full", 21);
        return;
    }

    if (do_close) {
        s->eof_after_send = 1;
    } else {
        s->credits = s->max_chunk;
        if (s->llen > 0) flush_sock_lines(s, s->read_eof);
    }
    flush_sock_outq(s);
}

int pshd_sock_add_credits(int ci, uint32_t id, uint32_t add) {
    sock_ent_t *s = find_owned_sock(ci, id);
    if (!s || s->is_listener) return 0;
    uint64_t next = (uint64_t)s->credits + (uint64_t)add;
    s->credits = next > PSHD_MAX_FRAME ? (PSHD_MAX_FRAME - 32u) : (uint32_t)next;
    if (SOCK_FRAMED(s)) flush_sock_lines(s, s->read_eof);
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
        struct sockaddr_storage peer_ss;
        socklen_t peer_len = sizeof(peer_ss);
#if defined(__linux__) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
        int cfd = accept4(lst->fd, lst->is_tcp ? (struct sockaddr *)&peer_ss : NULL,
                          lst->is_tcp ? &peer_len : NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
        int cfd = accept(lst->fd, lst->is_tcp ? (struct sockaddr *)&peer_ss : NULL,
                         lst->is_tcp ? &peer_len : NULL);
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
        if (lst->is_tcp) {
            int one = 1;
            setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        }

        uint32_t peer_pid = 0;
        uint32_t peer_uid = (uint32_t)-1;
        char peer_addr[96];
        size_t peer_addr_len = 0;
        peer_addr[0] = '\0';
        if (lst->is_tcp) {
            char ip[INET6_ADDRSTRLEN];
            ip[0] = '\0';
            uint16_t pport = 0;
            if (peer_ss.ss_family == AF_INET) {
                const struct sockaddr_in *s4 = (const struct sockaddr_in *)&peer_ss;
                inet_ntop(AF_INET, &s4->sin_addr, ip, sizeof(ip));
                pport = ntohs(s4->sin_port);
                int w = snprintf(peer_addr, sizeof(peer_addr), "%s:%u", ip, (unsigned)pport);
                if (w > 0) peer_addr_len = (size_t)w;
            } else if (peer_ss.ss_family == AF_INET6) {
                const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)&peer_ss;
                inet_ntop(AF_INET6, &s6->sin6_addr, ip, sizeof(ip));
                pport = ntohs(s6->sin6_port);
                int w = snprintf(peer_addr, sizeof(peer_addr), "[%s]:%u", ip, (unsigned)pport);
                if (w > 0) peer_addr_len = (size_t)w;
            }
        } else {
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
        c->is_tcp = lst->is_tcp;
        c->owner = lst->owner;
        c->id = pshd_alloc_id();
        c->listener_id = lst->id;
        c->fd = cfd;
        c->flags = lst->flags;
        c->max_chunk = lst->max_chunk;
        c->credits = lst->max_chunk;
        socks[slot] = c;
        socks_count++;
        sock_sync_io(c);

        if (!(lst->flags & PSHD_SOCK_HTTP_SERVER)) {
            uint8_t msg[20];
            pshd_put_u32(msg + 0, lst->id);
            pshd_put_u32(msg + 4, c->id);
            pshd_put_u32(msg + 8, peer_pid);
            pshd_put_u32(msg + 12, peer_uid);
            if (peer_addr_len > 0) {
                pshd_put_u32(msg + 16, (uint32_t)peer_addr_len);
                struct iovec iov[2] = {
                    { msg, 20u },
                    { peer_addr, peer_addr_len },
                };
                pshd_client_push_framev(lst->owner, PSHD_MSG_SOCK_ACCEPT, c->id, iov, 2);
            } else {
                pshd_client_push_frame(lst->owner, PSHD_MSG_SOCK_ACCEPT, c->id, msg, 16);
            }
        }
    }
}

static void handle_conn_read(sock_ent_t *s) {
    uint8_t tmp[32768];
    size_t blim = sock_buf_limit(s);
    while (s->credits > 0) {
        size_t want = sizeof(tmp);
        if (SOCK_FRAMED(s)) {
            if (s->llen >= blim) break;
            if (want > blim - s->llen) want = blim - s->llen;
        } else {
            if (want > s->credits) want = s->credits;
            if (want > s->max_chunk) want = s->max_chunk;
        }
        ssize_t r = recv(s->fd, tmp, want, 0);
        if (r > 0) {
            if (SOCK_FRAMED(s)) {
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
            if (SOCK_FRAMED(s)) flush_sock_lines(s, 1);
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
