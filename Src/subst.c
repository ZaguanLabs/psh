/*
 * subst.c - various substitutions
 *
 * This file is part of zsh, the Z shell.
 *
 * Copyright (c) 1992-1997 Paul Falstad
 * All rights reserved.
 *
 * Permission is hereby granted, without written agreement and without
 * license or royalty fees, to use, copy, modify, and distribute this
 * software and to distribute modified versions of this software for any
 * purpose, provided that the above copyright notice and the following
 * two paragraphs appear in all copies of this software.
 *
 * In no event shall Paul Falstad or the Zsh Development Group be liable
 * to any party for direct, indirect, special, incidental, or consequential
 * damages arising out of the use of this software and its documentation,
 * even if Paul Falstad and the Zsh Development Group have been advised of
 * the possibility of such damage.
 *
 * Paul Falstad and the Zsh Development Group specifically disclaim any
 * warranties, including, but not limited to, the implied warranties of
 * merchantability and fitness for a particular purpose.  The software
 * provided hereunder is on an "as is" basis, and Paul Falstad and the
 * Zsh Development Group have no obligation to provide maintenance,
 * support, updates, enhancements, or modifications.
 *
 */

#include "zsh.mdh"
#include "subst.pro"

#define LF_ARRAY	1

/**/
char nulstring[] = {Nularg, '\0'};

/* Check for array assignent with entries like [key]=val.
 *
 * Insert Marker node, convert following nodes to list to alternate key
 * / val form, perform appropriate substitution, and return last
 * inserted (value) node if found.
 *
 * Caller to check errflag.
 */

/**/
static LinkNode
keyvalpairelement(LinkList list, LinkNode node)
{
    char *start, *end, *dat;

    if ((start = (char *)getdata(node)) &&
	start[0] == Inbrack &&
	(end = strchr(start+1, Outbrack)) &&
	/* ..]=value or ]+=Value */
	(end[1] == Equals ||
	 (end[1] == '+' && end[2] == Equals))) {
	static char marker[2] = { Marker, '\0' };
	static char marker_plus[3] = { Marker, '+', '\0' };
	*end = '\0';

	dat = start + 1;
	singsub(&dat);
	untokenize(dat);
	if (end[1] == '+') {
	    setdata(node, marker_plus);
	    node = insertlinknode(list, node, dat);
	    dat = end + 3;
	} else {
	    setdata(node, marker);
	    node = insertlinknode(list, node, dat);
	    dat = end + 2;
	}
	singsub(&dat);
	untokenize(dat);
	return insertlinknode(list, node, dat);
    }
    return NULL;
}

/* Do substitutions before fork. These are:
 *  - Process substitution: <(...), >(...), =(...)
 *  - Parameter substitution
 *  - Command substitution
 * Followed by
 *  - Quote removal
 *  - Brace expansion
 *  - Tilde and equals substitution
 *
 * "flag"s contains PREFORK_* flags, defined in zsh.h.
 *
 * "ret_flags" is used to return PREFORK_* values from nested parameter
 * substitutions.  It may be NULL in which case PREFORK_SUBEXP must not
 * appear in flags; any return value from below will be discarded.
 */

/**/
mod_export void
prefork(LinkList list, int flags, int *ret_flags)
{
    LinkNode node, insnode, stop = 0;
    int keep = 0, asssub = (flags & PREFORK_TYPESET) && isset(KSHTYPESET);
    int ret_flags_local = 0;
    int all_plain = !isset(SHFILEEXPANSION);
    if (!ret_flags)
	ret_flags = &ret_flags_local; /* will be discarded */

    queue_signals();
    node = firstnode(list);
    if (!node)
	all_plain = 0;
    while (node) {
	if ((flags & (PREFORK_SINGLE|PREFORK_ASSIGN)) == PREFORK_ASSIGN &&
	    (insnode = keyvalpairelement(list, node))) {
	    node = insnode;
	    incnode(node);
	    *ret_flags |= PREFORK_KEY_VALUE;
	    all_plain = 0;
	    continue;
	}
	if (errflag) {
	    unqueue_signals();
	    return;
	}
	if (isset(SHFILEEXPANSION)) {
	    /*
	     * Here and below we avoid taking the address
	     * of a void * and then pretending it's a char **
	     * instead of a void ** by a little inefficiency.
	     * This could be avoided with some extra linked list
	     * machinery, but that would need quite a lot of work
	     * to ensure consistency.  What we really need is
	     * templates...
	     */
	    char *cptr = (char *)getdata(node);
	    filesub(&cptr, flags & (PREFORK_TYPESET|PREFORK_ASSIGN));
	    /*
	     * The assignment is so simple it's not worth
	     * testing if cptr changed...
	     */
	    setdata(node, cptr);
	}
	else
	{
	    LinkNode orig_node = node;
	    *ret_flags &= ~PREFORK_PSH_NODE_PLAIN;
	    if (!(node = stringsubst(list, node,
				     flags & ~(PREFORK_TYPESET|PREFORK_ASSIGN),
				     ret_flags, asssub))) {
		unqueue_signals();
		return;
	    }
	    if (node != orig_node || !(*ret_flags & PREFORK_PSH_NODE_PLAIN))
		all_plain = 0;
	}
	incnode(node);
    }
    *ret_flags &= ~PREFORK_PSH_NODE_PLAIN;
    if (all_plain) {
	*ret_flags |= PREFORK_PSH_ALL_PLAIN;
	unqueue_signals();
	return;
    }
    if (isset(SHFILEEXPANSION)) {
	/*
	 * stringsubst() may insert new nodes, so doesn't work
	 * well in the same loop as file expansion.
	 */
	for (node = firstnode(list); node; incnode(node)) {
	    if (!(node = stringsubst(list, node,
				     flags & ~(PREFORK_TYPESET|PREFORK_ASSIGN),
				     ret_flags, asssub))) {
		unqueue_signals();
		return;
	    }
	}
    }
    for (node = firstnode(list); node; incnode(node)) {
	if (node == stop)
	    keep = 0;
	if (*(char *)getdata(node)) {
	    remnulargs(getdata(node));
	    if (unset(IGNOREBRACES) && !(flags & PREFORK_SINGLE)) {
		if (!keep)
		    stop = nextnode(node);
		while (hasbraces(getdata(node))) {
		    keep = 1;
		    xpandbraces(list, &node);
		}
	    }
	    if (unset(SHFILEEXPANSION)) {
		char *cptr = (char *)getdata(node);
		int fs_assign = flags & (PREFORK_TYPESET|PREFORK_ASSIGN);
		if (fs_assign || *cptr == Tilde || *cptr == Equals) {
		    filesub(&cptr, fs_assign);
		    setdata(node, cptr);
		}
	    }
	} else if (!(flags & PREFORK_SINGLE) &&
		   !(*ret_flags & PREFORK_KEY_VALUE) &&
		   !keep)
	    uremnode(list, node);
	if (errflag) {
	    unqueue_signals();
	    return;
	}
    }
    unqueue_signals();
}

/*
 * Perform $'...' quoting.  The arguments are
 *   strstart   The start of the string
 *   pstrdpos   Initially, *pstrdpos is the position where the $ of the $'
 *              occurs.  It will be updated to the next character after the
 *              last ' of the $'...'.
 * The return value is the entire allocated string from strstart on the heap.
 * Note the original string may be modified in the process.
 */
/**/
static char *
stringsubstquote(char *strstart, char **pstrdpos)
{
    int len;
    char *strdpos = *pstrdpos, *strsub, *strret;

    strsub = getkeystring(strdpos+2, &len,
			  GETKEYS_DOLLARS_QUOTE, NULL);
    len += 2;			/* measured from strdpos */

    if (strstart != strdpos) {
	*strdpos = '\0';
	if (strdpos[len])
	    strret = zhtricat(strstart, strsub, strdpos + len);
	else
	    strret = dyncat(strstart, strsub);
    } else if (strdpos[len])
	strret = dyncat(strsub, strdpos + len);
    else if (*strsub)
	strret = strsub;
    else {
	/* This ensures a $'' doesn't get elided. */
	strret = dupstring(nulstring);
    }

    *pstrdpos = strret + (strdpos - strstart) + strlen(strsub);

    return strret;
}

/*
 * Fast path for plain scalar/integer/positional parameter expansions:
 * $var, "$var", ${var}, "${var}", $1..$9, ${1}..${9} with no flags,
 * subscripts, modifiers, word splitting, or globsubst.
 * Returns 1 if handled (updating node data and *str), 0 to fall back to
 * paramsubst() without mutating *str or node.
 */
#ifdef __GNUC__
#define PSH_ALWAYS_INLINE static inline __attribute__((always_inline))
#define PSH_NOINLINE static __attribute__((noinline))
#else
#define PSH_ALWAYS_INLINE static inline
#define PSH_NOINLINE static
#endif

#define PSH_PARAMTAB_STD() \
    (paramtab == realparamtab && \
     paramtab->getnode == psh_std_getparamnode && \
     paramtab->hash == hasher && \
     paramtab->cmpnodes == strcmp)

PSH_ALWAYS_INLINE Param
subst_lookup_param(const char *idbeg, size_t idlen, unsigned hv)
{
    unsigned hsize = (unsigned)paramtab->hsize;
    unsigned bucket = ((hsize & (hsize - 1)) == 0) ? (hv & (hsize - 1))
						   : (hv % hsize);
    unsigned char c0 = (unsigned char)idbeg[0];
    HashNode hp;

    for (hp = paramtab->nodes[bucket]; hp; hp = hp->next) {
	if ((unsigned char)hp->nam[0] == c0 &&
	    (idlen == 1 || memcmp(hp->nam + 1, idbeg + 1, idlen - 1) == 0) &&
	    hp->nam[idlen] == '\0')
	    return (Param)hp;
    }
    return NULL;
}

PSH_ALWAYS_INLINE char *
subst_format_zlong(zlong iv, char *endp, size_t *len_out)
{
    zulong uv = (iv < 0) ? (zulong)0 - (zulong)iv : (zulong)iv;
    char *np = endp;
    *np = '\0';
    do {
	*--np = (char)('0' + (uv % 10));
	uv /= 10;
    } while (uv);
    if (iv < 0)
	*--np = '-';
    *len_out = (size_t)(endp - np);
    return np;
}

/* Parse a non-zero signed integer literal or plain PM_INTEGER variable name
 * inside a subscript.  Updates *sp past the parsed index and returns 1 on
 * success, 0 to fall back to paramsubst(). */
PSH_ALWAYS_INLINE int
subst_parse_sub_idx(char **sp, zlong *idx_out)
{
    char *sub = *sp;
    int neg = 0;

    if (*sub == '-' || *sub == Dash) {
	neg = 1;
	sub++;
    }
    if ((unsigned char)(*sub - '1') <= 8U) {
	zlong idx = 0;
	int digits = 0;
	while ((unsigned char)(*sub - '0') <= 9U && digits < 9) {
	    idx = idx * 10 + (*sub - '0');
	    sub++;
	    digits++;
	}
	if ((unsigned char)(*sub - '0') <= 9U)
	    return 0;
	*idx_out = neg ? -idx : idx;
	*sp = sub;
	return 1;
    }
    if (!neg && (unsigned char)*sub <= 0x7f &&
	(typtab[(unsigned char)*sub] & IIDENT) && !idigit(*sub)) {
	const char *ib = sub;
	unsigned ihv = 0;
	Param ipm;
	do {
	    ihv += (ihv << 5) + (unsigned char)*sub;
	    sub++;
	} while ((unsigned char)*sub <= 0x7f &&
		 (typtab[(unsigned char)*sub] & IIDENT));
	ipm = subst_lookup_param(ib, (size_t)(sub - ib), ihv);
	if (!ipm || (ipm->node.flags & (PM_UNSET|PM_AUTOLOAD)) ||
	    PM_TYPE(ipm->node.flags) != PM_INTEGER ||
	    ipm->gsu.i != &stdinteger_gsu ||
	    ipm->u.val == 0 ||
	    ipm->u.val > (zlong)0x7fffffff ||
	    ipm->u.val < -(zlong)0x7fffffff)
	    return 0;
	*idx_out = ipm->u.val;
	*sp = sub;
	return 1;
    }
    return 0;
}

/* Parse simple braced default/alternate suffix: :-lit, -lit, :+lit, +lit
 * where lit is empty or plain safe ASCII literal (no tokens/globs/expansions).
 * Sets *is_plus = 0 for '-' / ':-', 1 for '+' / ':+'. */
static inline int
subst_parse_simple_default(char *s, int *is_plus, int *colon,
			   const char **def_out, size_t *deflen_out,
			   char **fstr_out)
{
    int col = (*s == ':');
    char op;
    const char *def;

    if (col)
	s++;
    op = *s;
    if (op != '-' && op != Dash && op != '+')
	return 0;
    def = ++s;
    while (*s != Outbrace) {
	unsigned char c = (unsigned char)*s;
	if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	      (c >= '0' && c <= '9') || c == '_' || c == '.' ||
	      c == '/' || c == '-'))
	    return 0;
	s++;
    }
    *is_plus = (op == '+');
    *colon = col;
    *def_out = def;
    *deflen_out = (size_t)(s - def);
    *fstr_out = s + 1;
    return 1;
}

/* Parse a signed integer literal or plain PM_INTEGER variable name, optionally
 * followed by +N or -N (non-negative integer literal).  Allows 0 (caller checks
 * whether 0 is permitted). */
static int
subst_parse_sub_expr(char **sp, zlong *val_out)
{
    char *sub = *sp;
    zlong base = 0;
    int neg = 0;

    if (*sub == '-' || *sub == Dash) {
	neg = 1;
	sub++;
    }
    if ((unsigned char)(*sub - '0') <= 9U) {
	int digits = 0;
	while ((unsigned char)(*sub - '0') <= 9U && digits < 9) {
	    base = base * 10 + (*sub - '0');
	    sub++;
	    digits++;
	}
	if ((unsigned char)(*sub - '0') <= 9U)
	    return 0;
	if (neg)
	    base = -base;
    } else if (!neg && (unsigned char)*sub <= 0x7f &&
	       (typtab[(unsigned char)*sub] & IIDENT) && !idigit(*sub)) {
	const char *ib = sub;
	unsigned ihv = 0;
	Param ipm;
	do {
	    ihv += (ihv << 5) + (unsigned char)*sub;
	    sub++;
	} while ((unsigned char)*sub <= 0x7f &&
		 (typtab[(unsigned char)*sub] & IIDENT));
	ipm = subst_lookup_param(ib, (size_t)(sub - ib), ihv);
	if (!ipm || (ipm->node.flags & (PM_UNSET|PM_AUTOLOAD)) ||
	    PM_TYPE(ipm->node.flags) != PM_INTEGER ||
	    ipm->gsu.i != &stdinteger_gsu ||
	    ipm->u.val > 999999999LL || ipm->u.val < -999999999LL)
	    return 0;
	base = ipm->u.val;
    } else {
	return 0;
    }

    if (*sub == '+' || *sub == '-' || *sub == Dash) {
	int add = (*sub == '+');
	zlong delta = 0;
	int digits = 0;
	sub++;
	if ((unsigned char)(*sub - '0') > 9U)
	    return 0;
	while ((unsigned char)(*sub - '0') <= 9U && digits < 9) {
	    delta = delta * 10 + (*sub - '0');
	    sub++;
	    digits++;
	}
	if ((unsigned char)(*sub - '0') <= 9U)
	    return 0;
	base = add ? (base + delta) : (base - delta);
    }

    *val_out = base;
    *sp = sub;
    return 1;
}

static inline int
subst_is_glob_meta(unsigned char c)
{
    switch (c) {
    case '*': case '?': case '[': case ']': case '(': case ')':
    case '|': case '<': case '>': case '#': case '~': case '^':
    case '\\':
	return 1;
    default:
	return 0;
    }
}

/* Fast path for ${(j:SEP:)arr} and ${(j:SEP:)arr[e1,e2]} (0 <= seplen <= 16). */
PSH_NOINLINE int
try_simple_arr_join(LinkList l, LinkNode n, char **str, int qt, char *s)
{
    const char *idbeg, *sep;
    unsigned hv = 0;
    size_t idlen, seplen, vlen = 0, jlen, pl, sl;
    Param pm;
    int has_slice = 0;
    zlong idx1 = 0, idx2 = 0, s0 = 1, e0 = 0, k;
    char **arr = NULL;
    char *aptr = *str, *fstr, *ostr, *y, *dst;

    if (s[1] != 'j' || s[2] != ':')
	return 0;
    {
	char *sp = s + 3;
	sep = sp;
	while (*sp && *sp != ':') {
	    unsigned char uc = (unsigned char)*sp;
	    if (uc < 0x20 || uc >= 0x7f || uc == '\\' || uc == '$' ||
		uc == '`' || uc == '\'' || uc == '"' ||
		(size_t)(sp - sep) >= 16)
		return 0;
	    sp++;
	}
	if (*sp != ':' || (sp[1] != ')' && sp[1] != Outpar))
	    return 0;
	seplen = (size_t)(sp - sep);
	s = sp + 2;
    }

    if (!((unsigned char)*s <= 0x7f &&
	  (typtab[(unsigned char)*s] & IIDENT) && !idigit(*s)))
	return 0;
    if (!PSH_PARAMTAB_STD())
	return 0;
    idbeg = s;
    do {
	hv += (hv << 5) + (unsigned char)*s;
	s++;
    } while ((unsigned char)*s <= 0x7f &&
	     (typtab[(unsigned char)*s] & IIDENT));
    idlen = (size_t)(s - idbeg);

    if ((*s == '[' || *s == Inbrack) && !isset(KSHARRAYS)) {
	char close_br = (*s == Inbrack) ? Outbrack : ']';
	char *sub = s + 1;
	if (!subst_parse_sub_expr(&sub, &idx1) || *sub != ',')
	    return 0;
	sub++;
	if (!subst_parse_sub_expr(&sub, &idx2) || *sub != close_br)
	    return 0;
	s = sub + 1;
	has_slice = 1;
    }
    if (*s != Outbrace)
	return 0;
    fstr = s + 1;

    pm = subst_lookup_param(idbeg, idlen, hv);
    if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|
				  PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
				  PM_LOWER|PM_UPPER)))
	return 0;
    if (!psh_fast_arr_join_prep(pm, has_slice, idx1, idx2,
				&arr, &s0, &e0, &vlen))
	return 0;

    l->list.flags &= ~LF_ARRAY;
    ostr = (char *)getdata(n);
    pl = (size_t)(aptr - ostr);
    sl = !fstr[0] ? 0 : (!fstr[1] ? 1 : strlen(fstr));
    jlen = vlen + ((seplen && s0 < e0) ? (size_t)(e0 - s0) * seplen : 0);

    if (!pl && !sl && qt && !jlen) {
	y = dupstring(nulstring);
	setdata(n, (void *)y);
	*str = y + 1;
	return 1;
    }

    y = (char *)zhalloc(pl + jlen + sl + 1);
    if (pl)
	memcpy(y, ostr, pl);
    dst = y + pl;
    {
	const char *slab;
	size_t scount;
	if (s0 <= e0 && psh_slab_get_ascii_raw(pm, &slab, &scount)) {
	    const char *sp = slab + ((size_t)s0 << 1);
	    if (!seplen) {
		for (k = s0; k <= e0; k++) {
		    *dst++ = *sp;
		    sp += 2;
		}
	    } else if (seplen == 1) {
		char sc = sep[0];
		for (k = s0; k <= e0; k++) {
		    if (k > s0)
			*dst++ = sc;
		    *dst++ = *sp;
		    sp += 2;
		}
	    } else {
		for (k = s0; k <= e0; k++) {
		    if (k > s0) {
			memcpy(dst, sep, seplen);
			dst += seplen;
		    }
		    *dst++ = *sp;
		    sp += 2;
		}
	    }
	} else {
	    for (k = s0; k <= e0; k++) {
		const char *e = arr[k];
		if (seplen && k > s0) {
		    if (seplen == 1)
			*dst++ = sep[0];
		    else {
			memcpy(dst, sep, seplen);
			dst += seplen;
		    }
		}
		if (e[0]) {
		    if (!e[1]) {
			*dst++ = e[0];
		    } else {
			size_t el = strlen(e);
			memcpy(dst, e, el);
			dst += el;
		    }
		}
	    }
	}
    }
    memcpy(dst, fstr, sl + 1);
    setdata(n, (void *)y);
    *str = y + pl + jlen + (sl == 1 && fstr[0] == Dnull ? 1 : 0);
    return 1;
}

/* Fast path for ${arr[(i)PAT]} and ${arr[(ib:EXPR:)PAT]} where PAT is a
 * single-character ASCII bracket class or plain literal / $var needle. */
