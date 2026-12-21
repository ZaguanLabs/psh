/*
 * regex.c
 *
 * This file is part of zsh, the Z shell.
 *
 * Copyright (c) 2007,2012 Phil Pennock
 * All Rights Reserved.
 *
 * Permission is hereby granted, without written agreement and without
 * license or royalty fees, to use, copy, modify, and distribute this
 * software and to distribute modified versions of this software for any
 * purpose, provided that the above copyright notice and the following
 * two paragraphs appear in all copies of this software.
 *
 * In no event shall Phil Pennock or the Zsh Development Group be liable
 * to any party for direct, indirect, special, incidental, or consequential
 * damages arising out of the use of this software and its documentation,
 * even if Phil Pennock and the Zsh Development Group have been advised of
 * the possibility of such damage.
 *
 * Phil Pennock and the Zsh Development Group specifically disclaim any
 * warranties, including, but not limited to, the implied warranties of
 * merchantability and fitness for a particular purpose.  The software
 * provided hereunder is on an "as is" basis, and Phil Pennock and the
 * Zsh Development Group have no obligation to provide maintenance,
 * support, updates, enhancements, or modifications.
 *
 */

#include "regex.mdh"
#include "regex.pro"

#include <regex.h>

/* we default to a vaguely modern syntax and set of capabilities */
#define ZREGEX_EXTENDED 0
/* if you want Basic syntax, make it an alternative options */

static void
zregex_regerrwarn(int r, regex_t *re, char *msg)
{
    char *errbuf;
    size_t errbufsz;

    errbufsz = regerror(r, re, NULL, 0);
    errbuf = zalloc(errbufsz*sizeof(char));
    regerror(r, re, errbuf, errbufsz);
    zwarn("%s: %s", msg, errbuf);
    zfree(errbuf, errbufsz);
}

static int
zregex_ctype_is_utf8(void)
{
#if defined(HAVE_NL_LANGINFO) && defined(CODESET)
    static const char *cached_utf8_cs;
    const char *cs = nl_langinfo(CODESET);
    if (cs && cs == cached_utf8_cs)
	return 1;
    if (cs && cs[0] == 'U' && cs[1] == 'T' && cs[2] == 'F' &&
	cs[3] == '-' && cs[4] == '8' && cs[5] == '\0') {
	cached_utf8_cs = cs;
	return 1;
    }
#endif
    return 0;
}

/* Rarest-byte AVX2 memchr-anchored substring search for pure-ASCII needles. */
static const char *
zregex_find_lit(const char *hay, size_t haylen,
		const char *needle, size_t nlen)
{
    static const unsigned char freq[128] = {
	1,1,1,1,1,1,1,1, 1,40,40,1,1,20,1,1,
	1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
	95,5,90,10,5,5,5,25, 20,20,15,10,85,30,45,35,
	40,40,35,30,30,30,30,30, 30,30,85,15,15,25,15,10,
	5,25,15,25,20,30,15,15, 20,25,5,8,20,20,25,25,
	20,5,25,30,30,15,8,15, 8,15,5,35,20,35,5,8,
	5,82,25,55,50,95,30,25, 60,75,5,15,55,40,75,80,
	35,5,70,70,85,45,15,25, 8,12,5,45,10,45,5,1
    };
    size_t best_k = 0, k;
    unsigned char best_f = 255, anchor_b;
    const char *cur, *end;

    if (nlen == 0 || nlen > haylen)
	return NULL;
    if (nlen == 1)
	return (const char *)memchr(hay, (unsigned char)needle[0], haylen);

    for (k = 0; k < nlen; k++) {
	unsigned char f = freq[(unsigned char)needle[k] & 0x7f];
	if (f < best_f) {
	    best_f = f;
	    best_k = k;
	}
    }
    anchor_b = (unsigned char)needle[best_k];
    cur = hay + best_k;
    end = hay + haylen - (nlen - 1) + best_k;
    while (cur < end) {
	const char *hit = (const char *)memchr(cur, anchor_b,
					       (size_t)(end - cur));
	if (!hit)
	    return NULL;
	if (memcmp(hit - best_k, needle, nlen) == 0)
	    return hit - best_k;
	cur = hit + 1;
    }
    return NULL;
}

/* Zero-copy peek of simple scalar $VAR / "$VAR" argument to avoid singsub()
 * duplicating megabyte-scale subjects onto the Zsh heap. */
