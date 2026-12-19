/*
 * pshd_sandbox.c — Unprivileged Linux sandboxing for pshd child jobs:
 *   - Landlock filesystem rulesets (--landlock-ro / -rw / -exec)
 *   - Classic BPF seccomp network denial (--no-net: blocks AF_INET/AF_INET6/AF_PACKET)
 *   - Extra per-job rlimits (--mem-max, --cpu-max, --nofile-max, --nproc-max)
 *
 * Pure Linux syscalls, zero external libraries, 0 bytes resident when unused.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pshd_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

static int landlock_abi_ver = 0;

uint32_t pshd_sandbox_probe_caps(void) {
    uint32_t caps = 0;
#if defined(__linux__)
#if defined(SYS_landlock_create_ruleset) && defined(LANDLOCK_CREATE_RULESET_VERSION)
    long abi = syscall(SYS_landlock_create_ruleset, NULL, (size_t)0,
                       (uint32_t)LANDLOCK_CREATE_RULESET_VERSION);
    if (abi >= 1) {
        landlock_abi_ver = (int)abi;
        caps |= PSHD_CAP_LANDLOCK;
    }
#endif
#if defined(PR_GET_SECCOMP) && defined(SECCOMP_MODE_FILTER)
    if (prctl(PR_GET_SECCOMP, 0, 0, 0, 0) >= 0) {
        caps |= PSHD_CAP_SECCOMP;
    }
#endif
#endif
    return caps;
}

int pshd_sandbox_needed(const pshd_submit_spec_t *sp) {
    if (!sp) return 0;
    return (sp->flags & PSHD_JOB_NO_NET) != 0 ||
           sp->landlock_count > 0 ||
           sp->rlimit_as > 0 ||
           sp->rlimit_cpu > 0 ||
           sp->rlimit_nofile > 0 ||
           sp->rlimit_nproc > 0;
}

static int apply_rlimit_capped(int resource, uint64_t val) {
    if (val == 0) return 0;
    struct rlimit cur;
    rlim_t target = (rlim_t)val;
    if (getrlimit(resource, &cur) == 0) {
        if (cur.rlim_max != RLIM_INFINITY && target > cur.rlim_max)
            target = cur.rlim_max;
    }
    struct rlimit rl;
    rl.rlim_cur = target;
    rl.rlim_max = target;
    return setrlimit(resource, &rl);
}

#if defined(__linux__) && defined(SYS_landlock_create_ruleset) && defined(SYS_landlock_add_rule) && defined(SYS_landlock_restrict_self)
static int apply_landlock(const pshd_submit_spec_t *sp) {
    int abi = landlock_abi_ver;
    if (abi < 1) {
#ifdef LANDLOCK_CREATE_RULESET_VERSION
        long v = syscall(SYS_landlock_create_ruleset, NULL, (size_t)0,
                         (uint32_t)LANDLOCK_CREATE_RULESET_VERSION);
        if (v >= 1) abi = (int)v;
#endif
    }
    if (abi < 1) {
        errno = ENOSYS;
        return -1;
    }

    uint64_t handled =
        LANDLOCK_ACCESS_FS_EXECUTE |
        LANDLOCK_ACCESS_FS_WRITE_FILE |
        LANDLOCK_ACCESS_FS_READ_FILE |
        LANDLOCK_ACCESS_FS_READ_DIR |
        LANDLOCK_ACCESS_FS_REMOVE_DIR |
        LANDLOCK_ACCESS_FS_REMOVE_FILE |
        LANDLOCK_ACCESS_FS_MAKE_CHAR |
        LANDLOCK_ACCESS_FS_MAKE_DIR |
        LANDLOCK_ACCESS_FS_MAKE_REG |
        LANDLOCK_ACCESS_FS_MAKE_SOCK |
        LANDLOCK_ACCESS_FS_MAKE_FIFO |
        LANDLOCK_ACCESS_FS_MAKE_BLOCK |
        LANDLOCK_ACCESS_FS_MAKE_SYM;
#ifdef LANDLOCK_ACCESS_FS_REFER
    if (abi >= 2) handled |= LANDLOCK_ACCESS_FS_REFER;
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) handled |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif

    struct landlock_ruleset_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.handled_access_fs = handled;

    int ruleset_fd = (int)syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), (uint32_t)0);
    if (ruleset_fd < 0) return -1;

    char pathbuf[PSHD_MAX_CWD_LEN + 1];
    for (uint32_t i = 0; i < sp->landlock_count; i++) {
        uint32_t plen = sp->landlock_lens[i];
        if (plen == 0 || plen > PSHD_MAX_CWD_LEN) {
            close(ruleset_fd);
            errno = EINVAL;
            return -1;
        }
        memcpy(pathbuf, sp->landlock_ptrs[i], plen);
        pathbuf[plen] = '\0';

        int pfd = open(pathbuf, O_PATH | O_CLOEXEC);
        if (pfd < 0) {
            int saved = errno;
            close(ruleset_fd);
            errno = saved;
            return -1;
        }
        struct stat st;
        int is_dir = (fstat(pfd, &st) == 0 && S_ISDIR(st.st_mode));
        uint64_t allowed = 0;
        uint32_t mode = sp->landlock_modes[i];
        if (mode == PSHD_LL_RO) {
            allowed = LANDLOCK_ACCESS_FS_READ_FILE;
            if (is_dir) allowed |= LANDLOCK_ACCESS_FS_READ_DIR;
        } else if (mode == PSHD_LL_RW) {
            allowed = LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE;
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
            if (abi >= 3) allowed |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif
            if (is_dir) {
                allowed |= LANDLOCK_ACCESS_FS_READ_DIR |
                           LANDLOCK_ACCESS_FS_REMOVE_DIR |
                           LANDLOCK_ACCESS_FS_REMOVE_FILE |
                           LANDLOCK_ACCESS_FS_MAKE_DIR |
                           LANDLOCK_ACCESS_FS_MAKE_REG |
                           LANDLOCK_ACCESS_FS_MAKE_SYM |
                           LANDLOCK_ACCESS_FS_MAKE_FIFO |
                           LANDLOCK_ACCESS_FS_MAKE_SOCK;
#ifdef LANDLOCK_ACCESS_FS_REFER
                if (abi >= 2) allowed |= LANDLOCK_ACCESS_FS_REFER;
#endif
            }
        } else if (mode == PSHD_LL_EXEC) {
            allowed = LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_EXECUTE;
            if (is_dir) allowed |= LANDLOCK_ACCESS_FS_READ_DIR;
        } else {
            close(pfd);
            close(ruleset_fd);
            errno = EINVAL;
            return -1;
        }

        struct landlock_path_beneath_attr pb;
        memset(&pb, 0, sizeof(pb));
        pb.allowed_access = allowed & handled;
        pb.parent_fd = pfd;
        int rc = (int)syscall(SYS_landlock_add_rule, ruleset_fd,
                              LANDLOCK_RULE_PATH_BENEATH, &pb, (uint32_t)0);
        int saved = errno;
        close(pfd);
        if (rc < 0) {
            close(ruleset_fd);
            errno = saved;
            return -1;
        }
    }

    int rc = (int)syscall(SYS_landlock_restrict_self, ruleset_fd, (uint32_t)0);
    int saved = errno;
    close(ruleset_fd);
    if (rc < 0) {
        errno = saved;
        return -1;
    }
    return 0;
}
#endif

#if defined(__linux__) && defined(SECCOMP_MODE_FILTER) && defined(SYS_socket)
static int apply_no_net_seccomp(void) {
#if defined(__x86_64__)
    const uint32_t native_arch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
    const uint32_t native_arch = AUDIT_ARCH_AARCH64;
#elif defined(__riscv) && (__riscv_xlen == 64)
    const uint32_t native_arch = AUDIT_ARCH_RISCV64;
#else
    errno = ENOSYS;
    return -1;
#endif

    struct sock_filter filter[] = {
        /* 0: Load arch */
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, arch)),
        /* 1: If arch == native_arch, skip 1; else deny (blocks 32-bit compat socketcall bypass) */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, native_arch, 1, 0),
        /* 2: Deny non-native arch with EACCES */
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EACCES & SECCOMP_RET_DATA)),
        /* 3: Load syscall nr */
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, nr)),
        /* 4: If nr == SYS_socket, inspect domain; else jump to ALLOW (offset 5 -> idx 10) */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)SYS_socket, 0, 5),
        /* 5: Load args[0] (socket domain) */
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, args[0])),
        /* 6: If AF_INET -> deny (idx 9) */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)AF_INET, 2, 0),
        /* 7: If AF_INET6 -> deny (idx 9) */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)AF_INET6, 1, 0),
        /* 8: If AF_PACKET -> deny (idx 9), else allow (idx 10) */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)AF_PACKET, 0, 1),
        /* 9: Return EACCES */
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EACCES & SECCOMP_RET_DATA)),
        /* 10: Allow */
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog;
    prog.len = (unsigned short)(sizeof(filter) / sizeof(filter[0]));
    prog.filter = filter;
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog);
}
#endif