PSH_NOINLINE int
try_simple_arr_revsearch(LinkList l, LinkNode n, char **str, int qt,
			 const char *idbeg, size_t idlen, unsigned hv,
			 char close_br, char *sub)
{
    char *p = sub + 1;
    int seen_i = 0, seen_b = 0;
    zlong beg = 0, res = 0;
    Param pm;
    char *aptr = *str, *fstr, *ostr, *y;
    char numbuf[32];
    const char *val;
    size_t vlen, pl, sl;

    while (*p && *p != ')' && *p != Outpar) {
	if (*p == 'i') {
	    seen_i = 1;
	    p++;
	} else if (*p == 'b' && p[1] == ':') {
	    zlong beg_val = 0;
	    p += 2;
	    if (!subst_parse_sub_expr(&p, &beg_val) || *p != ':')
		return 0;
	    if (beg_val < 0)
		return 0;
	    beg = (beg_val > 0) ? (beg_val - 1) : 0;
	    seen_b = 1;
	    p++;
	} else {
	    return 0;
	}
    }
    if (!seen_i || (*p != ')' && *p != Outpar))
	return 0;
    p++;

    pm = subst_lookup_param(idbeg, idlen, hv);
    if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|
				  PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
				  PM_LOWER|PM_UPPER)) ||
	PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu)
	return 0;

    if (*p == '[' || *p == Inbrack) {
	uint64_t mask[2] = { 0, 0 };
	int negated = 0, has_posix = 0, first = 1;

	p++;
	if (*p == '^' || *p == Hat || *p == '!') {
	    negated = 1;
	    p++;
	}
	while (*p && *p != ']' && *p != Outbrack) {
	    if ((*p == '[' || *p == Inbrack) && p[1] == ':') {
		const char *cn = p + 2;
		const char *ce = cn;
		int c;
		while (*ce >= 'a' && *ce <= 'z')
		    ce++;
		if (ce == cn || ce[0] != ':' ||
		    (ce[1] != ']' && ce[1] != Outbrack))
		    return 0;
		{
		    size_t cl = (size_t)(ce - cn);
		    if (cl == 5 && memcmp(cn, "alpha", 5) == 0) {
			for (c = 1; c <= 127; c++)
			    if (isalpha(c))
				mask[c >> 6] |= 1ULL << (c & 63);
		    } else if (cl == 5 && memcmp(cn, "digit", 5) == 0) {
			for (c = 1; c <= 127; c++)
			    if (isdigit(c))
				mask[c >> 6] |= 1ULL << (c & 63);
		    } else if (cl == 5 && memcmp(cn, "alnum", 5) == 0) {
			for (c = 1; c <= 127; c++)
			    if (isalnum(c))
				mask[c >> 6] |= 1ULL << (c & 63);
		    } else if (cl == 5 && memcmp(cn, "space", 5) == 0) {
			for (c = 1; c <= 127; c++)
			    if (isspace(c))
				mask[c >> 6] |= 1ULL << (c & 63);
		    } else if (cl == 6 && memcmp(cn, "xdigit", 6) == 0) {
			for (c = 1; c <= 127; c++)
			    if (isxdigit(c))
				mask[c >> 6] |= 1ULL << (c & 63);
		    } else if (cl == 5 && memcmp(cn, "lower", 5) == 0) {
			for (c = 1; c <= 127; c++)
			    if (islower(c))
				mask[c >> 6] |= 1ULL << (c & 63);
		    } else if (cl == 5 && memcmp(cn, "upper", 5) == 0) {
			for (c = 1; c <= 127; c++)
			    if (isupper(c))
				mask[c >> 6] |= 1ULL << (c & 63);
		    } else {
			return 0;
		    }
		}
		has_posix = 1;
		p = (char *)ce + 2;
	    } else if (*p == String || *p == Qstring) {
		char *q = p + 1;
		int vbrace = 0;
		const char *vb;
		unsigned vhv = 0;
		Param vpm;
		const char *vs;

		if (*q == Inbrace) {
		    vbrace = 1;
		    q++;
		}
		if (!((unsigned char)*q <= 0x7f &&
		      (typtab[(unsigned char)*q] & IIDENT) && !idigit(*q)))
		    return 0;
		vb = q;
		do {
		    vhv += (vhv << 5) + (unsigned char)*q;
		    q++;
		} while ((unsigned char)*q <= 0x7f &&
			 (typtab[(unsigned char)*q] & IIDENT));
		if (vbrace) {
		    if (*q != Outbrace)
			return 0;
		    q++;
		}
		if (*q == '-' || *q == Dash)
		    return 0;
		vpm = subst_lookup_param(vb, (size_t)(q - vb - vbrace), vhv);
		if (!vpm || (vpm->node.flags & (PM_UNSET|PM_AUTOLOAD|
						PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
						PM_LOWER|PM_UPPER)) ||
		    PM_TYPE(vpm->node.flags) != PM_SCALAR ||
		    vpm->gsu.s != &stdscalar_gsu)
		    return 0;
		vs = vpm->u.str ? vpm->u.str : "";
		for (; *vs; vs++) {
		    unsigned char vc = (unsigned char)*vs;
		    if (vc > 0x7f || vc == '[' || vc == ']' || vc == '\\' ||
			vc == '-' || vc == '^' || vc == '!' || vc == ':')
			return 0;
		    mask[vc >> 6] |= 1ULL << (vc & 63);
		}
		p = q;
	    } else if (*p == Bnull && !qt) {
		unsigned char ec;
		if (p[1] == '"') {
		    ec = '"';
		    p += 2;
		} else if (p[1] == '\\' && p[2] == Bnull && p[3] == '\\') {
		    ec = '\\';
		    p += 4;
		} else {
		    return 0;
		}
		if (*p == '-' || *p == Dash)
		    return 0;
		mask[ec >> 6] |= 1ULL << (ec & 63);
	    } else {
		unsigned char c1;
		if (*p == Dash) {
		    c1 = '-';
		} else if ((unsigned char)*p >= 1 && (unsigned char)*p <= 0x7f &&
			   *p != '[' && *p != '\\' && *p != '\'' && *p != '"' &&
			   *p != '`' && *p != '~' && *p != '=' &&
			   *p != '(' && *p != ')') {
		    c1 = (unsigned char)*p;
		} else {
		    return 0;
		}
		p++;
		if ((*p == '-' || *p == Dash) &&
		    p[1] != ']' && p[1] != Outbrack) {
		    unsigned char c2;
		    if (c1 == '-')
			return 0;
		    p++;
		    if ((unsigned char)*p < 1 || (unsigned char)*p > 0x7f ||
			*p == '[' || *p == ']' || *p == '\\' || *p == '-' ||
			*p == '\'' || *p == '"' || *p == '`' || *p == '~' ||
			*p == '=' || *p == '(' || *p == ')')
			return 0;
		    c2 = (unsigned char)*p++;
		    for (; c1 <= c2; c1++)
			mask[c1 >> 6] |= 1ULL << (c1 & 63);
		} else {
		    mask[c1 >> 6] |= 1ULL << (c1 & 63);
		}
	    }
	    first = 0;
	}
	if (first || (*p != ']' && *p != Outbrack))
	    return 0;
	p++;
	if (*p != close_br || p[1] != Outbrace)
	    return 0;
	fstr = p + 2;

	if (negated) {
	    mask[0] = (~mask[0]) & ~1ULL;
	    mask[1] = ~mask[1];
	}
	if (!psh_fast_arr_revsearch_class(pm, beg, mask, negated, has_posix,
					  &res))
	    return 0;
    } else if (*p == String || *p == Qstring) {
	char *q = p + 1;
	int vbrace = 0;
	const char *vb, *vs;
	unsigned vhv = 0;
	Param vpm;
	size_t nlen = 0;

	if (*q == Inbrace) {
	    vbrace = 1;
	    q++;
	}
	if (!((unsigned char)*q <= 0x7f &&
	      (typtab[(unsigned char)*q] & IIDENT) && !idigit(*q)))
	    return 0;
	vb = q;
	do {
	    vhv += (vhv << 5) + (unsigned char)*q;
	    q++;
	} while ((unsigned char)*q <= 0x7f &&
		 (typtab[(unsigned char)*q] & IIDENT));
	if (vbrace) {
	    if (*q != Outbrace)
		return 0;
	    q++;
	}
	if (*q != close_br || q[1] != Outbrace)
	    return 0;
	fstr = q + 2;

	vpm = subst_lookup_param(vb, (size_t)(q - vb - vbrace), vhv);
	if (!vpm || (vpm->node.flags & (PM_UNSET|PM_AUTOLOAD|
					PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
					PM_LOWER|PM_UPPER)) ||
	    PM_TYPE(vpm->node.flags) != PM_SCALAR ||
	    vpm->gsu.s != &stdscalar_gsu)
	    return 0;
	vs = vpm->u.str ? vpm->u.str : "";
	while (vs[nlen]) {
	    unsigned char vc = (unsigned char)vs[nlen];
	    if (vc > 0x7f || subst_is_glob_meta(vc))
		return 0;
	    nlen++;
	}
	if (!psh_fast_arr_revsearch_lit(pm, beg, vs, nlen, &res))
	    return 0;
    } else {
	const char *lb = p;
	while (*p && *p != close_br) {
	    unsigned char lc = (unsigned char)*p;
	    if (lc < 0x20 || lc > 0x7e || subst_is_glob_meta(lc) ||
		lc == '$' || lc == '\'' || lc == '"' || lc == '`' ||
		lc == '=' || lc == '{' || lc == '}' || lc == ',')
		return 0;
	    p++;
	}
	if (*p != close_br || p[1] != Outbrace)
	    return 0;
	fstr = p + 2;
	if (!psh_fast_arr_revsearch_lit(pm, beg, lb, (size_t)(p - lb), &res))
	    return 0;
    }

    (void)seen_b;
    val = subst_format_zlong(res, numbuf + sizeof(numbuf) - 1, &vlen);
    l->list.flags &= ~LF_ARRAY;
    ostr = (char *)getdata(n);
    pl = (size_t)(aptr - ostr);
    sl = !fstr[0] ? 0 : (!fstr[1] ? 1 : strlen(fstr));

    if (!pl && !sl) {
	y = (char *)zhalloc(vlen + 1);
	memcpy(y, val, vlen);
	y[vlen] = '\0';
	setdata(n, (void *)y);
	*str = y + vlen;
	return 1;
    }
    y = (char *)zhalloc(pl + vlen + sl + 1);
    if (pl)
	memcpy(y, ostr, pl);
    memcpy(y + pl, val, vlen);
    memcpy(y + pl + vlen, fstr, sl + 1);
    setdata(n, (void *)y);
    *str = y + pl + vlen + (sl == 1 && fstr[0] == Dnull ? 1 : 0);
    return 1;
}

/* Parse a simple associative-array subscript key starting after '[' or Inbrack.
 * Accepts plain ASCII/UTF-8 non-token literal keys (not starting with '(', not
 * '*' or '@', no nested '[', ']', quotes, backslashes, or tokens) or a single
 * simple $kvar / "$kvar" scalar/integer parameter reference. */
static int
subst_parse_hash_key(char *sub, char close_br, char keybuf[256],
		     const char **key_out, char **after_br_out)
{
    char *p = sub;
    size_t n = 0;

    if (*p == close_br || *p == '(' || *p == Inpar)
	return 0;

    while (*p && *p != close_br) {
	unsigned char c = (unsigned char)*p;
	if (c == (unsigned char)String || c == (unsigned char)Qstring ||
	    (c == (unsigned char)Dnull && p[1] == Qstring)) {
	    int dq = (c == (unsigned char)Dnull);
	    char *kp = p + (dq ? 2 : 1);
	    int braced = 0;
	    const char *idbeg;
	    unsigned hv = 0;
	    size_t idlen;
	    Param kpm;

	    if (*kp == Inbrace) {
		braced = 1;
		kp++;
	    }
	    if (!((unsigned char)*kp <= 0x7f &&
		  (typtab[(unsigned char)*kp] & IIDENT) && !idigit(*kp)))
		return 0;
	    idbeg = kp;
	    do {
		hv += (hv << 5) + (unsigned char)*kp;
		kp++;
	    } while ((unsigned char)*kp <= 0x7f &&
		     (typtab[(unsigned char)*kp] & IIDENT));
	    idlen = (size_t)(kp - idbeg);
	    if (braced) {
		if (*kp != Outbrace)
		    return 0;
		kp++;
	    }
	    if (dq) {
		if (*kp != Dnull)
		    return 0;
		kp++;
	    }
	    kpm = subst_lookup_param(idbeg, idlen, hv);
	    if (!kpm || (kpm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL|
					    PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
					    PM_LOWER|PM_UPPER)))
		return 0;
	    if (PM_TYPE(kpm->node.flags) == PM_SCALAR &&
		kpm->gsu.s == &stdscalar_gsu) {
		const char *ks = kpm->u.str ? kpm->u.str : "";
		size_t kl = strlen(ks);
		if (n == 0 && *kp == close_br) {
		    if (!*ks || ((ks[0] == '*' || ks[0] == '@') && ks[1] == '\0'))
			return 0;
		    *key_out = ks;
		    *after_br_out = kp + 1;
		    return 1;
		}
		if (n + kl >= 255)
		    return 0;
		if (kl) {
		    memcpy(keybuf + n, ks, kl);
		    n += kl;
		}
	    } else if (PM_TYPE(kpm->node.flags) == PM_INTEGER &&
		       kpm->gsu.i == &stdinteger_gsu &&
		       (kpm->base == 0 || kpm->base == 10 || kpm->base == -10)) {
		char nbuf[32];
		size_t kl;
		const char *ns = subst_format_zlong(kpm->u.val,
						    nbuf + sizeof(nbuf) - 1, &kl);
		if (n + kl >= 255)
		    return 0;
		memcpy(keybuf + n, ns, kl);
		n += kl;
	    } else {
		return 0;
	    }
	    p = kp;
	    continue;
	}
	if (c == '[' || c == ']' || c == Inbrack || c == Outbrack ||
	    c == '\\' || c == '\'' || c == '"' || c == Snull || c == Dnull ||
	    c == '$' || c == '`' || c == Meta || itok((char)c) || n >= 255)
	    return 0;
	keybuf[n++] = (char)c;
	p++;
    }
    if (*p != close_br || n == 0)
	return 0;
    if (n == 1 && (keybuf[0] == '*' || keybuf[0] == '@'))
	return 0;
    keybuf[n] = '\0';
    *key_out = keybuf;
    *after_br_out = p + 1;
    return 1;
}

/* Recognize ##[[:space:]]# (dir=1) or %%[[:space:]]# (dir=2) immediately
 * followed by Outbrace under EXTENDEDGLOB. Returns dir or 0. */
static inline int
subst_parse_trim_space(char *s, char **fstr_out)
{
    int dir = 0;
    if (!isset(EXTENDEDGLOB) || zpc_disables[ZPC_INBRACK] ||
	zpc_disables[ZPC_HASH])
	return 0;
    if ((s[0] == Pound || s[0] == '#') && (s[1] == Pound || s[1] == '#'))
	dir = 1;
    else if (s[0] == '%' && s[1] == '%')
	dir = 2;
    else
	return 0;
    s += 2;
    if ((s[0] == Inbrack || s[0] == '[') &&
	(s[1] == Inbrack || s[1] == '[') &&
	s[2] == ':' && s[3] == 's' && s[4] == 'p' && s[5] == 'a' &&
	s[6] == 'c' && s[7] == 'e' && s[8] == ':' &&
	(s[9] == Outbrack || s[9] == ']') &&
	(s[10] == Outbrack || s[10] == ']') &&
	(s[11] == Pound || s[11] == '#') &&
	s[12] == Outbrace) {
	*fstr_out = s + 13;
	return dir;
    }
    return 0;
}

static inline int
subst_apply_ascii_trim(const char **val_io, size_t *len_io, int dir)
{
    const char *v = *val_io;
    size_t l = *len_io;
    if (dir == 1) {
	while (l > 0) {
	    unsigned char c = (unsigned char)*v;
	    if (c == ' ' || c == '\t' || c == '\n' ||
		c == '\r' || c == '\v' || c == '\f') {
		v++; l--;
	    } else if (c >= 0x80) {
		return 0; /* possible multibyte space -> fallback */
	    } else {
		break;
	    }
	}
    } else {
	while (l > 0) {
	    unsigned char c = (unsigned char)v[l - 1];
	    if (c == ' ' || c == '\t' || c == '\n' ||
		c == '\r' || c == '\v' || c == '\f') {
		l--;
	    } else if (c >= 0x80) {
		return 0; /* possible multibyte space -> fallback */
	    } else {
		break;
	    }
	}
    }
    *val_io = v;
    *len_io = l;
    return 1;
}

static int
try_simple_paramsubst(LinkList l, LinkNode n, char **str, int qt, int pf_flags)
{
    char *aptr = *str;
    char *s = aptr + 1;
    char *fstr, *ostr, *y;
    const char *val;
    char numbuf[32];
    size_t vlen, pl, sl;
    int inbrace = 0;

    if (((pf_flags & PREFORK_SHWORDSPLIT) && !(pf_flags & PREFORK_SINGLE) && !qt) ||
	(!qt && isset(GLOBSUBST)))
	return 0;

    if (*s == Inbrace) {
	inbrace = 1;
	s++;
    }

    if (inbrace && (*s == '(' || *s == Inpar))
	return try_simple_arr_join(l, n, str, qt, s);

    if (*s == Quest || *s == '?') {
	char next = s[1];
	if (inbrace) {
	    if (next != Outbrace)
		return 0;
	    fstr = s + 2;
	} else {
	    if (!(next == '\0' ||
		  ((unsigned char)next <= 0x7f && next != '[' && next != ':') ||
		  (next != Inbrack && itok(next))))
		return 0;
	    fstr = s + 1;
	}
	val = subst_format_zlong((zlong)lastval, numbuf + sizeof(numbuf) - 1, &vlen);
    } else if ((*s == Pound || *s == '#') &&
	       (inbrace ? s[1] == Outbrace :
		(s[1] == '\0' || s[1] == Dnull || s[1] == ' ' ||
		 s[1] == '\t' || s[1] == '\n'))) {
	fstr = inbrace ? (s + 2) : (s + 1);
	val = subst_format_zlong((zlong)(pparams ? arrlen(pparams) : 0),
				 numbuf + sizeof(numbuf) - 1, &vlen);
    } else if (inbrace && (*s == Pound || *s == '#')) {
	const char *idbeg;
	unsigned hv = 0;
	Param pm;
	zlong cnt;

	s++;
	if (!((unsigned char)*s <= 0x7f &&
	      (typtab[(unsigned char)*s] & IIDENT) && !idigit(*s)))
	    return 0;
	if (!PSH_PARAMTAB_STD())
	    return 0;
	idbeg = s;
	do {
	    hv += (hv << 5) + (unsigned char)*s;
	    s++;
	} while ((unsigned char)*s <= 0x7f &&
		 (typtab[(unsigned char)*s] & IIDENT));
	if (*s != Outbrace)
	    return 0;
	fstr = s + 1;
	pm = subst_lookup_param(idbeg, (size_t)(s - idbeg), hv);
	if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|
				      PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
				      PM_LOWER|PM_UPPER)))
	    return 0;
	if (!psh_fast_param_len(pm, &cnt))
	    return 0;
	val = subst_format_zlong(cnt, numbuf + sizeof(numbuf) - 1, &vlen);
    } else if (inbrace && *s == '+') {
	const char *idbeg;
	unsigned hv = 0;
	Param pm;

	s++;
	if (!((unsigned char)*s <= 0x7f &&
	      (typtab[(unsigned char)*s] & IIDENT) && !idigit(*s)))
	    return 0;
	if (!PSH_PARAMTAB_STD())
	    return 0;
	idbeg = s;
	do {
	    hv += (hv << 5) + (unsigned char)*s;
	    s++;
	} while ((unsigned char)*s <= 0x7f &&
		 (typtab[(unsigned char)*s] & IIDENT));
	if (*s == Outbrace) {
	    fstr = s + 1;
	    pm = subst_lookup_param(idbeg, (size_t)(s - idbeg), hv);
	    if (pm && (pm->node.flags & (PM_AUTOLOAD|PM_SPECIAL)))
		return 0;
	    val = (pm && !(pm->node.flags & PM_UNSET)) ? "1" : "0";
	    vlen = 1;
	} else if (*s == '[' || *s == Inbrack) {
	    char close_br = (*s == Inbrack) ? Outbrack : ']';
	    char keybuf[256];
	    const char *key = NULL;
	    char *after_br = NULL;
	    pm = subst_lookup_param(idbeg, (size_t)(s - idbeg), hv);
	    if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL)) ||
		PM_TYPE(pm->node.flags) != PM_HASHED ||
		pm->gsu.h != &stdhash_gsu)
		return 0;
	    if (!subst_parse_hash_key(s + 1, close_br, keybuf, &key, &after_br) ||
		*after_br != Outbrace)
		return 0;
	    fstr = after_br + 1;
	    if (pm->u.hash && pm->u.hash->getnode == realparamtab->getnode &&
		pm->u.hash->hash == hasher && pm->u.hash->cmpnodes == strcmp) {
		Param epm = (Param)gethashnode2(pm->u.hash, key);
		val = (epm && !(epm->node.flags & PM_UNSET)) ? "1" : "0";
		vlen = 1;
	    } else if (!pm->u.hash) {
		val = "0";
		vlen = 1;
	    } else {
		return 0;
	    }
	} else {
	    return 0;
	}
    } else if ((unsigned char)(*s - '1') <= 8U) {
	int ppar = *s - '0';
	int i, has_def = 0, is_plus = 0, colon = 0, trim_dir = 0;
	const char *def = NULL;
	size_t deflen = 0;
	char next = s[1];

	if (inbrace) {
	    if (next == Outbrace) {
		fstr = s + 2;
	    } else if (subst_parse_simple_default(s + 1, &is_plus, &colon,
						  &def, &deflen, &fstr)) {
		has_def = 1;
	    } else if ((trim_dir = subst_parse_trim_space(s + 1, &fstr))) {
		/* handled after value retrieval */
	    } else {
		return 0;
	    }
	} else {
	    if (!(next == '\0' ||
		  ((unsigned char)next <= 0x7f &&
		   !idigit(next) && next != '[' && next != ':') ||
		  (next != Inbrack && itok(next))))
		return 0;
	    fstr = s + 1;
	}
	if (!pparams)
	    return 0;
	for (i = 0; i < ppar && pparams[i]; i++)
	    ;
	if (i == ppar) {
	    val = pparams[ppar - 1];
	    vlen = strlen(val);
	    if (trim_dir && !subst_apply_ascii_trim(&val, &vlen, trim_dir))
		return 0;
	    if (has_def) {
		int is_empty = (colon && vlen == 0);
		if (is_plus) {
		    if (!is_empty) {
			val = def;
			vlen = deflen;
		    } else {
			val = "";
			vlen = 0;
		    }
		} else if (is_empty) {
		    val = def;
		    vlen = deflen;
		}
	    }
	} else if (has_def) {
	    if (is_plus) {
		val = "";
		vlen = 0;
	    } else {
		val = def;
		vlen = deflen;
	    }
	} else {
	    if (unset(UNSET))
		return 0;
	    val = "";
	    vlen = 0;
	}
    } else if ((unsigned char)*s <= 0x7f &&
	       (typtab[(unsigned char)*s] & IIDENT) && !idigit(*s)) {
	const char *idbeg = s;
	unsigned hv = 0;
	size_t idlen;
	Param pm;

	if (!PSH_PARAMTAB_STD())
	    return 0;
	do {
	    hv += (hv << 5) + (unsigned char)*s;
	    s++;
	} while ((unsigned char)*s <= 0x7f &&
		 (typtab[(unsigned char)*s] & IIDENT));
	idlen = (size_t)(s - idbeg);

	if (*s == '[' || *s == Inbrack) {
	    char close_br = (*s == Inbrack) ? Outbrack : ']';
	    char *sub = s + 1;
	    zlong idx1 = 0, idx2 = 0;
	    int is_slice = 0;

	    if (!isset(KSHARRAYS) && inbrace && (*sub == '(' || *sub == Inpar))
		return try_simple_arr_revsearch(l, n, str, qt, idbeg, idlen,
						hv, close_br, sub);
	    pm = subst_lookup_param(idbeg, idlen, hv);
	    if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|
					  PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
					  PM_LOWER|PM_UPPER)))
		return 0;
	    if (PM_TYPE(pm->node.flags) == PM_HASHED) {
		char keybuf[256];
		const char *key = NULL;
		char *after_br = NULL;
		int has_def = 0, is_plus = 0, colon = 0;
		const char *def = NULL;
		size_t deflen = 0;
		Param epm = NULL;

		if (pm->gsu.h != &stdhash_gsu || (pm->node.flags & PM_SPECIAL))
		    return 0;
		if (pm->u.hash &&
		    (pm->u.hash->getnode != realparamtab->getnode ||
		     pm->u.hash->hash != hasher ||
		     pm->u.hash->cmpnodes != strcmp))
		    return 0;
		if (!subst_parse_hash_key(sub, close_br, keybuf, &key, &after_br))
		    return 0;
		s = after_br;
		if (inbrace) {
		    if (*s == Outbrace) {
			fstr = s + 1;
		    } else if (subst_parse_simple_default(s, &is_plus, &colon,
							  &def, &deflen, &fstr)) {
			has_def = 1;
		    } else {
			return 0;
		    }
		} else {
		    unsigned char next = (unsigned char)*s;
		    if (!(next == 0 ||
			  (next <= 0x7f && next != '[' && next != ':') ||
			  (next != (unsigned char)Inbrack && itok((char)next))))
			return 0;
		    fstr = s;
		}
		if (pm->u.hash)
		    epm = (Param)gethashnode2(pm->u.hash, key);
		if (!epm || (epm->node.flags & PM_UNSET)) {
		    if (has_def) {
			if (is_plus) {
			    val = "";
			    vlen = 0;
			} else {
			    val = def;
			    vlen = deflen;
			}
		    } else {
			if (unset(UNSET))
			    return 0;
			val = "";
			vlen = 0;
		    }
		} else {
		    if (PM_TYPE(epm->node.flags) != PM_SCALAR ||
			epm->gsu.s != &stdscalar_gsu ||
			(epm->node.flags & (PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
					    PM_LOWER|PM_UPPER)))
			return 0;
		    val = epm->u.str ? epm->u.str : "";
		    vlen = strlen(val);
		    if (has_def) {
			int is_empty = (colon && vlen == 0);
			if (is_plus) {
			    if (!is_empty) {
				val = def;
				vlen = deflen;
			    } else {
				val = "";
				vlen = 0;
			    }
			} else if (is_empty) {
			    val = def;
			    vlen = deflen;
			}
		    }
		}
	    } else {
		if (isset(KSHARRAYS))
		    return 0;
		if (!subst_parse_sub_expr(&sub, &idx1) || idx1 == 0)
		    return 0;
		if (*sub == ',') {
		    sub++;
		    if (!subst_parse_sub_expr(&sub, &idx2) || idx2 == 0)
			return 0;
		    is_slice = 1;
		}
		if (*sub != close_br)
		    return 0;
		s = sub + 1;
		if (inbrace) {
		    if (*s != Outbrace)
			return 0;
		    fstr = s + 1;
		} else {
		    unsigned char next = (unsigned char)*s;
		    if (!(next == 0 ||
			  (next <= 0x7f && next != '[' && next != ':') ||
			  (next != (unsigned char)Inbrack && itok((char)next))))
			return 0;
		    fstr = s;
		}
		if (is_slice) {
		    if (!psh_fast_param_slice(pm, idx1, idx2, &val, &vlen))
			return 0;
		} else {
		    if (!psh_fast_param_elem(pm, idx1, &val, &vlen))
			return 0;
		}
	    }
	} else if (inbrace && *s == ':' && idigit(s[1])) {
	    /* Fast ${var:off} and ${var:off:len} substring extraction for
	     * non-negative decimal offset/length on plain ASCII scalars. */
	    char *sp = s + 1;
	    zlong off = 0, sublen = -1;
	    int has_sublen = 0, digits = 0;
	    while (idigit(*sp) && digits < 15) {
		off = off * 10 + (*sp - '0');
		sp++;
		digits++;
	    }
	    if (*sp == ':') {
		sp++;
		if (!idigit(*sp))
		    return 0;
		sublen = 0;
		digits = 0;
		while (idigit(*sp) && digits < 15) {
		    sublen = sublen * 10 + (*sp - '0');
		    sp++;
		    digits++;
		}
		has_sublen = 1;
	    }
	    if (*sp != Outbrace)
		return 0;
	    fstr = sp + 1;
	    pm = subst_lookup_param(idbeg, idlen, hv);
	    if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL|
					  PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
					  PM_LOWER|PM_UPPER)) ||
		PM_TYPE(pm->node.flags) != PM_SCALAR ||
		pm->gsu.s != &stdscalar_gsu)
		return 0;
	    val = pm->u.str ? pm->u.str : "";
	    {
		const unsigned char *vp = (const unsigned char *)val;
		if (isset(MULTIBYTE)) {
		    while (*vp) {
			if (*vp >= 0x80)
			    return 0;
			vp++;
		    }
		} else {
		    while (*vp) {
			if (*vp == (unsigned char)Meta)
			    return 0;
			vp++;
		    }
		}
		vlen = (size_t)(vp - (const unsigned char *)val);
	    }
	    if ((size_t)off >= vlen) {
		val = "";
		vlen = 0;
	    } else {
		val += (size_t)off;
		vlen -= (size_t)off;
		if (has_sublen && (size_t)sublen < vlen)
		    vlen = (size_t)sublen;
	    }
	} else {
	    int has_def = 0, is_plus = 0, colon = 0, trim_dir = 0;
	    const char *def = NULL;
	    size_t deflen = 0;

	    if (inbrace) {
		if (*s == Outbrace) {
		    fstr = s + 1;
		} else if (subst_parse_simple_default(s, &is_plus, &colon,
						      &def, &deflen, &fstr)) {
		    has_def = 1;
		} else if ((trim_dir = subst_parse_trim_space(s, &fstr))) {
		    /* handled after value retrieval */
		} else {
		    return 0;
		}
	    } else {
		unsigned char next = (unsigned char)*s;
		if (!(next == 0 ||
		      (next <= 0x7f && next != '[' && next != ':') ||
		      (next != (unsigned char)Inbrack && itok((char)next))))
		    return 0;
		fstr = s;
	    }
	    pm = subst_lookup_param(idbeg, idlen, hv);
	    if (!pm || (pm->node.flags & PM_UNSET)) {
		if (trim_dir || !has_def ||
		    (pm && (pm->node.flags & (PM_AUTOLOAD|PM_SPECIAL))))
		    return 0;
		if (is_plus) {
		    val = "";
		    vlen = 0;
		} else {
		    val = def;
		    vlen = deflen;
		}
	    } else {
		if (pm->node.flags & (PM_AUTOLOAD|
				      PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
				      PM_LOWER|PM_UPPER))
		    return 0;

		switch (PM_TYPE(pm->node.flags)) {
		case PM_SCALAR:
		    if (pm->gsu.s != &stdscalar_gsu)
			return 0;
		    val = pm->u.str ? pm->u.str : "";
		    vlen = strlen(val);
		    if (trim_dir && !subst_apply_ascii_trim(&val, &vlen, trim_dir))
			return 0;
		    break;
		case PM_INTEGER:
		    if (trim_dir || pm->gsu.i != &stdinteger_gsu ||
			(pm->base != 0 && pm->base != 10 && pm->base != -10))
			return 0;
		    val = subst_format_zlong(pm->u.val,
					     numbuf + sizeof(numbuf) - 1,
					     &vlen);
		    break;
		default:
		    return 0;
		}
		if (has_def) {
		    int is_empty = (colon && vlen == 0);
		    if (is_plus) {
			if (!is_empty) {
			    val = def;
			    vlen = deflen;
			} else {
			    val = "";
			    vlen = 0;
			}
		    } else if (is_empty) {
			val = def;
			vlen = deflen;
		    }
		}
	    }
	}
    } else {
	return 0;
    }

    l->list.flags &= ~LF_ARRAY;
    ostr = (char *)getdata(n);
    pl = (size_t)(aptr - ostr);
    sl = !fstr[0] ? 0 : (!fstr[1] ? 1 : strlen(fstr));

    if (!pl && !sl) {
	if (qt && !vlen) {
	    y = dupstring(nulstring);
	    setdata(n, (void *)y);
	    *str = y + 1;
	    return 1;
	}
	y = (char *)zhalloc(vlen + 1);
	memcpy(y, val, vlen);
	y[vlen] = '\0';
	setdata(n, (void *)y);
	*str = y + vlen;
	return vlen > 0 ? 2 : 1;
    }

    if (pl == 1 && sl == 1 && ostr[0] == Dnull && fstr[0] == Dnull) {
	if (!vlen) {
	    y = dupstring(nulstring);
	    setdata(n, (void *)y);
	    *str = y + 1;
	    return 1;
	}
	y = (char *)zhalloc(vlen + 1);
	memcpy(y, val, vlen);
	y[vlen] = '\0';
	setdata(n, (void *)y);
	*str = y + vlen;
	return 2;
    }

    y = (char *)zhalloc(pl + vlen + sl + 1);
    if (pl)
	memcpy(y, ostr, pl);
    if (vlen)
	memcpy(y + pl, val, vlen);
    memcpy(y + pl + vlen, fstr, sl + 1);
    setdata(n, (void *)y);
    *str = y + pl + vlen + (sl == 1 && fstr[0] == Dnull ? 1 : 0);
    return 1;
}

