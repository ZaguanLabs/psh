/*
 * pshd_search.c — Native directory walker & fast content search for pshd.
 *
 * Features:
 *   - openat()+fdopendir()+d_type directory traversal (zero chdir, symlink-safe)
 *   - Scoped .gitignore rule evaluation + --ignore CSV + -g glob filtering
 *   - Binary file skipping (NUL check in first 4 KiB)
 *   - Fast literal search (memmem / ASCII case-insensitive) with 0 external libs
 *   - Optional PCRE2 regex search (-r) via lazy dlopen("libpcre2-8.so.0")
 *     (0 bytes mapped until -r is actually invoked)
 *   - Zero-copy memfd spill when results exceed PSHD_MAX_FRAME
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pshd_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define SEARCH_MAX_DEPTH_HARD 64
#define SEARCH_MAX_FILE_SIZE  (32u * 1024u * 1024u)
#define SEARCH_MAX_LINE_OUT   4096u
#define SEARCH_MAX_RESULTS    50000u
#define SEARCH_MAX_GLOBS      16
#define SEARCH_MAX_IGNORES    32

/* --- Lazy-dlopen libpcre2-8.so.0 bindings (ABI-stable opaque pointers) --- */

#define PCRE2_CASELESS_VAL 0x00000008u
#define PCRE2_UTF_VAL      0x00080000u
#define PCRE2_JIT_COMPLETE 0x00000001u

typedef void pcre2_code_t;
typedef void pcre2_match_data_t;

typedef pcre2_code_t *(*fn_pcre2_compile_8)(const uint8_t *, size_t, uint32_t, int *, size_t *, void *);
typedef int           (*fn_pcre2_jit_compile_8)(pcre2_code_t *, uint32_t);
typedef pcre2_match_data_t *(*fn_pcre2_md_create_8)(const pcre2_code_t *, void *);
typedef int           (*fn_pcre2_match_8)(const pcre2_code_t *, const uint8_t *, size_t, size_t, uint32_t, pcre2_match_data_t *, void *);
typedef size_t       *(*fn_pcre2_get_ovector_8)(pcre2_match_data_t *);
typedef void          (*fn_pcre2_code_free_8)(pcre2_code_t *);
typedef void          (*fn_pcre2_md_free_8)(pcre2_match_data_t *);

static struct {
    int attempted;
    int ready;
    void *dl;
    fn_pcre2_compile_8    compile;
    fn_pcre2_jit_compile_8 jit_compile;
    fn_pcre2_md_create_8  md_create;
    fn_pcre2_match_8      match;
    fn_pcre2_get_ovector_8 get_ovector;
    fn_pcre2_code_free_8  code_free;
    fn_pcre2_md_free_8    md_free;
} pcre2_api;