static const char *
zregex_peek_simple_scalar(const char *raw)
{
    const char *p = raw, *id;
    char namebuf[64];
    int quoted = 0;
    size_t len = 0;
    Param pm;

    if (!raw)
	return NULL;
    if (*p == Dnull) {
	quoted = 1;
	p++;
    }
    if (*p != String && *p != Qstring)
	return NULL;
    p++;
    if (!((unsigned char)*p <= 0x7f &&
	  ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || *p == '_')))
	return NULL;
    id = p;
    while ((unsigned char)*p <= 0x7f &&
	   ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
	    (*p >= '0' && *p <= '9') || *p == '_')) {
	if (len >= sizeof(namebuf) - 1)
	    return NULL;
	namebuf[len++] = *p++;
    }
    if (quoted) {
	if (*p != Dnull)
	    return NULL;
	p++;
    }
    if (*p != '\0')
	return NULL;
    (void)id;
    namebuf[len] = '\0';
    pm = (Param)paramtab->getnode(paramtab, namebuf);
    if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD | PM_SPECIAL |
				  PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z |
				  PM_LOWER | PM_UPPER)) ||
	PM_TYPE(pm->node.flags) != PM_SCALAR)
	return NULL;
    return pm->u.str ? pm->u.str : "";
}

static int
zregex_raw_has_subst(const char *s)
{
    if (!s)
	return 1;
    while (*s) {
	if (*s == Meta && s[1]) {
	    s += 2;
	    continue;
	}
	if (*s == String || *s == Qstring || *s == Tick || *s == Qtick ||
	    *s == Inang || *s == Outang || *s == OutangProc)
	    return 1;
	s++;
    }
    return 0;
}

/* Zero-copy POSIX-ERE-exact fast path for pure-ASCII literal alternations
 * (lit_0|lit_1|...|lit_{k-1}, 1 <= k <= 8, each len >= 1, no ERE metachars).
 * Preserves strict left-to-right evaluation order of a[0] then a[1].
 * Returns 1 if handled (with *res_out set to 0 or 1), 0 to fall back to regcomp. */
static int
zregex_try_fast_lit_alt(char **a, const char **lh_out, const char **rhre_out,
			int *res_out)
{
    char rebuf[256];
    const char *alts[8];
    size_t alt_lens[8];
    int nalts = 0, i;
    size_t rlen = 0, lh_len, scan_len;
    const char *p, *best_pos = NULL;
    const char *lhstr_zshmeta = NULL, *rhre_zshmeta;
    size_t best_len = 0;

    if (!isset(CASEMATCH))
	return 0;
#ifdef MULTIBYTE_SUPPORT
    if (isset(MULTIBYTE) && MB_CUR_MAX > 1 && !zregex_ctype_is_utf8())
	return 0;
#endif

    /* Zero-copy peek a[0] when simple $VAR/"$VAR" AND a[1] has no substitutions
     * that could mutate a[0]; otherwise evaluate a[0] first to preserve exact
     * left-to-right Zsh evaluation order. */
    if (!zregex_raw_has_subst(a[1]))
	lhstr_zshmeta = zregex_peek_simple_scalar(a[0]);
    if (!lhstr_zshmeta) {
	lhstr_zshmeta = cond_str(a, 0, 0);
	*lh_out = lhstr_zshmeta;
    }
    rhre_zshmeta = cond_str(a, 1, 0);
    *rhre_out = rhre_zshmeta;

    /* Unmetafy rhre_zshmeta into rebuf and verify pure-ASCII non-meta literal alternation */
    for (p = rhre_zshmeta; *p; ) {
	unsigned char c = (unsigned char)*p++;
	if (c == (unsigned char)Meta) {
	    if (!*p) return 0;
	    c = (unsigned char)((*p++) ^ 32);
	}
	if (c == 0 || c >= 0x80 || rlen + 1 >= sizeof(rebuf))
	    return 0;
	switch (c) {
	case '.': case '^': case '$': case '*': case '+': case '?':
	case '[': case ']': case '(': case ')': case '\\': case '{': case '}':
	    return 0;
	default:
	    break;
	}
	rebuf[rlen++] = (char)c;
    }
    if (rlen == 0)
	return 0;
    rebuf[rlen] = '\0';

    /* Split on '|' requiring every alternative to be non-empty */
    {
	const char *seg = rebuf;
	const char *end = rebuf + rlen;
	const char *q;
	for (q = rebuf; q <= end; q++) {
	    if (q == end || *q == '|') {
		size_t slen = (size_t)(q - seg);
		if (slen == 0 || nalts >= 8)
		    return 0;
		alts[nalts] = seg;
		alt_lens[nalts] = slen;
		nalts++;
		seg = q + 1;
	    }
	}
    }

    /* Scan lhstr_zshmeta in-place up to the first embedded NUL (Meta ' '), if any.
     * Use AVX2 memchr(Meta) instead of 2-byte memmem for maximum throughput. */
    lh_len = strlen(lhstr_zshmeta);
    scan_len = lh_len;
    if (lh_len >= 2) {
	const char *mp = (const char *)memchr(lhstr_zshmeta,
					      (unsigned char)Meta, lh_len);
	while (mp) {
	    size_t off = (size_t)(mp - lhstr_zshmeta);
	    if (off + 1 < lh_len && mp[1] == ' ') {
		scan_len = off;
		break;
	    }
	    if (off + 2 >= lh_len)
		break;
	    mp = (const char *)memchr(mp + 2, (unsigned char)Meta,
				      lh_len - (off + 2));
	}
    }

    for (i = 0; i < nalts; i++) {
	size_t alen = alt_lens[i];
	size_t lim = scan_len;
	const char *hit;
	if (alen > scan_len)
	    continue;
	if (best_pos) {
	    size_t best_off = (size_t)(best_pos - lhstr_zshmeta);
	    if (alen <= scan_len - best_off)
		lim = best_off + alen;
	}
	hit = zregex_find_lit(lhstr_zshmeta, lim, alts[i], alen);
	if (hit) {
	    if (!best_pos || hit < best_pos ||
		(hit == best_pos && alen > best_len)) {
		best_pos = hit;
		best_len = alen;
	    }
	}
    }

    if (!best_pos) {
	*res_out = 0;
	return 1;
    }

    if (isset(BASHREMATCH)) {
	char **arr = (char **)zalloc(2 * sizeof(char *));
	arr[0] = ztrduppfx(best_pos, best_len);
	arr[1] = NULL;
	assignaparam("BASH_REMATCH", arr, 0);
    } else {
	size_t best_off = (size_t)(best_pos - lhstr_zshmeta);
	zlong offs = 0;
	char *s = ztrduppfx(best_pos, best_len);

	/* Compute char offset BEFORE assignsparam("MATCH", ...) so even
	 * self-aliasing [[ $MATCH =~ ... ]] never reads freed memory. */
	if (best_off > 0) {
	    const char *q = lhstr_zshmeta;
	    size_t rem = best_off;
#ifdef MULTIBYTE_SUPPORT
	    if (isset(MULTIBYTE) && MB_CUR_MAX > 1) {
		MB_METACHARINIT();
		while (rem > 0) {
		    if ((unsigned char)*q < 0x80) {
			offs++;
			q++;
			rem--;
		    } else {
			int cl = MB_METACHARLEN((char *)q);
			if (cl <= 0 || (size_t)cl > rem)
			    cl = 1;
			offs++;
			q += cl;
			rem -= (size_t)cl;
		    }
		}
	    } else
#endif
	    {
		if (!memchr(lhstr_zshmeta, Meta, best_off)) {
		    offs = (zlong)best_off;
		} else {
		    while (rem > 0) {
			if (*q == Meta && rem >= 2) {
			    q += 2;
			    rem -= 2;
			} else {
			    q++;
			    rem--;
			}
			offs++;
		    }
		}
	    }
	}
	assignsparam("MATCH", s, 0);
	assigniparam("MBEGIN", offs + !isset(KSHARRAYS), 0);
	assigniparam("MEND", offs + (zlong)best_len + !isset(KSHARRAYS) - 1, 0);
    }

    *res_out = 1;
    return 1;
}