static inline int
psh_parse_arith_atom(const char **pp, const char *end, zlong *val_out)
{
    const char *p = *pp;

    while (p < end && *p == ' ')
	p++;
    if (p >= end)
	return 0;
    if ((unsigned char)(*p - '0') <= 9U) {
	zlong v = 0;
	int digits = 0;
	if (*p == '0' && p + 1 < end &&
	    (((unsigned char)(p[1] - '0') <= 9U) || p[1] == 'x' ||
	     p[1] == 'X' || p[1] == 'b' || p[1] == 'B' || p[1] == '#'))
	    return 0;
	while (p < end && (unsigned char)(*p - '0') <= 9U && digits < 9) {
	    v = v * 10 + (*p - '0');
	    p++;
	    digits++;
	}
	if (p < end && ((unsigned char)(*p - '0') <= 9U || *p == '.' ||
			*p == '#' || *p == '_' || *p == 'e' || *p == 'E'))
	    return 0;
	*val_out = v;
	*pp = p;
	return 1;
    }
    if ((unsigned char)*p <= 0x7f &&
	(typtab[(unsigned char)*p] & IIDENT) && !idigit(*p)) {
	const char *ib = p;
	unsigned hv = 0;
	Param pm;
	do {
	    hv += (hv << 5) + (unsigned char)*p;
	    p++;
	} while (p < end && (unsigned char)*p <= 0x7f &&
		 (typtab[(unsigned char)*p] & IIDENT));
	if (p < end && (*p == '[' || *p == '(' || *p == '='))
	    return 0;
	pm = subst_lookup_param(ib, (size_t)(p - ib), hv);
	if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD)) ||
	    PM_TYPE(pm->node.flags) != PM_INTEGER ||
	    pm->gsu.i != &stdinteger_gsu ||
	    pm->u.val > 1000000000LL || pm->u.val < -1000000000LL)
	    return 0;
	*val_out = pm->u.val;
	*pp = p;
	return 1;
    }
    return 0;
}

/* Fast evaluator for simple pure-integer $((a)), $((a+b)), $((a-b)), $((a*b))
 * expressions on existing stdinteger_gsu PM_INTEGER parameters / literals. */
static inline int
psh_eval_simple_int_arith(const char *start, const char *end, zlong *res_out)
{
    const char *p = start;
    zlong a = 0, b = 0;
    char op;

    if (!psh_parse_arith_atom(&p, end, &a))
	return 0;
    while (p < end && *p == ' ')
	p++;
    if (p == end) {
	*res_out = a;
	return 1;
    }
    op = *p;
    if (op != '+' && op != '-' && op != Dash && op != '*')
	return 0;
    p++;
    if (p >= end || *p == '=' || *p == '+' || *p == '-' || *p == Dash ||
	*p == '*')
	return 0;
    if (!psh_parse_arith_atom(&p, end, &b))
	return 0;
    while (p < end && *p == ' ')
	p++;
    if (p != end)
	return 0;
    if (op == '+')
	*res_out = a + b;
    else if (op == '*')
	*res_out = a * b;
    else
	*res_out = a - b;
    return 1;
}

static inline char *
psh_append_zlong(char *dst, zlong v)
{
    char tmp[32];
    char *q = tmp + sizeof(tmp);
    zulong uv;
    int neg = 0;
    if (v < 0) {
	neg = 1;
	uv = (zulong)(-(v + 1)) + 1;
    } else {
	uv = (zulong)v;
    }
    do {
	*--q = (char)('0' + (uv % 10));
	uv /= 10;
    } while (uv);
    if (neg)
	*--q = '-';
    {
	size_t n = (size_t)((tmp + sizeof(tmp)) - q);
	memcpy(dst, q, n);
	return dst + n;
    }
}

/* Single-pass double-quoted template interpolation for words containing
 * multiple $var / $arr[expr] / $((expr)) expansions, eliminating quadratic
 * per-substitution heap reallocations and redundant matheval()/convbase().
 * Uses a 512-byte stack buffer for short strings and grows dynamically up to
 * 64 KiB on demand. */
#define PSH_DQUOTE_GROW(need_extra) do { \
    size_t _need = (size_t)(out - outbuf) + (size_t)(need_extra) + 24u; \
    if (_need > out_cap) { \
	size_t _nc = out_cap * 2u; \
	char *_nb; \
	if (_need > 65536u) { if (heap_buf) free(heap_buf); return 0; } \
	while (_nc < _need) _nc *= 2u; \
	if (_nc > 65536u) _nc = 65536u; \
	if (heap_buf) { \
	    _nb = (char *)realloc(heap_buf, _nc); \
	} else { \
	    _nb = (char *)malloc(_nc); \
	    if (_nb) memcpy(_nb, outbuf, (size_t)(out - outbuf)); \
	} \
	if (!_nb) { if (heap_buf) free(heap_buf); return 0; } \
	out = _nb + (out - outbuf); \
	outbuf = heap_buf = _nb; \
	out_cap = _nc; \
	out_lim = outbuf + out_cap - 24u; \
    } \
} while (0)

PSH_NOINLINE int
psh_try_fast_dquote_interp(LinkNode node, char *str3)
{
    char stack_buf[512];
    char *heap_buf = NULL;
    char *outbuf = stack_buf;
    size_t out_cap = sizeof(stack_buf);
    char *out = outbuf;
    char *out_lim = outbuf + out_cap - 24;
    char *p = str3 + 1;
    int did_math = 0;

    while (*p != Dnull) {
	unsigned char c = (unsigned char)*p;
	if (!c)
	    goto bail;
	if (c == (unsigned char)Meta) {
	    if (!p[1])
		goto bail;
	    if (out + 2 >= out_lim)
		PSH_DQUOTE_GROW(2);
	    *out++ = *p++;
	    *out++ = *p++;
	    continue;
	}
	if (c == (unsigned char)Qstring) {
	    if (p[1] == Inparmath && p[2] == '(') {
		char *q = p + 3;
		zlong ival = 0;
		while (*q && *q != Outparmath) {
		    unsigned char qc = (unsigned char)*q;
		    if (qc == (unsigned char)Inparmath ||
			qc == (unsigned char)Meta ||
			(qc >= (unsigned char)Pound &&
			 qc <= (unsigned char)Marker &&
			 qc != (unsigned char)Dash))
			goto bail;
		    q++;
		}
		if (*q != Outparmath || q <= p + 3 || q[-1] != ')')
		    goto bail;
		if (!psh_eval_simple_int_arith(p + 3, q - 1, &ival))
		    goto bail;
		if (out >= out_lim)
		    PSH_DQUOTE_GROW(24);
		out = psh_append_zlong(out, ival);
		did_math = 1;
		p = q + 1;
		continue;
	    }
	    {
		int inbrace = (p[1] == Inbrace);
		char *s = p + (inbrace ? 2 : 1);
		const char *idbeg;
		unsigned hv = 0;
		size_t idlen;
		Param pm;
		const char *val = NULL;
		size_t vlen = 0;

		if (!((unsigned char)*s <= 0x7f &&
		      (typtab[(unsigned char)*s] & IIDENT) && !idigit(*s)))
		    goto bail;
		idbeg = s;
		do {
		    hv += (hv << 5) + (unsigned char)*s;
		    s++;
		} while ((unsigned char)*s <= 0x7f &&
			 (typtab[(unsigned char)*s] & IIDENT));
		idlen = (size_t)(s - idbeg);

		if (*s == '[' || *s == Inbrack) {
		    char close_br = (*s == Inbrack) ? Outbrack : ']';
		    char *sub = s + 1;
		    zlong idx = 0;
		    if (!subst_parse_sub_expr(&sub, &idx) || idx == 0 ||
			*sub != close_br)
			goto bail;
		    s = sub + 1;
		    if (inbrace) {
			if (*s != Outbrace)
			    goto bail;
			s++;
		    } else {
			unsigned char next = (unsigned char)*s;
			if (!(next == 0 ||
			      (next <= 0x7f && next != '[' && next != ':') ||
			      (next != (unsigned char)Inbrack &&
			       itok((char)next))))
			    goto bail;
		    }
		    pm = subst_lookup_param(idbeg, idlen, hv);
		    if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|
						  PM_LEFT|PM_RIGHT_B|
						  PM_RIGHT_Z|PM_LOWER|
						  PM_UPPER)))
			goto bail;
		    if (!psh_fast_param_elem(pm, idx, &val, &vlen))
			goto bail;
		    if (vlen > (size_t)(out_lim - out))
			PSH_DQUOTE_GROW(vlen);
		    if (vlen) {
			memcpy(out, val, vlen);
			out += vlen;
		    }
		    p = s;
		    continue;
		} else {
		    if (inbrace) {
			if (*s != Outbrace)
			    goto bail;
			s++;
		    } else {
			unsigned char next = (unsigned char)*s;
			if (!(next == 0 ||
			      (next <= 0x7f && next != '[' && next != ':') ||
			      (next != (unsigned char)Inbrack &&
			       itok((char)next))))
			    goto bail;
		    }
		    pm = subst_lookup_param(idbeg, idlen, hv);
		    if (!pm || (pm->node.flags & PM_UNSET)) {
			if (unset(UNSET) ||
			    (pm && (pm->node.flags & (PM_AUTOLOAD|PM_SPECIAL))))
			    goto bail;
			p = s;
			continue;
		    }
		    if (pm->node.flags & (PM_AUTOLOAD|PM_LEFT|PM_RIGHT_B|
					  PM_RIGHT_Z|PM_LOWER|PM_UPPER))
			goto bail;
		    if (PM_TYPE(pm->node.flags) == PM_SCALAR &&
			pm->gsu.s == &stdscalar_gsu) {
			val = pm->u.str ? pm->u.str : "";
			vlen = strlen(val);
			if (vlen > (size_t)(out_lim - out))
			    PSH_DQUOTE_GROW(vlen);
			if (vlen) {
			    memcpy(out, val, vlen);
			    out += vlen;
			}
			p = s;
			continue;
		    }
		    if (PM_TYPE(pm->node.flags) == PM_INTEGER &&
			pm->gsu.i == &stdinteger_gsu &&
			!pm->base && !pm->width) {
			if (out >= out_lim)
			    PSH_DQUOTE_GROW(24);
			out = psh_append_zlong(out, pm->u.val);
			p = s;
			continue;
		    }
		    goto bail;
		}
	    }
	}
	if (c >= (unsigned char)Pound && c <= (unsigned char)Marker)
	    goto bail;
	if (out >= out_lim)
	    PSH_DQUOTE_GROW(1);
	*out++ = (char)c;
	p++;
    }
    if (p[1] != '\0')
	goto bail;

    if (did_math)
	outputradix = outputunderscore = 0;

    {
	size_t outlen = (size_t)(out - outbuf);
	char *res;
	if (outlen == 0) {
	    res = dupstring(nulstring);
	} else {
	    res = (char *)zhalloc(outlen + 1);
	    memcpy(res, outbuf, outlen);
	    res[outlen] = '\0';
	}
	if (heap_buf)
	    free(heap_buf);
	setdata(node, (void *)res);
    }
    return 1;

bail:
    if (heap_buf)
	free(heap_buf);
    return 0;
}
#undef PSH_DQUOTE_GROW

/**/
static LinkNode
stringsubst(LinkList list, LinkNode node, int pf_flags, int *ret_flags,
	    int asssub)
{
    static const char subst_tokens[] = { String, Qstring, Tick, Qtick, 0 };
    static const char assign_tokens[] =
	{ String, Qstring, Tick, Qtick, '=', Equals, 0 };
    int qt;
    char *str3 = (char *)getdata(node);
    char *str  = str3, *first_hi = str3, c;

    if (!errflag && !asssub) {
	char *p = str3, *first_subst = NULL;
	int nsubst = 0;
	int any_tok = 0;
	for (;;) {
	    while ((signed char)p[0] > 0 && (signed char)p[1] > 0 &&
		   (signed char)p[2] > 0 && (signed char)p[3] > 0)
		p += 4;
	    while ((signed char)*p > 0)
		p++;
	    c = *p;
	    if (!c) {
		if (!first_subst) {
		    if (!any_tok && *str3 && ret_flags)
			*ret_flags |= PREFORK_PSH_NODE_PLAIN;
		    return node;
		}
		if (str3[0] == Dnull && *first_subst == Qstring &&
		    (nsubst >= 2 || first_subst[1] == Inparmath) &&
		    isset(EXECOPT) && PSH_PARAMTAB_STD() &&
		    !isset(KSHARRAYS) && !isset(OCTALZEROES) &&
		    !isset(GLOBSUBST) &&
		    psh_try_fast_dquote_interp(node, str3)) {
		    if (*(char *)getdata(node) && ret_flags)
			*ret_flags |= PREFORK_PSH_NODE_PLAIN;
		    return node;
		}
		str = first_subst;
		goto subst_loop;
	    }
	    if (c == Meta) {
		p += p[1] ? 2 : 1;
		continue;
	    }
	    if (c == Inpar && p > str3 &&
		(p[-1] == Inang || p[-1] == OutangProc ||
		 (p == str3 + 1 && p[-1] == Equals))) {
		str = p - 1;
		first_hi = first_subst ? first_subst : str3;
		goto proc_subst;
	    }
	    if (c == String || c == Qstring || c == Tick || c == Qtick) {
		if (!first_subst)
		    first_subst = p;
		nsubst++;
	    } else if (itok(c)) {
		any_tok = 1;
	    }
	    p++;
	}
    }

proc_subst:
    while (!errflag && *str) {
	/* Every process substitution starts with a marker and Inpar. */
	char *paren = strchr(str + 1, Inpar);
	if (!paren || errflag)
	    break;
	str = paren - 1;
	if ((c = *str) == Inang || c == OutangProc ||
	    (str == str3 && c == Equals)) {
	    char *subst, *rest, *snew, *sptr;
	    int str3len = str - str3, sublen, restlen;

	    if (c == Inang || c == OutangProc)
		subst = getproc(str, &rest);	/* <(...) or >(...) */
	    else
		subst = getoutputfile(str, &rest);	/* =(...) */
	    if (errflag)
		return NULL;
	    if (!subst)
		rest = subst = "";

	    sublen = strlen(subst);
	    restlen = strlen(rest);
	    sptr = snew = hcalloc(str3len + sublen + restlen + 1);
	    if (str3len) {
		memcpy(sptr, str3, str3len);
		sptr += str3len;
	    }
	    if (sublen) {
		memcpy(sptr, subst, sublen);
		sptr += sublen;
	    }
	    if (restlen)
		memcpy(sptr, rest, restlen);
	    sptr[restlen] = '\0';
	    str3 = snew;
	    str = snew + str3len + sublen;
	    first_hi = str3;
	    setdata(node, str3);
	} else {
	    str = paren;
	}
    }
    str = first_hi;

subst_loop:
    while (!errflag && (c = *str)) {
	if ((qt = c == Qstring) || c == String) {
	    if ((c = str[1]) == Inpar || c == Inparmath) {
		if (!qt)
		    list->list.flags |= LF_ARRAY;
		str++;
		goto comsub;
	    } else if (c == Inbrack) {
		/* $[...] */
		char *str2 = str;
		str2++;
		if (skipparens(Inbrack, Outbrack, &str2)) {
		    zerr("closing bracket missing");
		    return NULL;
		}
		str2[-1] = *str = '\0';
		str = arithsubst(str + 2, &str3, str2);
		setdata(node, (void *) str3);
		continue;
	    } else if (c == Snull) {
		str3 = stringsubstquote(str3, &str);
		setdata(node, (void *) str3);
		continue;
	    } else {
		/*
		 * To avoid setting and unsetting the SHWORDSPLIT
		 * option, we pass flags if we need to control it for
		 * recursive expansion via multsub()
		 * If PREFORK_NOSHWORDSPLIT is set, the option is
		 * disregarded; otherwise, use it if set.
		 * If PREFORK_SPLIT is set, splitting is forced,
		 * regardless of the option
		 * If PREFORK_SHWORDSPLIT is already set, or used by the
		 * previous two to signal paramsubst(), we'll do
		 * sh-style wordsplitting on parameters.
		 */
		if ((isset(SHWORDSPLIT) &&
		     !(pf_flags & PREFORK_NOSHWORDSPLIT)) ||
		    (pf_flags & PREFORK_SPLIT))
		    pf_flags |= PREFORK_SHWORDSPLIT;
		{
		    int tsp_rc = try_simple_paramsubst(
			list, node, &str, qt,
			pf_flags & (PREFORK_SINGLE|PREFORK_SHWORDSPLIT|
				    PREFORK_SUBEXP));
		    if (tsp_rc) {
			str3 = (char *)getdata(node);
			if (tsp_rc == 2 && !*str && ret_flags)
			    *ret_flags |= PREFORK_PSH_NODE_PLAIN;
			continue;
		    }
		}
		node = paramsubst(
		    list, node, &str, qt,
		    pf_flags & (PREFORK_SINGLE|PREFORK_SHWORDSPLIT|
				PREFORK_SUBEXP), ret_flags);
		if (errflag || !node)
		    return NULL;
		str3 = (char *)getdata(node);
		continue;
	    }
	} else if ((qt = c == Qtick) || (c == Tick ? (list->list.flags |= LF_ARRAY) : 0))
	  comsub: {
	    LinkList pl;
	    char *s, *str2 = str;
	    char endchar;
	    int l1, l2;

	    if (c == Inpar) {
		endchar = Outpar;
		str[-1] = '\0';
#ifdef DEBUG
		if (skipparens(Inpar, Outpar, &str))
		    dputs("BUG: parse error in command substitution");
#else
		skipparens(Inpar, Outpar, &str);
#endif
		str--;
	    } else if (c == Inparmath) {
		/*
		 * Math substitution of the form $((...)).
		 * These can be nested, for goodness sake...
		 */
		int mathpar = 1;
		str[-1] = '\0';
		while (mathpar && *str) {
		    str++;
		    if (*str == Outparmath)
			mathpar--;
		    else if (*str == Inparmath)
			mathpar++;
		}
		if (*str != Outparmath) {
		    zerr("failed to find end of math substitution");
		    return NULL;
		}
		str[-1] = '\0';
		if (isset(EXECOPT))
		    str = arithsubst(str2 + 2, &str3, str+1);
		else
		    strncpy(str3, str2, 1);
		setdata(node, (void *) str3);
		continue;
	    } else {
		endchar = c;
		*str = '\0';

		while (*++str != endchar) {
		    if (!*str) {
			zerr("failed to find end of command substitution");
			return NULL;
		    }
		}
	    }
	    *str++ = '\0';

	    /* It is a command substitution, which will be parsed again   *
	     * by the lexer, so we untokenize it first, but we cannot use *
	     * untokenize() since in the case of `...` some Bnulls should *
	     * be left unchanged.  Note that the lexer doesn't tokenize   *
	     * the body of a command substitution so if there are some    *
	     * tokens here they are from a ${(e)~...} substitution.       */
	    for (str = str2; (c = *++str); )
		if (itok(c) && c != Nularg &&
		    !(endchar != Outpar && c == Bnull &&
		      (str[1] == '$' || str[1] == '\\' || str[1] == '`' ||
		       (qt && str[1] == '"'))))
		    *str = ztokens[c - Pound];
	    str++;
	    if (!(pl = getoutput(str2 + 1, qt ||
				 (pf_flags & PREFORK_SINGLE)))) {
		zerr("parse error in command substitution");
		return NULL;
	    }
	    if (endchar == Outpar)
		str2--;
	    if (!(s = (char *) ugetnode(pl))) {
		str = (char *)memmove(str2, str, strlen(str)+1);
		continue;
	    }
	    if (!qt && (pf_flags & PREFORK_SINGLE) && isset(GLOBSUBST))
		shtokenize(s);
	    l1 = str2 - str3;
	    l2 = strlen(s);
	    if (nonempty(pl)) {
		LinkNode n = lastnode(pl);
		str2 = (char *) hcalloc(l1 + l2 + 1);
		strcpy(str2, str3);
		strcpy(str2 + l1, s);
		setdata(node, str2);
		insertlinklist(pl, node, list);
		s = (char *) getdata(node = n);
		l1 = 0;
		l2 = strlen(s);
	    }
	    str2 = (char *) hcalloc(l1 + l2 + strlen(str) + 1);
	    if (l1)
		strcpy(str2, str3);
	    strcpy(str2 + l1, s);
	    str = strcpy(str2 + l1 + l2, str);
	    str3 = str2;
	    setdata(node, str3);
	    continue;
	} else if (asssub && ((c == '=') || c == Equals) && str != str3) {
	    /*
	     * We are in a normal argument which looks like an assignment
	     * and is to be treated like one, with no word splitting.
	     */
	    pf_flags |= PREFORK_SINGLE;
	}
	str++;
	/* Literal spans have no effects; retain assignment-marker handling. */
	if (!asssub) {
	    while ((signed char)*str > 0)
		str++;
	    if (!*str || *str == String || *str == Qstring ||
		*str == Tick || *str == Qtick)
		continue;
	}
	str += strcspn(str, asssub ? assign_tokens : subst_tokens);
    }
    return errflag ? NULL : node;
}