int pshd_sandbox_apply(const pshd_submit_spec_t *sp) {
    if (!sp) return 0;

    if (sp->rlimit_as > 0 && apply_rlimit_capped(RLIMIT_AS, sp->rlimit_as) < 0)
        return -1;
    if (sp->rlimit_cpu > 0 && apply_rlimit_capped(RLIMIT_CPU, (uint64_t)sp->rlimit_cpu) < 0)
        return -1;
    if (sp->rlimit_nofile > 0 && apply_rlimit_capped(RLIMIT_NOFILE, (uint64_t)sp->rlimit_nofile) < 0)
        return -1;
#ifdef RLIMIT_NPROC
    if (sp->rlimit_nproc > 0 && apply_rlimit_capped(RLIMIT_NPROC, (uint64_t)sp->rlimit_nproc) < 0)
        return -1;
#endif

    int need_ll = sp->landlock_count > 0;
    int need_nn = (sp->flags & PSHD_JOB_NO_NET) != 0;
    if (!need_ll && !need_nn) return 0;

#if defined(__linux__)
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0)
        return -1;
#if defined(SYS_landlock_create_ruleset)
    if (need_ll && apply_landlock(sp) < 0)
        return -1;
#else
    if (need_ll) { errno = ENOSYS; return -1; }
#endif
#if defined(SECCOMP_MODE_FILTER) && defined(SYS_socket)
    if (need_nn && apply_no_net_seccomp() < 0)
        return -1;
#else
    if (need_nn) { errno = ENOSYS; return -1; }
#endif
    return 0;
#else
    errno = ENOSYS;
    return -1;
#endif
}
