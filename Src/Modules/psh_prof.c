/* SPDX-License-Identifier: Apache-2.0 */
/*
 * psh/prof — Opt-in native profiling & memory footprint module for psh
 * (zero core footprint unless explicitly loaded via `zmodload psh/prof`).
 *
 * Builtins:
 *   psh_memstat [-a assoc_name]
 *     Reads /proc/self/smaps_rollup, /proc/self/statm, and getrusage(RUSAGE_SELF),
 *     populates associative array PSH_MEMSTAT (or -a name), and sets REPLY to a
 *     one-line summary string.
 */

#include "psh_prof.mdh"
#include "psh_prof.pro"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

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

static struct builtin bintab[] = {
    BUILTIN("psh_memstat", BINF_HANDLES_OPTS, bin_psh_memstat, 0, -1, 0, NULL, NULL),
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
    return setfeatureenables(m, &module_features, NULL);
}

/**/
int
finish_(UNUSED(Module m))
{
    return 0;
}