/*
 * Simplified version of the prefork/singsub processing where
 * we only do substitutions appropriate to quoting.  Currently
 * this means only the expansions in $'....'.  This is used
 * for the end tag for here documents.  As we are not doing
 * `...` expansions, we just use those for quoting.  However,
 * they stay in the text.  This is weird, but that's not
 * my fault.
 *
 * The remnulargs() makes this consistent with the other forms
 * of substitution, indicating that quotes have been fully
 * processed.
 *
 * The fully processed string is returned.
 */

/**/
char *
quotesubst(char *str)
{
    char *s = str;

    while (*s) {
	if (*s == String && s[1] == Snull) {
	    str = stringsubstquote(str, &s);
	} else {
	    s++;
	}
    }
    remnulargs(str);
    return str;
}

/* Glob entries of a linked list.
 *
 * flags are from PREFORK_*, but only two are handled:
 * - PREFORK_NO_UNTOK: pass into zglob() a flag saying do not untokenise.
 * - PREFORK_KEY_VALUE: look out for Marker / Key / Value list triads
 *   and don't glob them.  The key and value should already have
 *   been untokenised as they are not subject to further expansion.
 */

/**/
mod_export void
globlist(LinkList list, int flags)
{
    LinkNode node, next;

    badcshglob = 0;
    if (flags & PREFORK_PSH_ALL_PLAIN)
	return;
    for (node = firstnode(list); !errflag && node; node = next) {
	next = nextnode(node);
	if ((flags & PREFORK_KEY_VALUE) &&
	    *(char *)getdata(node) == Marker) {
	    /* Skip key / value pair */
	    next = nextnode(nextnode(next));
	} else {
	    zglob(list, node, (flags & PREFORK_NO_UNTOK) != 0);
	}
    }
    if (noerrs)
	badcshglob = 0;
    else if (badcshglob == 1)
	zerr("no match");
}

/* perform substitution on a single word */

/**/
mod_export void
singsub(char **s)
{
    local_list1(foo);

    init_list1(foo, *s);

    prefork(&foo, PREFORK_SINGLE, NULL);
    if (errflag)
	return;
    *s = (char *) ugetnode(&foo);
    DPUTS(nonempty(&foo), "BUG: singsub() produced more than one word!");
}

/* Perform substitution on a single word, *s. Unlike with singsub(), the
 * result can be more than one word. If split is non-zero, the string is
 * first word-split using IFS, but only for non-quoted "whitespace" (as
 * indicated by Dnull, Snull, Tick, Bnull, Inpar, and Outpar).
 *
 * If arg "a" was non-NULL and we got an array as a result of the parsing,
 * the strings are stored in *a (even for a 1-element array) and *isarr is
 * set to 1.  Otherwise, *isarr is set to 0, and the result is put into *s,
 * with any necessary joining of multiple elements using sep (which can be
 * NULL to use IFS).  The return value is true iff the expansion resulted
 * in an empty list.
 *
 * *ms_flags is set to bits in the enum above as needed.
 */

/**/
static int
multsub(char **s, int pf_flags, char ***a, int *isarr, char *sep,
	int *ms_flags)
{
    int l;
    char **r, **p, *x = *s;
    local_list1(foo);

    if (pf_flags & PREFORK_SPLIT) {
	/*
	 * This doesn't handle multibyte characters, but we're
	 * looking for whitespace separators which must be ASCII.
	 */
	for ( ; *x; x += l) {
	    char c = (l = *x == Meta) ? x[1] ^ 32 : *x;
	    l++;
	    if (!iwsep((unsigned char) c))
		break;
	    *ms_flags |= MULTSUB_WS_AT_START;
	}
    }

    init_list1(foo, x);

    if (pf_flags & PREFORK_SPLIT) {
	LinkNode n = firstnode(&foo);
	int inq = 0, inp = 0;
	MB_METACHARINIT();
	for ( ; *x; x += l) {
	    int rawc = -1;
	    convchar_t c;
	    if (*x == Dash)
		*x = '-';
	    if (itok((unsigned char) *x)) {
		/* token, can't be separator, must be single byte */
		rawc = *x;
		l = 1;
	    } else {
		l = MB_METACHARLENCONV(x, &c);
		if (!inq && !inp && WC_ZISTYPE(c, ISEP)) {
		    *x = '\0';
		    for (x += l; *x; x += l) {
			if (itok((unsigned char) *x)) {
			    /* as above */
			    rawc = *x;
			    l = 1;
			    break;
			}
			l = MB_METACHARLENCONV(x, &c);
			if (!WC_ZISTYPE(c, ISEP))
			    break;
		    }
		    if (!*x) {
			*ms_flags |= MULTSUB_WS_AT_END;
			break;
		    }
		    insertlinknode(&foo, n, (void *)x), incnode(n);
		}
	    }
	    switch (rawc) {
	    case Dnull:  /* " */
	    case Snull:  /* ' */
	    case Tick:   /* ` (note: no Qtick!) */
		/* These always occur in unnested pairs. */
		inq = !inq;
		break;
	    case Inpar:  /* ( */
		inp++;
		break;
	    case Outpar: /* ) */
		inp--;
		break;
	    case Bnull:  /* \ */
	    case Bnullkeep:
		/* The parser verified the following char's existence. */
		x += l;
		l = MB_METACHARLEN(x);
		break;
	    }
	}
    }

    prefork(&foo, pf_flags, ms_flags);
    if (errflag) {
	if (isarr)
	    *isarr = 0;
	return 0;
    }

    if ((l = countlinknodes(&foo)) > 1 || (foo.list.flags & LF_ARRAY && a)) {
	p = r = hcalloc((l + 1) * sizeof(char*));
	while (nonempty(&foo))
	    *p++ = (char *)ugetnode(&foo);
	*p = NULL;
	/* We need a way to figure out if a one-item result was a scalar
	 * or a single-item array.  The parser will have set LF_ARRAY
	 * in the latter case, allowing us to return it as an array to
	 * our caller (if they provided for that result). */
	if (a && (l > 1 || foo.list.flags & LF_ARRAY)) {
	    *a = r;
	    *isarr = SCANPM_MATCHMANY;
	    return 0;
	}
	*s = sepjoin(r, sep, 1);
	if (isarr)
	    *isarr = 0;
	return 0;
    }
    if (l)
	*s = (char *) ugetnode(&foo);
    else
	*s = dupstring("");
    if (isarr)
	*isarr = 0;
    return !l;
}

/*
 * ~, = subs: assign & PREFORK_TYPESET => typeset or magic equals
 *            assign & PREFORK_ASSIGN => normal assignment
 */

/**/
mod_export void
filesub(char **namptr, int assign)
{
    char *eql = NULL, *sub = NULL, *str, *ptr;
    int len;

    {
	char c0 = **namptr;
	if (c0 == Tilde || c0 == Equals)
	    filesubstr(namptr, assign);
    }

    if (!assign)
	return;

    if (assign & PREFORK_TYPESET) {
	if ((*namptr)[1] && (eql = sub = strchr(*namptr + 1, Equals))) {
	    str = sub + 1;
	    if ((sub[1] == Tilde || sub[1] == Equals) && filesubstr(&str, assign)) {
		sub[1] = '\0';
		*namptr = dyncat(*namptr, str);
	    }
	} else
	    return;
    }

    ptr = *namptr;
    while ((sub = strchr(ptr, ':'))) {
	str = sub + 1;
	len = sub - *namptr;
	if (sub > eql &&
	    (sub[1] == Tilde || sub[1] == Equals) &&
	    filesubstr(&str, assign)) {
	    sub[1] = '\0';
	    *namptr = dyncat(*namptr, str);
	}
	ptr = *namptr + len + 1;
    }
}

#define isend(c) ( !(c) || (c)=='/' || (c)==Inpar || (assign && (c)==':') )
#define isend2(c) ( !(c) || (c)==Inpar || (assign && (c)==':') )

/*
 * do =foo substitution, or equivalent.
 * on entry, str should point to the "foo".
 * if assign, this is in an assignment
 * if nomatch, report hard error on failure.
 * if successful, returns the expansion, else NULL.
 */

/**/
char *
equalsubstr(char *str, int assign, int nomatch)
{
    char *pp, *cnam, *cmdstr;

    for (pp = str; !isend2(*pp); pp++)
	;
    cmdstr = dupstrpfx(str, pp-str);
    untokenize(cmdstr);
    remnulargs(cmdstr);
    if (!(cnam = findcmd(cmdstr, 1, 0))) {
	if (nomatch)
	    zerr("%s not found", cmdstr);
	return NULL;
    }
    if (*pp)
	return dyncat(cnam, pp);
    else
	return cnam;		/* already duplicated */
}

/**/
mod_export int
filesubstr(char **namptr, int assign)
{
    char *str = *namptr;

    if (*str == Tilde && str[1] != '=' && str[1] != Equals) {
	char *ptr, *tmp, *res, *ptr2;
	int val;

	if (str[1] == Dash)
	    str[1] = '-';
	val = zstrtol(str + 1, &ptr, 10);
	if (isend(str[1])) {   /* ~ */
	    *namptr = dyncat(home ? home : "", str + 1);
	    return 1;
	} else if (str[1] == '+' && isend(str[2])) {   /* ~+ */
	    *namptr = dyncat(pwd, str + 2);
	    return 1;
	} else if (str[1] == '-' && isend(str[2])) {   /* ~- */
	    *namptr = dyncat((tmp = oldpwd) ? tmp : pwd, str + 2);
	    return 1;
	} else if (str[1] == Inbrack &&
		   (ptr2 = strchr(str+2, Outbrack))) {
	    char **arr;
	    untokenize(tmp = dupstrpfx(str+2, ptr2 - (str+2)));
	    remnulargs(tmp);
	    arr = subst_string_by_hook("zsh_directory_name", "n", tmp);
	    res = arr ? *arr : NULL;
	    if (res) {
		*namptr = dyncat(res, ptr2+1);
		return 1;
	    }
	    if (isset(NOMATCH) && isset(EXECOPT))
		zerr("no directory expansion: ~[%s]", tmp);
	    return 0;
	} else if (!inblank(str[1]) && isend(*ptr) &&
		   (!idigit(str[1]) || (ptr - str < 4))) {
	    char *ds;

	    if (val < 0)
		val = -val;
	    ds = dstackent(str[1], val);
	    if (!ds)
		return 0;
	    *namptr = dyncat(ds, ptr);
	    return 1;
	} else if ((ptr = itype_end(str+1, IUSER, 0)) != str+1) {   /* ~foo */
	    char *untok, *hom;

	    if (!isend(*ptr))
		return 0;
	    untok = dupstring(++str);
	    untok[ptr-str] = 0;
	    untokenize(untok);

	    if (!(hom = getnameddir(untok))) {
		if (isset(NOMATCH) && isset(EXECOPT))
		    zerr("no such user or named directory: %s", untok);
		return 0;
	    }
	    *namptr = dyncat(hom, ptr);
	    return 1;
	}
    } else if (*str == Equals && isset(EQUALS) && str[1] && str[1] != Inpar) {   /* =foo */
	char *expn = equalsubstr(str+1, assign, isset(NOMATCH));
	if (expn) {
	    *namptr = expn;
	    return 1;
	}
    }
    return 0;
}

#undef isend
#undef isend2

/**/
static char *
strcatsub(char **d, char *pb, char *pe, char *src, size_t l, char *s, int glbsub,
	  int copied)
{
    char *dest;
    size_t pl = pe - pb;

    if (!pl && (!s || !*s)) {
	*d = dest = (copied ? src : dupstring(src));
	if (glbsub)
	    shtokenize(dest);
    } else {
	size_t sl = s ? strlen(s) : 0;

	*d = dest = zhalloc(pl + l + sl + 1);
	strncpy(dest, pb, pl);
	dest += pl;
	memcpy(dest, src, l + 1);
	if (glbsub)
	    shtokenize(dest);
	dest += l;
	if (s)
	    memcpy(dest, s, sl + 1);
    }
    return dest;
}

#ifdef MULTIBYTE_SUPPORT
#define WCPADWIDTH(cchar, mw)	wcpadwidth(cchar, mw)

/*
 * Width of character for padding purposes.
 * 0: all characters count 1.
 * 1: use width of multibyte character.
 * 2: non-zero width characters count 1, zero width 0.
 */
static int
wcpadwidth(wchar_t wc, int multi_width)
{
    int width;

    switch (multi_width)
    {
    case 0:
	return 1;

    case 1:
	width = WCWIDTH(wc);
	if (width >= 0)
	    return width;
	return 0;

    default:
	return WCWIDTH(wc) > 0 ? 1 : 0;
    }
}

#else
#define WCPADWIDTH(cchar, mw)	(1)
#endif

/*
 * Pad the string str, returning a result from the heap (or str itself,
 * if it didn't need padding).  If str is too large, it will be truncated.
 * Calculations are in terms of width if MULTIBYTE is in effect and
 * multi_width is non-zero, else characters.
 *
 * prenum and postnum are the width to which the string needs padding
 * on the left and right.
 *
 * preone and postone are string to insert once only before and after
 * str.  They will be truncated on the left or right, respectively,
 * if necessary to fit the width.  Either or both may be NULL in which
 * case they will not be used.
 *
 * premul and postmul are the padding strings to be repeated before
 * on the left (if prenum is non-zero) and right (if postnum is non-zero).  If
 * NULL the first character of IFS (typically but not necessarily a space)
 * will be used.
 */

static char *
dopadding(char *str, int prenum, int postnum, char *preone, char *postone,
	  char *premul, char *postmul
#ifdef MULTIBYTE_SUPPORT
	  , int multi_width
#endif
    )
{
    char *def, *ret, *t, *r;
    int ls, ls2, lpreone, lpostone, lpremul, lpostmul, lr, f, m, c, cc, cl;
    convchar_t cchar;

    MB_METACHARINIT();
    if (!ifs || *ifs) {
	char *tmpifs = ifs ? ifs : DEFAULT_IFS;
	def = dupstrpfx(tmpifs, MB_METACHARLEN(tmpifs));
    } else
	def = "";
    if (preone && !*preone)
	preone = def;
    if (postone && !*postone)
	postone = def;
    if (!premul || !*premul)
	premul = def;
    if (!postmul || !*postmul)
	postmul = def;

    ls = MB_METASTRLEN2(str, multi_width);
    lpreone = preone ? MB_METASTRLEN2(preone, multi_width) : 0;
    lpostone = postone ? MB_METASTRLEN2(postone, multi_width) : 0;
    lpremul = MB_METASTRLEN2(premul, multi_width);
    lpostmul = MB_METASTRLEN2(postmul, multi_width);

    if (prenum + postnum == ls)
	return str;

    /*
     * Try to be careful with allocated lengths.  The following
     * is a maximum, in case we need the entire repeated string
     * for each repetition.  We probably don't, but in case the user
     * has given us something pathological which doesn't convert
     * easily into a width we'd better be safe.
     */
    lr = strlen(str) + strlen(premul) * prenum + strlen(postmul) * postnum;
    /*
     * Same logic for preone and postone, except those may be NULL.
     */
    if (preone)
	lr += strlen(preone);
    if (postone)
	lr += strlen(postone);
    r = ret = (char *)zhalloc(lr + 1);

    if (prenum) {
	/*
	 * Pad on the left.
	 */
	if (postnum) {
	    /*
	     * Pad on both right and left.
	     * The strategy is to divide the string into two halves.
	     * The first half is dealt with by the left hand padding
	     * code, the second by the right hand.
	     */
	    ls2 = ls / 2;

	    /* The width left to pad for the first half. */
	    f = prenum - ls2;
	    if (f <= 0) {
		/* First half doesn't fit.  Skip the first -f width. */
		f = -f;
		MB_METACHARINIT();
		while (f > 0) {
		    cl = MB_METACHARLENCONV(str, &cchar);
		    if (!cl)
			break;
		    str += cl;
		    f -= WCPADWIDTH(cchar, multi_width);
		}
		/* Now finish the first half. */
		for (c = prenum; c > 0; ) {
		    cl = MB_METACHARLENCONV(str, &cchar);
		    if (!cl)
			break;
		    while (cl--)
			*r++ = *str++;
		    c -= WCPADWIDTH(cchar, multi_width);
		}
	    } else {
		if (f <= lpreone) {
		    if (preone) {
			/*
			 * The unrepeated string doesn't fit.
			 */
			MB_METACHARINIT();
			/* The width we need to skip */
			f = lpreone - f;
			/* So skip. */
			for (t = preone; f > 0; ) {
			    cl = MB_METACHARLENCONV(t, &cchar);
			    if (!cl)
				break;
			    t += cl;
			    f -= WCPADWIDTH(cchar, multi_width);
			}
			/* Then copy the entire remainder. */
			while (*t)
			    *r++ = *t++;
		    }
		} else {
		    f -= lpreone;
		    if (lpremul) {
			if ((m = f % lpremul)) {
			    /*
			     * Left over fraction of repeated string.
			     */
			    MB_METACHARINIT();
			    /* Skip this much. */
			    m = lpremul - m;
			    for (t = premul; m > 0; ) {
				cl = MB_METACHARLENCONV(t, &cchar);
				if (!cl)
				    break;
				t += cl;
				m -= WCPADWIDTH(cchar, multi_width);
			    }
			    /* Output the rest. */
			    while (*t)
				*r++ = *t++;
			}
			for (cc = f / lpremul; cc--;) {
			    /* Repeat the repeated string */
			    MB_METACHARINIT();
			    for (c = lpremul, t = premul; c > 0; ) {
				cl = MB_METACHARLENCONV(t, &cchar);
				if (!cl)
				    break;
				while (cl--)
				    *r++ = *t++;
				c -= WCPADWIDTH(cchar, multi_width);
			    }
			}
		    }
		    if (preone) {
			/* Output the full unrepeated string */
			while (*preone)
			    *r++ = *preone++;
		    }
		}
		/* Output the first half width of the original string. */
		for (c = ls2; c > 0; ) {
		    cl = MB_METACHARLENCONV(str, &cchar);
		    if (!cl)
			break;
		    c -= WCPADWIDTH(cchar, multi_width);
		    while (cl--)
			*r++ = *str++;
		}
	    }
	    /* Other half.  In case the string had an odd length... */
	    ls2 = ls - ls2;
	    /* Width that needs padding... */
	    f = postnum - ls2;
	    if (f <= 0) {
		/* ...is negative, truncate original string */
		MB_METACHARINIT();
		for (c = postnum; c > 0; ) {
		    cl = MB_METACHARLENCONV(str, &cchar);
		    if (!cl)
			break;
		    c -= WCPADWIDTH(cchar, multi_width);
		    while (cl--)
			*r++ = *str++;
		}
	    } else {
		/* Rest of original string fits, output it complete */
		while (*str)
		    *r++ = *str++;
		if (f <= lpostone) {
		    if (postone) {
			/* Can't fit unrepeated string, truncate it */
			for (c = f; c > 0; ) {
			    cl = MB_METACHARLENCONV(postone, &cchar);
			    if (!cl)
				break;
			    c -= WCPADWIDTH(cchar, multi_width);
			    while (cl--)
				*r++ = *postone++;
			}
		    }
		} else {
		    if (postone) {
			f -= lpostone;
			/* Output entire unrepeated string */
			while (*postone)
			    *r++ = *postone++;
		    }
		    if (lpostmul) {
			for (cc = f / lpostmul; cc--;) {
			    /* Begin the beguine */
			    for (t = postmul; *t; )
				*r++ = *t++;
			}
			if ((m = f % lpostmul)) {
			    /* Fill leftovers with chunk of repeated string */
			    MB_METACHARINIT();
			    while (m > 0) {
				cl = MB_METACHARLENCONV(postmul, &cchar);
				if (!cl)
				    break;
				m -= WCPADWIDTH(cchar, multi_width);
				while (cl--)
				    *r++ = *postmul++;
			    }
			}
		    }
		}
	    }
	} else {
	    /*
	     * Pad only on the left.
	     */
	    f = prenum - ls;
	    if (f <= 0) {
		/*
		 * Original string is at least as wide as padding.
		 * Truncate original string to width.
		 * Truncate on left, so skip the characters we
		 * don't need.
		 */
		f = -f;
		MB_METACHARINIT();
		while (f > 0) {
		    cl = MB_METACHARLENCONV(str, &cchar);
		    if (!cl)
			break;
		    str += cl;
		    f -= WCPADWIDTH(cchar, multi_width);
		}
		/* Copy the rest of the original string */
		for (c = prenum; c > 0; ) {
		    cl = MB_METACHARLENCONV(str, &cchar);
		    if (!cl)
			break;
		    while (cl--)
			*r++ = *str++;
		    c -= WCPADWIDTH(cchar, multi_width);
		}
	    } else {
		/*
		 * We can fit the entire string...
		 */
		if (f <= lpreone) {
		    if (preone) {
			/*
			 * ...with some fraction of the unrepeated string.
			 */
			/* We need this width of characters. */
			c = f;
			/*
			 * We therefore need to skip this width of
			 * characters.
			 */
			f = lpreone - f;
			MB_METACHARINIT();
			for (t = preone; f > 0; ) {
			    cl = MB_METACHARLENCONV(t, &cchar);
			    if (!cl)
				break;
			    t += cl;
			    f -= WCPADWIDTH(cchar, multi_width);
			}
			/* Copy the rest of preone */
			while (*t)
			    *r++ = *t++;
		    }
		} else {
		    /*
		     * We can fit the whole of preone, needing this width
		     * first
		     */
		    f -= lpreone;
		    if (lpremul) {
			if ((m = f % lpremul)) {
			    /*
			     * Some fraction of the repeated string needed.
			     */
			    /* Need this much... */
			    c = m;
			    /* ...skipping this much first. */
			    m = lpremul - m;
			    MB_METACHARINIT();
			    for (t = premul; m > 0; ) {
				cl = MB_METACHARLENCONV(t, &cchar);
				if (!cl)
				    break;
				t += cl;
				m -= WCPADWIDTH(cchar, multi_width);
			    }
			    /* Now the rest of the repeated string. */
			    while (c > 0) {
				cl = MB_METACHARLENCONV(t, &cchar);
				if (!cl)
				    break;
				while (cl--)
				    *r++ = *t++;
				c -= WCPADWIDTH(cchar, multi_width);
			    }
			}
			for (cc = f / lpremul; cc--;) {
			    /*
			     * Repeat the repeated string.
			     */
			    MB_METACHARINIT();
			    for (c = lpremul, t = premul; c > 0; ) {
				cl = MB_METACHARLENCONV(t, &cchar);
				if (!cl)
				    break;
				while (cl--)
				    *r++ = *t++;
				c -= WCPADWIDTH(cchar, multi_width);
			    }
			}
		    }
		    if (preone) {
			/*
			 * Now the entire unrepeated string.  Don't
			 * count the width, just dump it.  This is
			 * significant if there are special characters
			 * in this string.  It's sort of a historical
			 * accident that this worked, but there's nothing
			 * to stop us just dumping the thing out and assuming
			 * the user knows what they're doing.
			 */
			while (*preone)
			    *r++ = *preone++;
		    }
		}
		/* Now the string being padded */
		while (*str)
		    *r++ = *str++;
	    }
	}
    } else if (postnum) {
	/*
	 * Pad on the right.
	 */
	f = postnum - ls;
	MB_METACHARINIT();
	if (f <= 0) {
	    /*
	     * Original string is at least as wide as padding.
	     * Truncate original string to width.
	     */
	    for (c = postnum; c > 0; ) {
		cl = MB_METACHARLENCONV(str, &cchar);
		if (!cl)
		    break;
		while (cl--)
		    *r++ = *str++;
		c -= WCPADWIDTH(cchar, multi_width);
	    }
	} else {
	    /*
	     * There's some space to fill.  First copy the original
	     * string, counting the width.  Make sure we copy the
	     * entire string.
	     */
	    for (c = ls; *str; ) {
		cl = MB_METACHARLENCONV(str, &cchar);
		if (!cl)
		    break;
		while (cl--)
		    *r++ = *str++;
		c -= WCPADWIDTH(cchar, multi_width);
	    }
	    MB_METACHARINIT();
	    if (f <= lpostone) {
		if (postone) {
		    /*
		     * Not enough or only just enough space to fit
		     * the unrepeated string.  Truncate as necessary.
		     */
		    for (c = f; c > 0; ) {
			cl = MB_METACHARLENCONV(postone, &cchar);
			if (!cl)
			    break;
			while (cl--)
			    *r++ = *postone++;
			c -= WCPADWIDTH(cchar, multi_width);
		    }
		}
	    } else {
		if (postone) {
		    f -= lpostone;
		    /* Copy the entire unrepeated string */
		    for (c = lpostone; *postone; ) {
			cl = MB_METACHARLENCONV(postone, &cchar);
			if (!cl)
			    break;
			while (cl--)
			    *r++ = *postone++;
			c -= WCPADWIDTH(cchar, multi_width);
		    }
		}
		if (lpostmul) {
		    /* Repeat the repeated string */
		    for (cc = f / lpostmul; cc--;) {
			MB_METACHARINIT();
			for (c = lpostmul, t = postmul; *t; ) {
			    cl = MB_METACHARLENCONV(t, &cchar);
			    if (!cl)
				break;
			    while (cl--)
				*r++ = *t++;
			    c -= WCPADWIDTH(cchar, multi_width);
			}
		    }
		    /*
		     * See if there's any fraction of the repeated
		     * string needed to fill up the remaining space.
		     */
		    if ((m = f % lpostmul)) {
			MB_METACHARINIT();
			while (m > 0) {
			    cl = MB_METACHARLENCONV(postmul, &cchar);
			    if (!cl)
				break;
			    while (cl--)
				*r++ = *postmul++;
			    m -= WCPADWIDTH(cchar, multi_width);
			}
		    }
		}
	    }
	}
    }
    *r = '\0';

    return ret;
}