static int pcre2_ensure_loaded(void) {
    if (pcre2_api.attempted) return pcre2_api.ready ? 0 : -1;
    pcre2_api.attempted = 1;
    void *h = dlopen("libpcre2-8.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!h) h = dlopen("libpcre2-8.so", RTLD_LAZY | RTLD_LOCAL);
    if (!h) return -1;
    pcre2_api.dl          = h;
    pcre2_api.compile     = (fn_pcre2_compile_8)dlsym(h, "pcre2_compile_8");
    pcre2_api.jit_compile = (fn_pcre2_jit_compile_8)dlsym(h, "pcre2_jit_compile_8");
    pcre2_api.md_create   = (fn_pcre2_md_create_8)dlsym(h, "pcre2_match_data_create_from_pattern_8");
    pcre2_api.match       = (fn_pcre2_match_8)dlsym(h, "pcre2_match_8");
    pcre2_api.get_ovector = (fn_pcre2_get_ovector_8)dlsym(h, "pcre2_get_ovector_pointer_8");
    pcre2_api.code_free   = (fn_pcre2_code_free_8)dlsym(h, "pcre2_code_free_8");
    pcre2_api.md_free     = (fn_pcre2_md_free_8)dlsym(h, "pcre2_match_data_free_8");
    if (!pcre2_api.compile || !pcre2_api.md_create || !pcre2_api.match ||
        !pcre2_api.get_ovector || !pcre2_api.code_free || !pcre2_api.md_free) {
        dlclose(h);
        pcre2_api.dl = NULL;
        return -1;
    }
    pcre2_api.ready = 1;
    return 0;
}

/* --- Scoped .gitignore rules --- */

typedef struct {
    char *pat;
    char *base_rel;
    size_t base_len;
    uint8_t negated;
    uint8_t dir_only;
    uint8_t has_slash;
} gi_rule_t;

typedef struct {
    gi_rule_t *rules;
    size_t len;
    size_t cap;
} gi_stack_t;

static void gi_push_file(gi_stack_t *st, int dirfd, const char *base_rel, size_t base_len) {
    int fd = openat(dirfd, ".gitignore", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    struct stat sb;
    if (fstat(fd, &sb) < 0 || !S_ISREG(sb.st_mode) || sb.st_size <= 0 || sb.st_size > 262144) {
        close(fd);
        return;
    }
    char *buf = (char *)malloc((size_t)sb.st_size + 1u);
    if (!buf) { close(fd); return; }
    ssize_t nr = read(fd, buf, (size_t)sb.st_size);
    close(fd);
    if (nr <= 0) { free(buf); return; }
    buf[nr] = '\0';

    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        while (llen > 0 && (p[llen - 1] == '\r' || p[llen - 1] == ' ' || p[llen - 1] == '\t'))
            llen--;
        if (llen > 0 && p[0] != '#') {
            uint8_t neg = 0, dir_only = 0, has_slash = 0;
            const char *s = p;
            if (s[0] == '!') { neg = 1; s++; llen--; }
            if (llen > 0 && s[llen - 1] == '/') { dir_only = 1; llen--; }
            if (llen > 0 && s[0] == '/') { has_slash = 1; s++; llen--; }
            if (llen > 0) {
                for (size_t k = 0; k < llen; k++) {
                    if (s[k] == '/') { has_slash = 1; break; }
                }
                if (st->len >= st->cap) {
                    size_t nc = st->cap ? st->cap * 2u : 32u;
                    gi_rule_t *nr_arr = (gi_rule_t *)realloc(st->rules, nc * sizeof(*nr_arr));
                    if (!nr_arr) break;
                    st->rules = nr_arr;
                    st->cap = nc;
                }
                gi_rule_t *r = &st->rules[st->len];
                r->pat = (char *)malloc(llen + 1u);
                r->base_rel = base_len ? (char *)malloc(base_len + 1u) : NULL;
                if (r->pat && (base_len == 0 || r->base_rel)) {
                    memcpy(r->pat, s, llen);
                    r->pat[llen] = '\0';
                    if (base_len) {
                        memcpy(r->base_rel, base_rel, base_len);
                        r->base_rel[base_len] = '\0';
                    }
                    r->base_len = base_len;
                    r->negated = neg;
                    r->dir_only = dir_only;
                    r->has_slash = has_slash;
                    st->len++;
                } else {
                    free(r->pat);
                    free(r->base_rel);
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
}

static void gi_pop_to(gi_stack_t *st, size_t mark) {
    while (st->len > mark) {
        st->len--;
        free(st->rules[st->len].pat);
        free(st->rules[st->len].base_rel);
    }
}

static int gi_is_ignored(const gi_stack_t *st, const char *rel, size_t rlen,
                         const char *name, int is_dir) {
    int ignored = 0;
    for (size_t i = 0; i < st->len; i++) {
        const gi_rule_t *r = &st->rules[i];
        if (r->dir_only && !is_dir) continue;
        const char *sub_rel = rel;
        if (r->base_len > 0) {
            if (rlen <= r->base_len || memcmp(rel, r->base_rel, r->base_len) != 0 ||
                rel[r->base_len] != '/')
                continue;
            sub_rel = rel + r->base_len + 1u;
        }
        int matched = 0;
        if (r->has_slash) {
            matched = (fnmatch(r->pat, sub_rel, FNM_PATHNAME) == 0);
        } else {
            matched = (fnmatch(r->pat, name, 0) == 0);
        }
        if (matched) ignored = !r->negated;
    }
    return ignored;
}

/* --- Result buffer & matcher context --- */

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    size_t max_bytes;
} out_buf_t;

static void ob_append(out_buf_t *o, const void *data, size_t n) {
    if (n == 0) return;
    if (o->len + n > o->max_bytes) return;
    if (o->len + n > o->cap) {
        size_t nc = o->cap ? o->cap * 2u : 4096u;
        while (nc < o->len + n) nc *= 2u;
        if (nc > o->max_bytes) nc = o->max_bytes;
        uint8_t *nb = (uint8_t *)realloc(o->buf, nc);
        if (!nb) return;
        o->buf = nb;
        o->cap = nc;
    }
    memcpy(o->buf + o->len, data, n);
    o->len += n;
}

typedef struct {
    uint32_t flags;
    uint32_t max_matches;
    uint32_t max_depth;
    uint32_t matches;
    uint32_t files_scanned;
    int truncated;

    const uint8_t *pat;
    size_t pat_len;
    uint8_t *pat_lower; /* for ASCII icase literal search */

    pcre2_code_t *re;
    pcre2_match_data_t *re_md;

    char *globs[SEARCH_MAX_GLOBS];
    int n_globs;
    char *ignores[SEARCH_MAX_IGNORES];
    int n_ignores;

    gi_stack_t gi;
    out_buf_t out;
} search_ctx_t;

static int split_csv(const uint8_t *src, uint32_t len, char **dst, int max_n) {
    if (!src || len == 0) return 0;
    int n = 0;
    uint32_t pos = 0;
    while (pos < len && n < max_n) {
        uint32_t start = pos;
        while (pos < len && src[pos] != ',') pos++;
        uint32_t seg = pos - start;
        if (seg > 0) {
            char *s = (char *)malloc(seg + 1u);
            if (s) {
                memcpy(s, src + start, seg);
                s[seg] = '\0';
                dst[n++] = s;
            }
        }
        if (pos < len && src[pos] == ',') pos++;
    }
    return n;
}

static int name_in_ignores(const search_ctx_t *ctx, const char *name) {
    for (int i = 0; i < ctx->n_ignores; i++) {
        if (strcmp(ctx->ignores[i], name) == 0) return 1;
    }
    return 0;
}

static int path_matches_globs(const search_ctx_t *ctx, const char *rel, const char *name) {
    if (ctx->n_globs == 0) return 1;
    for (int i = 0; i < ctx->n_globs; i++) {
        const char *g = ctx->globs[i];
        if (strchr(g, '/')) {
            if (fnmatch(g, rel, FNM_PATHNAME) == 0) return 1;
        } else {
            if (fnmatch(g, name, 0) == 0) return 1;
        }
    }
    return 0;
}

static const uint8_t *find_literal_icase(const uint8_t *hay, size_t hlen,
                                         const uint8_t *needle_lc, size_t nlen) {
    if (nlen == 0) return hay;
    if (nlen > hlen) return NULL;
    uint8_t first = needle_lc[0];
    size_t limit = hlen - nlen;
    for (size_t i = 0; i <= limit; i++) {
        uint8_t c = hay[i];
        if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + ('a' - 'A'));
        if (c != first) continue;
        size_t j = 1;
        for (; j < nlen; j++) {
            uint8_t cj = hay[i + j];
            if (cj >= 'A' && cj <= 'Z') cj = (uint8_t)(cj + ('a' - 'A'));
            if (cj != needle_lc[j]) break;
        }
        if (j == nlen) return hay + i;
    }
    return NULL;
}

static void emit_record_path(search_ctx_t *ctx, const char *rel, size_t rlen) {
    uint8_t nul = 0;
    ob_append(&ctx->out, rel, rlen);
    ob_append(&ctx->out, &nul, 1);
    ctx->matches++;
    if (ctx->matches >= ctx->max_matches) ctx->truncated = 1;
}

static void emit_record_line(search_ctx_t *ctx, const char *rel, size_t rlen,
                             uint32_t lineno, const uint8_t *line, size_t llen) {
    if (llen > 0 && line[llen - 1] == '\r') llen--;
    if (llen > SEARCH_MAX_LINE_OUT) llen = SEARCH_MAX_LINE_OUT;
    char lnum[24];
    int nl = snprintf(lnum, sizeof(lnum), ":%u:", lineno);
    uint8_t nul = 0;
    ob_append(&ctx->out, rel, rlen);
    if (nl > 0) ob_append(&ctx->out, lnum, (size_t)nl);
    ob_append(&ctx->out, line, llen);
    ob_append(&ctx->out, &nul, 1);
    ctx->matches++;
    if (ctx->matches >= ctx->max_matches) ctx->truncated = 1;
}

static void search_file(search_ctx_t *ctx, int dirfd, const char *name,
                        const char *rel, size_t rlen) {
    if (ctx->pat_len == 0) {
        ctx->files_scanned++;
        emit_record_path(ctx, rel, rlen);
        return;
    }

    int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > SEARCH_MAX_FILE_SIZE) {
        close(fd);
        return;
    }
    size_t fsize = (size_t)st.st_size;
    ctx->files_scanned++;

    uint8_t *mapped = NULL;
    uint8_t *heap = NULL;
    const uint8_t *data = NULL;
    if (fsize >= 16384u) {
        void *m = mmap(NULL, fsize, PROT_READ, MAP_PRIVATE, fd, 0);
        if (m != MAP_FAILED) {
            mapped = (uint8_t *)m;
            data = mapped;
        }
    }
    if (!data) {
        heap = (uint8_t *)malloc(fsize + 16u);
        if (!heap) { close(fd); return; }
        size_t got = 0;
        while (got < fsize) {
            ssize_t r = read(fd, heap + got, fsize - got);
            if (r <= 0) {
                if (r < 0 && errno == EINTR) continue;
                break;
            }
            got += (size_t)r;
        }
        memset(heap + got, 0, 16u);
        fsize = got;
        data = heap;
    }
    close(fd);

    /* Fast binary detection: skip files with NUL bytes in first 4 KiB */
    size_t probe = fsize < 4096u ? fsize : 4096u;
    if (memchr(data, '\0', probe) != NULL) {
        if (mapped) munmap(mapped, (size_t)st.st_size);
        free(heap);
        return;
    }

    int files_only = (ctx->flags & PSHD_SEARCH_FILES_ONLY) != 0;
    int icase = (ctx->flags & PSHD_SEARCH_ICASE) != 0;
    int use_regex = (ctx->re != NULL);

    uint32_t lineno = 1;
    size_t pos = 0;
    while (pos < fsize && !ctx->truncated) {
        const uint8_t *nl = (const uint8_t *)memchr(data + pos, '\n', fsize - pos);
        size_t lend = nl ? (size_t)(nl - data) : fsize;
        size_t llen = lend - pos;
        const uint8_t *lptr = data + pos;

        int matched = 0;
        if (use_regex) {
            int rc = pcre2_api.match(ctx->re, lptr, llen, 0, 0, ctx->re_md, NULL);
            if (rc >= 0) matched = 1;
        } else if (icase) {
            if (find_literal_icase(lptr, llen, ctx->pat_lower, ctx->pat_len) != NULL)
                matched = 1;
        } else {
            if (llen >= ctx->pat_len && memmem(lptr, llen, ctx->pat, ctx->pat_len) != NULL)
                matched = 1;
        }

        if (matched) {
            if (files_only) {
                emit_record_path(ctx, rel, rlen);
                break;
            }
            emit_record_line(ctx, rel, rlen, lineno, lptr, llen);
        }
        lineno++;
        pos = nl ? (lend + 1u) : fsize;
    }

    if (mapped) munmap(mapped, (size_t)st.st_size);
    free(heap);
}

static void walk_dir(search_ctx_t *ctx, int dirfd, const char *rel, size_t rlen, uint32_t depth) {
    if (ctx->truncated) return;
    if (depth > ctx->max_depth || depth > SEARCH_MAX_DEPTH_HARD) return;

    size_t gi_mark = ctx->gi.len;
    if (!(ctx->flags & PSHD_SEARCH_NO_GITIGNORE)) {
        gi_push_file(&ctx->gi, dirfd, rel, rlen);
    }

    int dupfd = dup(dirfd);
    if (dupfd < 0) { gi_pop_to(&ctx->gi, gi_mark); return; }
    pshd_set_cloexec(dupfd);
    DIR *d = fdopendir(dupfd);
    if (!d) { close(dupfd); gi_pop_to(&ctx->gi, gi_mark); return; }

    struct dirent *de;
    char child_rel[PSHD_MAX_CWD_LEN + 2];
    int show_hidden = (ctx->flags & PSHD_SEARCH_HIDDEN) != 0;

    while (!ctx->truncated && (de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
            continue;
        if (!show_hidden && name[0] == '.') continue;
        if (name_in_ignores(ctx, name)) continue;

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

        int is_dir = 0, is_reg = 0;
#ifdef DT_DIR
        if (de->d_type == DT_DIR) is_dir = 1;
        else if (de->d_type == DT_REG) is_reg = 1;
        else if (de->d_type == DT_LNK) continue; /* never follow symlinks */
        else
#endif
        {
            struct stat st;
            if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) < 0) continue;
            if (S_ISDIR(st.st_mode)) is_dir = 1;
            else if (S_ISREG(st.st_mode)) is_reg = 1;
            else continue;
        }

        if (!(ctx->flags & PSHD_SEARCH_NO_GITIGNORE) &&
            gi_is_ignored(&ctx->gi, child_rel, clen, name, is_dir)) {
            continue;
        }

        if (is_dir) {
            if (depth < ctx->max_depth && depth < SEARCH_MAX_DEPTH_HARD) {
                int subfd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                if (subfd >= 0) {
                    walk_dir(ctx, subfd, child_rel, clen, depth + 1u);
                    close(subfd);
                }
            }
        } else if (is_reg) {
            if (path_matches_globs(ctx, child_rel, name)) {
                search_file(ctx, dirfd, name, child_rel, clen);
            }
        }
    }

    closedir(d);
    gi_pop_to(&ctx->gi, gi_mark);
}

void pshd_search_handle(int ci, uint32_t req_id, const uint8_t *pl, uint32_t plen) {
    /* [u32 flags][u32 max_matches][u32 max_depth]
     * [u32 root_len][root][u32 pat_len][pat][u32 glob_len][glob][u32 ign_len][ign] */
    if (plen < 28u) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid search payload", 22);
        return;
    }
    size_t off = 0;
    uint32_t flags       = pshd_get_u32(pl + off); off += 4;
    uint32_t max_matches = pshd_get_u32(pl + off); off += 4;
    uint32_t max_depth   = pshd_get_u32(pl + off); off += 4;

    uint32_t root_len = pshd_get_u32(pl + off); off += 4;
    if (root_len == 0 || root_len > PSHD_MAX_CWD_LEN || root_len > plen - off) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid search root", 19);
        return;
    }
    const uint8_t *root_p = pl + off; off += root_len;
    if (pshd_has_nul(root_p, root_len) || off + 4u > plen) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid search payload", 22);
        return;
    }

    uint32_t pat_len = pshd_get_u32(pl + off); off += 4;
    if (pat_len > 4096u || pat_len > plen - off) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid search pattern", 22);
        return;
    }
    const uint8_t *pat_p = pl + off; off += pat_len;
    if (off + 4u > plen) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid search payload", 22);
        return;
    }

    uint32_t glob_len = pshd_get_u32(pl + off); off += 4;
    if (glob_len > 1024u || glob_len > plen - off) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid search glob", 19);
        return;
    }
    const uint8_t *glob_p = pl + off; off += glob_len;
    if (off + 4u > plen) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid search payload", 22);
        return;
    }

    uint32_t ign_len = pshd_get_u32(pl + off); off += 4;
    if (ign_len > 1024u || off + ign_len != plen) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "invalid search ignore", 21);
        return;
    }
    const uint8_t *ign_p = pl + off;

    char root[PSHD_MAX_CWD_LEN + 1];
    memcpy(root, root_p, root_len);
    root[root_len] = '\0';

    int rootfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rootfd < 0) {
        const char *msg = strerror(errno);
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, msg, (uint32_t)strlen(msg));
        return;
    }

    search_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.flags = flags;
    ctx.max_matches = (max_matches == 0 || max_matches > SEARCH_MAX_RESULTS) ? 1000u : max_matches;
    ctx.max_depth = (max_depth == 0 || max_depth > SEARCH_MAX_DEPTH_HARD) ? SEARCH_MAX_DEPTH_HARD : max_depth;
    ctx.pat = pat_p;
    ctx.pat_len = pat_len;
    ctx.out.max_bytes = pshd_has_cap(PSHD_CAP_MEMFD) ? PSHD_MAX_MEMFD_CAP : (PSHD_MAX_FRAME - 64u);

    ctx.n_globs = split_csv(glob_p, glob_len, ctx.globs, SEARCH_MAX_GLOBS);
    ctx.n_ignores = split_csv(ign_p, ign_len, ctx.ignores, SEARCH_MAX_IGNORES);

    if (pat_len > 0 && (flags & PSHD_SEARCH_REGEX)) {
        if (pcre2_ensure_loaded() < 0) {
            close(rootfd);
            for (int i = 0; i < ctx.n_globs; i++) free(ctx.globs[i]);
            for (int i = 0; i < ctx.n_ignores; i++) free(ctx.ignores[i]);
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "libpcre2-8 unavailable", 22);
            return;
        }
        uint32_t opts = PCRE2_UTF_VAL | ((flags & PSHD_SEARCH_ICASE) ? PCRE2_CASELESS_VAL : 0u);
        int errcode = 0;
        size_t erroff = 0;
        ctx.re = pcre2_api.compile(pat_p, pat_len, opts, &errcode, &erroff, NULL);
        if (!ctx.re) {
            close(rootfd);
            for (int i = 0; i < ctx.n_globs; i++) free(ctx.globs[i]);
            for (int i = 0; i < ctx.n_ignores; i++) free(ctx.ignores[i]);
            char emsg[64];
            int el = snprintf(emsg, sizeof(emsg), "invalid regex (err %d at %zu)", errcode, erroff);
            pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, emsg, (uint32_t)el);
            return;
        }
        if (pcre2_api.jit_compile) pcre2_api.jit_compile(ctx.re, PCRE2_JIT_COMPLETE);
        ctx.re_md = pcre2_api.md_create(ctx.re, NULL);
    } else if (pat_len > 0 && (flags & PSHD_SEARCH_ICASE)) {
        ctx.pat_lower = (uint8_t *)malloc(pat_len);
        if (ctx.pat_lower) {
            for (size_t i = 0; i < pat_len; i++) {
                uint8_t c = pat_p[i];
                ctx.pat_lower[i] = (c >= 'A' && c <= 'Z') ? (uint8_t)(c + ('a' - 'A')) : c;
            }
        }
    }

    walk_dir(&ctx, rootfd, "", 0, 0);
    close(rootfd);

    uint32_t rflags = ctx.truncated ? PSHD_DONE_TRUNCATED : 0u;
    int out_memfd = -1;
    size_t inline_len = ctx.out.len;
    if (ctx.out.len > PSHD_MAX_FRAME - 32u && pshd_has_cap(PSHD_CAP_MEMFD)) {
        out_memfd = pshd_create_memfd(ctx.out.buf, ctx.out.len);
        if (out_memfd >= 0) {
            rflags |= PSHD_DONE_MEMFD;
            inline_len = 0;
        }
    }

    uint8_t hdr[16];
    pshd_put_u32(hdr + 0, ctx.matches);
    pshd_put_u32(hdr + 4, ctx.files_scanned);
    pshd_put_u32(hdr + 8, rflags);
    pshd_put_u32(hdr + 12, (uint32_t)ctx.out.len);
    struct iovec iov[2];
    iov[0].iov_base = hdr; iov[0].iov_len = sizeof(hdr);
    int niov = 1;
    if (inline_len > 0 && ctx.out.buf) {
        iov[1].iov_base = ctx.out.buf;
        iov[1].iov_len = inline_len;
        niov = 2;
    }
    pshd_client_push_framev_fd(ci, PSHD_MSG_SEARCH_RESP, req_id, iov, niov, out_memfd);

    if (ctx.re_md) pcre2_api.md_free(ctx.re_md);
    if (ctx.re) pcre2_api.code_free(ctx.re);
    free(ctx.pat_lower);
    free(ctx.out.buf);
    gi_pop_to(&ctx.gi, 0);
    free(ctx.gi.rules);
    for (int i = 0; i < ctx.n_globs; i++) free(ctx.globs[i]);
    for (int i = 0; i < ctx.n_ignores; i++) free(ctx.ignores[i]);
}

void pshd_search_teardown(void) {
    if (pcre2_api.dl) {
        dlclose(pcre2_api.dl);
        pcre2_api.dl = NULL;
        pcre2_api.ready = 0;
        pcre2_api.attempted = 0;
    }
}