/**/
static int
zcond_regex_match(char **a, int id)
{
    regex_t re;
    regmatch_t *m, *matches = NULL;
    size_t matchessz = 0;
    char *lhstr, *lhstr_zshmeta, *rhre, *rhre_zshmeta = NULL, *s, **arr, **x;
    int r, n, return_value, rcflags, reflags, nelem, start;

    rcflags = reflags = 0;
    return_value = 0; /* 1 => matched successfully */

    if (id == ZREGEX_EXTENDED) {
	const char *lh_eval = NULL, *rh_eval = NULL;
	if (zregex_try_fast_lit_alt(a, &lh_eval, &rh_eval, &return_value))
	    return return_value;
	lhstr_zshmeta = (char *)lh_eval;
	rhre_zshmeta = (char *)rh_eval;
    } else {
	lhstr_zshmeta = NULL;
    }

    if (!lhstr_zshmeta)
	lhstr_zshmeta = cond_str(a,0,0);
    if (!rhre_zshmeta)
	rhre_zshmeta = cond_str(a,1,0);

    lhstr = ztrdup(lhstr_zshmeta);
    unmetafy(lhstr, NULL);
    rhre = ztrdup(rhre_zshmeta);
    unmetafy(rhre, NULL);

    switch(id) {
    case ZREGEX_EXTENDED:
	rcflags |= REG_EXTENDED;
	if (!isset(CASEMATCH))
	    rcflags |= REG_ICASE;
	r = regcomp(&re, rhre, rcflags);
	if (r) {
	    zregex_regerrwarn(r, &re, "failed to compile regex");
	    goto CLEAN_BASEMETA;
	}
	/* re.re_nsub is number of parenthesized groups, we also need
	 * 1 for the 0 offset, which is the entire matched portion
	 */
	if ((int)re.re_nsub < 0) {
	    zwarn("INTERNAL ERROR: regcomp() returned "
		    "negative subpattern count %d", (int)re.re_nsub);
	    break;
	}
	matchessz = (re.re_nsub + 1) * sizeof(regmatch_t);
	matches = zalloc(matchessz);
	r = regexec(&re, lhstr, re.re_nsub+1, matches, reflags);
	if (r == REG_NOMATCH)
	    ; /* We do nothing when we fail to match. */
	else if (r == 0) {
	    return_value = 1;
	    if (isset(BASHREMATCH)) {
		start = 0;
		nelem = re.re_nsub + 1;
	    } else {
		start = 1;
		nelem = re.re_nsub;
	    }
	    arr = NULL; /* bogus gcc warning of used uninitialised */
	    /* entire matched portion + re_nsub substrings + NULL */
	    if (nelem) {
		arr = x = (char **) zalloc(sizeof(char *) * (nelem + 1));
		for (m = matches + start, n = start; n <= (int)re.re_nsub; ++n, ++m, ++x) {
		    *x = metafy(lhstr + m->rm_so, m->rm_eo - m->rm_so, META_DUP);
		}
		*x = NULL;
	    }
	    if (isset(BASHREMATCH)) {
		assignaparam("BASH_REMATCH", arr, 0);
	    } else {
		zlong offs;
		char *ptr;
		int clen, leftlen;

		m = matches;
		s = metafy(lhstr + m->rm_so, m->rm_eo - m->rm_so, META_DUP);
		assignsparam("MATCH", s, 0);
		/*
		 * Count the characters before the match.
		 */
		ptr = lhstr;
		leftlen = m->rm_so;
		offs = 0;
		MB_CHARINIT();
		while (leftlen) {
		    offs++;
		    clen = MB_CHARLEN(ptr, leftlen);
		    ptr += clen;
		    leftlen -= clen;
		}
		assigniparam("MBEGIN", offs + !isset(KSHARRAYS), 0);
		/*
		 * Add on the characters in the match.
		 */
		leftlen = m->rm_eo - m->rm_so;
		while (leftlen) {
		    offs++;
		    clen = MB_CHARLEN(ptr, leftlen);
		    ptr += clen;
		    leftlen -= clen;
		}
		assigniparam("MEND", offs + !isset(KSHARRAYS) - 1, 0);
		if (nelem) {
		    char **mbegin, **mend, **bptr, **eptr;
		    bptr = mbegin = (char **)zalloc(sizeof(char *)*(nelem+1));
		    eptr = mend = (char **)zalloc(sizeof(char *)*(nelem+1));

		    for (m = matches + start, n = 0;
			 n < nelem;
			 ++n, ++m, ++bptr, ++eptr)
		    {
			char buf[DIGBUFSIZE];
			if (m->rm_so < 0 || m->rm_eo < 0) {
			    *bptr = ztrdup("-1");
			    *eptr = ztrdup("-1");
			    continue;
			}
			ptr = lhstr;
			leftlen = m->rm_so;
			offs = 0;
			/* Find the start offset */
			MB_CHARINIT();
			while (leftlen) {
			    offs++;
			    clen = MB_CHARLEN(ptr, leftlen);
			    ptr += clen;
			    leftlen -= clen;
			}
			convbase(buf, offs + !isset(KSHARRAYS), 10);
			*bptr = ztrdup(buf);
			/* Continue to the end offset */
			leftlen = m->rm_eo - m->rm_so;
			while (leftlen ) {
			    offs++;
			    clen = MB_CHARLEN(ptr, leftlen);
			    ptr += clen;
			    leftlen -= clen;
			}
			convbase(buf, offs + !isset(KSHARRAYS) - 1, 10);
			*eptr = ztrdup(buf);
		    }
		    *bptr = *eptr = NULL;

		    setaparam("match", arr);
		    setaparam("mbegin", mbegin);
		    setaparam("mend", mend);
		}
	    }
	}
	else
	    zregex_regerrwarn(r, &re, "regex matching error");
	break;
    default:
	DPUTS(1, "bad regex option");
	return_value = 0;
	goto CLEAN_BASEMETA;
    }

    if (matches)
	zfree(matches, matchessz);
    regfree(&re);
CLEAN_BASEMETA:
    free(lhstr);
    free(rhre);
    return return_value;
}

static struct conddef cotab[] = {
    CONDDEF("regex-match", CONDF_INFIX, zcond_regex_match, 0, 0, ZREGEX_EXTENDED)
};


static struct features module_features = {
    NULL, 0,
    cotab, sizeof(cotab)/sizeof(*cotab),
    NULL, 0,
    NULL, 0,
    0
};


/**/
int
setup_(UNUSED(Module m))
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