/*
 * Look for a delimited portion of a string.  The first (possibly
 * multibyte) character at s is the delimiter.  Various forms
 * of brackets are treated separately, as documented.
 *
 * Returns a pointer to the final delimiter.  Sets *len to the
 * length of the final delimiter; a NULL causes *len to be set
 * to zero since we shouldn't advance past it.  (The string is
 * tokenized, so a NULL is a real end of string.)
 */

/**/
char *
get_strarg(char *s, int *lenp)
{
    convchar_t del;
    int len;
    char ctok = 0;

    MB_METACHARINIT();
    len = MB_METACHARLENCONV(s, &del);
    if (!len) {
	*lenp = 0;
	return s;
    }

#ifdef MULTIBYTE_SUPPORT
    if (del == WEOF)
	del = (wint_t)((*s == Meta) ? s[1] ^ 32 : *s);
#endif
    s += len;
    switch (del) {
    case ZWC('('):
	del = ZWC(')');
	break;
    case '[':
	del = ZWC(']');
	break;
    case '{':
	del = ZWC('}');
	break;
    case '<':
	del = ZWC('>');
	break;
    case Inpar:
	ctok = Outpar;
	break;
    case Inang:
	ctok = Outang;
	break;
    case Inbrace:
	ctok = Outbrace;
	break;
    case Inbrack:
	ctok = Outbrack;
	break;
    }

    if (ctok) {
	/*
	 * Looking for a matching token; we want the literal byte,
	 * not a decoded multibyte character, so search specially.
	 */
	while (*s && *s != ctok)
	    s++;
    } else {
	convchar_t del2;
	len = 0;
	while (*s) {
	    len = MB_METACHARLENCONV(s, &del2);
#ifdef MULTIBYTE_SUPPORT
	    if (del2 == WEOF)
		del2 = (wint_t)((*s == Meta) ? s[1] ^ 32 : *s);
#endif
	    if (del == del2)
		break;
	    s += len;
	}
    }

    *lenp = len;
    return s;
}

/*
 * Get an integer argument; update *s to the end of the
 * final delimiter.  *delmatchp is set to the length of the
 * matched delimiter if we have matching, delimiters and there was no error in
 * the evaluation, else 0.
 */

/**/
static int
get_intarg(char **s, int *delmatchp)
{
    int arglen;
    char *t = get_strarg(*s, &arglen);
    char *p, sav;
    zlong ret;

    *delmatchp = 0;
    if (!*t)
	return -1;
    sav = *t;
    *t = '\0';
    p = dupstring(*s + arglen);
    *s = t + arglen;
    *t = sav;
    if (parsestr(&p))
	return -1;
    singsub(&p);
    if (errflag)
	return -1;
    ret = mathevali(p);
    if (errflag)
	return -1;
    if (ret < 0)
	ret = -ret;
    *delmatchp = arglen;
    return ret;
}

/* Parsing for the (e) flag. */

static int
subst_parse_str(char **sp, int single, int err)
{
    char *s;

    *sp = s = dupstring(*sp);

    if (!(err ? parsestr(&s) : parsestrnoerr(&s))) {
	*sp = s;
	if (!single) {
            int qt = 0;

	    for (; *s; s++) {
		if (!qt) {
		    if (*s == Qstring)
			*s = String;
		    else if (*s == Qtick)
			*s = Tick;
                }
		if (*s == Dnull)
                    qt = !qt;
	    }
	}
	return 0;
    }
    return 1;
}

/* Evaluation for (#) flag */

static char *
substevalchar(char *ptr)
{
    zlong ires;
    int len = 0;
    int saved_errflag = errflag;

    errflag = 0;
    ires = mathevali(ptr);

    if (errflag) {  /* not a valid numerical expression */
	errflag |= saved_errflag;
	return noerrs ? dupstring(""): NULL;
    }
    errflag |= saved_errflag;
#ifdef MULTIBYTE_SUPPORT
    if (isset(MULTIBYTE) && ires > 127) {
	/* '\\' + 'U' + 8 bytes of character + '\0' */
	char buf[11];

	/* inefficient: should separate out \U handling from getkeystring */
	sprintf(buf, "\\U%.8x", (unsigned int)ires & 0xFFFFFFFFu);
	ptr = getkeystring(buf, &len, GETKEYS_BINDKEY, NULL);
    }
    if (len == 0)
#endif
    {
	ptr = zhalloc(2);
	len = 1;
	sprintf(ptr, "%c", (int)ires);
    }
    return metafy(ptr, len, META_USEHEAP);
}

/*
 * Helper function for arguments to parameter flags which
 * handles the (p) and (~) flags as escapes and tok_arg respectively.
 */

static char *
untok_and_escape(char *s, int escapes, int tok_arg)
{
    int klen;
    char *dst = NULL;

    if (escapes && (*s == String || *s == Qstring) && s[1]) {
	char *pstart = s+1, *pend;
	for (pend = pstart; *pend; pend++)
	    if (!iident(*pend))
		break;
	if (!*pend) {
	    dst = dupstring(getsparam(pstart));
	}
    }
    if (dst == NULL) {
	untokenize(dst = dupstring(s));
	if (escapes) {
	    dst = getkeystring(dst, &klen, GETKEYS_SEP, NULL);
	    dst = metafy(dst, klen, META_HREALLOC);
	}
    }
    if (tok_arg)
	shtokenize(dst);
    return dst;
}

/*
 * See if an argument str looks like a subscript or length following
 * a colon and parse it.  It must be followed by a ':' or nothing.
 * If this succeeds, expand and return the evaluated expression if
 * found, else return NULL.
 *
 * We assume this is what is meant if the first character is not
 * an alphabetic character or '&', which signify modifiers.
 *
 * Set *endp to point to the next character following.
 */
static char *
check_colon_subscript(char *str, char **endp)
{
    int sav;

    /* Could this be a modifier (or empty)? */
    if (!*str || ialpha(*str) || *str == '&')
	return NULL;

    if (*str == ':') {
	*endp = str;
	return dupstring("0");
    }

    *endp = parse_subscript(str, 0, ':');
    if (!*endp) {
	/* No trailing colon? */
	*endp = parse_subscript(str, 0, '\0');
	if (!*endp)
	    return NULL;
    }
    sav = **endp;
    **endp = '\0';
    str = dupstring(str);
    if (parsestr(&str)) {
	**endp = sav;
	return NULL;
    }
    singsub(&str);
    remnulargs(str);
    untokenize(str);

    **endp = sav;
    return str;
}

/* parameter substitution */

#define	isstring(c) ((c) == '$' || (char)(c) == String || (char)(c) == Qstring)
#define isbrack(c)  ((c) == '[' || (char)(c) == Inbrack)

/*
 * Given a linked list l with node n, perform parameter substitution
 * starting from *str.  Return the node with the substitutuion performed
 * or NULL if it failed.
 *
 * If qt is true, the `$' was quoted.  TODO: why can't we just look
 * to see if the first character was String or Qstring?
 *
 * If ssub is true, we are being called via singsubst(), which means
 * the result will be a single word.  TODO: can we generate the
 * single word at the end?  TODO: if not, or maybe in any case,
 * can we pass down the ssub flag from prefork with the other flags
 * instead of pushing it into different arguments?  (How exactly
 * to qt and ssub differ?  Are both necessary, if so is there some
 * better way of separating the two?)
 */

/**/
static LinkNode
paramsubst(LinkList l, LinkNode n, char **str, int qt, int pf_flags,
	   int *ret_flags)
{
    char *aptr = *str, c, cc;
    char *arr[2];
    char *s = aptr, *fstr, *idbeg, *idend, *ostr = (char *) getdata(n);
    int colf;			/* != 0 means we found a colon after the name */
    /*
     * There are far too many flags.  They need to be grouped
     * together into some structure which ties them to where they
     * came from.
     *
     * Some flags have a an obscure relationship to their effect which
     * depends on incrementing them to particular values in particular
     * ways.
     */
    /*
     * Whether the value is an array (in aval) or not (in val).  There's
     * a movement from storing the value in the stuff read from the
     * parameter (the value v) to storing them in val and aval.
     * However, sometimes you find v reappearing temporarily.
     *
     * The values -1 and 2 are special to isarr.  The value -1 is used
     * to force us to keep an empty array.  It's tested in the YUK chunk
     * (I mean the one explicitly marked as such).  The value 2
     * indicates an array has come from splitting a scalar.  We use
     * that to override the usual rule that in double quotes we don't
     * remove empty elements (so "${(s.:):-foo::bar}" produces two
     * words).  This seems to me to be quite the wrong thing to do,
     * but it looks like code may be relying on it.  So we require (@)
     * as well before we keep the empty fields (look for assignments
     * like "isarr = nojoin ? 1 : 2").
     */
    int isarr = 0;
    /*
     * This is just the setting of the option except we need to
     * take account of ^ and ^^.
     */
    int plan9 = isset(RCEXPANDPARAM);
    /*
     * Likwise, but with ~ and ~~.  Also, we turn it off later
     * on if qt is passed down. The value can go to 2 if we
     * use ~ to force this on.
     */
    int globsubst = isset(GLOBSUBST);
    /*
     * Indicates ${(#)...}.
     */
    int evalchar = 0;
    /*
     * Indicates ${#pm}, massaged by whichlen which is set by
     * the (c), (w), and (W) flags to indicate how we take the length.
     */
    int getlen = 0;
    int whichlen = 0;
    /*
     * Indicates ${+pm}: a simple boolean for once.
     */
    int chkset = 0;
    /*
     * Indicates we have tried to get a value in v but that was
     * unset.  I don't quite understand why (v == NULL) isn't
     * good enough, but there are places where we seem to need
     * to second guess whether a value is a real value or not.
     * See in particular the (colf && !vunset) test below.
     */
    int vunset = 0;
    /*
     * Indicates (t) flag, i.e. print out types.  The code for
     * this actually isn't too horrifically inbred compared with
     * that for (P).
     */
    int wantt = 0;
    /*
     * Indicates splitting a string into an array.  There aren't
     * actually that many special cases for this --- which may
     * be why it doesn't work properly; we split in some cases
     * where we shouldn't, in particular on the multsubs for
     * handling embedded values for ${...=...} and the like.
     */
    int spbreak = (pf_flags & PREFORK_SHWORDSPLIT) &&
	!(pf_flags & PREFORK_SINGLE) && !qt;
    /* Scalar and array value, see isarr above */
    char *val = NULL, **aval = NULL;
    /*
     * vbuf and v are both used to retrieve parameter values; this
     * is a kludge, we pass down vbuf and it may or may not return v.
     */
    struct value vbuf;
    Value v = NULL;
    /*
     * This expressive name refers to the set of flags which
     * is applied to matching for #, %, / and their doubled variants:
     * (M), (R), (B), (E), (N), (S), (*).
     */
    int flags = 0;
    /* Value from (I) flag, used for ditto. */
    int flnum = 0;
    /*
     * sortit is to be passed to strmetasort().
     * indord is the (a) flag, which for consistency doesn't get
     * combined into sortit.
     */
    int sortit = SORTIT_ANYOLDHOW, indord = 0;
    /* (u): straightforward. */
    int unique = 0;
    /* combination of (L), (U) and (C) flags. */
    int casmod = CASMOD_NONE;
    /*
     * quotemod says we are doing either (q/b) (positive), (Q) (negative)
     * or not (0).  quotetype counts the q's for the first case.
     * quoterr is simply (X) but gets passed around a lot because the
     * combination (eX) needs it.
     */
    int quotemod = 0, quotetype = QT_NONE, quoteerr = 0;
    /*
     * Various fairly straightforward modifications, except that as with so
     * many flags it's not easy to decide where to put them in the order.
     * bit 0: (D) flag.
     * bit 1: (V) flag.
     */
    int mods = 0;
    /*
     * The (z) flag, nothing to do with SH_WORD_SPLIT which is tied
     * spbreak, see above; fairly straightforward in use but cf.
     * the comment for mods.
     *
     * This gets set to one of the LEXFLAGS_* values.
     */
    int shsplit = 0;
    /*
     * "ssub" is true when we are called from singsub (via prefork):
     * it means that we must join arrays and should not split words.
     */
    int ssub = (pf_flags & PREFORK_SINGLE);
    /*
     * The separator from (j) and (s) respectively, or (F) and (f)
     * respectively (hardwired to "\n" in that case).  Slightly
     * confusingly also used for ${#pm}, thought that's at least
     * documented in the manual
     */
    char *sep = NULL, *spsep = NULL;
    /*
     * Padding strings.  The left and right padding strings which
     * are repeated, then the ones which only occur once, for
     * the (l) and (r) flags.
     */
    char *premul = NULL, *postmul = NULL, *preone = NULL, *postone = NULL;
    /* Replacement string for /orig/repl and //orig/repl */
    char *replstr = NULL;
    /* The numbers for (l) and (r) */
    zlong prenum = 0, postnum = 0;
#ifdef MULTIBYTE_SUPPORT
    /* The (m) flag: use width of multibyte characters */
    int multi_width = 0;
#endif
    /*
     * Whether the value has been copied.  Optimisation:  if we
     * are modifying an expression, we only need to copy it the
     * first time, and if we don't modify it we can just use the
     * value from the parameter or input.
     */
    int copied = 0;
    /*
     * The (A) flag for array assignment, with consequences for
     * splitting and joining; (AA) gives arrasg == 2 for associative
     * arrays.
     */
    int arrasg = 0;
    /*
     * The (e) flag.  As we need to do extra work not quite
     * at the end, the effect of this is kludged in several places.
     */
    int eval = 0;
    /*
     * The (P) flag.  This interacts a bit obscurely with whether
     * or not we are dealing with a sub expression (subexp).
     */
    int aspar = 0;
    /*
     * The (%) flag, c.f. mods again.
     */	
    int presc = 0;
    /*
     * The (g) flag.  Process escape sequences with various GETKEY_ flags.
     */
    int getkeys = -1;
    /*
     * The (@) flag; interacts obscurely with qt and isarr.
     * This is one of the things that decides whether multsub
     * will produce an array, but in an extremely indirect fashion.
     */
    int nojoin = (pf_flags & PREFORK_SHWORDSPLIT) ? !(ifs && *ifs) && !qt : 0;
    /*
     * != 0 means ${...}, otherwise $...  What works without braces
     * is largely a historical artefact (everything works with braces,
     * I sincerely hope).
     */
    char inbrace = 0;
    /*
     * Use for the (k) flag.  Goes down into the parameter code,
     * sometimes.
     */
    char hkeys = 0;
    /*
     * Used for the (v) flag, ditto.  Not quite sure why they're
     * separate, but the tradition seems to be that things only
     * get combined when that makes the result more obscure rather
     * than less.
     */
    char hvals = 0;
    /*
     * Whether we had to evaluate a subexpression, i.e. an
     * internal ${...} or $(...) or plain $pm.  We almost don't
     * need to remember this (which would be neater), but the (P)
     * flag means the subexp and !subexp code is obscurely combined,
     * and the argument passing to fetchvalue has another kludge.
     */
    int subexp;
    /*
     * If we're referring to the positional parameters, then
     * e.g ${*:1:1} refers to $1.
     * This is for compatibility.
     */
    int horrible_offset_hack = 0;
    /*
     * Signal back from multsub: with something like
     *   x${:- $foo}
     * with word-splitting active we need to split on that leading
     * whitespace.  However, if there's no "x" the whitespace is
     * simply removed.
     */
    int ms_flags = 0;
    /*
     * We need to do an extra fetch to honour the (P) flag.
     * Complicated by the use of subexpressions that may have
     * nested (P) flags.
     */
    int fetch_needed;
    /*
     * If an array parameter is quoted but has :offset:length (as in
     * "${array:off:len}"), we apply :off:len as array index before
     * joining the array into a string (for compatibility with ksh/bash).
     */
    int quoted_array_with_offset = 0;

    *s++ = '\0';
    /*
     * Nothing to do unless the character following the $ is
     * something we recognise.
     *
     * Shouldn't this be a table or something?  We test for all
     * these later on, too.
     */
    c = *s;
    if (itype_end(s, IIDENT, 1) == s && *s != '#' && c != Pound &&
	!IS_DASH(c) &&
	c != '!' && c != '$' && c != String && c != Qstring &&
	c != '?' && c != Quest &&
	c != '*' && c != Star && c != '@' && c != '{' &&
	c != Inbrace && c != '=' && c != Equals && c != Hat &&
	c != '^' && c != '~' && c != Tilde && c != '+') {
	s[-1] = '$';
	*str = s;
	return n;
    }
    DPUTS(c == '{', "BUG: inbrace == '{' in paramsubst()");
    /*
     * Extra processing if there is an opening brace: mostly
     * flags in parentheses, but also one ksh hack.
     */
    if (c == Inbrace) {
	inbrace = 1;
	s++;
	/*
	 * In ksh emulation a leading `!' is a special flag working
	 * sort of like our (k).
	 * TODO: this is one of very few cases tied directly to
	 * the emulation mode rather than an option.  Since ksh
	 * doesn't have parameter flags it might be neater to
	 * handle this with the ^, =, ~ stuff, below.
	 */
	if ((c = *s) == '!' && s[1] != Outbrace && EMULATION(EMULATE_KSH)) {
	    hkeys = SCANPM_WANTKEYS;
	    s++;
	} else if (c == '(' || c == Inpar) {
	    char *t, sav;
	    int tt = 0;
	    zlong num;
	    /*
	     * The (p) flag is only remembered within
	     * this block.  It says we do print-style handling
	     * on the values for flags, but only on those.
	     */
	    int escapes = 0;
	    /*
	     * '~' in parentheses caused tokenization of string arg:
	     * similar to (p).
	     */
	    int tok_arg = 0;

	    for (s++; (c = *s) != ')' && c != Outpar; s++, tt = 0) {
		int arglen;	/* length of modifier argument */
		int dellen;	/* length of matched delimiter, 0 if not */
		char *del0;	/* pointer to initial delimiter */

		switch (c) {
		case ')':
		case Outpar:
		    /* how can this happen? */
		    break;
		case '~':
		case Tilde:
		    tok_arg = !tok_arg;
		    break;
		case 'A':
		    ++arrasg;
		    break;
		case '@':
		    nojoin = 2;	/* nojoin = 2 means force */
		    break;
		case '*':
		case Star:
		    flags |= SUB_EGLOB;
		    break;
		case 'M':
		    flags |= SUB_MATCH;
		    break;
		case 'R':
		    flags |= SUB_REST;
		    break;
		case 'B':
		    flags |= SUB_BIND;
		    break;
		case 'E':
		    flags |= SUB_EIND;
		    break;
		case 'N':
		    flags |= SUB_LEN;
		    break;
		case 'S':
		    flags |= SUB_SUBSTR;
		    break;
		case 'I':
		    s++;
		    flnum = get_intarg(&s, &dellen);
		    if (flnum < 0)
			goto flagerr;
		    s--;
		    break;

		case 'L':
		    casmod = CASMOD_LOWER;
		    break;
		case 'U':
		    casmod = CASMOD_UPPER;
		    break;
		case 'C':
		    casmod = CASMOD_CAPS;
		    break;

		case 'o':
		    if (!sortit)
			sortit |= SORTIT_SOMEHOW; /* sort, no modifiers */
		    break;
		case 'O':
		    sortit |= SORTIT_BACKWARDS;
		    break;
		case 'i':
		    sortit |= SORTIT_IGNORING_CASE;
		    break;
		case 'n':
		    sortit |= SORTIT_NUMERICALLY;
		    break;
		case '-':
		case Dash:
		    sortit |= SORTIT_NUMERICALLY_SIGNED;
		    break;
		case 'a':
		    sortit |= SORTIT_SOMEHOW;
		    indord = 1;
		    break;

		case 'D':
		    mods |= 1;
		    break;
		case 'V':
		    mods |= 2;
		    break;

		case 'q':
		    if (quotetype == QT_DOLLARS ||
			quotetype == QT_BACKSLASH_PATTERN)
			goto flagerr;
		    if (IS_DASH(s[1]) || s[1] == '+') {
			if (quotemod)
			    goto flagerr;
			s++;
			quotemod = 1;
			quotetype = (*s == '+') ? QT_QUOTEDZPUTS :
			    QT_SINGLE_OPTIONAL;
		    } else {
			if (quotetype == QT_SINGLE_OPTIONAL) {
			    /* extra q's after '-' not allowed */
			    goto flagerr;
			}
			quotemod++, quotetype++;
		    }
		    break;
		case 'b':
		    if (quotemod || quotetype != QT_NONE)
			goto flagerr;
		    quotemod = 1;
		    quotetype = QT_BACKSLASH_PATTERN;
		    break;
		case 'Q':
		    quotemod--;
		    break;
		case 'X':
		    quoteerr = 1;
		    break;

		case 'e':
		    eval = 1;
		    break;
		case 'P':
		    aspar = 1;
		    break;

		case 'c':
		    whichlen = 1;
		    break;
		case 'w':
		    whichlen = 2;
		    break;
		case 'W':
		    whichlen = 3;
		    break;

		case 'f':
		    spsep = "\n";
		    break;
		case 'F':
		    sep = "\n";
		    break;

		case '0':
		    spsep = zhalloc(3);
		    spsep[0] = Meta;
		    spsep[1] = '\0' ^ 32;
		    spsep[2] = '\0';
		    break;

		case 's':
		    tt = 1;
		/* fall through */
		case 'j':
		    t = get_strarg(++s, &arglen);
		    if (*t) {
			sav = *t;
			*t = '\0';
			if (tt)
			    spsep = untok_and_escape(s + arglen,
						     escapes, tok_arg);
			else
			    sep = untok_and_escape(s + arglen,
						   escapes, tok_arg);
			*t = sav;
			s = t + arglen - 1;
		    } else
			goto flagerr;
		    break;

		case 'l':
		    tt = 1;
		/* fall through */
		case 'r':
		    s++;
		    /* delimiter position */
		    del0 = s;
		    num = get_intarg(&s, &dellen);
		    if (num < 0)
			goto flagerr;
		    if (tt)
			prenum = num;
		    else
			postnum = num;
		    /* must have same delimiter if more arguments */
		    if (!dellen || memcmp(del0, s, dellen)) {
			/* decrement since loop will increment */
			s--;
			break;
		    }
		    t = get_strarg(s, &arglen);
		    if (!*t)
			goto flagerr;
		    sav = *t;
		    *t = '\0';
		    if (tt)
			premul = untok_and_escape(s + arglen, escapes,
						  tok_arg);
		    else
			postmul = untok_and_escape(s + arglen, escapes,
						   tok_arg);
		    *t = sav;
		    sav = *s;
		    s = t + arglen;
		    /* again, continue only if another start delimiter */
		    if (memcmp(del0, s, dellen)) {
			/* decrement since loop will increment */
			s--;
			break;
		    }
		    t = get_strarg(s, &arglen);
		    if (!*t)
			goto flagerr;
		    sav = *t;
		    *t = '\0';
		    if (tt)
			preone = untok_and_escape(s + arglen,
						  escapes, tok_arg);
		    else
			postone = untok_and_escape(s + arglen,
						   escapes, tok_arg);
		    *t = sav;
		    /* -1 since loop will increment */
		    s = t + arglen - 1;
		    break;

		case 'm':
#ifdef MULTIBYTE_SUPPORT
		    multi_width++;
#endif
		    break;

		case 'p':
		    escapes = 1;
		    break;

		case 'k':
		    hkeys = SCANPM_WANTKEYS;
		    break;
		case 'v':
		    hvals = SCANPM_WANTVALS;
		    break;

		case 't':
		    wantt = 1;
		    break;

		case '%':
		    presc++;
		    break;

		case 'g':
		    t = get_strarg(++s, &arglen);
		    if (getkeys < 0)
			getkeys = 0;
		    if (*t) {
			sav = *t;
			*t = 0;
			while (*++s) {
			    switch (*s) {
			    case 'e':
				getkeys |= GETKEY_EMACS;
				break;
			    case 'o':
				getkeys |= GETKEY_OCTAL_ESC;
				break;
			    case 'c':
				getkeys |= GETKEY_CTRL;
				break;

			    default:
				*t = sav;
				goto flagerr;
			    }
			}
			*t = sav;
			s = t + arglen - 1;
		    } else
			goto flagerr;
		    break;

		case 'z':
		    shsplit = LEXFLAGS_ACTIVE;
		    break;

		case 'Z':
		    t = get_strarg(++s, &arglen);
		    if (*t) {
			sav = *t;
			*t = 0;
			while (*++s) {
			    switch (*s) {
			    case 'c':
				/* Parse and keep comments */
				shsplit |= LEXFLAGS_COMMENTS_KEEP;
				break;

			    case 'C':
				/* Parse and remove comments */
				shsplit |= LEXFLAGS_COMMENTS_STRIP;
				break;

			    case 'n':
				/* Treat newlines as whitespace */
				shsplit |= LEXFLAGS_NEWLINE;
				break;

			    default:
				*t = sav;
 				goto flagerr;
			    }
			}
			*t = sav;
			s = t + arglen - 1;
		    } else
			goto flagerr;
		    break;

		case 'u':
		    unique = 1;
		    break;

		case '#':
		case Pound:
		    evalchar = 1;
		    break;

		case '_':
		    t = get_strarg(++s, &arglen);
		    if (*t) {
			sav = *t;
			*t = 0;
			while (*++s) {
			    /* Reserved for future use */
			    switch (*s) {
			    default:
				*t = sav;
				goto flagerr;
			    }
			}
			*t = sav;
			s = t + arglen - 1;
		    } else
			goto flagerr;
		    break;

		default:
		flagerr:
		    {
			/* 
			 * We're trying to output the string that failed to
			 * parse and the offset of the parse error within that.
			 *
			 * The string is *str.  It hasn't been changed since
			 * entry to this function, I think, except that the
			 * first non-variable-declaration line in this function
			 * (currently the 238th line in this function)
			 * writes a NUL to the first place in *str, so we'll
			 * compensate by outputting the dollar sign manually.
			 */
			char *str_copy_for_output = dupstring(*str + 1);

			/* 
			 * Convert to a 1-based offset, because the shell
			 * language is 1-based by default.
			 */
			zlong offset = s - *str + 1;

			untokenize(str_copy_for_output);
			zerr("error in flags near position %z in '$%s'", offset, str_copy_for_output);
			return NULL;
		    }
		}
	    }
	    s++;
	}
    }

    /*
     * premul, postmul specify the padding character to be used
     * multiple times with the (l) and (r) flags respectively.
     */
    if (!premul)
	premul = " ";
    if (!postmul)
	postmul = " ";

    /*
     * Look for special unparenthesised flags.
     * TODO: could make these able to appear inside parentheses, too,
     * i.e. ${(^)...} etc.
     */
    for (;;) {
	if ((c = *s) == '^' || c == Hat) {
	    /* RC_EXPAND_PARAM on or off (doubled )*/
	    if ((c = *++s) == '^' || c == Hat) {
		plan9 = 0;
		s++;
	    } else
		plan9 = 1;
	} else if ((c = *s) == '=' || c == Equals) {
	    /* SH_WORD_SPLIT on or off (doubled). spbreak = 2 means force */
	    if ((c = *++s) == '=' || c == Equals) {
		spbreak = 0;
		if (nojoin < 2)
		    nojoin = 0;
		s++;
	    } else {
		spbreak = 2;
		if (nojoin < 2)
		    nojoin = !(ifs && *ifs);
	    }
	} else if ((c == '#' || c == Pound) &&
		   (inbrace || !isset(POSIXIDENTIFIERS)) &&
		   (itype_end(s+1, IIDENT, 0) != s + 1
		    || (cc = s[1]) == '*' || cc == Star || cc == '@'
		    || cc == '?' || cc == Quest
		    || cc == '$' || cc == String || cc == Qstring
		    /*
		     * Me And My Squiggle:
		     * ${##} is the length of $#, but ${##foo}
		     * is $# with a "foo" removed from the start.
		     * If someone had defined the *@!@! language
		     * properly in the first place we wouldn't
		     * have this nonsense.
		     */
		    || ((cc == '#' || cc == Pound) && s[2] == Outbrace)
		    || IS_DASH(cc)
		    || (cc == ':' && IS_DASH(s[2]))
		    || (isstring(cc) && (s[2] == Inbrace || s[2] == Inpar)))) {
	    getlen = 1 + whichlen, s++;
	    /*
	     * Return the length of the parameter.
	     * getlen can be more than 1 to indicate characters (2),
	     * words ignoring multiple delimiters (3), words taking
	     * account of multiple delimiters.  delimiter is in
	     * spsep, NULL means $IFS.
	     */
	} else if (c == '~' || c == Tilde) {
	    /* GLOB_SUBST (forced) on or off (doubled) */
	    if ((c = *++s) == '~' || c == Tilde) {
		globsubst = 0;
		s++;
	    } else
		globsubst = 2;
	} else if (c == '+') {
	    /*
	     * Return whether indicated parameter is set. 
	     * Try to handle this when parameter is named
	     * by (P) (second part of test).
	     */
	    if (itype_end(s+1, IIDENT, 0) != s+1 || (aspar && isstring(s[1]) &&
				 (s[2] == Inbrace || s[2] == Inpar)))
		chkset = 1, s++;
	    else if (!inbrace) {
		/* Special case for `$+' on its own --- leave unmodified */
		*aptr = '$';
		*str = aptr + 1;
		return n;
	    } else {
		zerr("bad substitution");
		return NULL;
	    }
	} else if (inbrace && inull(*s) && *s != Bnull) {
	    /*
	     * Handles things like ${(f)"$(<file)"} by skipping 
	     * the double quotes.  We don't need to know what was
	     * actually there; the presence of a String or Qstring
	     * is good enough.
	     */
	    s++;
	} else
	    break;
    }
    /* Don't activate special pattern characters if inside quotes */
    if (qt)
	globsubst = 0;

    /*
     * At this point, we usually expect a parameter name.
     * However, there may be a nested ${...} or $(...).
     * These say that the parameter itself is somewhere inside,
     * or that there isn't a parameter and we will get the values
     * from a command substitution itself.  In either case,
     * the current instance of paramsubst() doesn't fetch a value,
     * it just operates on what gets passed up.
     * (The first ought to have been {...}, reserving ${...}
     * for substituting a value at that point, but it's too late now.)
     */
    idbeg = s;
    if ((subexp = (inbrace && s[-1] && isstring(*s) &&
		   (s[1] == Inbrace || s[1] == Inpar || s[1] == Inparmath)))) {
	int sav;
	int quoted = *s == Qstring;
	int outtok;

	val = s++;
	switch (*s) {
	case Inbrace:
	    outtok = Outbrace;
	    break;
	case Inpar:
	    outtok = Outpar;
	    break;
	case Inparmath:
	    outtok = Outparmath;
	    break;
	default:
	    /* "Can't Happen" (TM) */
	    DPUTS(1, "Nested substitution: This Can't Happen (TM)");
	    return NULL;
	}
	skipparens(*s, outtok, &s);
	sav = *s;
	*s = 0;
	/*
	 * This handles arrays.  TODO: this is not the most obscure call to
	 * multsub() (see below) but even so it would be nicer to pass down
	 * and back the arrayness more rationally.  In that case, we should
	 * remove the aspar test and extract a value from an array, if
	 * necessary, when we handle (P) lower down.
	 */
	if (multsub(&val, PREFORK_SUBEXP, (aspar ? NULL : &aval), &isarr, NULL,
		    &ms_flags) && quoted) {
	    /* Empty quoted string --- treat as null string, not elided */
	    isarr = -1;
	    aval = (char **) hcalloc(sizeof(char *));
	    aspar = 0;
	} else if (aspar)
	    idbeg = val;
	if (*val == Nularg)
	    ++val;
	*s = sav;
	/*
	 * This tests for the second double quote in an expression
	 * like ${(f)"$(<file)"}, compare above.
	 */
	while (inull(*s))
	    s++;
	if (ms_flags & MULTSUB_PARAM_NAME) {
	    /*
	     * Downbelow has told us this is a parameter name, e.g.
	     * ${${(P)name}...}.  We're going to behave as if
	     * we have exactly that name followed by the rest of
	     * the parameter for subscripting etc.
	     *
	     * See below for where we set the flag in the nested
	     * substitution.
	     */
	    if (isarr) {
		if (aval[0] && aval[1]) {
		    zerr("parameter name reference used with array");
		    return NULL;
		}
		val = aval[0];
		isarr = 0;
	    }
	    s = val ? dyncat(val, s) : dupstring(s);
	    /* Now behave po-faced as if it was always like that... */
	    subexp = 0;
	    /*
	     * If this is a (P) (first test) and at the top level
	     * (second test) we can't rely on the caller fetching
	     * the result from the pending aspar.  So do it below.
	     */
	    fetch_needed = aspar && !(pf_flags & PREFORK_SUBEXP);
	} else
	    fetch_needed = 0; 	/* any initial aspar fetch already done */
	v = (Value) NULL;
    } else
	fetch_needed = aspar;	/* aspar fetch still needed */
    if (fetch_needed) {
	/*
	 * No subexpression, but in any case the value is going
	 * to give us the name of a parameter on which we do
	 * our remaining processing.  In other words, this
	 * makes ${(P)param} work like ${(P)${param}}.  (Probably
	 * better looked at, this is the basic code for ${(P)param}
	 * and it's been kludged into the subexp code because no
	 * opportunity for a kludge has been neglected.)
	 */
	if ((v = fetchvalue(&vbuf, &s, 1, (qt ? SCANPM_DQUOTED : 0)))) {
	    val = idbeg = getstrvalue(v);
	    subexp = 1;
	} else
	    vunset = 1;
    }
    if (aspar && (pf_flags & PREFORK_SUBEXP)) {
	/*
	 * This is the inner handling for the case referred to above
	 * where we have something like ${${(P)name}...}.
	 *
	 * Treat this as a normal value here; all transformations on
	 * result are in outer instance.
	 */
	aspar = 0;
	*ret_flags |= MULTSUB_PARAM_NAME;
    }
    /*
     * We need to retrieve a value either if we haven't already
     * got it from a subexpression, or if the processing so
     * far has just yielded us a parameter name to be processed
     * with (P).
     */
    if (!subexp || aspar) {
	char *ov = val;
	int scanflags = hkeys | hvals;
	if (arrasg)
	    scanflags |= SCANPM_ASSIGNING;
	if (qt)
	    scanflags |= SCANPM_DQUOTED;
	if (chkset)
	    scanflags |= SCANPM_CHECKING;
	/*
	 * Second argument: decide whether to use the subexpression or
	 *   the string next on the line as the parameter name.
	 * Third argument:  decide how processing for brackets
	 *   1 means full processing
	 *   -1 appears to mean something along the lines of
	 *     only handle single digits and don't handle brackets.
	 *     I *think* (but it's really only a guess) that this
	 *     is used by the test below the wantt handling, so
	 *     that in certain cases we handle brackets there.
	 *   0 would apparently mean something like we know we
	 *     should have the name of a scalar and we get cross
	 *     if there's anything present which disagrees with that
	 * but you will search fetchvalue() in vain for comments on this.
	 * Fourth argument gives flags to do with keys, values, quoting,
	 * assigning depending on context and parameter flags.
	 *
	 * This is the last mention of subexp, so presumably this
	 * is what the code which makes sure subexp is set if aspar (the
	 * (P) flag) is set.  I *think* what's going on here is the
	 * second argument is for both input and output: with
	 * subexp, we only want the input effect, whereas normally
	 * we let fetchvalue set the main string pointer s to
	 * the end of the bit it's fetched.
	 */
	if (!(v = fetchvalue(&vbuf, (subexp ? &ov : &s),
			     (wantt ? -1 :
			      ((unset(KSHARRAYS) || inbrace) ? 1 : -1)),
			     scanflags)) ||
	    (v->pm && (v->pm->node.flags & PM_UNSET)) ||
	    (v->flags & VALFLAG_EMPTY))
	    vunset = 1;

	if (wantt) {
	    /*
	     * Handle the (t) flag: value now becomes the type
	     * information for the parameter.
	     */
	    if (v && v->pm && ((v->pm->node.flags & PM_DECLARED) ||
			       !(v->pm->node.flags & PM_UNSET))) {
		int f = v->pm->node.flags;

		switch (PM_TYPE(f)) {
		case PM_SCALAR:  val = "scalar"; break;
		case PM_ARRAY:   val = "array"; break;
		case PM_INTEGER: val = "integer"; break;
		case PM_EFLOAT:
		case PM_FFLOAT:  val = "float"; break;
		case PM_HASHED:  val = "association"; break;
		}
		val = dupstring(val);
		if (v->pm->level)
		    val = dyncat(val, "-local");
		if (f & PM_LEFT)
		    val = dyncat(val, "-left");
		if (f & PM_RIGHT_B)
		    val = dyncat(val, "-right_blanks");
		if (f & PM_RIGHT_Z)
		    val = dyncat(val, "-right_zeros");
		if (f & PM_LOWER)
		    val = dyncat(val, "-lower");
		if (f & PM_UPPER)
		    val = dyncat(val, "-upper");
		if (f & PM_READONLY)
		    val = dyncat(val, "-readonly");
		if (f & PM_TAGGED)
		    val = dyncat(val, "-tag");
		if (f & PM_TIED)
		    val = dyncat(val, "-tied");
		if (f & PM_EXPORTED)
		    val = dyncat(val, "-export");
		if (f & PM_UNIQUE)
		    val = dyncat(val, "-unique");
		if (f & PM_HIDE)
		    val = dyncat(val, "-hide");
		if (f & PM_HIDEVAL)
		    val = dyncat(val, "-hideval");
		if (f & PM_SPECIAL)
		    val = dyncat(val, "-special");
		vunset = 0;
	    } else
		val = dupstring("");

	    v = NULL;
	    isarr = 0;
	}
    }
    /*
     * We get in here two ways; either we need to convert v into
     * the local value system, or we need to get rid of brackets
     * even if there isn't a v.
     */
    while (v || ((inbrace || (unset(KSHARRAYS) && vunset)) && isbrack(*s))) {
	if (!v) {
	    /*
	     * Index applied to non-existent parameter; we may or may
	     * not have a value to index, however.  Create a temporary
	     * empty parameter as a trick, and index on that.  This
	     * usually happens the second time around the loop when
	     * we've used up the original parameter value and want to
	     * apply a subscript to what's left.  However, it's also
	     * possible it's got something to do with some of that murky
	     * passing of -1's as the third argument to fetchvalue() to
	     * inhibit bracket parsing at that stage.
	     */
	    Param pm;
	    char *os = s;

	    if (!isbrack(*s))
		break;
	    if (vunset) {
		val = dupstring("");
		isarr = 0;
	    }
	    pm = createparam(nulstring, isarr ? PM_ARRAY : PM_SCALAR);
	    DPUTS(!pm, "BUG: parameter not created");
	    if (isarr)
		pm->u.arr = aval;
	    else
		pm->u.str = val;
	    v = (Value) hcalloc(sizeof *v);
	    v->isarr = isarr;
	    v->pm = pm;
	    v->end = -1;
	    if (getindex(&s, v, qt ? SCANPM_DQUOTED : 0) || s == os)
		break;
	}
	/*
	 * This is where we extract a value (we know now we have
	 * one) into the local parameters for a scalar (val) or
	 * array (aval) value.  TODO: move val and aval into
	 * a structure with a discriminator.  Hope we can make
	 * more things array values at this point and dearrayify later.
	 * v->isarr tells us whether the stuff from down below looks
	 * like an array.
	 *
	 * I think we get to discard the existing value of isarr
	 * here because it's already been taken account of, either
	 * in the subexp stuff or immediately above.
	 */
	if ((isarr = v->isarr)) {
	    /*
	     * No way to get here with v->flags & VALFLAG_INV, so
	     * getvaluearr() is called by getarrvalue(); needn't test
	     * PM_HASHED.
	     */
	    if (v->isarr == SCANPM_WANTINDEX) {
		isarr = v->isarr = 0;
		val = dupstring(v->pm->node.nam);
	    } else
		aval = getarrvaluereadonly(v);
	} else {
	    /* Value retrieved from parameter/subexpression is scalar */
	    if (v->pm->node.flags & PM_ARRAY) {
		/*
		 * Although the value is a scalar, the parameter
		 * itself is an array.  Presumably this is due to
		 * being quoted, or doing single substitution or something,
		 * TODO: we're about to do some definitely stringy
		 * stuff, so something like this bit is probably
		 * necessary.  However, I'd like to leave any
		 * necessary joining of arrays until this point
		 * to avoid the multsub() horror.
		 */

		/* arrlen() is expensive, so only compute it if needed. */
		int tmplen = -1;

		if (v->start < 0) {
		    tmplen = arrlen(getarrayreadonly(v->pm));
		    v->start += tmplen + ((v->flags & VALFLAG_INV) ? 1 : 0);
		}
		if (!(v->flags & VALFLAG_INV))
		    if (v->start < 0 ||
			(tmplen != -1
			 ? v->start >= tmplen
			 : !arrayparaminrange(v->pm, (unsigned)v->start + 1)))
		    vunset = 1;
	    }
	    if (!vunset) {
		/*
		 * There really is a value.  Padding and case
		 * transformations used to be handled here, but
		 * are now handled in getstrvalue() for greater
		 * consistency.  However, we get unexpected effects
		 * if we allow them to applied on every call, so
		 * set the flag that allows them to be substituted.
		 */
		v->flags |= VALFLAG_SUBST;
		val = getstrvalue(v);
	    }
	}
	/* See if this is a reference to the positional parameters. */
	if (v && v->pm && v->pm->gsu.a == &vararray_gsu &&
	    (char ***)v->pm->u.data == &pparams)
	    horrible_offset_hack = 1;
	else
	    horrible_offset_hack = 0;
	/*
	 * Finished with the original parameter and its indices;
	 * carry on looping to see if we need to do more indexing.
	 * This means we final get rid of v in favour of val and
	 * aval.  We could do with somehow encapsulating the bit
	 * where we need v.
	 */
	v = NULL;
	if (!inbrace)
	    break;
    }
    /*
     * We're now past the name or subexpression; the only things
     * which can happen now are a closing brace, one of the standard
     * parameter postmodifiers, or a history-style colon-modifier.
     *
     * Again, this duplicates tests for characters we're about to
     * examine properly later on.
     */
    if (inbrace) {
	c = *s;
	if (!IS_DASH(c) &&
	    c != '+' && c != ':' && c != '%'  && c != '/' &&
	    c != '=' && c != Equals &&
	    c != '#' && c != Pound &&
	    c != '?' && c != Quest &&
	    c != '}' && c != Outbrace) {
	    zerr("bad substitution");
	    return NULL;
	}
    }
    /*
     * Join arrays up if we're in quotes and there isn't some
     * override such as (@).
     * TODO: hmm, if we're called as part of some recursive
     * substitution do we want to delay this until we get back to
     * the top level?  Or is if there's a qt (i.e. this parameter
     * substitution is in quotes) always good enough?  Potentially
     * we may be OK by now --- all potential `@'s and subexpressions
     * have been handled, including any [@] index which comes up
     * by virtue of v->isarr being set to SCANPM_ISVAR_AT which
     * is now in isarr.
     *
     * However, if we are replacing multsub() with something that
     * doesn't mangle arrays, we may need to delay this step until after
     * the foo:- or foo:= or whatever that causes that.  Note the value
     * (string or array) at this point is irrelevant if we are going to
     * be doing that.  This would mean // and stuff get applied
     * arraywise even if quoted.  That's probably wrong, so maybe
     * this just stays.
     *
     * We do a separate stage of dearrayification in the YUK chunk,
     * I think mostly because of the way we make array or scalar
     * values appear to the caller.
     */
    if (isarr) {
	if (nojoin)
	    isarr = -1;
	if (qt && !getlen && isarr > 0) {
	    val = sepjoin(aval, sep, 1);
	    isarr = 0;
	}
    }

    idend = s;
    if (inbrace) {
	/*
	 * This is to match a closing double quote in case
	 * we didn't have a subexpression, e.g. ${"foo"}.
	 * This form is pointless, but logically it ought to work.
	 */
	while (inull(*s))
	    s++;
    }
    /*
     * We don't yet know whether a `:' introduces a history-style
     * colon modifier or qualifies something like ${...:=...}.
     * But if we remember the colon here it's easy to check later.
     */
    if ((colf = *s == ':'))
	s++;


    /* fstr is to be the text following the substitution.  If we have *
     * braces, we look for it here, else we infer it later on.        */
    fstr = s;
    if (inbrace) {
	int bct;
	for (bct = 1; (c = *fstr); fstr++) {
	    if (c == Inbrace)
		bct++;
	    else if (c == Outbrace && !--bct)
		break;
	}

	if (bct) {
	    zerr("closing brace expected");
	    return NULL;
	}
	if (c)
	    *fstr++ = '\0';
    }

    /* Check for ${..?..} or ${..=..} or one of those. *
     * Only works if the name is in braces.            */

    if (inbrace && ((c = *s) == '+' ||
		    IS_DASH(c) ||
		    c == ':' ||	/* i.e. a doubled colon */
		    c == '=' || c == Equals ||
		    c == '%' ||
		    c == '#' || c == Pound ||
		    c == '?' || c == Quest ||
		    c == '/')) {
	int eglob = isset(EXTENDEDGLOB);
	/*
	 * Default index is 1 if no (I) or (I) gave zero.   But
	 * why don't we set the default explicitly at the start
	 * and massage any passed index where we set flnum anyway?
	 */
	if (!flnum)
	    flnum++;
	if (c == '%')
	    flags |= SUB_END;

	/* Check for ${..%%..} or ${..##..} */
	if ((c == '%' || c == '#' || c == Pound) && c == s[1]) {
	    s++;
	    /* we have %%, not %, or ##, not # */
	    flags |= SUB_LONG;
	}
	s++;
	if (s[-1] == '/') {
	    char *ptr;
	    /*
	     * previous flags are irrelevant, except for (S) which
	     * indicates shortest substring; else look for longest,
	     * and (*) which temporarily enables extended globbing.
	     */
	    flags = ((flags & SUB_SUBSTR) ? 0 : SUB_LONG)|(flags & SUB_EGLOB);
	    if ((c = *s) == '/') {
		/* doubled, so replace all occurrences */
		flags |= SUB_GLOBAL;
		c = *++s;
	    }
	    /* Check for anchored substitution */
	    if (c == '#' || c == Pound) {
		/*
		 * anchor at head: this is the `normal' case in
		 * getmatch and we only require the flag if SUB_END
		 * is also present.
		 */
		flags |= SUB_START;
		s++;
	    }
	    if (*s == '%') {
		/* anchor at tail */
		flags |= SUB_END;
		s++;
	    }
	    if (!(flags & (SUB_START|SUB_END))) {
		/* No anchor, so substring */
		flags |= SUB_SUBSTR;
	    }
	    /*
	     * Find the / marking the end of the search pattern.
	     * If there isn't one, we're just going to delete that,
	     * i.e. replace it with an empty string.
	     *
	     * We used to use double backslashes to quote slashes,
	     * but actually that was buggy and using a single backslash
	     * is easier and more obvious.
	     */
	    for (ptr = s; (c = *ptr) && c != '/'; ptr++)
	    {
		if ((c == Bnull || c == Bnullkeep || c == '\\') && ptr[1])
		{
		    if (ptr[1] == '/')
			chuck(ptr);
		    else
			ptr++;
		}
	    }
	    replstr = (*ptr && ptr[1]) ? ptr+1 : "";
	    *ptr = '\0';
	}

	/* See if this was ${...:-...}, ${...:=...}, etc. */
	if (colf)
	    flags |= SUB_ALL;
	/*
	 * With no special flags, i.e. just a # or % or whatever,
	 * the matched portion is removed and we keep the rest.
	 * We also want the rest when we're doing a substitution.
	 */
	if (!(flags & (SUB_MATCH|SUB_REST|SUB_BIND|SUB_EIND|SUB_LEN)))
	    flags |= SUB_REST;
	/* If matching at start and end, don't stop early */
	if ((flags & (SUB_START|SUB_END)) == (SUB_START|SUB_END))
	    flags |= SUB_LONG;

	/*
	 * With ":" treat a value as unset if the variable is set but
	 * - (array) contains no elements
	 * - (scalar) contains an empty string
	 */
	if (colf && !vunset) {
	    vunset = (isarr) ? !*aval : !*val || (*val == Nularg && !val[1]);
	    vunset *= -1; /* Record that vunset was originally false */
	}

	switch (s[-1]) {
	case '+':
	    if (vunset) {
		val = dupstring("");
		copied = 1;
		isarr = 0;
		break;
	    }
	    vunset = 1;
	/* Fall Through! */
	case '-':
	case Dash:
	    if (vunset) {
		int split_flags;
		val = dupstring(s);
		/* If word-splitting is enabled, we ask multsub() to split
		 * the substituted string at unquoted whitespace.  Then, we
		 * turn off spbreak so that no further splitting occurs.
		 * This allows a construct such as ${1+"$@"} to correctly
		 * keep its array splits, and weird constructs such as
		 * ${str+"one two" "3 2 1" foo "$str"} to only be split
		 * at the unquoted spaces. */
		if (spbreak) {
		    split_flags = PREFORK_SHWORDSPLIT;
		    if (!aspar)
			split_flags |= PREFORK_SPLIT;
		} else {
		    /*
		     * It's not good enough not passing the flag to use
		     * SHWORDSPLIT, because when we get to a nested
		     * paramsubst we need to ignore isset(SHWORDSPLIT).
		     */
		    split_flags = PREFORK_NOSHWORDSPLIT;
		}
		multsub(&val, split_flags, (aspar ? NULL : &aval),
			&isarr, NULL, &ms_flags);
		copied = 1;
		spbreak = 0;
		/* Leave globsubst on if forced */
		if (globsubst != 2)
		    globsubst = 0;
	    }
	    break;
	case ':':
	    /* this could be either `::=', unconditional assignment
	     * or a ${name:offset:length} with an empty offset */
	    if (*s != '=' && *s != Equals) {
		s -= 1;
		goto colonsubscript;
	    }
	    vunset = 1;
	    s++;
	    /* Fall through */
	case '=':
	case Equals:
	    if (vunset) {
		char sav = *idend;
		int l, split_flags;

		*idend = '\0';
		val = dupstring(s);
		if (spsep || !arrasg) {
		    /* POSIX requires PREFORK_SINGLE semantics here, but
		     * traditional zsh used PREFORK_NOSHWORDSPLIT.  Base
		     * behavior on caller choice of PREFORK_SHWORDSPLIT. */
		    multsub(&val,
			    spbreak ? PREFORK_SINGLE : PREFORK_NOSHWORDSPLIT,
			    NULL, &isarr, NULL, &ms_flags);
		} else {
		    if (spbreak)
			split_flags = PREFORK_SPLIT|PREFORK_SHWORDSPLIT;
		    else
			split_flags = PREFORK_NOSHWORDSPLIT;
		    multsub(&val, split_flags, &aval, &isarr, NULL,
			    &ms_flags);
		    spbreak = 0;
		}
		if (arrasg) {
		    /* This is an array assignment. */
		    char **t, **a, **p;
		    if (spsep || spbreak) {
			aval = sepsplit(val, spsep, 0, 1);
			isarr = nojoin ? 1 : 2;
			l = arrlen(aval);
			if (l && !*(aval[l-1]))
			    l--;
			if (l && !**aval)
			    l--, t = aval + 1;
			else
			    t = aval;
		    } else if (!isarr) {
			if (!*val && arrasg > 1) {
			    arr[0] = NULL;
			    l = 0;
			} else {
			    arr[0] = val;
			    arr[1] = NULL;
			    l = 1;
			}
			t = aval = arr;
		    } else
			l = arrlen(aval), t = aval;
		    p = a = zalloc(sizeof(char *) * (l + 1));
		    while (l--) {
			untokenize(*t);
			*p++ = ztrdup(*t++);
		    }
		    *p++ = NULL;
		    if (arrasg > 1) {
			Param pm = sethparam(idbeg, a);
			if (pm)
			    aval = paramvalarr(pm->gsu.h->getfn(pm), hkeys|hvals);
		    } else
			setaparam(idbeg, a);
		    isarr = 1;
		    arrasg = 0;
		} else {
		    untokenize(val);
		    setsparam(idbeg, ztrdup(val));
		}
		*idend = sav;
		copied = 1;
		if (isarr) {
		    if (nojoin)
			isarr = -1;
		    if (qt && !getlen && isarr > 0 && !spsep && spbreak < 2) {
			val = sepjoin(aval, sep, 1);
			isarr = 0;
		    }
		    sep = spsep = NULL;
		    spbreak = 0;
		}
	    }
	    break;
	case '?':
	case Quest:
	    if (vunset) {
                if (isset(EXECOPT)) {
                    *idend = '\0';
		    if (*s){
			singsub(&s);
			zerr("%s: %s", idbeg, s);
		    } else
			zerr("%s: %s", idbeg, "parameter not set");
                    /*
                     * In interactive shell we need to return to
                     * top-level prompt --- don't clear this error
                     * after handling a command as we do with
                     * most errors.
                     */
                    errflag |= ERRFLAG_HARD;
                    if (!interact) {
                        if (mypid == getpid()) {
                            /*
                             * paranoia: don't check for jobs, but there
                             * shouldn't be any if not interactive.
                             */
                            stopmsg = 1;
                            zexit(1, ZEXIT_NORMAL);
                        } else
                            _exit(1);
                    }
                }
		return NULL;
	    }
	    break;
	case '%':
	case '#':
	case Pound:
	case '/':
            /* This once was executed only `if (qt) ...'. But with that
             * patterns in a expansion resulting from a ${(e)...} aren't
             * tokenized even though this function thinks they are (it thinks
             * they are because parse_subst_str() turns Qstring tokens
             * into String tokens and for unquoted parameter expansions the
             * lexer normally does tokenize patterns inside parameter
             * expansions). */
            {
		int one = noerrs, oef = errflag, haserr;

		if (!quoteerr)
		    noerrs = 1;
		haserr = parse_subst_string(s);
		noerrs = one;
		if (!quoteerr) {
		    /* Retain user interrupt error status */
		    errflag = oef | (errflag & ERRFLAG_INT);
		    if (haserr)
			shtokenize(s);
		} else if (haserr || errflag) {
		    zerr("parse error in ${...%c...} substitution", s[-1]);
		    return NULL;
		}
	    }
	    {
#if 0
		/*
		 * This allows # and % to be at the start of
		 * a parameter in the substitution, which is
		 * a bit nasty, and can be done (although
		 * less efficiently) with anchors.
		 */

		char t = s[-1];

		singsub(&s);

		if (t == '/' && (flags & SUB_SUBSTR)) {
		    if ((c = *s) == '#' || c == '%') {
			flags &= ~SUB_SUBSTR;
			if (c == '%')
			    flags |= SUB_END;
			s++;
		    } else if (c == '\\') {
			s++;
		    }
		}
#else
		singsub(&s);
#endif
	    }

	    /*
	     * Either loop over an array doing replacements or
	     * do the replacement on a string.
	     *
	     * We need an untokenized value for matching.
	     */
	    if (!vunset && isarr) {
		char **ap;
		if (!copied) {
		    aval = arrdup(aval);
		    copied = 1;
		}
		for (ap = aval; *ap; ap++) {
		    untokenize(*ap);
		}
		if (flags & SUB_EGLOB)
		    opts[EXTENDEDGLOB] = 1;
		getmatcharr(&aval, s, flags, flnum, replstr);
		opts[EXTENDEDGLOB] = eglob;
	    } else {
		if (vunset) {
		    if (vunset > 0 && unset(UNSET)) {
			*idend = '\0';
			zerr("%s: parameter not set", idbeg);
			return NULL;
		    }
		    val = dupstring("");
		}
		if (!copied) {
		    val = dupstring(val);
		    copied = 1;
		    untokenize(val);
		}
		if (flags & SUB_EGLOB)
		    opts[EXTENDEDGLOB] = 1;
		getmatch(&val, s, flags, flnum, replstr);
		opts[EXTENDEDGLOB] = eglob;
	    }
	    break;
	}
    } else if (inbrace && (*s == '^' || *s == Hat)) {
	char **zip;
	int shortest = 1;
	++s;
	if (*s == '^' || *s == Hat) {
	    shortest = 0;
	    ++s;
	}
	if (*itype_end(s, IIDENT, 0)) {
	    untokenize(s);
	    zerr("not an identifier: %s", s);
	    return NULL;
	}
	if (vunset) {
	    if (vunset > 0 && unset(UNSET)) {
		*idend = '\0';
		zerr("%s: parameter not set", idbeg);
		return NULL;
	    }
	    val = dupstring("");
	} else {
	    char *sval;
	    zip = getaparam(s);
	    if (!zip) {
		sval = getsparam(s);
		if (sval)
		    zip = hmkarray(sval);
	    }
	    if (!isarr) {
		aval = hmkarray(val);
		isarr = 1;
	    }
	    if (zip) {
		char **out;
		int alen, ziplen, outlen, i = 0;
		alen = arrlen(aval);
		ziplen = arrlen(zip);
		outlen = shortest ^ (alen > ziplen) ? alen : ziplen;
		if (!shortest && (alen == 0 || ziplen == 0)) {
		    if (ziplen)
			aval = arrdup(zip);
		} else {
		    out = zhalloc(sizeof(char *) * (2 * outlen + 1));
		    while (i < outlen) {
			if (copied)
			    out[i*2] = aval[i % alen];
			else
			    out[i*2] = dupstring(aval[i % alen]);
			out[i*2+1] = dupstring(zip[i % ziplen]);
			i++;
		    }
		    out[i*2] = NULL;
		    aval = out;
		    copied = 1;
		}
	    } else {
		if (unset(UNSET)) {
		    zerr("%s: parameter not set", s);
		    return NULL;
		}
		val = dupstring("");
	    }
	}
    } else if (inbrace && (*s == '|' || *s == Bar ||
			   *s == '*' || *s == Star)) {
	int intersect = (*s == '*' || *s == Star);
	char **compare, **ap, **apsrc;
	++s;
	if (*itype_end(s, IIDENT, 0)) {
	    untokenize(s);
	    zerr("not an identifier: %s", s);
	    return NULL;
	}
	compare = getaparam(s);
	if (compare) {
	    HashTable ht = newuniqtable(arrlen(compare)+1);
	    int present;
	    for (ap = compare; *ap; ap++)
		(void)addhashnode2(ht, *ap, (HashNode)
				   zhalloc(sizeof(struct hashnode)));
	    if (!vunset && isarr) {
		if (!copied) {
		    aval = arrdup(aval);
		    copied = 1;
		}
		for (ap = apsrc = aval; *apsrc; apsrc++) {
		    untokenize(*apsrc);
		    present = (gethashnode2(ht, *apsrc) != NULL);
		    if (intersect ? present : !present) {
			if (ap != apsrc) {
			    *ap = *apsrc;
			}
			ap++;
		    }
		}
		*ap = NULL;
	    } else {
		if (vunset) {
		    if (vunset > 0 && unset(UNSET)) {
			*idend = '\0';
			zerr("%s: parameter not set", idbeg);
			deletehashtable(ht);
			return NULL;
		    }
		    val = dupstring("");
		} else {
		    present = (gethashnode2(ht, val) != NULL);
		    if (intersect ? !present : present)
			val = dupstring("");
		}
	    }
	    deletehashtable(ht);
	} else if (intersect) {
	    /*
	     * The intersection with nothing is nothing...
	     * Seems a bit pointless complaining that the first
	     * expression is unset here if the second is, too.
	     */
	    if (!vunset) {
		if (isarr) {
		    aval = hmkarray(NULL);
		} else {
		    val = dupstring("");
		}
	    }
	}
	if (vunset) {
	    if (vunset > 0 && unset(UNSET)) {
		*idend = '\0';
		zerr("%s: parameter not set", idbeg);
		return NULL;
	    }
	    val = dupstring("");
	}
    } else {			/* no ${...=...} or anything, but possible modifiers. */
	/*
	 * Handler ${+...}.  TODO: strange, why do we handle this only
	 * if there isn't a trailing modifier?  Why don't we do this
	 * e.g. when we handle the ${(t)...} flag?
	 */
colonsubscript:
	if (chkset) {
	    val = dupstring(vunset ? "0" : "1");
	    isarr = 0;
	} else if (vunset) {
	    if (vunset > 0 && unset(UNSET)) {
		*idend = '\0';
		zerr("%s: parameter not set", idbeg);
		return NULL;
	    }
	    val = dupstring("");
	}
	if (colf && inbrace) {
	    /*
	     * Look for ${PARAM:OFFSET} or ${PARAM:OFFSET:LENGTH}.
	     * This must appear before modifiers.  For compatibility
	     * with bash we perform both standard string substitutions
	     * and math eval.
	     */
	    char *check_offset2;
	    char *check_offset = check_colon_subscript(s, &check_offset2);
	    if (check_offset) {
		zlong offset = mathevali(check_offset);
		zlong length = 0;
		int length_set = 0;
		int offset_hack_argzero = 0;
		if (errflag)
		    return NULL;
		if ((*check_offset2 && *check_offset2 != ':')) {
		    zerr("invalid subscript: %s", check_offset);
		    return NULL;
		}
		if (*check_offset2) {
		    char *nextp;
		    check_offset = check_colon_subscript(check_offset2 + 1,
							 &nextp);
		    if (check_offset) {
			check_offset2 = nextp;
			if (*check_offset2 && *check_offset2 != ':') {
			    zerr("invalid length: %s", check_offset);
			    return NULL;
			}
			length = mathevali(check_offset);
			length_set = 1;
			if (errflag)
			    return NULL;
		    }
		}
		/*
		 * We've got :OFFSET (and :LENGTH).
		 * If aval is non-NULL but isarr is 0, PARAM is (probably)
		 * an array but quoted like "${PARAM:OFFSET}". We apply
		 * :OFFSET as array index (as if it is not quoted). We will
		 * join them later (search for quoted_array_with_offset).
		 */
		if (aval && !isarr)
		    quoted_array_with_offset = 1;
		if (isarr || quoted_array_with_offset) {
		    int alen, count;
		    char **srcptr, **dstptr, **newarr;

		    if (horrible_offset_hack) {
			/*
			 * As part of the 'orrible hoffset 'ack,
			 * (what hare you? Han 'orrible hoffset 'ack,
			 * sergeant major), if we are given a ksh/bash/POSIX
			 * style positional parameter array which includes
			 * offset 0, we use $0.
			 */
			if (offset == 0) {
			    offset_hack_argzero = 1;
			} else if (offset > 0) {
			    offset--;
			}
		    }

		    alen = arrlen(aval);
		    if (offset < 0) {
			offset += alen;
			if (offset < 0)
			    offset = 0;
		    }
		    if (offset_hack_argzero)
			alen++;
		    if (length_set) {
			if (length < 0)
			    length += alen - offset;
			if (length < 0) {
			    zerr("substring expression: %d < %d",
			         (int)(length + offset), (int)offset);
			    return NULL;
			}
		    } else
			length = alen;
		    if (offset > alen)
			offset = alen;
		    if (offset + length > alen)
			length = alen - offset;
		    count = length;
		    srcptr = aval + offset;
		    newarr = dstptr = (char **)
			zhalloc((length+1)*sizeof(char *));
		    if (count && offset_hack_argzero) {
			*dstptr++ = dupstring(argzero);
			count--;
		    }
		    while (count--)
			*dstptr++ = dupstring(*srcptr++);
		    *dstptr = (char *)NULL;
		    aval = newarr;
		} else {
		    char *sptr, *eptr;
		    int given_offset;
		    if (offset < 0) {
			MB_METACHARINIT();
			for (sptr = val; *sptr; ) {
			    sptr += MB_METACHARLEN(sptr);
			    offset++;
			}
			if (offset < 0)
			    offset = 0;
		    }
		    given_offset = offset;
		    MB_METACHARINIT();
		    if (length_set && length < 0)
			length -= offset;
		    for (sptr = val; *sptr && offset; ) {
			sptr += MB_METACHARLEN(sptr);
			offset--;
		    }
		    if (length_set) {
			if (length < 0) {
			    MB_METACHARINIT();
			    for (eptr = val; *eptr; ) {
				eptr += MB_METACHARLEN(eptr);
				length++;
			    }
			    if (length < 0) {
				zerr("substring expression: %d < %d",
				     (int)(length + given_offset),
				     (int)given_offset);
				return NULL;
			    }
			}
			for (eptr = sptr; *eptr && length; ) {
			    eptr += MB_METACHARLEN(eptr);
			    length--;
			}
			val = dupstrpfx(sptr, eptr - sptr);
		    } else {
			val = dupstring(sptr);
		    }
		}
		if (!*check_offset2) {
		    colf = 0;
		} else {
		    s = check_offset2 + 1;
		}
	    }
	}
	if (colf) {
	    /*
	     * History style colon modifiers.  May need to apply
	     * on multiple elements of an array.
	     */
	    s--;
	    if (unset(KSHARRAYS) || inbrace) {
		if (!isarr)
		    modify(&val, &s, inbrace);
		else {
		    char *ss;
		    char **ap = aval;
		    char **pp = aval = (char **) hcalloc(sizeof(char *) *
							 (arrlen(aval) + 1));

		    while ((*pp = *ap++)) {
			ss = s;
			modify(pp++, &ss, inbrace);
		    }
		    if (pp == aval) {
			char *t = "";
			ss = s;
			modify(&t, &ss, inbrace);
		    }
		    s = ss;
		}
		copied = 1;
		if (inbrace && *s) {
		    if (*s == ':' && !imeta(s[1]))
			zerr("unrecognized modifier `%c'", s[1]);
		    else
			zerr("unrecognized modifier");
		    return NULL;
		}
	    }
	}
	if (!inbrace)
	    fstr = s;
    }
    if (errflag)
	return NULL;
    if (evalchar) {
	int one = noerrs, oef = errflag, haserr = 0;

	if (!quoteerr)
	    noerrs = 1;
	/*
	 * Evaluate the value numerically and output the result as
	 * a character.
	 */
	if (isarr) {
	    char **aval2, **avptr, **av2ptr;

	    aval2 = (char **)zhalloc((arrlen(aval)+1)*sizeof(char *));

	    for (avptr = aval, av2ptr = aval2; *avptr; avptr++, av2ptr++)
	    {
		/* When noerrs = 1, the only error is out-of-memory */
		if (!(*av2ptr = substevalchar(*avptr))) {
		    haserr = 1;
		    break;
		}
	    }
	    *av2ptr = NULL;
	    aval = aval2;
	} else {
	    /* When noerrs = 1, the only error is out-of-memory */
	    if (!(val = substevalchar(val)))
		haserr = 1;
	}
	noerrs = one;
	if (!quoteerr) {
	    /* Retain user interrupt error status */
	    errflag = oef | (errflag & ERRFLAG_INT);
	}
	if (haserr || errflag)
	    return NULL;
	ms_flags = 0;
    }
    /*
     * This handles taking a length with ${#foo} and variations.
     * TODO: again. one might naively have thought this had the
     * same sort of effect as the ${(t)...} flag and the ${+...}
     * test, although in this case we do need the value rather
     * the parameter, so maybe it's a bit different.
     */
    if (getlen) {
	long len = 0;
	char buf[DIGBUFSIZE];

	if (isarr) {
	    char **ctr;
	    int sl = sep ? MB_METASTRLEN(sep) : 1;

	    if (getlen == 1)
		for (ctr = aval; *ctr; ctr++, len++);
	    else if (getlen == 2) {
		if (*aval)
		    for (len = -sl, ctr = aval;
			 len += sl + MB_METASTRLEN2(*ctr, multi_width),
			     *++ctr;);
	    }
	    else
		for (ctr = aval;
		     *ctr;
		     len += wordcount(*ctr, spsep, getlen > 3), ctr++);
	} else {
	    if (getlen < 3)
		len = MB_METASTRLEN2(val, multi_width);
	    else
		len = wordcount(val, spsep, getlen > 3);
	}

	sprintf(buf, "%ld", len);
	val = dupstring(buf);
	isarr = 0;
	ms_flags = 0;
    }
    /* At this point we make sure that our arrayness has affected the
     * arrayness of the linked list.  Then, we can turn our value into
     * a scalar for convenience sake without affecting the arrayness
     * of the resulting value.  ## This is the YUK chunk. ## */
    if (isarr)
	l->list.flags |= LF_ARRAY;
    else
	l->list.flags &= ~LF_ARRAY;
    if (isarr > 0 && !plan9 && (!aval || !aval[0])) {
	val = dupstring("");
	isarr = 0;
    } else if (isarr && aval && aval[0] && !aval[1]) {
	/* treat a one-element array as a scalar for purposes of   *
	 * concatenation with surrounding text (some${param}thing) *
	 * and rc_expand_param handling.  Note: LF_ARRAY (above)   *
	 * propagates the true array type from nested expansions.  */
	val = aval[0];
	isarr = 0;
    }
    /* This is where we may join arrays together, e.g. (j:,:) sets "sep", and
     * (afterward) may split the joined value (e.g. (s:-:) sets "spsep").  One
     * exception is that ${name:-word} and ${name:+word} will have already
     * done any requested splitting of the word value with quoting preserved.
     */
    if (ssub || spbreak || spsep || sep || quoted_array_with_offset) {
	int force_split = !ssub && (spbreak || spsep);
	if (isarr || quoted_array_with_offset) {
	    /* sep non-null here means F or j flag, force join */
	    if (nojoin == 0 || sep) {
		val = sepjoin(aval, sep, 1);
		isarr = 0;
	    } else if (force_split &&
		       (spsep || nojoin == 2 || (!ifs && isarr < 0))) {
		/* Hack to simulate splitting individual elements:
		 * forced joining as previously determined, or
		 * join on what we later use to forcibly split
		 */
		val = sepjoin(aval, (nojoin == 1 ? NULL : spsep), 1);
		isarr = 0;
	    }
	    if (!isarr)
		ms_flags = 0;
	}
	if (force_split && !isarr) {
	    aval = sepsplit(val, spsep, 0, 1);
	    if (!aval || !aval[0])
		val = dupstring("");
	    else if (!aval[1])
		val = aval[0];
	    else
		isarr = nojoin ? 1 : 2;
	}
	if (isarr)
	    l->list.flags |= LF_ARRAY;
	else
	    l->list.flags &= ~LF_ARRAY;
    }
    /*
     * Perform case modififications.
     */
    if (casmod != CASMOD_NONE) {
	copied = 1;		/* string is always modified by copy */
	if (isarr) {
	    char **ap, **ap2;

	    ap = aval;
	    ap2 = aval = (char **) zhalloc(sizeof(char *) * (arrlen(aval)+1));

	    while (*ap)
		*ap2++ = casemodify(*ap++, casmod);
	    *ap2++ = NULL;
	} else {
	    val = casemodify(val, casmod);
	}
    }
    /*
     * Process echo- and print-style escape sequences.
     */
    if (getkeys >= 0) {
	int len;

	copied = 1;		/* string is always copied */
	if (isarr) {
	    char **ap, **ap2;

	    ap = aval;
	    aval = (char **) zhalloc(sizeof(char *) * (arrlen(aval)+1));
	    for (ap2 = aval; *ap; ap++, ap2++) {
		*ap2 = getkeystring(*ap, &len, getkeys, NULL);
		*ap2 = metafy(*ap2, len, META_USEHEAP);
	    }
	    *ap2++ = NULL;
	} else {
	    val = getkeystring(val, &len, getkeys, NULL);
	    val = metafy(val, len, META_USEHEAP);
	}
    }
    /*
     * Perform prompt-style modifications.
     */
    if (presc) {
	int ops = opts[PROMPTSUBST], opb = opts[PROMPTBANG];
	int opp = opts[PROMPTPERCENT];

	if (presc < 2) {
	    opts[PROMPTPERCENT] = 1;
	    opts[PROMPTSUBST] = opts[PROMPTBANG] = 0;
	}
	/*
	 * TODO:  It would be really quite nice to abstract the
	 * isarr and !isarr code into a function which gets
	 * passed a pointer to a function with the effect of
	 * the promptexpand bit.  Then we could use this for
	 * a lot of stuff and bury val/aval/isarr inside a structure
	 * which gets passed to it.
	 */
	if (isarr) {
	    char **ap;

	    if (!copied)
		aval = arrdup(aval), copied = 1;
	    ap = aval;
	    for (; *ap; ap++) {
		char *tmps;
		untokenize(*ap);
		tmps = promptexpand(*ap, 0, NULL, NULL, NULL);
		*ap = dupstring(tmps);
		free(tmps);
	    }
	} else {
	    char *tmps;
	    if (!copied)
		val = dupstring(val), copied = 1;
	    untokenize(val);
	    tmps = promptexpand(val, 0, NULL, NULL, NULL);
	    val = dupstring(tmps);
	    free(tmps);
	}
	opts[PROMPTSUBST] = ops;
	opts[PROMPTBANG] = opb;
	opts[PROMPTPERCENT] = opp;
    }
    /*
     * One of the possible set of quotes to apply, depending on
     * the repetitions of the (q) flag.
     */
    if (quotemod) {
	int pre = 0, post = 0;

	if (quotemod > 0) {
	    switch (quotetype)
	    {
	    case QT_DOLLARS:
		/* space for "$" */
		pre = 2;
		post = 1;
		break;

	    case QT_SINGLE_OPTIONAL:
		/* quotes will be added for us */
	    case QT_BACKSLASH:
	    case QT_BACKSLASH_PATTERN:
		/* no quotes */
		break;

	    default:
		pre = post = 1;
		break;
	    }
	}
	if (isarr) {
	    char **ap;

	    if (!copied)
		aval = arrdup(aval), copied = 1;
	    ap = aval;

	    if (quotemod > 0) {
		if (quotetype == QT_QUOTEDZPUTS) {
		    for (; *ap; ap++) {
			untokenize(*ap);
			*ap = quotedzputs(*ap, NULL);
		    }
		} else if (quotetype > QT_BACKSLASH) {
		    int sl;
		    char *tmp;

		    for (; *ap; ap++) {
			untokenize(*ap);
			tmp = quotestring(*ap, quotetype);
			sl = strlen(tmp);
			*ap = (char *) zhalloc(pre + sl + post + 1);
			strcpy((*ap) + pre, tmp);
			if (pre)
			    ap[0][pre - 1] = ap[0][pre + sl] =
				(quotetype != QT_DOUBLE ? '\'' : '"');
			ap[0][pre + sl + post] = '\0';
			if (quotetype == QT_DOLLARS)
			  ap[0][0] = '$';
		    }
		} else
		    for (; *ap; ap++)
			*ap = quotestring(*ap, QT_BACKSLASH_SHOWNULL);
	    } else {
		int one = noerrs, oef = errflag, haserr = 0;

		if (!quoteerr)
		    noerrs = 1;
		for (; *ap; ap++) {
		    haserr |= parse_subst_string(*ap);
		    remnulargs(*ap);
		    untokenize(*ap);
		}
		noerrs = one;
		if (!quoteerr) {
		    /* Retain any user interrupt error status */
		    errflag = oef | (errflag & ERRFLAG_INT);
		}
		else if (haserr || errflag) {
		    zerr("parse error in parameter value");
		    return NULL;
		}
	    }
	} else {
	    if (!copied)
		val = dupstring(val), copied = 1;
	    if (quotemod > 0) {
		if (quotetype == QT_QUOTEDZPUTS) {
		    untokenize(val);
		    val = quotedzputs(val, NULL);
		} else if (quotetype > QT_BACKSLASH) {
		    int sl;
		    char *tmp;
		    untokenize(val);
		    tmp = quotestring(val, quotetype);
		    sl = strlen(tmp);
		    val = (char *) zhalloc(pre + sl + post + 1);
		    strcpy(val + pre, tmp);
		    if (pre)
			val[pre - 1] = val[pre + sl] =
			    (quotetype != QT_DOUBLE ? '\'' : '"');
		    val[pre + sl + post] = '\0';
		    if (quotetype == QT_DOLLARS)
		      val[0] = '$';
		} else
		    val = quotestring(val, QT_BACKSLASH_SHOWNULL);
	    } else {
		int one = noerrs, oef = errflag, haserr;

		if (!quoteerr)
		    noerrs = 1;
		haserr = parse_subst_string(val);
		noerrs = one;
		if (!quoteerr) {
		    /* Retain any user interrupt error status */
		    errflag = oef | (errflag & ERRFLAG_INT);
		}
		else if (haserr || errflag) {
		    zerr("parse error in parameter value");
		    return NULL;
		}
		remnulargs(val);
		untokenize(val);
	    }
	}
    }
    /*
     * Transform special characters in the string to make them
     * printable, or to show directories, or possibly even both.
     */
    if (mods) {
	if (isarr) {
	    char **ap;
	    if (!copied)
		aval = arrdup(aval), copied = 1;
	    for (ap = aval; *ap; ap++) {
		if (mods & 1)
		    *ap = substnamedir(*ap);
		if (mods & 2)
		    *ap = nicedupstring(*ap);
	    }
	} else {
	    if (!copied)
		val = dupstring(val), copied = 1;
	    if (mods & 1)
		val = substnamedir(val);
	    if (mods & 2)
		val = nicedupstring(val);
	}
    }
    /*
     * Nothing particularly to do with SH_WORD_SPLIT --- this
     * performs lexical splitting on a string as specified by
     * the (z) flag.
     */
    if (shsplit) {
	LinkList list = NULL;

	if (isarr) {
	    char **ap;
	    for (ap = aval; *ap; ap++) {
		untokenize(*ap);
		list = bufferwords(list, *ap, NULL, shsplit);
	    }
	    isarr = 0;
	} else {
	    untokenize(val);
	    list = bufferwords(NULL, val, NULL, shsplit);
	}

	if (!list || !firstnode(list))
	    val = dupstring("");
	else if (!nextnode(firstnode(list)))
	    val = getdata(firstnode(list));
	else {
	    aval = hlinklist2array(list, 0);
	    isarr = nojoin ? 1 : 2;
	    l->list.flags |= LF_ARRAY;
	}
	copied = 1;
    }
    /*
     * TODO: hmm.  At this point we have to be on our toes about
     * whether we're putting stuff into a line or not, i.e.
     * we don't want to do this from a recursive call.
     * Rather than passing back flags in a non-trivial way, maybe
     * we could decide on the basis of flags passed down to us.
     *
     * This is the ideal place to do any last-minute conversion from
     * array to strings.  However, given all the transformations we've
     * already done, probably if it's going to be done it will already
     * have been.  (I'd really like to keep everying in aval or
     * equivalent and only locally decide if we need to treat it
     * as a scalar.)
     */

    if (isarr && ssub) {
	/* prefork() wants a scalar, so join no matter what else */
	val = sepjoin(aval, NULL, 1);
	isarr = 0;
	l->list.flags &= ~LF_ARRAY;
    }

    /*
     * If a multsub result had whitespace at the start and we're
     * splitting and there's a previous string, now's the time to do so.
     */
    if ((ms_flags & MULTSUB_WS_AT_START) && aptr > ostr) {
	insertlinknode(l, n, dupstrpfx(ostr, aptr - ostr)), incnode(n);
	ostr = aptr;
    }
    /* Likewise at the end */
    if ((ms_flags & MULTSUB_WS_AT_END) && *fstr) {
	insertlinknode(l, n, dupstring(fstr)); /* appended, no incnode */
	*fstr = '\0';
    }
    if (arrasg && !isarr) {
	/*
	 * Caller requested this be forced to an array even if scalar.
	 * Any point in distinguishing arrasg == 2 (assoc array) here?
	 */
	l->list.flags |= LF_ARRAY;
	aval = hmkarray(val);
	isarr = 1;
	DPUTS(!val, "value is NULL in paramsubst, empty array");
    }
    if (isarr) {
	char *x;
	char *y;
	size_t xlen;
	int i;
	LinkNode on = n;

	/* Handle the (u) flag; we need this before the next test */
	if (unique) {
	    if(!copied)
		aval = arrdup(aval);

	    i = arrlen(aval);
	    if (i > 1)
		zhuniqarray(aval);
	}
	if ((!aval[0] || !aval[1]) && !plan9) {
	    /*
	     * Empty array or single element.  Currently you only
	     * get a single element array at this point from the
	     * unique expansion above. but we can potentially
	     * have other reasons.
	     *
	     * The following test removes the markers
	     * from surrounding double quotes, but I don't know why
	     * that's necessary.
	     */
	    int vallen;
	    if (aptr > (char *) getdata(n) &&
		aptr[-1] == Dnull && *fstr == Dnull)
		*--aptr = '\0', fstr++;
	    vallen = aval[0] ? strlen(aval[0]) : 0;
	    y = (char *) hcalloc((aptr - ostr) + vallen + strlen(fstr) + 1);
	    strcpy(y, ostr);
	    *str = y + (aptr - ostr);
	    if (vallen)
	    {
		strcpy(*str, aval[0]);
		*str += vallen;
	    }
	    strcpy(*str, fstr);
	    setdata(n, y);
	    return n;
	}
	/* Handle (o) and (O) and their variants */
	if (sortit != SORTIT_ANYOLDHOW) {
	    if (!copied)
		aval = arrdup(aval);
	    if (indord) {
		if (sortit & SORTIT_BACKWARDS) {
		    char *copy;
		    char **end = aval + arrlen(aval) - 1, **start = aval;

		    /* reverse the array */
		    while (start < end) {
			copy = *end;
			*end-- = *start;
			*start++ = copy;
		    }
		}
	    } else {
		/*
		 * HERE: we tested if the last element of the array
		 * was not a NULL string.  Why the last element?
		 * Why didn't we expect NULL strings to work?
		 * Was it just a clumsy way of testing whether there
		 * was enough in the array to sort?
		 */
		strmetasort(aval, sortit, NULL);
	    }
	}
	if (plan9) {
	    /* Handle RC_EXPAND_PARAM */
	    LinkNode tn;
	    local_list1(tl);

	    *--fstr = Marker;
	    init_list1(tl, fstr);
	    if (!eval && !stringsubst(&tl, firstnode(&tl), ssub, ret_flags, 0))
		return NULL;
	    *str = aptr;
	    tn = firstnode(&tl);
	    while ((x = *aval++)) {
		if (prenum || postnum)
		    x = dopadding(x, prenum, postnum, preone, postone,
				  premul, postmul
#ifdef MULTIBYTE_SUPPORT
				  , multi_width
#endif
			);
		if (eval && subst_parse_str(&x, (qt && !nojoin), quoteerr))
		    return NULL;
		xlen = strlen(x);
		for (tn = firstnode(&tl);
		     tn && *(y = (char *) getdata(tn)) == Marker;
		     incnode(tn)) {
		    strcatsub(&y, ostr, aptr, x, xlen, y + 1, globsubst,
			      copied);
		    if (qt && !*y && isarr != 2)
			y = dupstring(nulstring);
		    if (plan9)
			setdata(n, (void *) y), plan9 = 0;
		    else
			insertlinknode(l, n, (void *) y), incnode(n);
		}
	    }
	    for (; tn; incnode(tn)) {
		y = (char *) getdata(tn);
		if (*y == Marker)
		    continue;
		if (qt && !*y && isarr != 2)
		    y = dupstring(nulstring);
		if (plan9)
		    setdata(n, (void *) y), plan9 = 0;
		else
		    insertlinknode(l, n, (void *) y), incnode(n);
	    }
	    if (plan9) {
		uremnode(l, n);
		return n;
	    }
	} else {
	    /*
	     * Not RC_EXPAND_PARAM: simply join the first and
	     * last values.
	     * TODO: how about removing the restriction that
	     * aval[1] is non-NULL to promote consistency?, or
	     * simply changing the test so that we drop into
	     * the scalar branch, instead of tricking isarr?
	     */
	    x = aval[0];
	    if (prenum || postnum)
		x = dopadding(x, prenum, postnum, preone, postone,
			      premul, postmul
#ifdef MULTIBYTE_SUPPORT
			      , multi_width
#endif
		    );
	    if (eval && subst_parse_str(&x, (qt && !nojoin), quoteerr))
		return NULL;
	    xlen = strlen(x);
	    strcatsub(&y, ostr, aptr, x, xlen, NULL, globsubst, copied);
	    if (qt && !*y && isarr != 2)
		y = dupstring(nulstring);
	    setdata(n, (void *) y);

	    i = 1;
	    /* aval[1] is non-null here */
	    while (aval[i + 1]) {
		x = aval[i++];
		if (prenum || postnum)
		    x = dopadding(x, prenum, postnum, preone, postone,
				  premul, postmul
#ifdef MULTIBYTE_SUPPORT
				  , multi_width
#endif
			);
		if (eval && subst_parse_str(&x, (qt && !nojoin), quoteerr))
		    return NULL;
		if (qt && !*x && isarr != 2)
		    y = dupstring(nulstring);
		else {
		    y = dupstring(x);
		    if (globsubst)
			shtokenize(y);
		}
		insertlinknode(l, n, (void *) y), incnode(n);
	    }

	    x = aval[i];
	    if (prenum || postnum)
		x = dopadding(x, prenum, postnum, preone, postone,
			      premul, postmul
#ifdef MULTIBYTE_SUPPORT
			      , multi_width
#endif
		    );
	    if (eval && subst_parse_str(&x, (qt && !nojoin), quoteerr))
		return NULL;
	    xlen = strlen(x);
	    *str = strcatsub(&y, aptr, aptr, x, xlen, fstr, globsubst, copied);
	    if (qt && !*y && isarr != 2)
		y = dupstring(nulstring);
	    insertlinknode(l, n, (void *) y), incnode(n);
	}
	/* This used to omit restoring of *str and instead test
	 *   if (eval)
	 *       n = on;
	 * but that causes strange behavior of history modifiers when
	 * applied across all values of an array.  What is magic about
	 * eval here that *str seemed not to need restoring?
	 */
	*str = getdata(n = on);
    } else {
	/*
	 * Scalar value.  Handle last minute transformations
	 * such as left- or right-padding and the (e) flag to
	 * revaluate the result.
	 */
	size_t xlen;
	char *x;
	char *y;

	x = val;
	if (!x) {
	    /* Shouldn't have got here with a NULL string. */
	    DPUTS(1, "value is NULL in paramsubst");
	    return NULL;
	}
	if (prenum || postnum)
	    x = dopadding(x, prenum, postnum, preone, postone,
			  premul, postmul
#ifdef MULTIBYTE_SUPPORT
			  , multi_width
#endif
		);
	if (eval && subst_parse_str(&x, (qt && !nojoin), quoteerr))
	    return NULL;
	xlen = strlen(x);
	*str = strcatsub(&y, ostr, aptr, x, xlen, fstr, globsubst, copied);
	if (qt && !*y)
	    y = dupstring(nulstring);
	setdata(n, (void *) y);
    }
    if (eval)
	*str = (char *) getdata(n);

    return n;
}

/*
 * Arithmetic substitution: `a' is the string to be evaluated, `bptr'
 * points to the beginning of the string containing it.  The tail of
 * the string is given by `rest'. *bptr is modified with the substituted
 * string. The function returns a pointer to the tail in the substituted
 * string.
 */

/**/
static char *
arithsubst(char *a, char **bptr, char *rest)
{
    char *s = *bptr, *t;
    char buf[BDIGBUFSIZE], *b;
    size_t slen, blen, rlen;
    mnumber v;

    {
	const char *p = a;
	while ((signed char)*p > 0)
	    p++;
	if (!*p) {
	    zlong ival = 0;
	    if (PSH_PARAMTAB_STD() && !isset(OCTALZEROES) &&
		psh_eval_simple_int_arith(a, p, &ival)) {
		outputradix = outputunderscore = 0;
		b = buf;
		blen = (size_t)(psh_append_zlong(buf, ival) - buf);
		buf[blen] = '\0';
		goto format_done;
	    }
	} else {
	    singsub(&a);
	}
    }
    v = matheval(a);
    if ((v.type & MN_FLOAT) && !outputradix)
	b = convfloat_underscore(v.u.d, outputunderscore);
    else {
	if (v.type & MN_FLOAT)
	    v.u.l = (zlong) v.u.d;
	b = convbase_underscore(buf, v.u.l, outputradix, outputunderscore);
    }
    blen = strlen(b);

format_done:
    slen = *s ? strlen(s) : 0;
    rlen = *rest ? strlen(rest) : 0;
    t = *bptr = (char *) zhalloc(slen + blen + rlen + 1);
    if (slen)
	memcpy(t, s, slen);
    if (blen)
	memcpy(t + slen, b, blen);
    if (rlen)
	memcpy(t + slen + blen, rest, rlen);
    t[slen + blen + rlen] = '\0';
    return t + slen + blen;
}

/* This function implements colon modifiers.
 *
 * STR is an in/out parameter.  On entry it is the string (e.g., path)
 * to modified.  On return it is the modified path.
 *
 * PTR is an in/out parameter.  On entry it contains the string of colon
 * modifiers.  On return it points past the last recognised modifier.
 *
 * INBRACE is non-zero if we are in some form of a bracketed or
 * parenthesised expression; it is zero for modifiers ocurring
 * in an an unbracketed variable substitution.  This means that
 * $foo:t222 is treated ias ${foo:t}222 rather than ${foo:t222}
 * for backward compatibility.
 *
 * Example:
 *     ENTRY:   *str is "."   *ptr is ":AN"
 *     RETURN:  *str is "/home/foobar" (equal to $PWD)   *ptr points to the "N"
 */

/**/
void
modify(char **str, char **ptr, int inbrace)
{
    char *ptr1, *ptr2, *ptr3, *lptr, c, *test, *sep, *t, *tt, tc, *e;
    char *copy, *all, *tmp, sav, sav1, *ptr1end;
    int gbal, wall, rec, al, nl, charlen, dellen;
    convchar_t del;

    test = NULL;

    if (**ptr == ':')
	*str = dupstring(*str);

    while (**ptr == ':') {
	int count = 0;

	lptr = *ptr;
	(*ptr)++;
	wall = gbal = 0;
	rec = 1;
	c = '\0';
	sep = NULL;

	for (; !c && **ptr;) {
	    switch (**ptr) {
            case 'a':
            case 'A':
	    case 'c':
	    case 'r':
	    case 'e':
	    case 'l':
	    case 'u':
	    case 'q':
	    case 'Q':
	    case 'P':
		c = **ptr;
		break;

	    case 'h':
	    case 't':
		c = **ptr;
		if (inbrace && idigit((*ptr)[1])) {
		    do {
			count = 10 * count + ((*ptr)[1] - '0');
			++(*ptr);
		    } while (idigit((*ptr)[1]));
		}
		break;

	    case 's':
		c = **ptr;
		(*ptr)++;
		ptr1 = *ptr;
		MB_METACHARINIT();
		charlen = MB_METACHARLENCONV(ptr1, &del);
#ifdef MULTIBYTE_SUPPORT
		if (del == WEOF)
		    del = (wint_t)((*ptr1 == Meta) ? ptr1[1] ^ 32 : *ptr1);
#endif
		ptr1 += charlen;
		for (ptr2 = ptr1, charlen = 0; *ptr2; ptr2 += charlen) {
		    convchar_t del2;
		    if ((*ptr2 == Bnull || *ptr2 == '\\') && ptr2[1]) {
			/* in double quotes, the backslash isn't tokenized */
			if (*ptr2 == '\\')
			    *ptr2 = Bnull;
			charlen = 2;
			continue;
		    }
		    charlen = MB_METACHARLENCONV(ptr2, &del2);
#ifdef MULTIBYTE_SUPPORT
		    if (del2 == WEOF)
			del2 = (wint_t)((*ptr2 == Meta) ?
					ptr2[1] ^ 32 : *ptr2);
#endif
		    if (del2 == del)
			break;
		}
		if (!*ptr2) {
		    zerr("bad substitution");
		    return;
		}
		ptr1end = ptr2;
		ptr2 += charlen;
		sav1 = *ptr1end;
		*ptr1end = '\0';
		for (ptr3 = ptr2, charlen = 0; *ptr3; ptr3 += charlen) {
		    convchar_t del3;
		    if ((*ptr3 == Bnull || *ptr3 == '\\') && ptr3[1]) {
			/* in double quotes, the backslash isn't tokenized */
			if (*ptr3 == '\\')
			    *ptr3 = Bnull;
			charlen = 2;
			continue;
		    }
		    charlen = MB_METACHARLENCONV(ptr3, &del3);
#ifdef MULTIBYTE_SUPPORT
		    if (del3 == WEOF)
			del3 = (wint_t)((*ptr3 == Meta) ?
					ptr3[1] ^ 32 : *ptr3);
#endif
		    if (del3 == del)
			break;
		}
		sav = *ptr3;
		*ptr3 = '\0';
		if (*ptr1) {
		    zsfree(hsubl);
		    hsubl = ztrdup(ptr1);
 		}
		if (!hsubl) {
		    zerr("no previous substitution");
		    return;
		}
		zsfree(hsubr);
		for (tt = hsubl; *tt; tt++)
		    if (inull(*tt) && *tt != Bnullkeep)
			chuck(tt--);
		if (!isset(HISTSUBSTPATTERN))
		    untokenize(hsubl);
		for (tt = hsubr = ztrdup(ptr2); *tt; tt++) {
		    if (inull(*tt) && *tt != Bnullkeep) {
			if (*tt == Bnull && (tt[1] == '&' || tt[1] == '\\')) {
			    /*
			     * The substitution will treat \& and \\
			     * specially.  We need to leave real \'s
			     * as the first character for this to work.
			     */
			    *tt = '\\';
			} else {
			    chuck(tt--);
			}
		    }
		}
		*ptr1end = sav1;
		*ptr3 = sav;
		*ptr = ptr3 - 1;
		if (*ptr3) {
		    /* Final terminator is optional. */
		    *ptr += charlen;
		}
		break;

	    case '&':
		c = 's';
		break;

	    case 'g':
		(*ptr)++;
		gbal = 1;
		break;

	    case 'w':
		wall = 1;
		(*ptr)++;
		break;
	    case 'W':
		wall = 1;
		(*ptr)++;
		ptr1 = get_strarg(ptr2 = *ptr, &charlen);
		if ((sav = *ptr1))
		    *ptr1 = '\0';
		sep = dupstring(ptr2 + charlen);
		if (sav)
		    *ptr1 = sav;
		*ptr = ptr1 + charlen;
		c = '\0';
		break;

	    case 'f':
		rec = -1;
		(*ptr)++;
		break;
	    case 'F':
		(*ptr)++;
		rec = get_intarg(ptr, &dellen);
		break;
	    default:
		*ptr = lptr;
		return;
	    }
	}
	(*ptr)++;
	if (!c) {
	    *ptr = lptr;
	    return;
	}
	if (rec < 0)
	    test = dupstring(*str);

	while (rec--) {
	    if (wall) {
		al = 0;
		all = NULL;
		for (t = e = *str; (tt = findword(&e, sep));) {
		    tc = *e;
		    *e = '\0';
		    if (c != 'l' && c != 'u')
			copy = dupstring(tt);
		    switch (c) {
                    case 'a':
			chabspath(&copy);
			break;
		    case 'A':
			chrealpath(&copy, 'A', 1);
			break;
		    case 'c':
		    {
			char *copy2 = equalsubstr(copy, 0, 0);
			if (copy2)
			    copy = copy2;
			break;
		    }
		    case 'h':
			remtpath(&copy, count);
			break;
		    case 'r':
			remtext(&copy);
			break;
		    case 'e':
			rembutext(&copy);
			break;
		    case 't':
			remlpaths(&copy, count);
			break;
		    case 'l':
			copy = casemodify(tt, CASMOD_LOWER);
			break;
		    case 'u':
			copy = casemodify(tt, CASMOD_UPPER);
			break;
		    case 's':
			if (hsubl && hsubr)
			    subst(&copy, dupstring(hsubl), dupstring(hsubr), gbal);
			break;
		    case 'q':
			copy = quotestring(copy, QT_BACKSLASH_SHOWNULL);
			break;
		    case 'Q':
			{
			    int one = noerrs, oef = errflag;

			    noerrs = 1;
			    parse_subst_string(copy);
			    noerrs = one;
			    /* Retain any user interrupt error status */
			    errflag = oef | (errflag & ERRFLAG_INT);
			    remnulargs(copy);
			    untokenize(copy);
			}
			break;
		    case 'P':
			if (*copy != '/') {
			    char *here = zgetcwd();
			    if (here[strlen(here)-1] != '/')
				copy = zhtricat(metafy(here, -1, META_HEAPDUP), "/", copy);
			    else
				copy = dyncat(here, copy);
			}
			copy = xsymlink(copy, 1);
			break;
		    }
		    *e = tc;
		    tc = *tt;
		    *tt = '\0';
		    nl = al + strlen(t) + strlen(copy);
		    ptr1 = tmp = (char *)zhalloc(nl + 1);
		    if (all)
			for (ptr2 = all; *ptr2;)
			    *ptr1++ = *ptr2++;
		    for (ptr2 = t; *ptr2;)
			*ptr1++ = *ptr2++;
		    *tt = tc;
		    for (ptr2 = copy; *ptr2;)
			*ptr1++ = *ptr2++;
		    *ptr1 = '\0';
		    al = nl;
		    all = tmp;
		    t = e;
		}
		if (!all)
		    *str = dupstring("");
		else
		    *str = all;

	    } else {
		switch (c) {
		case 'a':
		    chabspath(str);
		    break;
		case 'A':
		    chrealpath(str, 'A', 1);
		    break;
		case 'c':
		{
		    char *copy2 = equalsubstr(*str, 0, 0);
		    if (copy2)
			*str = copy2;
		    break;
		}
		case 'h':
		    remtpath(str, count);
		    break;
		case 'r':
		    remtext(str);
		    break;
		case 'e':
		    rembutext(str);
		    break;
		case 't':
		    remlpaths(str, count);
		    break;
		case 'l':
		    *str = casemodify(*str, CASMOD_LOWER);
		    break;
		case 'u':
		    *str = casemodify(*str, CASMOD_UPPER);
		    break;
		case 's':
		    if (hsubl && hsubr)
			subst(str, dupstring(hsubl), dupstring(hsubr), gbal);
		    break;
		case 'q':
		    *str = quotestring(*str, QT_BACKSLASH);
		    break;
		case 'Q':
		    {
			int one = noerrs, oef = errflag;

			noerrs = 1;
			parse_subst_string(*str);
			noerrs = one;
			/* Retain any user interrupt error status */
			errflag = oef | (errflag & ERRFLAG_INT);
			remnulargs(*str);
			untokenize(*str);
		    }
		    break;
		case 'P':
		    if (**str != '/') {
			char *here = zgetcwd();
			if (here[strlen(here)-1] != '/')
			    *str = zhtricat(metafy(here, -1, META_HEAPDUP), "/", *str);
			else
			    *str = dyncat(here, *str);
		    }
		    *str = xsymlink(*str, 1);
		    break;
		}
	    }
	    if (rec < 0) {
		if (!strcmp(test, *str))
		    rec = 0;
		else
		    test = dupstring(*str);
	    }
	}
    }
}

/* get a directory stack entry */

/**/
static char *
dstackent(char ch, int val)
{
    int backwards;
    LinkNode end=(LinkNode)dirstack, n;

    backwards = ch == (isset(PUSHDMINUS) ? '+' : '-');
    if(!backwards && !val--)
	return pwd;
    if (backwards)
	for (n=lastnode(dirstack); n != end && val; val--, n=prevnode(n));
    else
	for (end=NULL, n=firstnode(dirstack); n && val; val--, n=nextnode(n));
    if (n == end) {
	if (backwards && !val)
	    return pwd;
	if (isset(NOMATCH))
	    zerr("not enough directory stack entries.");
	return NULL;
    }
    return (char *)getdata(n);
}
