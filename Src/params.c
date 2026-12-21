/*
 * params.c - parameters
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
#include "params.pro"

#include "version.h"
#ifdef CUSTOM_PATCHLEVEL
#define ZSH_PATCHLEVEL	CUSTOM_PATCHLEVEL
#else
#include "patchlevel.h"

#include <math.h>
#include <fenv.h>
#if defined(__x86_64__) && defined(__SSE2__) && defined(FE_TONEAREST)
static inline int
psh_params_fegetround(void)
{
    unsigned int mxcsr;
    __asm__ volatile ("stmxcsr %0" : "=m" (mxcsr));
    return (int)((mxcsr >> 3) & 0xc00U);
}
#else
# define psh_params_fegetround() fegetround()
#endif
#if defined(__GLIBC__) && defined(__linux__)
#include <link.h>
#endif

/* If removed from the ChangeLog for some reason */
#ifndef ZSH_PATCHLEVEL
#define ZSH_PATCHLEVEL "unknown"
#endif
#endif

/* What level of localness we are at.
 *
 * Hand-wavingly, this is incremented at every function call and decremented
 * at every function return.  See startparamscope().
 */
 
/**/
mod_export int locallevel;

/* Variables holding values of special parameters */
 
/**/
char **cdpath,		/* $cdpath      */
     **fpath,		/* $fpath       */
     **mailpath,	/* $mailpath    */
     **manpath,		/* $manpath     */
     **psvar,		/* $psvar       */
     **zsh_eval_context; /* $zsh_eval_context */
/**/
mod_export
char **path,		/* $path        */
     **pparams,		/* $argv        */
     **fignore;		/* $fignore     */
 
/**/
char *argzero,		/* $0           */
     *ifs,		/* $IFS         */
     *nullcmd,		/* $NULLCMD     */
     *oldpwd,		/* $OLDPWD      */
     *posixzero,	/* $0           */
     *prompt,		/* $PROMPT      */
     *prompt2,		/* $PROMPT2     */
     *prompt3,		/* $PROMPT3     */
     *prompt4,		/* $PROMPT4     */
     *readnullcmd,	/* $READNULLCMD */
     *rprompt,		/* $RPROMPT     */
     *rprompt2,		/* $RPROMPT2    */
     *sprompt,		/* $SPROMPT     */
     *wordchars,	/* $WORDCHARS   */
     *zoptarg,		/* $OPTARG      */
     *zsh_terminfo,     /* $TERMINFO    */
     *zsh_terminfodirs; /* $TERMINFO_DIRS */
/**/
mod_export
char *home,		/* $HOME        */
     *postedit,		/* $POSTEDIT    */
     *term,		/* $TERM        */
     *ttystrname,	/* $TTY         */
     *pwd;		/* $PWD         */

/**/
mod_export volatile zlong
     lastval;		/* $?           */
/**/
mod_export zlong
     mypid,		/* $$           */
     lastpid,		/* $!           */
     zterm_columns,	/* $COLUMNS     */
     zterm_lines,	/* $LINES       */
     rprompt_indent,	/* $ZLE_RPROMPT_INDENT */
     ppid,		/* $PPID        */
     zsh_subshell;	/* $ZSH_SUBSHELL */

/* $FUNCNEST    */
/**/
mod_export
zlong zsh_funcnest =
#ifdef MAX_FUNCTION_DEPTH
    MAX_FUNCTION_DEPTH
#else
    /* Disabled by default but can be enabled at run time */
    -1
#endif
    ;

/**/
zlong lineno,		/* $LINENO      */
     zoptind,		/* $OPTIND      */
     shlvl;		/* $SHLVL       */

/* $histchars */
 
/**/
mod_export unsigned char bangchar;
/**/
unsigned char hatchar, hashchar;

/**/
unsigned char keyboardhackchar = '\0';
 
/* $SECONDS = now.tv_sec - shtimer.tv_sec
 *          + (now.tv_usec - shtimer.tv_usec) / 1000000.0
 * (rounded to an integer if the parameter is not set to float) */
 
/**/
struct timeval shtimer;
 
/* 0 if this $TERM setup is usable, otherwise it contains TERM_* flags */

/**/
mod_export int termflags;

/* Forward declaration */

static void
rprompt_indent_unsetfn(Param pm, int exp);

/* Standard methods for get/set/unset pointers in parameters */

/**/
mod_export const struct gsu_scalar stdscalar_gsu =
{ strgetfn, strsetfn, stdunsetfn };
/**/
mod_export const struct gsu_scalar varscalar_gsu =
{ strvargetfn, strvarsetfn, stdunsetfn };
/**/
mod_export const struct gsu_scalar nullsetscalar_gsu =
{ strgetfn, nullstrsetfn, NULL };

/**/
mod_export const struct gsu_integer stdinteger_gsu =
{ intgetfn, intsetfn, stdunsetfn };
/**/
mod_export const struct gsu_integer varinteger_gsu =
{ intvargetfn, intvarsetfn, stdunsetfn };
/**/
mod_export const struct gsu_integer nullsetinteger_gsu =
{ intgetfn, NULL, NULL };

/**/
mod_export const struct gsu_float stdfloat_gsu =
{ floatgetfn, floatsetfn, stdunsetfn };

/**/
mod_export const struct gsu_array stdarray_gsu =
{ arrgetfn, arrsetfn, stdunsetfn };
/**/
mod_export const struct gsu_array vararray_gsu =
{ arrvargetfn, arrvarsetfn, stdunsetfn };

/**/
mod_export const struct gsu_hash stdhash_gsu =
{ hashgetfn, hashsetfn, stdunsetfn };
/**/
mod_export const struct gsu_hash nullsethash_gsu =
{ hashgetfn, nullsethashfn, nullunsetfn };

/**/
mod_export const struct gsu_scalar colonarr_gsu =
{ colonarrgetfn, colonarrsetfn, stdunsetfn };


/* Non standard methods (not exported) */
static const struct gsu_integer pound_gsu =
{ poundgetfn, nullintsetfn, stdunsetfn };
static const struct gsu_integer errno_gsu =
{ errnogetfn, errnosetfn, stdunsetfn };
static const struct gsu_integer gid_gsu =
{ gidgetfn, gidsetfn, stdunsetfn };
static const struct gsu_integer egid_gsu =
{ egidgetfn, egidsetfn, stdunsetfn };
static const struct gsu_integer histsize_gsu =
{ histsizegetfn, histsizesetfn, stdunsetfn };
static const struct gsu_integer random_gsu =
{ randomgetfn, randomsetfn, stdunsetfn };
static const struct gsu_integer savehist_gsu =
{ savehistsizegetfn, savehistsizesetfn, stdunsetfn };
static const struct gsu_integer intseconds_gsu =
{ intsecondsgetfn, intsecondssetfn, stdunsetfn };
static const struct gsu_float floatseconds_gsu =
{ floatsecondsgetfn, floatsecondssetfn, stdunsetfn };
static const struct gsu_integer uid_gsu =
{ uidgetfn, uidsetfn, stdunsetfn };
static const struct gsu_integer euid_gsu =
{ euidgetfn, euidsetfn, stdunsetfn };
static const struct gsu_integer ttyidle_gsu =
{ ttyidlegetfn, nullintsetfn, stdunsetfn };

static const struct gsu_scalar argzero_gsu =
{ argzerogetfn, argzerosetfn, nullunsetfn };
static const struct gsu_scalar username_gsu =
{ usernamegetfn, usernamesetfn, stdunsetfn };
static const struct gsu_scalar dash_gsu =
{ dashgetfn, nullstrsetfn, stdunsetfn };
static const struct gsu_scalar histchars_gsu =
{ histcharsgetfn, histcharssetfn, stdunsetfn };
static const struct gsu_scalar home_gsu =
{ homegetfn, homesetfn, stdunsetfn };
static const struct gsu_scalar term_gsu =
{ termgetfn, termsetfn, stdunsetfn };
static const struct gsu_scalar terminfo_gsu =
{ terminfogetfn, terminfosetfn, stdunsetfn };
static const struct gsu_scalar terminfodirs_gsu =
{ terminfodirsgetfn, terminfodirssetfn, stdunsetfn };
static const struct gsu_scalar wordchars_gsu =
{ wordcharsgetfn, wordcharssetfn, stdunsetfn };
static const struct gsu_scalar ifs_gsu =
{ ifsgetfn, ifssetfn, stdunsetfn };
static const struct gsu_scalar underscore_gsu =
{ underscoregetfn, nullstrsetfn, stdunsetfn };
static const struct gsu_scalar keyboard_hack_gsu =
{ keyboardhackgetfn, keyboardhacksetfn, stdunsetfn };
#ifdef USE_LOCALE
static const struct gsu_scalar lc_blah_gsu =
{ strgetfn, lcsetfn, stdunsetfn };
static const struct gsu_scalar lang_gsu =
{ strgetfn, langsetfn, stdunsetfn };
static const struct gsu_scalar lc_all_gsu =
{ strgetfn, lc_allsetfn, stdunsetfn };
#endif

static const struct gsu_integer varint_readonly_gsu =
{ intvargetfn, nullintsetfn, stdunsetfn };
static const struct gsu_integer zlevar_gsu =
{ intvargetfn, zlevarsetfn, stdunsetfn };

static const struct gsu_integer argc_gsu =
{ poundgetfn, nullintsetfn, stdunsetfn };
static const struct gsu_array pipestatus_gsu =
{ pipestatgetfn, pipestatsetfn, stdunsetfn };

static const struct gsu_integer rprompt_indent_gsu =
{ intvargetfn, zlevarsetfn, rprompt_indent_unsetfn };

/* Nodes for special parameters for parameter hash table */

#ifdef HAVE_UNION_INIT
# define BR(X) {X}
typedef struct param initparam;
#else
# define BR(X) X
typedef struct iparam {
    struct hashnode *next;
    char *nam;			/* hash data                             */
    int flags;			/* PM_* flags (defined in zsh.h)         */
    void *value;
    void *gsu;			/* get/set/unset methods */
    int base;			/* output base                           */
    int width;			/* output field width                    */
    char *env;			/* location in environment, if exported  */
    char *ename;		/* name of corresponding environment var */
    Param old;			/* old struct for use with local         */
    int level;			/* if (old != NULL), level of localness  */
} initparam;
#endif

static initparam special_params[] ={
#define GSU(X) BR((GsuScalar)(void *)(&(X)))
#define NULL_GSU BR((GsuScalar)(void *)NULL)
#define IPDEF1(A,B,C) {{NULL,A,PM_INTEGER|PM_SPECIAL|C},BR(NULL),GSU(B),10,0,NULL,NULL,NULL,0}
IPDEF1("#", pound_gsu, PM_READONLY_SPECIAL),
IPDEF1("ERRNO", errno_gsu, PM_UNSET),
IPDEF1("GID", gid_gsu, PM_DONTIMPORT | PM_RESTRICTED),
IPDEF1("EGID", egid_gsu, PM_DONTIMPORT | PM_RESTRICTED),
IPDEF1("HISTSIZE", histsize_gsu, PM_RESTRICTED),
IPDEF1("RANDOM", random_gsu, 0),
IPDEF1("SAVEHIST", savehist_gsu, PM_RESTRICTED),
IPDEF1("SECONDS", intseconds_gsu, 0),
IPDEF1("UID", uid_gsu, PM_DONTIMPORT | PM_RESTRICTED),
IPDEF1("EUID", euid_gsu, PM_DONTIMPORT | PM_RESTRICTED),
IPDEF1("TTYIDLE", ttyidle_gsu, PM_READONLY_SPECIAL),

#define IPDEF2(A,B,C) {{NULL,A,PM_SCALAR|PM_SPECIAL|C},BR(NULL),GSU(B),0,0,NULL,NULL,NULL,0}
IPDEF2("USERNAME", username_gsu, PM_DONTIMPORT|PM_RESTRICTED),
IPDEF2("-", dash_gsu, PM_READONLY_SPECIAL),
IPDEF2("histchars", histchars_gsu, PM_DONTIMPORT),
IPDEF2("HOME", home_gsu, PM_UNSET),
IPDEF2("TERM", term_gsu, PM_UNSET),
IPDEF2("TERMINFO", terminfo_gsu, PM_UNSET),
IPDEF2("TERMINFO_DIRS", terminfodirs_gsu, PM_UNSET),
IPDEF2("WORDCHARS", wordchars_gsu, 0),
IPDEF2("IFS", ifs_gsu, PM_DONTIMPORT | PM_RESTRICTED),
IPDEF2("_", underscore_gsu, PM_DONTIMPORT),
IPDEF2("KEYBOARD_HACK", keyboard_hack_gsu, PM_DONTIMPORT),
IPDEF2("0", argzero_gsu, 0),

#ifdef USE_LOCALE
# define LCIPDEF(name) IPDEF2(name, lc_blah_gsu, PM_UNSET)
IPDEF2("LANG", lang_gsu, PM_UNSET),
IPDEF2("LC_ALL", lc_all_gsu, PM_UNSET),
# ifdef LC_COLLATE
LCIPDEF("LC_COLLATE"),
# endif
# ifdef LC_CTYPE
LCIPDEF("LC_CTYPE"),
# endif
# ifdef LC_MESSAGES
LCIPDEF("LC_MESSAGES"),
# endif
# ifdef LC_NUMERIC
LCIPDEF("LC_NUMERIC"),
# endif
# ifdef LC_TIME
LCIPDEF("LC_TIME"),
# endif
#endif /* USE_LOCALE */

#define IPDEF4(A,B) {{NULL,A,PM_INTEGER|PM_READONLY_SPECIAL},BR((void *)B),GSU(varint_readonly_gsu),10,0,NULL,NULL,NULL,0}
IPDEF4("!", &lastpid),
IPDEF4("$", &mypid),
IPDEF4("?", &lastval),
IPDEF4("HISTCMD", &curhist),
IPDEF4("LINENO", &lineno),
IPDEF4("PPID", &ppid),
IPDEF4("ZSH_SUBSHELL", &zsh_subshell),

#define IPDEF5(A,B,F) {{NULL,A,PM_INTEGER|PM_SPECIAL},BR((void *)B),GSU(F),10,0,NULL,NULL,NULL,0}
#define IPDEF5U(A,B,F) {{NULL,A,PM_INTEGER|PM_SPECIAL|PM_UNSET},BR((void *)B),GSU(F),10,0,NULL,NULL,NULL,0}
IPDEF5("COLUMNS", &zterm_columns, zlevar_gsu),
IPDEF5("LINES", &zterm_lines, zlevar_gsu),
IPDEF5U("ZLE_RPROMPT_INDENT", &rprompt_indent, rprompt_indent_gsu),
IPDEF5("SHLVL", &shlvl, varinteger_gsu),
IPDEF5("FUNCNEST", &zsh_funcnest, varinteger_gsu),

/* Don't import internal integer status variables. */
#define IPDEF6(A,B,F) {{NULL,A,PM_INTEGER|PM_SPECIAL|PM_DONTIMPORT},BR((void *)B),GSU(F),10,0,NULL,NULL,NULL,0}
IPDEF6("OPTIND", &zoptind, varinteger_gsu),
IPDEF6("TRY_BLOCK_ERROR", &try_errflag, varinteger_gsu),
IPDEF6("TRY_BLOCK_INTERRUPT", &try_interrupt, varinteger_gsu),

#define IPDEF7(A,B) {{NULL,A,PM_SCALAR|PM_SPECIAL},BR((void *)B),GSU(varscalar_gsu),0,0,NULL,NULL,NULL,0}
#define IPDEF7R(A,B) {{NULL,A,PM_SCALAR|PM_SPECIAL|PM_DONTIMPORT_SUID},BR((void *)B),GSU(varscalar_gsu),0,0,NULL,NULL,NULL,0}
#define IPDEF7U(A,B) {{NULL,A,PM_SCALAR|PM_SPECIAL|PM_UNSET},BR((void *)B),GSU(varscalar_gsu),0,0,NULL,NULL,NULL,0}
IPDEF7("OPTARG", &zoptarg),
IPDEF7("NULLCMD", &nullcmd),
IPDEF7U("POSTEDIT", &postedit),
IPDEF7("READNULLCMD", &readnullcmd),
IPDEF7("PS1", &prompt),
IPDEF7U("RPS1", &rprompt),
IPDEF7U("RPROMPT", &rprompt),
IPDEF7("PS2", &prompt2),
IPDEF7U("RPS2", &rprompt2),
IPDEF7U("RPROMPT2", &rprompt2),
IPDEF7("PS3", &prompt3),
IPDEF7R("PS4", &prompt4),
IPDEF7("SPROMPT", &sprompt),

#define IPDEF9(A,B,C,D) {{NULL,A,D|PM_ARRAY|PM_SPECIAL|PM_DONTIMPORT},BR((void *)B),GSU(vararray_gsu),0,0,NULL,C,NULL,0}
IPDEF9("*", &pparams, NULL, PM_ARRAY|PM_READONLY_SPECIAL|PM_DONTIMPORT),
IPDEF9("@", &pparams, NULL, PM_ARRAY|PM_READONLY_SPECIAL|PM_DONTIMPORT),

/*
 * This empty row indicates the end of parameters available in
 * all emulations.
 */
{{NULL,NULL,0},BR(NULL),NULL_GSU,0,0,NULL,NULL,NULL,0},

#define IPDEF8(A,B,C,D) {{NULL,A,D|PM_SCALAR|PM_SPECIAL},BR((void *)B),GSU(colonarr_gsu),0,0,NULL,C,NULL,0}
IPDEF8("CDPATH", &cdpath, "cdpath", PM_TIED),
IPDEF8("FIGNORE", &fignore, "fignore", PM_TIED),
IPDEF8("FPATH", &fpath, "fpath", PM_TIED),
IPDEF8("MAILPATH", &mailpath, "mailpath", PM_TIED),
IPDEF8("PATH", &path, "path", PM_RESTRICTED|PM_TIED),
IPDEF8("PSVAR", &psvar, "psvar", PM_TIED),
IPDEF8("ZSH_EVAL_CONTEXT", &zsh_eval_context, "zsh_eval_context", PM_READONLY_SPECIAL|PM_TIED),

/* MODULE_PATH is not imported for security reasons */
IPDEF8("MODULE_PATH", &module_path, "module_path", PM_DONTIMPORT|PM_RESTRICTED|PM_TIED),

#define IPDEF10(A,B) {{NULL,A,PM_ARRAY|PM_SPECIAL},BR(NULL),GSU(B),10,0,NULL,NULL,NULL,0}

/*
 * The following parameters are not available in sh/ksh compatibility *
 * mode.
 */

/* All of these have sh compatible equivalents.                */
IPDEF1("ARGC", argc_gsu, PM_READONLY_SPECIAL),
IPDEF2("HISTCHARS", histchars_gsu, PM_DONTIMPORT),
IPDEF4("status", &lastval),
IPDEF7("prompt", &prompt),
IPDEF7("PROMPT", &prompt),
IPDEF7("PROMPT2", &prompt2),
IPDEF7("PROMPT3", &prompt3),
IPDEF7("PROMPT4", &prompt4),
IPDEF8("MANPATH", &manpath, "manpath", PM_TIED),
IPDEF9("argv", &pparams, NULL, 0),
IPDEF9("fignore", &fignore, "FIGNORE", PM_TIED),
IPDEF9("cdpath", &cdpath, "CDPATH", PM_TIED),
IPDEF9("fpath", &fpath, "FPATH", PM_TIED),
IPDEF9("mailpath", &mailpath, "MAILPATH", PM_TIED),
IPDEF9("manpath", &manpath, "MANPATH", PM_TIED),
IPDEF9("psvar", &psvar, "PSVAR", PM_TIED),

IPDEF9("zsh_eval_context", &zsh_eval_context, "ZSH_EVAL_CONTEXT", PM_TIED|PM_READONLY_SPECIAL),

IPDEF9("module_path", &module_path, "MODULE_PATH", PM_TIED|PM_RESTRICTED),
IPDEF9("path", &path, "PATH", PM_TIED|PM_RESTRICTED),

/* These are known to zsh alone. */

IPDEF10("pipestatus", pipestatus_gsu),

{{NULL,NULL,0},BR(NULL),NULL_GSU,0,0,NULL,NULL,NULL,0},
};

/*
 * Alternative versions of colon-separated path parameters for
 * sh emulation.  These don't link to the array versions.
 */
static initparam special_params_sh[] = {
IPDEF8("CDPATH", &cdpath, NULL, 0),
IPDEF8("FIGNORE", &fignore, NULL, 0),
IPDEF8("FPATH", &fpath, NULL, 0),
IPDEF8("MAILPATH", &mailpath, NULL, 0),
IPDEF8("PATH", &path, NULL, PM_RESTRICTED),
IPDEF8("PSVAR", &psvar, NULL, 0),
IPDEF8("ZSH_EVAL_CONTEXT", &zsh_eval_context, NULL, PM_READONLY_SPECIAL),

/* MODULE_PATH is not imported for security reasons */
IPDEF8("MODULE_PATH", &module_path, NULL, PM_DONTIMPORT|PM_RESTRICTED),

{{NULL,NULL,0},BR(NULL),NULL_GSU,0,0,NULL,NULL,NULL,0},
};

/*
 * Special way of referring to the positional parameters.  Unlike $*
 * and $@, this is not readonly.  This parameter is not directly
 * visible in user space.
 */
static initparam argvparam_pm = IPDEF9("", &pparams, NULL, \
				 PM_ARRAY|PM_SPECIAL|PM_DONTIMPORT);

#undef BR

#define IS_UNSET_VALUE(V) \
	((V) && (!(V)->pm || ((V)->pm->node.flags & PM_UNSET) || \
		 !(V)->pm->node.nam || !*(V)->pm->node.nam))

static Param argvparam;

/* "parameter table" - hash table containing the parameters
 *
 * realparamtab always points to the shell's global table.  paramtab is sometimes
 * temporarily changed to point at another table, while dealing with the keys
 * of an associative array (for example, see makecompparams() which initializes
 * the associative array ${compstate}).
 */
 
/**/
mod_export HashTable paramtab, realparamtab;

/**/
mod_export HashTable
newparamtable(int size, char const *name)
{
    HashTable ht;
    if (!size)
	size = 32;
    ht = newhashtable(size, name, NULL);

    ht->hash        = hasher;
    ht->emptytable  = emptyhashtable;
    ht->filltable   = NULL;
    ht->cmpnodes    = strcmp;
    ht->addnode     = addhashnode;
    ht->getnode     = getparamnode;
    ht->getnode2    = gethashnode2;
    ht->removenode  = removehashnode;
    ht->disablenode = NULL;
    ht->enablenode  = NULL;
    ht->freenode    = freeparamnode;
    ht->printnode   = printparamnode;

    return ht;
}

/**/
static HashNode
getparamnode(HashTable ht, const char *nam)
{
    HashNode hn = gethashnode2(ht, nam);
    Param pm = (Param) hn;

    if (pm && pm->u.str && (pm->node.flags & PM_AUTOLOAD)) {
	char *mn = dupstring(pm->u.str);

	(void)ensurefeature(mn, "p:", (pm->node.flags & PM_AUTOALL) ? NULL :
			    nam);
	hn = gethashnode2(ht, nam);
	if (!hn) {
	    /*
	     * This used to be a warning, but surely if we allow
	     * stuff to go ahead with the autoload stub with
	     * no error status we're in for all sorts of mayhem?
	     */
	    zerr("autoloading module %s failed to define parameter: %s", mn,
		 nam);
	}
    }
    return hn;
}

/* Copy a parameter hash table */

static HashTable outtable;

/**/
static void
scancopyparams(HashNode hn, UNUSED(int flags))
{
    /* Going into a real parameter, so always use permanent storage */
    Param pm = (Param)hn;
    Param tpm = (Param) zshcalloc(sizeof *tpm);
    tpm->node.nam = ztrdup(pm->node.nam);
    copyparam(tpm, pm, 0);
    addhashnode(outtable, tpm->node.nam, tpm);
}

/**/
HashTable
copyparamtable(HashTable ht, char *name)
{
    HashTable nht = 0;
    if (ht) {
	nht = newparamtable(ht->hsize, name);
	outtable = nht;
	scanhashtable(ht, 0, 0, 0, scancopyparams, 0);
	outtable = NULL;
    }
    return nht;
}

/* Flag to freeparamnode to unset the struct */

static int delunset;

/* Function to delete a parameter table. */

/**/
mod_export void
deleteparamtable(HashTable t)
{
    /* The parameters in the hash table need to be unset *
     * before being deleted.                             */
    int odelunset = delunset;
    delunset = 1;
    deletehashtable(t);
    delunset = odelunset;
}

static unsigned numparamvals;

/**/
mod_export void
scancountparams(UNUSED(HashNode hn), int flags)
{
    ++numparamvals;
    if ((flags & SCANPM_WANTKEYS) && (flags & SCANPM_WANTVALS))
	++numparamvals;
}

static Patprog scanprog;
static char *scanstr;
static char **paramvals;
static Param foundparam;

/**/
static void
scanparamvals(HashNode hn, int flags)
{
    struct value v;
    Patprog prog;
    Patprog saved_scanprog;
    char *saved_scanstr, *value;
    Param saved_foundparam;

    if (numparamvals && !(flags & SCANPM_MATCHMANY) &&
	(flags & (SCANPM_MATCHVAL|SCANPM_MATCHKEY|SCANPM_KEYMATCH)))
	return;
    v.pm = (Param)hn;
    if ((flags & SCANPM_KEYMATCH)) {
	char *tmp = dupstring(v.pm->node.nam);

	tokenize(tmp);
	remnulargs(tmp);

	if (!(prog = patcompile(tmp, 0, NULL)) || !pattry(prog, scanstr))
	    return;
    } else if ((flags & SCANPM_MATCHKEY) && !pattry(scanprog, v.pm->node.nam)) {
	return;
    }
    foundparam = v.pm;
    if (flags & SCANPM_WANTKEYS) {
	paramvals[numparamvals++] = v.pm->node.nam;
	if (!(flags & (SCANPM_WANTVALS|SCANPM_MATCHVAL)))
	    return;
    }
    v.isarr = (PM_TYPE(v.pm->node.flags) & (PM_ARRAY|PM_HASHED));
    v.flags = 0;
    v.start = 0;
    v.end = -1;
    /* A native getter can perform another associative expansion, including
     * a pattern search. Preserve this scan's pattern and assignment target. */
    saved_scanprog = scanprog;
    saved_scanstr = scanstr;
    saved_foundparam = foundparam;
    value = getstrvalue(&v);
    scanprog = saved_scanprog;
    scanstr = saved_scanstr;
    foundparam = saved_foundparam;
    paramvals[numparamvals] = value;
    if (flags & SCANPM_MATCHVAL) {
	if (pattry(scanprog, paramvals[numparamvals])) {
	    numparamvals += ((flags & SCANPM_WANTVALS) ? 1 :
			     !(flags & SCANPM_WANTKEYS));
	} else if (flags & SCANPM_WANTKEYS)
	    --numparamvals;	/* Value didn't match, discard key */
    } else
	++numparamvals;
    foundparam = NULL;
}

/**/
static char **
paramvalarr_count(HashTable ht, int flags, unsigned *count)
{
    unsigned saved_numparamvals = numparamvals;
    char **saved_paramvals = paramvals, **result;

    DPUTS((flags & (SCANPM_MATCHKEY|SCANPM_MATCHVAL)) && !scanprog,
	  "BUG: scanning hash without scanprog set");
    numparamvals = 0;
    if (ht)
	scanhashtable(ht, 0, 0, PM_UNSET, scancountparams, flags);
    paramvals = (char **) zhalloc((numparamvals + 1) * sizeof(char *));
    if (ht) {
	numparamvals = 0;
	scanhashtable(ht, 0, 0, PM_UNSET, scanparamvals, flags);
    }
    paramvals[numparamvals] = 0;
    result = paramvals;
    if (count)
	*count = numparamvals;
    numparamvals = saved_numparamvals;
    paramvals = saved_paramvals;
    return result;
}

/**/
char **
paramvalarr(HashTable ht, int flags)
{
    return paramvalarr_count(ht, flags, NULL);
}

/* Private confirmed bounds for interpreter-owned vectors. A mutable getter
 * loan disables it for that allocation, even after cache eviction.
 * The normal setter and parameter destructor invalidate pointer identities.
 */
static struct {
    Param pm;
    char **array;
    unsigned bound;
} array_lengths[64];

static char *nullarray = NULL;

#ifndef ZSH_MEM
/* Bounded side-tables for geometric-growth owned scalar and array-element
 * appends (O(N) amortized += instead of O(N^2) strlen+realloc).
 * Lazy-allocated on first append (0 B static .bss) and invalidated on any
 * overwrite, unset, free, or mutable native loan (getsparam/arrgetfn). */
#define PSH_SCALAR_CAP_SIZE 64
#define PSH_ELEM_CAP_SIZE 64
#define PSH_ARR_CAP_SIZE 64

struct psh_scalar_cap {
    Param pm;
    char *ptr;
    size_t len;
    size_t cap;
    unsigned long gen;
    unsigned char ascii;
};

struct psh_elem_cap {
    Param pm;
    char *ptr;
    size_t idx;
    size_t len;
    size_t cap;
};

struct psh_arr_cap {
    Param pm;
    char **arr;
    size_t len;
    size_t cap;
};

static struct psh_scalar_cap *psh_scalar_caps;
static unsigned long psh_scalar_cap_gen = 1;
static struct psh_elem_cap *psh_elem_caps;
static uint64_t psh_elem_cap_mask;
static struct psh_arr_cap *psh_arr_caps;

static inline void
psh_invalidate_arr_cap(Param pm)
{
    if (psh_arr_caps) {
	struct psh_arr_cap *ac =
	    &psh_arr_caps[((uintptr_t)pm >> 4) & (PSH_ARR_CAP_SIZE - 1)];
	if (ac->pm == pm)
	    ac->pm = NULL;
    }
}

#ifdef __GNUC__
__attribute__((cold, noinline))
#endif
static int
psh_arr_caps_ensure(void)
{
    psh_arr_caps = (struct psh_arr_cap *)
	calloc(PSH_ARR_CAP_SIZE, sizeof(*psh_arr_caps));
    return psh_arr_caps != NULL;
}

static inline size_t
psh_grow_cap(size_t need, size_t cur_cap)
{
    size_t ncap = cur_cap ? cur_cap : 64;
    if (ncap < need) {
	if (cur_cap >= (4u << 20))
	    ncap = cur_cap + (4u << 20);
	else
	    ncap = ncap * 2;
	if (ncap < need)
	    ncap = (need + 63) & ~(size_t)63;
    }
    return ncap;
}

static unsigned char
psh_is_plain_ascii(const char *s, size_t len)
{
    const unsigned char *p = (const unsigned char *)s;
    while (len >= 8) {
	uint64_t w;
	memcpy(&w, p, 8);
	if (w & 0x8080808080808080ULL)
	    return 0;
	p += 8;
	len -= 8;
    }
    while (len--) {
	if (*p++ & 0x80u)
	    return 0;
    }
    return 1;
}

static inline void
psh_invalidate_scalar_cap(Param pm)
{
    if (psh_scalar_caps) {
	struct psh_scalar_cap *sc =
	    &psh_scalar_caps[((uintptr_t)pm >> 4) & (PSH_SCALAR_CAP_SIZE - 1)];
	if (sc->pm == pm)
	    sc->pm = NULL;
    }
}

static inline void
psh_invalidate_all_scalar_caps(void)
{
    if (!++psh_scalar_cap_gen) {
	if (psh_scalar_caps)
	    memset(psh_scalar_caps, 0,
		   PSH_SCALAR_CAP_SIZE * sizeof(*psh_scalar_caps));
	psh_scalar_cap_gen = 1;
    }
}

static inline unsigned
psh_elem_cap_slot(Param pm, size_t idx)
{
    return (unsigned)((((uintptr_t)pm >> 4) ^ (idx * 2654435761u)) &
		      (PSH_ELEM_CAP_SIZE - 1));
}

static inline void
psh_invalidate_elem_cap_one(Param pm, size_t idx)
{
    if (psh_elem_cap_mask) {
	unsigned slot = psh_elem_cap_slot(pm, idx);
	if ((psh_elem_cap_mask & (1ULL << slot)) &&
	    psh_elem_caps[slot].pm == pm &&
	    psh_elem_caps[slot].idx == idx) {
	    psh_elem_caps[slot].pm = NULL;
	    psh_elem_cap_mask &= ~(1ULL << slot);
	}
    }
}

static inline void
psh_invalidate_elem_caps_for(Param pm)
{
    uint64_t m = psh_elem_cap_mask;
    if (!m)
	return;
    while (m) {
	unsigned slot = (unsigned)__builtin_ctzll(m);
	m &= m - 1;
	if (psh_elem_caps[slot].pm == pm) {
	    psh_elem_caps[slot].pm = NULL;
	    psh_elem_cap_mask &= ~(1ULL << slot);
	}
    }
}

#ifdef __GNUC__
__attribute__((noinline))
#endif
static void
psh_record_scalar_exact(Param pm, char *ptr, size_t len)
{
    struct psh_scalar_cap *sc;
    if (!psh_scalar_caps)
	psh_scalar_caps = (struct psh_scalar_cap *)
	    zshcalloc(PSH_SCALAR_CAP_SIZE * sizeof(*psh_scalar_caps));
    sc = &psh_scalar_caps[((uintptr_t)pm >> 4) & (PSH_SCALAR_CAP_SIZE - 1)];
    sc->pm = pm;
    sc->ptr = ptr;
    sc->len = len;
    sc->cap = len + 1;
    sc->gen = psh_scalar_cap_gen;
    sc->ascii = psh_is_plain_ascii(ptr, len);
}

#ifdef __GNUC__
__attribute__((noinline))
#endif
static void
psh_append_scalar_owned(Param pm, const char *rhs, size_t rlen)
{
    struct psh_scalar_cap *sc;
    char *z = pm->u.str;
    size_t olen, cap = 0, need;
    unsigned char ascii = 0;
    int overlap;

    if (!psh_scalar_caps)
	psh_scalar_caps = (struct psh_scalar_cap *)
	    zshcalloc(PSH_SCALAR_CAP_SIZE * sizeof(*psh_scalar_caps));
    sc = &psh_scalar_caps[((uintptr_t)pm >> 4) & (PSH_SCALAR_CAP_SIZE - 1)];
    if (sc->gen == psh_scalar_cap_gen && sc->pm == pm && sc->ptr == z) {
	olen = sc->len;
	cap = sc->cap;
	ascii = sc->ascii;
    } else {
	olen = strlen(z);
	ascii = psh_is_plain_ascii(z, olen);
    }
    if (ascii && !psh_is_plain_ascii(rhs, rlen))
	ascii = 0;
    need = olen + rlen + 1;
    overlap = (rhs >= z && rhs <= z + olen);
    if (cap >= need) {
	if (overlap)
	    memmove(z + olen, rhs, rlen);
	else
	    memcpy(z + olen, rhs, rlen);
	z[olen + rlen] = '\0';
	sc->len = olen + rlen;
	sc->ascii = ascii;
	return;
    }
    {
	size_t ncap = psh_grow_cap(need, cap ? cap : olen + 1);
	char *x;
	if (overlap) {
	    x = (char *)zalloc(ncap);
	    memcpy(x, z, olen);
	    memcpy(x + olen, rhs, rlen);
	    x[olen + rlen] = '\0';
	    zsfree(z);
	} else {
	    x = (char *)zrealloc(z, ncap);
	    memcpy(x + olen, rhs, rlen);
	    x[olen + rlen] = '\0';
	}
	pm->u.str = x;
	sc->pm = pm;
	sc->ptr = x;
	sc->len = olen + rlen;
	sc->cap = ncap;
	sc->gen = psh_scalar_cap_gen;
	sc->ascii = ascii;
    }
}

#ifdef __GNUC__
__attribute__((noinline))
#endif
static void
psh_append_elem_owned(Param pm, size_t idx, char **slotp,
		      const char *rhs, size_t rlen)
{
    unsigned slot = psh_elem_cap_slot(pm, idx);
    struct psh_elem_cap *ec;
    char *z = *slotp;
    size_t olen, cap = 0, need;
    int overlap;

    if (!psh_elem_caps)
	psh_elem_caps = (struct psh_elem_cap *)
	    zshcalloc(PSH_ELEM_CAP_SIZE * sizeof(*psh_elem_caps));
    ec = &psh_elem_caps[slot];
    if ((psh_elem_cap_mask & (1ULL << slot)) &&
	ec->pm == pm && ec->idx == idx && ec->ptr == z) {
	olen = ec->len;
	cap = ec->cap;
    } else {
	olen = strlen(z);
    }
    need = olen + rlen + 1;
    overlap = (rhs >= z && rhs <= z + olen);
    if (cap >= need) {
	if (overlap)
	    memmove(z + olen, rhs, rlen);
	else
	    memcpy(z + olen, rhs, rlen);
	z[olen + rlen] = '\0';
	ec->len = olen + rlen;
	return;
    }
    {
	size_t ncap = psh_grow_cap(need, cap ? cap : olen + 1);
	char *x;
	if (overlap) {
	    x = (char *)zalloc(ncap);
	    memcpy(x, z, olen);
	    memcpy(x + olen, rhs, rlen);
	    x[olen + rlen] = '\0';
	    zsfree(z);
	} else {
	    x = (char *)zrealloc(z, ncap);
	    memcpy(x + olen, rhs, rlen);
	    x[olen + rlen] = '\0';
	}
	*slotp = x;
	ec->pm = pm;
	ec->ptr = x;
	ec->idx = idx;
	ec->len = olen + rlen;
	ec->cap = ncap;
	psh_elem_cap_mask |= (1ULL << slot);
    }
}
#else
static inline void psh_invalidate_scalar_cap(UNUSED(Param pm)) {}
static inline void psh_invalidate_all_scalar_caps(void) {}
static inline void psh_invalidate_elem_cap_one(UNUSED(Param pm), UNUSED(size_t idx)) {}
static inline void psh_invalidate_elem_caps_for(UNUSED(Param pm)) {}
static inline void psh_invalidate_arr_cap(UNUSED(Param pm)) {}
#endif

/* =========================================================================
 * B1: Slab-backed single-character arrays for arr=("${(@s::)str}")
 * B2: Shadow numeric arrays for zero-strtod / zero-malloc math array loops
 * ========================================================================= */

#define PSH_ARR_SLAB_MAX 32

struct psh_arr_slab {
    Param pm;
    char **arr;
    char *slab;
    size_t slab_bytes;
    size_t count;
    unsigned char ascii_stride2;
};

static struct psh_arr_slab *psh_arr_slabs;
static uint32_t psh_arr_slab_mask;

static inline int
psh_slab_find_slot(Param pm)
{
    uint32_t m = psh_arr_slab_mask;
    if (!m)
	return -1;
    while (m) {
	int idx = __builtin_ctz(m);
	m &= m - 1;
	if (psh_arr_slabs[idx].pm == pm)
	    return idx;
    }
    return -1;
}

/**/
void
psh_slab_materialize(Param pm)
{
    int slot;
    char **arr, *slab;
    size_t count, slab_bytes, i;
    unsigned char ascii;

    if (!psh_arr_slab_mask)
	return;
    queue_signals();
    slot = psh_slab_find_slot(pm);
    if (slot < 0) {
	unqueue_signals();
	return;
    }
    arr = psh_arr_slabs[slot].arr;
    slab = psh_arr_slabs[slot].slab;
    slab_bytes = psh_arr_slabs[slot].slab_bytes;
    count = psh_arr_slabs[slot].count;
    ascii = psh_arr_slabs[slot].ascii_stride2;
    psh_arr_slabs[slot].pm = NULL;
    psh_arr_slab_mask &= ~(1U << slot);

    if (pm->u.arr == arr && arr) {
	if (ascii) {
	    for (i = 0; i < count; i++) {
		char *ns = (char *)zalloc(2);
		ns[0] = arr[i][0];
		ns[1] = '\0';
		arr[i] = ns;
	    }
	} else {
	    for (i = 0; i < count; i++)
		arr[i] = ztrdup(arr[i]);
	}
    }
    zfree(slab, slab_bytes);
    unqueue_signals();
}

static int
psh_slab_free_arr(Param pm, char **arr)
{
    int slot;
    char *slab;
    size_t slab_bytes, count;

    if (!psh_arr_slab_mask)
	return 0;
    queue_signals();
    slot = psh_slab_find_slot(pm);
    if (slot < 0 || psh_arr_slabs[slot].arr != arr) {
	unqueue_signals();
	return 0;
    }
    slab = psh_arr_slabs[slot].slab;
    slab_bytes = psh_arr_slabs[slot].slab_bytes;
    count = psh_arr_slabs[slot].count;
    psh_arr_slabs[slot].pm = NULL;
    psh_arr_slab_mask &= ~(1U << slot);
    zfree(slab, slab_bytes);
    zfree(arr, (count + 1) * sizeof(char *));
    unqueue_signals();
    return 1;
}

/**/
int
psh_slab_get_ascii_raw(Param pm, const char **slab_out, size_t *count_out)
{
    int slot;
    if (!psh_arr_slab_mask)
	return 0;
    slot = psh_slab_find_slot(pm);
    if (slot >= 0 && psh_arr_slabs[slot].arr == pm->u.arr &&
	psh_arr_slabs[slot].ascii_stride2) {
	*slab_out = psh_arr_slabs[slot].slab;
	*count_out = psh_arr_slabs[slot].count;
	return 1;
    }
    return 0;
}

static inline int
psh_slab_count(Param pm, size_t *count_out)
{
    int slot;
    if (!psh_arr_slab_mask)
	return 0;
    slot = psh_slab_find_slot(pm);
    if (slot >= 0 && psh_arr_slabs[slot].arr == pm->u.arr) {
	*count_out = psh_arr_slabs[slot].count;
	return 1;
    }
    return 0;
}

static int
psh_slab_register(Param pm, char **arr, char *slab, size_t slab_bytes,
		  size_t count, unsigned char ascii_stride2)
{
    int slot;
    uint32_t free_mask;

    if (!psh_arr_slabs) {
	queue_signals();
	psh_arr_slabs = (struct psh_arr_slab *)
	    calloc(PSH_ARR_SLAB_MAX, sizeof(*psh_arr_slabs));
	unqueue_signals();
	if (!psh_arr_slabs)
	    return 0;
    }
    free_mask = ~psh_arr_slab_mask;
    if (!free_mask) {
	psh_slab_materialize(psh_arr_slabs[0].pm);
	free_mask = ~psh_arr_slab_mask;
	if (!free_mask)
	    return 0;
    }
    slot = __builtin_ctz(free_mask);
    psh_arr_slabs[slot].pm = pm;
    psh_arr_slabs[slot].arr = arr;
    psh_arr_slabs[slot].slab = slab;
    psh_arr_slabs[slot].slab_bytes = slab_bytes;
    psh_arr_slabs[slot].count = count;
    psh_arr_slabs[slot].ascii_stride2 = ascii_stride2;
    psh_arr_slab_mask |= (1U << slot);
    return 1;
}

static int
psh_build_charsplit_slab(const char *src, size_t slen,
			 char ***arr_out, char **slab_out,
			 size_t *slab_bytes_out, size_t *count_out,
			 unsigned char *ascii_out)
{
    unsigned char mb = isset(MULTIBYTE) ? 1 : 0;
    char **arr, *slab;
    size_t count = 0, slab_bytes = 0, i;

    if (slen == 0 || (mb && !psh_ctype_is_utf8()))
	return 0;

    if (psh_is_plain_ascii(src, slen)) {
	count = slen;
	slab_bytes = slen * 2;
	arr = (char **)zalloc((count + 1) * sizeof(char *));
	slab = (char *)zalloc(slab_bytes);
	for (i = 0; i < slen; i++) {
	    char *dst = slab + (i << 1);
	    dst[0] = src[i];
	    dst[1] = '\0';
	    arr[i] = dst;
	}
	arr[count] = NULL;
	*arr_out = arr;
	*slab_out = slab;
	*slab_bytes_out = slab_bytes;
	*count_out = count;
	*ascii_out = 1;
	return 1;
    }

    {
	const char *p = src, *end = src + slen;
	char *dst;
	if (mb)
	    MB_METACHARINIT();
	while (p < end) {
	    int clen = ((unsigned char)*p <= 0x7f) ? 1 :
		       (!mb ? (1 + (*p == Meta && p + 1 < end)) :
			MB_METACHARLEN((char *)p));
	    if (clen <= 0 || p + clen > end)
		return 0;
	    count++;
	    slab_bytes += (size_t)clen + 1;
	    p += clen;
	}
	arr = (char **)zalloc((count + 1) * sizeof(char *));
	slab = (char *)zalloc(slab_bytes);
	p = src;
	dst = slab;
	i = 0;
	if (mb)
	    MB_METACHARINIT();
	while (p < end) {
	    int clen = ((unsigned char)*p <= 0x7f) ? 1 :
		       (!mb ? (1 + (*p == Meta && p + 1 < end)) :
			MB_METACHARLEN((char *)p));
	    arr[i++] = dst;
	    memcpy(dst, p, (size_t)clen);
	    dst += clen;
	    *dst++ = '\0';
	    p += clen;
	}
	arr[count] = NULL;
	*arr_out = arr;
	*slab_out = slab;
	*slab_bytes_out = slab_bytes;
	*count_out = count;
	*ascii_out = 0;
	return 1;
    }
}

/* =========================================================================
 * B2: Shadow Numeric Arrays (zero-strtod reads & deferred-format writes)
 * ========================================================================= */

#define PSH_NUM_ARR_MAX 32

struct psh_num_arr {
    Param pm;
    char **arr;
    size_t len;
    size_t cap;
    mnumber *vals;
    unsigned char *tags; /* 0=unparsed, 1=clean, 2=dirty, 3=non-numeric */
    size_t dirty_lo;
    size_t dirty_hi;
};

static struct psh_num_arr *psh_num_arrs;
static uint32_t psh_num_arr_mask;
static unsigned psh_num_arr_evict_cursor;

static inline int
psh_num_arr_find_slot(Param pm)
{
    uint32_t m = psh_num_arr_mask;
    if (!m)
	return -1;
    while (m) {
	int idx = __builtin_ctz(m);
	m &= m - 1;
	if (psh_num_arrs[idx].pm == pm)
	    return idx;
    }
    return -1;
}

static char *
psh_format_mnumber_str(mnumber val, int *pushed_heap)
{
    if (val.type & MN_INTEGER) {
	char buf[32];
	char *p = buf + sizeof(buf);
	zlong v = val.u.l;
	zulong uv = (v < 0) ? (zulong)(-(v + 1)) + 1 : (zulong)v;
	size_t len;
	char *res;
	*--p = '\0';
	do {
	    *--p = (char)('0' + (uv % 10));
	    uv /= 10;
	} while (uv);
	if (v < 0)
	    *--p = '-';
	len = (size_t)((buf + sizeof(buf)) - p);
	res = (char *)zalloc(len);
	memcpy(res, p, len);
	return res;
    }
    if (!*pushed_heap) {
	pushheap();
	*pushed_heap = 1;
    }
    return ztrdup(convfloat(val.u.d, 0, 0, NULL));
}

static void
psh_num_arr_flush_slot(int slot)
{
    struct psh_num_arr *na = &psh_num_arrs[slot];
    size_t lo = na->dirty_lo, hi = na->dirty_hi, i;
    int pushed_heap = 0;

    if (hi <= lo || !na->arr || na->pm->u.arr != na->arr) {
	na->dirty_lo = na->len;
	na->dirty_hi = 0;
	return;
    }
    if (hi > na->len)
	hi = na->len;
    queue_signals();
    for (i = lo; i < hi; i++) {
	if (na->tags[i] == 2) {
	    char *ns = psh_format_mnumber_str(na->vals[i], &pushed_heap);
	    psh_invalidate_elem_cap_one(na->pm, i + 1);
	    zsfree(na->arr[i]);
	    na->arr[i] = ns;
	    na->tags[i] = 1;
	}
    }
    na->dirty_lo = na->len;
    na->dirty_hi = 0;
    if (pushed_heap)
	popheap();
    unqueue_signals();
}

/**/
void
psh_num_arr_flush(Param pm)
{
    int slot;
    if (!psh_num_arr_mask)
	return;
    slot = psh_num_arr_find_slot(pm);
    if (slot >= 0 && psh_num_arrs[slot].dirty_hi > psh_num_arrs[slot].dirty_lo)
	psh_num_arr_flush_slot(slot);
}

static void
psh_num_arr_drop_slot(int slot)
{
    struct psh_num_arr *na = &psh_num_arrs[slot];
    queue_signals();
    free(na->vals);
    free(na->tags);
    na->vals = NULL;
    na->tags = NULL;
    na->pm = NULL;
    na->arr = NULL;
    na->len = 0;
    na->cap = 0;
    na->dirty_lo = 0;
    na->dirty_hi = 0;
    psh_num_arr_mask &= ~(1U << slot);
    unqueue_signals();
}

/**/
void
psh_num_arr_flush_and_drop(Param pm)
{
    int slot;
    if (!psh_num_arr_mask)
	return;
    slot = psh_num_arr_find_slot(pm);
    if (slot >= 0) {
	if (psh_num_arrs[slot].dirty_hi > psh_num_arrs[slot].dirty_lo)
	    psh_num_arr_flush_slot(slot);
	psh_num_arr_drop_slot(slot);
    }
}

static void
psh_num_arr_discard(Param pm)
{
    int slot;
    if (!psh_num_arr_mask)
	return;
    slot = psh_num_arr_find_slot(pm);
    if (slot >= 0)
	psh_num_arr_drop_slot(slot);
}

static void
psh_num_arr_touch_elem(Param pm, size_t idx0, int need_flush)
{
    int slot;
    struct psh_num_arr *na;
    if (!psh_num_arr_mask)
	return;
    slot = psh_num_arr_find_slot(pm);
    if (slot < 0)
	return;
    na = &psh_num_arrs[slot];
    if (na->arr != pm->u.arr) {
	psh_num_arr_drop_slot(slot);
	return;
    }
    if (idx0 < na->len) {
	if (need_flush && na->tags[idx0] == 2) {
	    int pushed_heap = 0;
	    char *ns = psh_format_mnumber_str(na->vals[idx0], &pushed_heap);
	    zsfree(na->arr[idx0]);
	    na->arr[idx0] = ns;
	    if (pushed_heap)
		popheap();
	}
	na->tags[idx0] = 0;
    }
}

static int array_length_owned(Param pm);
static int array_length_full(Param pm, char **arr);

static struct psh_num_arr *
psh_num_arr_get_or_create(Param pm)
{
    int slot;
    size_t len, cap;
    struct psh_num_arr *na;

    if (!pm || PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu || pm->env || pm->ename ||
	(pm->node.flags & (PM_UNSET | PM_AUTOLOAD | PM_SPECIAL | PM_TIED |
			   PM_ARRAY_EXPOSED)))
	return NULL;

    slot = psh_num_arr_find_slot(pm);
    if (slot >= 0) {
	na = &psh_num_arrs[slot];
	if (na->arr == pm->u.arr)
	    return na;
	psh_num_arr_drop_slot(slot);
    }

    queue_signals();
    if (!psh_num_arrs) {
	psh_num_arrs = (struct psh_num_arr *)
	    calloc(PSH_NUM_ARR_MAX, sizeof(*psh_num_arrs));
	if (!psh_num_arrs) {
	    unqueue_signals();
	    return NULL;
	}
    }
    {
	uint32_t free_mask = ~psh_num_arr_mask;
	if (!free_mask) {
	    slot = (int)(psh_num_arr_evict_cursor++ & (PSH_NUM_ARR_MAX - 1));
	    if (psh_num_arrs[slot].dirty_hi > psh_num_arrs[slot].dirty_lo)
		psh_num_arr_flush_slot(slot);
	    psh_num_arr_drop_slot(slot);
	} else {
	    slot = __builtin_ctz(free_mask);
	}
    }

    len = pm->u.arr ? (size_t)(array_length_owned(pm) ?
			       array_length_full(pm, pm->u.arr) :
			       arrlen(pm->u.arr)) : 0;
    cap = len < 16 ? 16 : len;
    na = &psh_num_arrs[slot];
    na->vals = (mnumber *)malloc(cap * sizeof(mnumber));
    na->tags = (unsigned char *)calloc(cap, sizeof(unsigned char));
    if (!na->vals || !na->tags) {
	free(na->vals);
	free(na->tags);
	na->vals = NULL;
	na->tags = NULL;
	unqueue_signals();
	return NULL;
    }
    na->pm = pm;
    na->arr = pm->u.arr;
    na->len = len;
    na->cap = cap;
    na->dirty_lo = len;
    na->dirty_hi = 0;
    psh_num_arr_mask |= (1U << slot);
    unqueue_signals();
    return na;
}

/**/
int
psh_num_arr_acquire(Param pm, struct psh_num_arr_view *view_out)
{
    struct psh_num_arr *na = psh_num_arr_get_or_create(pm);
    if (!na)
	return 0;
    view_out->vals = na->vals;
    view_out->tags = na->tags;
    view_out->len = na->len;
    view_out->dirty_lo = &na->dirty_lo;
    view_out->dirty_hi = &na->dirty_hi;
    view_out->arr = na->arr;
    view_out->pm = pm;
    return 1;
}

/**/
int
psh_num_arr_fill_elem(struct psh_num_arr_view *v, size_t pos, mnumber *out)
{
    mnumber mn;
    if (pos >= v->len || !v->arr)
	return 0;
    if (psh_parse_math_elem_num(v->arr[pos], &mn)) {
	v->vals[pos] = mn;
	v->tags[pos] = 1;
	*out = mn;
	return 1;
    }
    v->tags[pos] = 3;
    return 0;
}

/**/
int
psh_num_arr_read(Param pm, zlong idx1, mnumber *out)
{
    struct psh_num_arr *na;
    size_t pos;

    if (idx1 == 0) {
	out->type = MN_INTEGER;
	out->u.l = 0;
	return 1;
    }
    na = psh_num_arr_get_or_create(pm);
    if (!na)
	return 0;
    if (idx1 < 0) {
	zlong p = (zlong)na->len + idx1;
	if (p < 0 || p >= (zlong)na->len) {
	    if (isset(UNSET)) {
		out->type = MN_INTEGER;
		out->u.l = 0;
		return 1;
	    }
	    return 0;
	}
	pos = (size_t)p;
    } else if ((size_t)idx1 > na->len) {
	if (isset(UNSET)) {
	    out->type = MN_INTEGER;
	    out->u.l = 0;
	    return 1;
	}
	return 0;
    } else {
	pos = (size_t)(idx1 - 1);
    }

    if (na->tags[pos] == 1 || na->tags[pos] == 2) {
	*out = na->vals[pos];
	return 1;
    }
    if (na->tags[pos] == 3)
	return 0;
    if (psh_parse_math_elem_num(na->arr[pos], out)) {
	na->vals[pos] = *out;
	na->tags[pos] = 1;
	return 1;
    }
    na->tags[pos] = 3;
    return 0;
}

/**/
int
psh_num_arr_write(Param pm, zlong idx1, mnumber val,
		  size_t *orig_len_out, unsigned char *prev_tag_out,
		  mnumber *prev_val_out)
{
    struct psh_num_arr *na;
    size_t pos;

    if (idx1 <= 0 || idx1 > INT_MAX)
	return 0;
    if (!pm || PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu || pm->env || pm->ename ||
	(pm->node.flags & (PM_UNSET | PM_AUTOLOAD | PM_READONLY |
			   PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			   PM_UNIQUE | PM_ARRAY_EXPOSED)))
	return 0;
    if (psh_arr_slab_mask)
	psh_slab_materialize(pm);
    na = psh_num_arr_get_or_create(pm);
    if (!na)
	return 0;
    pos = (size_t)(idx1 - 1);
    if (orig_len_out)
	*orig_len_out = na->len;

    if (pos >= na->len) {
	size_t new_len = pos + 1;
	size_t old_len = na->len;
	size_t i;
	char **new_arr;
	if (new_len > old_len + 1024)
	    return 0;
#ifndef ZSH_MEM
	if (psh_arr_caps || psh_arr_caps_ensure()) {
	    struct psh_arr_cap *ac =
		&psh_arr_caps[((uintptr_t)pm >> 4) & (PSH_ARR_CAP_SIZE - 1)];
	    size_t need = new_len + 1;
	    size_t cur_cap = (na->arr && ac->pm == pm && ac->arr == na->arr) ?
			     ac->cap : 0;
	    if (cur_cap >= need) {
		new_arr = na->arr;
	    } else {
		size_t ncap = cur_cap ? cur_cap : 16;
		while (ncap < need)
		    ncap = (ncap < 65536) ? (ncap << 1) : (ncap + (ncap >> 1));
		new_arr = na->arr ?
		    (char **)zrealloc(na->arr, ncap * sizeof(char *)) :
		    (char **)zalloc(ncap * sizeof(char *));
		cur_cap = ncap;
	    }
	    for (i = old_len; i < new_len; i++)
		new_arr[i] = ztrdup("");
	    new_arr[new_len] = NULL;
	    pm->u.arr = new_arr;
	    na->arr = new_arr;
	    ac->pm = pm;
	    ac->arr = new_arr;
	    ac->len = new_len;
	    ac->cap = cur_cap;
	} else
#endif
	{
	    new_arr = na->arr ?
		(char **)zrealloc(na->arr, (new_len + 1) * sizeof(char *)) :
		(char **)zalloc((new_len + 1) * sizeof(char *));
	    for (i = old_len; i < new_len; i++)
		new_arr[i] = ztrdup("");
	    new_arr[new_len] = NULL;
	    pm->u.arr = new_arr;
	    na->arr = new_arr;
	}
	if (new_len > na->cap) {
	    size_t ncap = na->cap ? na->cap : 16;
	    mnumber *nv;
	    unsigned char *nt;
	    while (ncap < new_len)
		ncap = (ncap < 65536) ? (ncap << 1) : (ncap + (ncap >> 1));
	    queue_signals();
	    nv = (mnumber *)realloc(na->vals, ncap * sizeof(mnumber));
	    nt = (unsigned char *)realloc(na->tags, ncap * sizeof(unsigned char));
	    unqueue_signals();
	    if (!nv || !nt) {
		if (nv) na->vals = nv;
		if (nt) na->tags = nt;
		na->len = new_len;
		return 0;
	    }
	    memset(nt + na->cap, 0, ncap - na->cap);
	    na->vals = nv;
	    na->tags = nt;
	    na->cap = ncap;
	}
	if (old_len < new_len)
	    memset(na->tags + old_len, 0, new_len - old_len);
	na->len = new_len;
	if (new_len >= 64) {
	    unsigned aslot = ((size_t)pm >> 4) & 63;
	    array_lengths[aslot].pm = pm;
	    array_lengths[aslot].array = na->arr;
	    array_lengths[aslot].bound = (unsigned)new_len;
	}
	if (prev_tag_out)
	    *prev_tag_out = 0;
    } else {
	if (prev_tag_out)
	    *prev_tag_out = na->tags[pos];
	if (prev_val_out)
	    *prev_val_out = na->vals[pos];
    }

    pm->node.flags &= ~PM_DEFAULTED;
    na->vals[pos] = val;
    na->tags[pos] = 2;
    if (pos < na->dirty_lo)
	na->dirty_lo = pos;
    if (pos + 1 > na->dirty_hi)
	na->dirty_hi = pos + 1;
    return 1;
}

/**/
void
psh_num_arr_rollback(Param pm, zlong idx1, size_t orig_len,
		     unsigned char prev_tag, mnumber prev_val)
{
    int slot;
    struct psh_num_arr *na;
    size_t pos;

    if (!psh_num_arr_mask || idx1 <= 0)
	return;
    slot = psh_num_arr_find_slot(pm);
    if (slot < 0)
	return;
    na = &psh_num_arrs[slot];
    pos = (size_t)(idx1 - 1);
    if (orig_len < na->len && na->arr) {
	size_t i;
	for (i = orig_len; i < na->len; i++)
	    zsfree(na->arr[i]);
	na->arr[orig_len] = NULL;
	na->len = orig_len;
	if (na->dirty_hi > orig_len)
	    na->dirty_hi = orig_len;
	invalidate_array_length(pm);
    } else if (pos < na->len) {
	na->tags[pos] = prev_tag;
	na->vals[pos] = prev_val;
    }
}

/**/
static void
invalidate_array_length(Param pm)
{
    unsigned slot = ((size_t)pm >> 4) & 63;
    if (array_lengths[slot].pm == pm)
	array_lengths[slot].pm = NULL;
    psh_invalidate_elem_caps_for(pm);
    psh_invalidate_arr_cap(pm);
}

/* Interpreter-owned read: the returned vector must not escape to mutable
 * native callers. Custom getters retain their original callback path.
 */
/**/
char **
getarrayreadonly(Param pm)
{
    if (pm->gsu.a == &stdarray_gsu) {
	psh_num_arr_flush(pm);
	return pm->u.arr ? pm->u.arr : &nullarray;
    }
    pm->node.flags |= PM_ARRAY_EXPOSED;
    return pm->gsu.a->getfn(pm);
}

/**/
static int
array_length_owned(Param pm)
{
    return pm->gsu.a == &stdarray_gsu &&
	!(pm->node.flags & (PM_SPECIAL|PM_TIED|PM_HASHELEM|PM_ARRAY_EXPOSED)) &&
	!pm->ename && pm->node.nam && *pm->node.nam;
}

/* Call only after an owned, callback-free read. A cached snapshot may differ
 * from the current vector; such snapshots retain the original scan.
 */
/**/
static int
array_length_ge(Param pm, char **arr, unsigned bound)
{
    unsigned slot, prefix = 0;
    /* Do not publish or consume shared metadata where a trap can run in the
     * middle of a probe. Preserve the caller's existing signal boundary. */
    if (!queue_signal_level())
	return arrlen_ge(arr, bound);
    if (arr != pm->u.arr)
	return arrlen_ge(arr, bound);
    slot = ((size_t)pm >> 4) & 63;

    if (array_lengths[slot].pm == pm && array_lengths[slot].array == arr) {
	prefix = array_lengths[slot].bound;
	if (prefix >= bound)
	    return 1;
    }
    /* Ownership/invalidation guarantee prefix live entries. The following
     * pointer may be the terminator; the bounded scan still checks it. */
    if (!arrlen_ge(arr + prefix, bound - prefix))
	return 0;
    if (bound >= 64) {
	/* Remember only the prefix this query actually validated. Never count
	 * an entire large vector merely to answer a small index query. */
	array_lengths[slot].pm = pm;
	array_lengths[slot].array = arr;
	array_lengths[slot].bound = bound;
    }
    return 1;
}

/* Fast 1-based array element read for Math Bytecode VM (requires
 * queue_signals() held by caller and !isset(KSHARRAYS)). */
/**/
int
psh_math_array_elem(Param pm, zlong idx, const char **elem_out)
{
    char **arr;

    if (!pm || pm->gsu.a != &stdarray_gsu ||
	(pm->node.flags & (PM_UNSET | PM_AUTOLOAD | PM_SPECIAL | PM_TIED)))
	return 0;
    if (idx == 0) {
	*elem_out = "";
	return 1;
    }
    if (idx < 0 || idx > INT_MAX)
	return 0;
    psh_num_arr_flush(pm);
    arr = pm->u.arr;
    if (!arr) {
	if (isset(UNSET)) {
	    *elem_out = "";
	    return 1;
	}
	return 0;
    }
    if (array_length_owned(pm) ?
	array_length_ge(pm, arr, (unsigned)idx) :
	arrlen_ge(arr, (unsigned)idx)) {
	*elem_out = arr[idx - 1];
	return 1;
    }
    if (isset(UNSET)) {
	*elem_out = "";
	return 1;
    }
    return 0;
}

/* Complete a length walk from an already confirmed prefix. The caller has
 * established ownership before the read; retain the original scan otherwise. */
/**/
static int
array_length_full(Param pm, char **arr)
{
    unsigned slot = ((size_t)pm >> 4) & 63;
    unsigned prefix = 0;
    int total;
    int can_cache = queue_signal_level() && arr == pm->u.arr;

    if (can_cache) {
#ifndef ZSH_MEM
	if (psh_arr_caps) {
	    struct psh_arr_cap *ac =
		&psh_arr_caps[((uintptr_t)pm >> 4) & (PSH_ARR_CAP_SIZE - 1)];
	    if (ac->pm == pm && ac->arr == arr && ac->len <= INT_MAX)
		return (int)ac->len;
	}
#endif
	if (array_lengths[slot].pm == pm && array_lengths[slot].array == arr &&
	    array_lengths[slot].bound <= INT_MAX)
	    prefix = array_lengths[slot].bound;
    }
    total = (int)prefix + arrlen(arr + prefix);
    if (can_cache && total >= 64) {
	array_lengths[slot].pm = pm;
	array_lengths[slot].array = arr;
	array_lengths[slot].bound = (unsigned)total;
    }
    return total;
}

/* Called before matching, with signals queued and arr owned by pm. Reuse
 * only a confirmed prefix, then walk once to the start or the terminator. */
/**/
static zlong
array_search_start(Param pm, char **arr, zlong begin)
{
    unsigned slot = ((size_t)pm >> 4) & 63;
    int same = array_lengths[slot].pm == pm && array_lengths[slot].array == arr;
    zlong prefix = same ? array_lengths[slot].bound : 0;
    char **p;

    if (prefix >= begin)
	return begin;
    for (p = arr + prefix; prefix < begin && *p; prefix++, p++);
    if (prefix >= 64 && (zulong)prefix <= (unsigned)-1 &&
	(!same || (zulong)prefix > array_lengths[slot].bound)) {
	array_lengths[slot].pm = pm;
	array_lengths[slot].array = arr;
	array_lengths[slot].bound = (unsigned)prefix;
    }
    return prefix;
}

/**/
int
arrayparaminrange(Param pm, unsigned bound)
{
    int owned = array_length_owned(pm);
    char **arr = getarrayreadonly(pm);
    return owned ? array_length_ge(pm, arr, bound) : arrlen_ge(arr, bound);
}

/* Return the full array (no indexing) referred to by a Value. *
 * The array value is cached for the lifetime of the Value.    */

/**/
static char **
getvaluearr(Value v)
{
    if (v->arr)
	return v->arr;
    else if (PM_TYPE(v->pm->node.flags) == PM_ARRAY)
	return v->arr = getarrayreadonly(v->pm);
    else if (PM_TYPE(v->pm->node.flags) == PM_HASHED) {
	unsigned count;
	v->arr = paramvalarr_count(v->pm->gsu.h->getfn(v->pm),
				  v->isarr, &count);
	/* Can't take numeric slices of associative arrays */
	v->start = 0;
	v->end = count + 1;
	return v->arr;
    } else
	return NULL;
}

/* Return whether the variable is set         *
 * checks that array slices are within range  *
 * used for [[ -v ... ]] condition test       */

/**/
int
issetvar(char *name)
{
    struct value vbuf;
    Value v;
    int slice, cacheable;
    char **arr;

    if (!(v = getvalue(&vbuf, &name, 1)) || *name)
	return 0; /* no value or more chars after the variable name */
    if (v->isarr & ~SCANPM_ARRONLY)
	return v->end > 1; /* for extracted elements, end gives us a count */

    slice = v->start != 0 || v->end != -1;
    if (PM_TYPE(v->pm->node.flags) != PM_ARRAY || !slice)
	return !slice && !(v->pm->node.flags & PM_UNSET);

    if (!v->end) /* empty array slice */
	return 0;
    cacheable = v->end > 0 && array_length_owned(v->pm);
    /* get the array and check end is within range */
    if (!(arr = getvaluearr(v)))
	return 0;
    if (cacheable)
	return array_length_ge(v->pm, arr, v->end);
    return arrlen_ge(arr, v->end < 0 ? - v->end : v->end);
}

/*
 * Split environment string into (name, value) pair.
 * this is used to avoid in-place editing of environment table
 * that results in core dump on some systems
 */

static int
split_env_string(char *env, char **name, char **value)
{
    char *str, *tenv;

    if (!env || !name || !value)
	return 0;

    tenv = strcpy(zhalloc(strlen(env) + 1), env);
    for (str = tenv; *str && *str != '='; str++) {
	if ((unsigned char) *str >= 128) {
	    /*
	     * We'll ignore environment variables with names not
	     * from the portable character set since we don't
	     * know of a good reason to accept them.
	     */
	    return 0;
	}
    }
    if (str != tenv && *str == '=') {
	*str = '\0';
	*name = tenv;
	*value = str + 1;
	return 1;
    } else
	return 0;
}

/**
 * Check parameter flags to see if parameter shouldn't be imported
 * from environment at start.
 *
 * return 1: don't import: 0: ok to import.
 */
static int dontimport(int flags)
{
    /* If explicitly marked as don't import */
    if (flags & PM_DONTIMPORT)
	return 1;
    /* If value already exported */
    if (flags & PM_EXPORTED)
	return 1;
    /* If security issue when importing and running with some privilege */
    if ((flags & PM_DONTIMPORT_SUID) && isset(PRIVILEGED))
	return 1;
    /* OK to import */
    return 0;
}

/* Set up parameter hash table.  This will add predefined  *
 * parameter entries as well as setting up parameter table *
 * entries for environment variables we inherit.           */

static const struct gsu_array psh_signals_gsu;

static char **
psh_build_signals_array(void)
{
    char **sigarr, **sigptr, **t;

    sigarr = sigptr = (char **)zalloc((TRAPCOUNT + 1) * sizeof(char *));
    t = sigs;
#if defined(SIGRTMIN) && defined(SIGRTMAX)
    while (t - sigs <= SIGCOUNT)
	*sigptr++ = ztrdup_metafy(*t++);
    {
	int sig;
	for (sig = SIGRTMIN; sig <= SIGRTMAX; sig++)
	    *sigptr++ = ztrdup_metafy(rtsigname(sig, 0));
    }
#endif
    while ((*sigptr++ = ztrdup_metafy(*t++))) /* empty */ ;
    return sigarr;
}

static char **
psh_signals_getfn(Param pm)
{
    if (pm->gsu.a == &psh_signals_gsu) {
	pm->u.arr = psh_build_signals_array();
	pm->gsu.a = &stdarray_gsu;
    }
    return arrgetfn(pm);
}

static void
psh_signals_setfn(Param pm, char **x)
{
    pm->gsu.a = &stdarray_gsu;
    arrsetfn(pm, x);
}

static void
psh_signals_unsetfn(Param pm, int exp)
{
    pm->gsu.a = &stdarray_gsu;
    stdunsetfn(pm, exp);
}

static const struct gsu_array psh_signals_gsu =
    { psh_signals_getfn, psh_signals_setfn, psh_signals_unsetfn };

static void
create_startup_int(const char *nam, zlong val)
{
    Param pm = (Param)zshcalloc(sizeof(struct param));
    pm->node.flags = PM_INTEGER;
    pm->u.val = val;
    pm->gsu.i = &stdinteger_gsu;
    paramtab->addnode(paramtab, ztrdup(nam), pm);
}

static void
create_startup_scalar(const char *nam, char *val)
{
    if (!paramtab->getnode2(paramtab, nam)) {
	Param pm = (Param)zshcalloc(sizeof(struct param));
	pm->node.flags = PM_SCALAR;
	pm->u.str = val;
	pm->gsu.s = &stdscalar_gsu;
	paramtab->addnode(paramtab, ztrdup(nam), pm);
	return;
    }
    setsparam((char *)nam, val);
}

/**/
void
createparamtable(void)
{
    Param ip, pm;
#if !defined(HAVE_PUTENV) && !defined(USE_SET_UNSET_ENV)
    char **new_environ;
    int  envsize;
#endif
#ifndef USE_SET_UNSET_ENV
    char **envp;
#endif
    char **envp2;
    char buf[50], *str, *iname, *ivalue, *hostnam;
    int  oae = opts[ALLEXPORT];
    int  env_count = 0, init_hsize = 256;
#ifdef HAVE_UNAME
    struct utsname unamebuf;
    int have_uname = 0;
    char *machinebuf;
#endif

    for (envp2 = environ; *envp2; envp2++)
	env_count++;
    while (init_hsize < env_count + 160 && init_hsize < (1 << 20))
	init_hsize <<= 1;

    paramtab = realparamtab = newparamtable(init_hsize, "paramtab");

    /* Add the special parameters to the hash table */
    for (ip = special_params; ip->node.nam; ip++)
	paramtab->addnode(paramtab, ztrdup(ip->node.nam), ip);
    if (EMULATION(EMULATE_SH|EMULATE_KSH)) {
	for (ip = special_params_sh; ip->node.nam; ip++)
	    paramtab->addnode(paramtab, ztrdup(ip->node.nam), ip);
    } else {
	while ((++ip)->node.nam)
	    paramtab->addnode(paramtab, ztrdup(ip->node.nam), ip);
    }

    argvparam = (Param) &argvparam_pm;

    noerrs = 2;

    /* Add the standard non-special parameters which have to    *
     * be initialized before we copy the environment variables. *
     * We don't want to override whatever values the user has   *
     * given them in the environment.                           */
    opts[ALLEXPORT] = 0;
    create_startup_int("MAILCHECK", 60);
    create_startup_int("KEYTIMEOUT", 40);
    create_startup_int("LISTMAX", 100);
    /*
     * We used to get the output baud rate here.  However, that's
     * pretty irrelevant to a terminal on an X display and can lead
     * to unnecessary delays if it's wrong (which it probably is).
     * Furthermore, even if the output is slow it's very likely
     * to be because of WAN delays, not covered by the output
     * baud rate.
     * So allow the user to set it in the special cases where it's
     * useful.
     */
    create_startup_scalar("TMPPREFIX", ztrdup_metafy(DEFAULT_TMPPREFIX));
    create_startup_scalar("TIMEFMT", ztrdup_metafy(DEFAULT_TIMEFMT));

    {
	char hostbuf[256];
#ifdef HAVE_UNAME
	have_uname = (uname(&unamebuf) == 0);
	if (have_uname && unamebuf.nodename[0]) {
	    create_startup_scalar("HOST", ztrdup_metafy(unamebuf.nodename));
	} else
#endif
	{
	    hostbuf[0] = '\0';
	    hostbuf[sizeof(hostbuf) - 1] = '\0';
	    gethostname(hostbuf, sizeof(hostbuf) - 1);
	    create_startup_scalar("HOST", ztrdup_metafy(hostbuf));
	}
    }

    if (!zgetenv("LOGNAME")) {
	create_startup_scalar("LOGNAME",
#ifndef DISABLE_DYNAMIC_NSS
		  (str = getlogin()) && *str ? ztrdup_metafy(str) :
#endif
		  ztrdup(get_username()));
    }

#if !defined(HAVE_PUTENV) && !defined(USE_SET_UNSET_ENV)
    /* Copy the environment variables we are inheriting to dynamic *
     * memory, so we can do mallocs and frees on it.               */
    envsize = sizeof(char *)*(1 + env_count);
    new_environ = (char **) zalloc(envsize);
    memcpy(new_environ, environ, envsize);
    environ = new_environ;
#endif

    /* Use heap allocation to avoid many small alloc/free calls */
    pushheap();

    /* Now incorporate environment variables we are inheriting *
     * into the parameter hash table. Copy them into dynamic   *
     * memory so that we can free them if needed               */
    for (
#ifndef USE_SET_UNSET_ENV
	envp = 
#endif
	    envp2 = environ; *envp2; envp2++) {
	/* Fast path for ordinary plain-ASCII NAME=VALUE entries not already
	 * in paramtab: single scan + hash + direct Param creation. */
	if (!isset(AUTONAMEDIRS)) {
	    const char *e = *envp2;
	    unsigned char c0 = (unsigned char)e[0];
	    if (c0 <= 0x7f && (typtab[c0] & IIDENT) && !idigit(c0)) {
		const char *p = e + 1;
		unsigned hv = c0;
		while ((unsigned char)*p <= 0x7f &&
		       (typtab[(unsigned char)*p] & IIDENT)) {
		    hv += (hv << 5) + (unsigned char)*p;
		    p++;
		}
		if (*p == '=') {
		    size_t nlen = (size_t)(p - e);
		    unsigned hsize = (unsigned)paramtab->hsize;
		    unsigned bucket = ((hsize & (hsize - 1)) == 0)
			? (hv & (hsize - 1)) : (hv % hsize);
		    HashNode hp;

		    for (hp = paramtab->nodes[bucket]; hp; hp = hp->next) {
			if ((unsigned char)hp->nam[0] == c0 &&
			    (nlen == 1 ||
			     memcmp(hp->nam + 1, e + 1, nlen - 1) == 0) &&
			    hp->nam[nlen] == '\0')
			    break;
		    }
		    if (!hp) {
			const char *v = p + 1, *vp = v;
			int has_meta = 0;
			size_t vlen, elen;
			char *nam, *u_str, *envstr;

			while (*vp) {
			    if (imeta(*vp))
				has_meta = 1;
			    vp++;
			}
			vlen = (size_t)(vp - v);
			nam = (char *)zalloc(nlen + 1);
			memcpy(nam, e, nlen);
			nam[nlen] = '\0';
			if (has_meta) {
			    u_str = metafy((char *)v, (int)vlen, META_DUP);
			} else {
			    u_str = (char *)zalloc(vlen + 1);
			    memcpy(u_str, v, vlen + 1);
			}
			elen = nlen + 1 + vlen + 1;
			envstr = (char *)zalloc(elen);
			memcpy(envstr, e, elen);

			pm = (Param)zshcalloc(sizeof(struct param));
			pm->node.flags = PM_SCALAR | PM_EXPORTED;
			pm->u.str = u_str;
			pm->gsu.s = &stdscalar_gsu;
			pm->env = envstr;
			if (paramtab->ct + 1 < paramtab->hsize * 2) {
			    pm->node.nam = nam;
			    pm->node.next = paramtab->nodes[bucket];
			    paramtab->nodes[bucket] = &pm->node;
			    paramtab->ct++;
			} else {
			    paramtab->addnode(paramtab, nam, pm);
			}
#ifndef USE_SET_UNSET_ENV
			*envp++ = pm->env;
#endif
			continue;
		    }
		}
	    }
	}
	if (split_env_string(*envp2, &iname, &ivalue)) {
	    if (!idigit(*iname) && isident(iname) && !strchr(iname, '[')) {
		/*
		 * Parameters that aren't already in the parameter table
		 * aren't special to the shell, so it's always OK to
		 * import.  Otherwise, check parameter flags.
		 */
		if ((!(pm = (Param) paramtab->getnode(paramtab, iname)) ||
		     !dontimport(pm->node.flags)) &&
		    (pm = assignsparam(iname, metafy(ivalue, -1, META_DUP),
				       ASSPM_ENV_IMPORT))) {
		    pm->node.flags |= PM_EXPORTED;
		    if (pm->node.flags & PM_SPECIAL)
			pm->env = mkenvstr (pm->node.nam,
					    getsparam(pm->node.nam), pm->node.flags);
		    else
			pm->env = ztrdup(*envp2);
#ifndef USE_SET_UNSET_ENV
		    *envp++ = pm->env;
#endif
		}
	    }
	}
    }
    popheap();
#ifndef USE_SET_UNSET_ENV
    *envp = NULL;
#endif
    opts[ALLEXPORT] = oae;

    /*
     * For native emulation we always set the variable home
     * (see setupvals()).
     */
    pm = (Param) paramtab->getnode(paramtab, "HOME");
    if (EMULATION(EMULATE_ZSH))
    {
	pm->node.flags &= ~PM_UNSET;
	if (!(pm->node.flags & PM_EXPORTED))
	    addenv(pm, home);
    } else if (!home)
	pm->node.flags |= PM_UNSET;
    pm = (Param) paramtab->getnode(paramtab, "LOGNAME");
    if (!(pm->node.flags & PM_EXPORTED))
	addenv(pm, pm->u.str);
    pm = (Param) paramtab->getnode(paramtab, "SHLVL");
    sprintf(buf, "%d", (int)++shlvl);
    /* shlvl value in environment needs updating unconditionally */
    addenv(pm, buf);

    /* Add the standard non-special parameters */
    set_pwd_env();
#ifdef HAVE_UNAME
    if (!have_uname) create_startup_scalar("CPUTYPE", ztrdup("unknown"));
    else
    {
       machinebuf = ztrdup_metafy(unamebuf.machine);
       create_startup_scalar("CPUTYPE", machinebuf);
    }

#else
    create_startup_scalar("CPUTYPE", ztrdup_metafy("unknown"));
#endif
    create_startup_scalar("MACHTYPE", ztrdup_metafy(MACHTYPE));
    create_startup_scalar("OSTYPE", ztrdup_metafy(OSTYPE));
    create_startup_scalar("TTY", ztrdup_metafy(ttystrname));
    create_startup_scalar("VENDOR", ztrdup_metafy(VENDOR));
    create_startup_scalar("ZSH_ARGZERO", ztrdup(posixzero));
    create_startup_scalar("ZSH_VERSION", ztrdup_metafy(ZSH_VERSION));
    create_startup_scalar("ZSH_PATCHLEVEL", ztrdup_metafy(ZSH_PATCHLEVEL));
    if (!paramtab->getnode2(paramtab, "signals")) {
	Param spm = (Param)zshcalloc(sizeof(struct param));
	spm->node.flags = PM_ARRAY;
	spm->gsu.a = &psh_signals_gsu;
	paramtab->addnode(paramtab, ztrdup("signals"), spm);
    } else {
	setaparam("signals", psh_build_signals_array());
    }

    noerrs = 0;
}

/* assign various functions used for non-special parameters */

/**/
static void
assigngetset(Param pm)
{
    switch (PM_TYPE(pm->node.flags)) {
    case PM_SCALAR:
	pm->gsu.s = &stdscalar_gsu;
	break;
    case PM_INTEGER:
	pm->gsu.i = &stdinteger_gsu;
	break;
    case PM_EFLOAT:
    case PM_FFLOAT:
	pm->gsu.f = &stdfloat_gsu;
	break;
    case PM_ARRAY:
	pm->gsu.a = &stdarray_gsu;
	break;
    case PM_HASHED:
	pm->gsu.h = &stdhash_gsu;
	break;
    default:
	DPUTS(1, "BUG: tried to create param node without valid flag");
	break;
    }
}

/* Create a parameter, so that it can be assigned to.  Returns NULL if the *
 * parameter already exists or can't be created, otherwise returns the     *
 * parameter node.  If a parameter of the same name exists in an outer     *
 * scope, it is hidden by a newly created parameter.  An already existing  *
 * parameter node at the current level may be `created' and returned       *
 * provided it is unset and not special.  If the parameter can't be        *
 * created because it already exists, the PM_UNSET flag is cleared.        */

/* Bounded freelist of recycled struct param heap blocks to avoid malloc/free
 * churn on local variable creation and function scope teardown.  Every block
 * remains a genuine zalloc(sizeof(struct param)) allocation. */
#define PARAM_POOL_MAX 256
static Param param_pool;
static int param_pool_count;

/**/
mod_export Param
createparam(char *name, int flags)
{
    Param pm, oldpm;

    if (paramtab != realparamtab)
	flags = (flags & ~PM_EXPORTED) | PM_HASHELEM;

    if (name != nulstring) {
	oldpm = (Param) (paramtab == realparamtab ?
			 /* gethashnode2() for direct table read */
			 gethashnode2(paramtab, name) :
			 paramtab->getnode(paramtab, name));

	DPUTS(oldpm && oldpm->level > locallevel,
	      "BUG: old local parameter not deleted");
	if (oldpm && (oldpm->level == locallevel || !(flags & PM_LOCAL))) {
	    if (isset(POSIXBUILTINS) && (oldpm->node.flags & PM_READONLY)) {
		zerr("read-only variable: %s", name);
		return NULL;
	    }
	    if ((oldpm->node.flags & PM_RESTRICTED) && isset(RESTRICTED)) {
		zerr("%s: restricted", name);
		return NULL;
	    }
	    if (!(oldpm->node.flags & PM_UNSET) ||
		(oldpm->node.flags & PM_SPECIAL) ||
		/* POSIXBUILTINS horror: we need to retain 'export' flags */
		(isset(POSIXBUILTINS) && (oldpm->node.flags & PM_EXPORTED))) {
		if (oldpm->node.flags & PM_RO_BY_DESIGN) {
		    zerr("%s: can't change parameter attribute",
			 name);
		    return NULL;
		}
		oldpm->node.flags &= ~PM_UNSET;
		if ((oldpm->node.flags & PM_SPECIAL) && oldpm->ename) {
		    Param altpm =
			(Param) paramtab->getnode(paramtab, oldpm->ename);
		    if (altpm)
			altpm->node.flags &= ~PM_UNSET;
		}
		return NULL;
	    }

	    pm = oldpm;
	    pm->base = pm->width = 0;
	    oldpm = pm->old;
	} else {
	    queue_signals();
	    if (param_pool) {
		pm = param_pool;
		param_pool = (Param)pm->node.next;
		param_pool_count--;
		unqueue_signals();
		memset(pm, 0, sizeof *pm);
	    } else {
		unqueue_signals();
		pm = (Param) zshcalloc(sizeof *pm);
	    }
	    if ((pm->old = oldpm)) {
		/*
		 * needed to avoid freeing oldpm, but we do take it
		 * out of the environment when it's hidden.
		 */
		if (oldpm->env)
		    delenv(oldpm);
		paramtab->removenode(paramtab, name);
	    }
	    paramtab->addnode(paramtab, ztrdup(name), pm);
	}

	if (isset(ALLEXPORT) && !(flags & PM_HASHELEM))
	    flags |= PM_EXPORTED;
    } else {
	pm = (Param) hcalloc(sizeof *pm);
	pm->node.nam = nulstring;
    }
    pm->node.flags = flags & ~PM_LOCAL;

    if(!(pm->node.flags & PM_SPECIAL))
	assigngetset(pm);
    return pm;
}

/* Fast-path helpers for simple WC_TYPESET `local [-i|-a|-A]` statements.
 * Returns 0 to fall back to bin_typeset, 1 to create/shadow a new local at
 * locallevel, or 2 to update an existing plain local at locallevel in place. */
/**/
int
psh_fast_local_check(const char *name, int target_type, int has_val,
		     Param *oldpm_out)
{
    Param oldpm = (Param)gethashnode2(realparamtab, name);

    if (!oldpm) {
	*oldpm_out = NULL;
	return 1;
    }
    if (oldpm->level < locallevel) {
	if (oldpm->env ||
	    (oldpm->node.flags & (PM_SPECIAL | PM_TIED | PM_RESTRICTED |
				  PM_HIDE | PM_EXPORTED)))
	    return 0;
	*oldpm_out = oldpm;
	return 1;
    }
    if (oldpm->level == locallevel && has_val &&
	PM_TYPE(oldpm->node.flags) == target_type &&
	!oldpm->env &&
	!(oldpm->node.flags & (PM_SPECIAL | PM_TIED | PM_READONLY |
			       PM_RESTRICTED | PM_UNSET | PM_EXPORTED |
			       PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z |
			       PM_LOWER | PM_UPPER | PM_UNIQUE | PM_HIDE))) {
	*oldpm_out = oldpm;
	return 2;
    }
    return 0;
}

static inline Param
psh_fast_local_alloc(int flags)
{
    Param pm;

    queue_signals();
    if (param_pool) {
	pm = param_pool;
	param_pool = (Param)pm->node.next;
	param_pool_count--;
	unqueue_signals();
	memset(pm, 0, sizeof *pm);
    } else {
	unqueue_signals();
	pm = (Param)zshcalloc(sizeof *pm);
    }
    pm->node.flags = flags;
    pm->level = locallevel;
    return pm;
}

/**/
void
psh_fast_local_commit_scalar(const char *name, Param oldpm, int mode,
			     const char *val, int recheck)
{
    char *s = (val && *val) ? ztrdup(val) : NULL;

    if (recheck) {
	mode = psh_fast_local_check(name, PM_SCALAR, val != NULL, &oldpm);
	if (!mode) {
	    assignsparam((char *)name, s ? s : ztrdup(""), 0);
	    return;
	}
    }
    if (mode == 2) {
	strsetfn(oldpm, s);
	return;
    }
    {
	Param pm = psh_fast_local_alloc(PM_SCALAR);
	pm->gsu.s = &stdscalar_gsu;
	pm->u.str = s;
	pm->old = oldpm;
	queue_signals();
	(void)addhashnode2(realparamtab, ztrdup(name), pm);
	unqueue_signals();
    }
}

/**/
void
psh_fast_local_commit_scalar_len(const char *name, Param oldpm, int mode,
				 const char *val, size_t len, int has_val,
				 int recheck)
{
    char *s = NULL;

    if (has_val && val && len > 0) {
	s = (char *)zalloc(len + 1);
	memcpy(s, val, len);
	s[len] = '\0';
    }
    if (recheck) {
	mode = psh_fast_local_check(name, PM_SCALAR, has_val, &oldpm);
	if (!mode) {
	    assignsparam((char *)name, s ? s : ztrdup(""), 0);
	    return;
	}
    }
    if (mode == 2) {
	strsetfn(oldpm, s);
	return;
    }
    {
	Param pm = psh_fast_local_alloc(PM_SCALAR);
	pm->gsu.s = &stdscalar_gsu;
	pm->u.str = s;
	pm->old = oldpm;
	queue_signals();
	(void)addhashnode2(realparamtab, ztrdup(name), pm);
	unqueue_signals();
    }
}

/* Zero-copy resolver for simple wordcode words:
 *   1) Quoted plain literal: 'abc', "abc", "" (Snull/Dnull ... Snull/Dnull)
 *   2) Simple scalar/int/positional param: $v, "$v", ${v}, "${v}", $1..$9
 * When len_out != NULL, *len_out receives the exact byte length (the returned
 * pointer is NOT guaranteed NUL-terminated at *len_out for quoted literals).
 * When len_out == NULL (used for -n / -z emptiness checks), *val_out is
 * guaranteed to have (**val_out != '\0') iff non-empty without calling strlen. */
/* Bounded lazy-allocated PC-keyed inline cache for psh_peek_word_value_site().
 * Guarded by psh_eprog_gen (permanent Eprog lifetime), psh_param_struct_gen
 * (parameter topology), and locallevel. Zero static .bss when unused. */
#define PSH_WORD_IC_SIZE 1024

enum {
    PSH_WIC_EMPTY = 0,
    PSH_WIC_MISS  = 1,
    PSH_WIC_LIT   = 2,
    PSH_WIC_POS   = 3,
    PSH_WIC_PARAM = 4,
    PSH_WIC_POS_LEN   = 5,
    PSH_WIC_PARAM_LEN = 6,
    PSH_WIC_ELEM      = 7,
    PSH_WIC_HASH2     = 8
};

struct psh_word_ic_entry {
    Wordcode pc;
    unsigned long eprog_gen;
    unsigned long param_gen;
    Param pm;
    Param pm2;
    Param pm3;
    const char *ptr;
    unsigned int len;
    int tail_k;
    int local_lvl;
    unsigned char kind;
    unsigned char quoted;
    unsigned char flags; /* bit 0: has_def, bit 1: def_colon, bit 2: inline_lit, bit 3: width_m/idx_var */
    unsigned char pos_idx;
    char lit[28];
    char lit2[20];
    char lit3[20];
};

static struct psh_word_ic_entry *psh_word_ic;

#ifdef __GNUC__
__attribute__((cold, noinline))
#endif
static int
psh_word_ic_ensure(void)
{
    psh_word_ic = (struct psh_word_ic_entry *)
	calloc(PSH_WORD_IC_SIZE, sizeof(*psh_word_ic));
    return psh_word_ic != NULL;
}

static inline int
psh_peek_eval_pm(Param pm, int quoted, int has_def, int def_colon,
		 const char *def_start, size_t def_len, size_t tail_k,
		 int *quoted_out, const char **val_out, size_t *len_out,
		 char numbuf[32])
{
    if (!pm || (pm->node.flags & PM_UNSET)) {
	if (tail_k)
	    return 0;
	if (has_def) {
	    if (len_out) {
		*val_out = def_start;
		*len_out = def_len;
	    } else {
		*val_out = def_len ? "x" : "";
	    }
	    if (quoted_out)
		*quoted_out = quoted;
	    return 1;
	}
	if (unset(UNSET))
	    return 0;
	*val_out = "";
	if (len_out)
	    *len_out = 0;
	if (quoted_out)
	    *quoted_out = quoted;
	return 1;
    }
    if (pm->node.flags & (PM_SPECIAL | PM_TIED | PM_LEFT |
			  PM_RIGHT_B | PM_RIGHT_Z | PM_LOWER | PM_UPPER))
	return 0;
    if (tail_k) {
#ifndef ZSH_MEM
	if (!isset(KSHARRAYS) &&
	    PM_TYPE(pm->node.flags) == PM_SCALAR &&
	    pm->gsu.s == &stdscalar_gsu &&
	    (!isset(MULTIBYTE) || psh_ctype_is_utf8())) {
	    const char *s = pm->u.str;
	    if (!s || !*s) {
		*val_out = "";
		if (len_out)
		    *len_out = 0;
		if (quoted_out)
		    *quoted_out = quoted;
		return 1;
	    }
	    if (psh_scalar_caps) {
		struct psh_scalar_cap *sc;
		size_t slen = 0;
		int hit = 0;
		queue_signals();
		sc = &psh_scalar_caps[((uintptr_t)pm >> 4) &
				      (PSH_SCALAR_CAP_SIZE - 1)];
		if (sc->gen == psh_scalar_cap_gen && sc->pm == pm &&
		    sc->ptr == s && sc->ascii) {
		    slen = sc->len;
		    hit = 1;
		}
		unqueue_signals();
		if (hit) {
		    size_t take = (slen <= tail_k) ? slen : tail_k;
		    *val_out = s + (slen - take);
		    if (len_out)
			*len_out = take;
		    if (quoted_out)
			*quoted_out = quoted;
		    return 1;
		}
	    }
	}
#endif
	return 0;
    }
    if (PM_TYPE(pm->node.flags) == PM_SCALAR &&
	pm->gsu.s == &stdscalar_gsu) {
	const char *s = pm->u.str ? pm->u.str : "";
	if (def_colon && !*s) {
	    if (len_out) {
		*val_out = def_start;
		*len_out = def_len;
	    } else {
		*val_out = def_len ? "x" : "";
	    }
	} else {
	    *val_out = s;
	    if (len_out) {
#ifndef ZSH_MEM
		if (psh_scalar_caps && pm->u.str) {
		    struct psh_scalar_cap *sc;
		    size_t slen = 0;
		    int hit = 0;
		    queue_signals();
		    sc = &psh_scalar_caps[((uintptr_t)pm >> 4) &
					  (PSH_SCALAR_CAP_SIZE - 1)];
		    if (sc->gen == psh_scalar_cap_gen && sc->pm == pm &&
			sc->ptr == s) {
			slen = sc->len;
			hit = 1;
		    }
		    unqueue_signals();
		    *len_out = hit ? slen : strlen(s);
		} else
#endif
		    *len_out = strlen(s);
	    }
	}
	if (quoted_out)
	    *quoted_out = quoted;
	return 1;
    }
    if (PM_TYPE(pm->node.flags) == PM_INTEGER &&
	pm->gsu.i == &stdinteger_gsu && !pm->base && !pm->width &&
	!isset(OCTALZEROES)) {
	if (!len_out) {
	    *val_out = "1";
	    if (quoted_out)
		*quoted_out = quoted;
	    return 1;
	}
	if (numbuf) {
	    zlong v = pm->u.val;
	    zulong uv;
	    int neg = 0;
	    char *q = numbuf + 31;
	    *q = '\0';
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
	    *val_out = q;
	    *len_out = (size_t)((numbuf + 31) - q);
	    if (quoted_out)
		*quoted_out = quoted;
	    return 1;
	}
    }
    return 0;
}

static inline int
psh_peek_fmt_zlong(zlong v, int quoted, int *quoted_out,
		   const char **val_out, size_t *len_out, char numbuf[32])
{
    if (quoted_out)
	*quoted_out = quoted;
    if (!len_out) {
	*val_out = "1";
	return 1;
    }
    if (!numbuf)
	return 0;
    {
	char *q = numbuf + 31;
	zulong uv = (v < 0) ? (zulong)0 - (zulong)v : (zulong)v;
	*q = '\0';
	do {
	    *--q = (char)('0' + (uv % 10));
	    uv /= 10;
	} while (uv);
	if (v < 0)
	    *--q = '-';
	*val_out = q;
	*len_out = (size_t)((numbuf + 31) - q);
	return 1;
    }
}

static inline int
psh_peek_eval_idx_pm(Param ipm, zlong *out)
{
    if (!ipm || (ipm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL)))
	return 0;
    if (PM_TYPE(ipm->node.flags) == PM_INTEGER && ipm->gsu.i == &stdinteger_gsu) {
	*out = ipm->u.val;
	return 1;
    }
    if (PM_TYPE(ipm->node.flags) == PM_SCALAR && ipm->gsu.s == &stdscalar_gsu) {
	const char *sv = ipm->u.str;
	if (!sv || !*sv) { *out = 0; return 1; }
	{
	    const unsigned char *q = (const unsigned char *)sv;
	    zlong iv = 0;
	    int neg = 0, dig = 0;
	    if (*q == '-') { neg = 1; q++; }
	    else if (*q == '+') q++;
	    while ((unsigned char)(*q - '0') <= 9U && dig < 12) {
		iv = iv * 10 + (zlong)(*q - '0');
		q++; dig++;
	    }
	    if (*q == '\0' && dig > 0) {
		*out = neg ? -iv : iv;
		return 1;
	    }
	}
    }
    return 0;
}

static inline int
psh_peek_append_key_pm(Param kpm, char *dst, size_t cap, size_t *pos_io)
{
    size_t pos = *pos_io;
    if (!kpm || (kpm->node.flags & PM_UNSET)) {
	if (unset(UNSET))
	    return 0;
	return 1;
    }
    if (kpm->node.flags & (PM_AUTOLOAD|PM_SPECIAL|PM_TIED|
			   PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|PM_LOWER|PM_UPPER))
	return 0;
    if (PM_TYPE(kpm->node.flags) == PM_INTEGER &&
	kpm->gsu.i == &stdinteger_gsu && !kpm->base && !kpm->width) {
	char tmp[24], *q = tmp + 23;
	zlong v = kpm->u.val;
	zulong uv = (v < 0) ? (zulong)0 - (zulong)v : (zulong)v;
	size_t n;
	do { *--q = (char)('0' + (uv % 10)); uv /= 10; } while (uv);
	if (v < 0) *--q = '-';
	n = (size_t)((tmp + 23) - q);
	if (pos + n >= cap)
	    return 0;
	memcpy(dst + pos, q, n);
	*pos_io = pos + n;
	return 1;
    }
    if (PM_TYPE(kpm->node.flags) == PM_SCALAR && kpm->gsu.s == &stdscalar_gsu) {
	const char *sv = kpm->u.str;
	size_t n = sv ? strlen(sv) : 0;
	if (pos + n >= cap)
	    return 0;
	if (n)
	    memcpy(dst + pos, sv, n);
	*pos_io = pos + n;
	return 1;
    }
    return 0;
}

static inline int
psh_peek_eval_hash2(Param pm, Param k1pm, Param k2pm, int sep_ch, int has_k2,
		    int quoted, int has_def, int def_colon,
		    const char *def_start, size_t def_len,
		    int *quoted_out, const char **val_out, size_t *len_out)
{
    char keybuf[96];
    size_t klen = 0;
    Param epm = NULL;

    if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL|
				  PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
				  PM_LOWER|PM_UPPER)) ||
	PM_TYPE(pm->node.flags) != PM_HASHED || pm->gsu.h != &stdhash_gsu)
	return 0;
    if (pm->u.hash &&
	(pm->u.hash->getnode != realparamtab->getnode ||
	 pm->u.hash->hash != hasher || pm->u.hash->cmpnodes != strcmp))
	return 0;
    if (!psh_peek_append_key_pm(k1pm, keybuf, sizeof(keybuf), &klen))
	return 0;
    if (sep_ch) {
	if (klen + 1 >= sizeof(keybuf))
	    return 0;
	keybuf[klen++] = (char)sep_ch;
    }
    if (has_k2 && !psh_peek_append_key_pm(k2pm, keybuf, sizeof(keybuf), &klen))
	return 0;
    keybuf[klen] = '\0';
    if (pm->u.hash)
	epm = (Param)gethashnode2(pm->u.hash, keybuf);
    if (!epm || (epm->node.flags & PM_UNSET)) {
	if (has_def) {
	    if (quoted_out) *quoted_out = quoted;
	    if (len_out) { *val_out = def_start; *len_out = def_len; }
	    else *val_out = def_len ? "x" : "";
	    return 1;
	}
	if (unset(UNSET))
	    return 0;
	if (quoted_out) *quoted_out = quoted;
	*val_out = "";
	if (len_out) *len_out = 0;
	return 1;
    }
    if (PM_TYPE(epm->node.flags) != PM_SCALAR || epm->gsu.s != &stdscalar_gsu ||
	(epm->node.flags & (PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|PM_LOWER|PM_UPPER)))
	return 0;
    {
	const char *sv = epm->u.str ? epm->u.str : "";
	if (has_def && def_colon && !*sv) {
	    if (quoted_out) *quoted_out = quoted;
	    if (len_out) { *val_out = def_start; *len_out = def_len; }
	    else *val_out = def_len ? "x" : "";
	    return 1;
	}
	if (quoted_out) *quoted_out = quoted;
	*val_out = sv;
	if (len_out) *len_out = strlen(sv);
	return 1;
    }
}

/**/
int
psh_peek_word_value_site(Wordcode site_pc, const char *raw, int *quoted_out,
			 const char **val_out, size_t *len_out, char numbuf[32])
{
    struct psh_word_ic_entry *ic = NULL;
    const char *p = raw;
    int quoted = 0, braced = 0;

    if (!p)
	return 0;

    if (site_pc && (psh_word_ic || psh_word_ic_ensure())) {
	size_t slot = (((uintptr_t)site_pc >> 2) ^
		       ((uintptr_t)site_pc >> 12)) & (PSH_WORD_IC_SIZE - 1);
	ic = &psh_word_ic[slot];
	if (ic->pc == site_pc && ic->eprog_gen == psh_eprog_gen) {
	    switch (ic->kind) {
	    case PSH_WIC_MISS:
		return 0;
	    case PSH_WIC_LIT:
		if (quoted_out)
		    *quoted_out = ic->quoted;
		if (len_out) {
		    *val_out = (ic->flags & 4) ? ic->lit : ic->ptr;
		    *len_out = ic->len;
		} else {
		    *val_out = ic->len ? "x" : "";
		}
		return 1;
	    case PSH_WIC_POS: {
		int idx = ic->pos_idx;
		char **pp = pparams;
		while (idx > 0 && pp && *pp) {
		    pp++;
		    idx--;
		}
		if (pp && *pp && (!(ic->flags & 2) || **pp != '\0')) {
		    *val_out = *pp;
		    if (len_out)
			*len_out = strlen(*pp);
		} else if (ic->flags & 1) {
		    if (len_out) {
			*val_out = ic->ptr;
			*len_out = ic->len;
		    } else {
			*val_out = ic->len ? "x" : "";
		    }
		} else {
		    if (unset(UNSET))
			return 0;
		    *val_out = "";
		    if (len_out)
			*len_out = 0;
		}
		if (quoted_out)
		    *quoted_out = ic->quoted;
		return 1;
	    }
	    case PSH_WIC_POS_LEN: {
		int idx = ic->pos_idx;
		char **pp = pparams;
		char *sv;
		zlong cnt;
		while (idx > 0 && pp && *pp) {
		    pp++;
		    idx--;
		}
		if (!pp || !*pp) {
		    if (unset(UNSET))
			return 0;
		    cnt = 0;
		} else {
		    sv = *pp;
		    if (!*sv)
			cnt = 0;
		    else if (!isset(MULTIBYTE))
			cnt = (zlong)ztrlen(sv);
		    else
			cnt = (zlong)mb_metastrlenend(sv, (ic->flags & 8) ? 1 : 0, NULL);
		}
		return psh_peek_fmt_zlong(cnt, ic->quoted, quoted_out,
					  val_out, len_out, numbuf);
	    }
	    case PSH_WIC_PARAM_LEN: {
		Param pm;
		zlong cnt;
		if (paramtab != realparamtab)
		    return 0;
		if (ic->param_gen == psh_param_struct_gen &&
		    ic->local_lvl == locallevel) {
		    pm = ic->pm;
		} else {
		    pm = (Param)gethashnode2(realparamtab, ic->lit);
		    ic->pm = pm;
		    ic->param_gen = psh_param_struct_gen;
		    ic->local_lvl = locallevel;
		}
		if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL|
					      PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
					      PM_LOWER|PM_UPPER)))
		    return 0;
		if (ic->flags & 8) {
		    char *sv;
		    if (PM_TYPE(pm->node.flags) != PM_SCALAR ||
			pm->gsu.s != &stdscalar_gsu)
			return 0;
		    sv = pm->u.str;
		    cnt = (!sv || !*sv) ? 0 : (zlong)mb_metastrlenend(sv, 1, NULL);
		} else if (!psh_fast_param_len(pm, &cnt)) {
		    return 0;
		}
		return psh_peek_fmt_zlong(cnt, ic->quoted, quoted_out,
					  val_out, len_out, numbuf);
	    }
	    case PSH_WIC_ELEM: {
		Param pm, ipm = NULL;
		zlong idx;
		const char *ev = NULL;
		size_t elen = 0;
		if (paramtab != realparamtab || isset(KSHARRAYS))
		    return 0;
		if (ic->param_gen == psh_param_struct_gen &&
		    ic->local_lvl == locallevel) {
		    pm = ic->pm;
		    ipm = ic->pm2;
		} else {
		    pm = (Param)gethashnode2(realparamtab, ic->lit);
		    ipm = (ic->flags & 8) ?
			(Param)gethashnode2(realparamtab, ic->lit2) : NULL;
		    ic->pm = pm;
		    ic->pm2 = ipm;
		    ic->param_gen = psh_param_struct_gen;
		    ic->local_lvl = locallevel;
		}
		if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL|
					      PM_TIED|PM_LEFT|PM_RIGHT_B|
					      PM_RIGHT_Z|PM_LOWER|PM_UPPER)))
		    return 0;
		if (ic->flags & 8) {
		    if (!psh_peek_eval_idx_pm(ipm, &idx))
			return 0;
		} else {
		    idx = (zlong)ic->tail_k;
		}
		if (!psh_fast_param_elem(pm, idx, &ev, &elen))
		    return 0;
		if (quoted_out)
		    *quoted_out = ic->quoted;
		if (len_out) {
		    *val_out = ev;
		    *len_out = elen;
		} else {
		    *val_out = elen ? "x" : "";
		}
		return 1;
	    }
	    case PSH_WIC_HASH2: {
		Param pm, k1pm, k2pm = NULL;
		if (paramtab != realparamtab)
		    return 0;
		if (ic->param_gen == psh_param_struct_gen &&
		    ic->local_lvl == locallevel) {
		    pm = ic->pm;
		    k1pm = ic->pm2;
		    k2pm = ic->pm3;
		} else {
		    pm = (Param)gethashnode2(realparamtab, ic->lit);
		    k1pm = (Param)gethashnode2(realparamtab, ic->lit2);
		    k2pm = (ic->flags & 8) ?
			(Param)gethashnode2(realparamtab, ic->lit3) : NULL;
		    ic->pm = pm;
		    ic->pm2 = k1pm;
		    ic->pm3 = k2pm;
		    ic->param_gen = psh_param_struct_gen;
		    ic->local_lvl = locallevel;
		}
		return psh_peek_eval_hash2(pm, k1pm, k2pm, ic->tail_k,
					   (ic->flags & 8) != 0,
					   ic->quoted, ic->flags & 1,
					   ic->flags & 2, ic->ptr, ic->len,
					   quoted_out, val_out, len_out);
	    }
	    case PSH_WIC_PARAM: {
		Param pm;
		if (paramtab != realparamtab)
		    return 0;
		if (ic->param_gen == psh_param_struct_gen &&
		    ic->local_lvl == locallevel) {
		    pm = ic->pm;
		} else {
		    pm = (Param)gethashnode2(realparamtab, ic->lit);
		    ic->pm = pm;
		    ic->param_gen = psh_param_struct_gen;
		    ic->local_lvl = locallevel;
		}
		return psh_peek_eval_pm(pm, ic->quoted,
					ic->flags & 1, ic->flags & 2,
					ic->ptr, ic->len, (size_t)ic->tail_k,
					quoted_out, val_out, len_out, numbuf);
	    }
	    default:
		break;
	    }
	}
    }

    if (*p == Snull || (*p == Dnull && p[1] != Qstring)) {
	char q = *p++;
	const char *start = p;
	while (*p != q) {
	    if (!*p)
		goto cache_miss;
	    if (*p == Meta) {
		if (!p[1])
		    goto cache_miss;
		p += 2;
		continue;
	    }
	    if (itok(*p))
		goto cache_miss;
	    p++;
	}
	if (p[1] != '\0')
	    goto cache_miss;
	{
	    size_t l = (size_t)(p - start);
	    if (ic) {
		ic->pc = site_pc;
		ic->eprog_gen = psh_eprog_gen;
		ic->kind = PSH_WIC_LIT;
		ic->quoted = 1;
		ic->len = (unsigned int)l;
		if (l <= sizeof(ic->lit)) {
		    if (l)
			memcpy(ic->lit, start, l);
		    ic->ptr = NULL;
		    ic->flags = 4;
		} else {
		    ic->ptr = start;
		    ic->flags = 0;
		}
	    }
	    if (quoted_out)
		*quoted_out = 1;
	    if (len_out) {
		*val_out = start;
		*len_out = l;
	    } else {
		*val_out = (l == 0) ? "" : "x";
	    }
	    return 1;
	}
    }

    /* ANSI-C quoted literal $'...' (e.g. $'\e[201~', $'\n', $'\r', $'\t') */
    if (*p == String && p[1] == Snull && numbuf) {
	const char *s = p + 2;
	char *out = numbuf;
	char *lim = numbuf + 28;
	while (*s != Snull) {
	    unsigned char c = (unsigned char)*s;
	    if (!c || out >= lim)
		goto cache_miss;
	    if (c == '\\') {
		unsigned char esc = (unsigned char)s[1];
		unsigned char b;
		if (!esc)
		    goto cache_miss;
		s += 2;
		switch (esc) {
		case 'e': case 'E': b = 0x1b; break;
		case 'n': b = '\n'; break;
		case 'r': b = '\r'; break;
		case 't': b = '\t'; break;
		case 'a': b = '\a'; break;
		case 'b': b = '\b'; break;
		case 'f': b = '\f'; break;
		case 'v': b = '\v'; break;
		case '\\': b = '\\'; break;
		case '\'': b = '\''; break;
		case '"': b = '"'; break;
		case 'x': {
		    unsigned val = 0;
		    int nd = 0;
		    while (nd < 2) {
			unsigned char hc = (unsigned char)*s;
			if (hc >= '0' && hc <= '9')
			    val = (val << 4) | (unsigned)(hc - '0');
			else if (hc >= 'a' && hc <= 'f')
			    val = (val << 4) | (unsigned)(hc - 'a' + 10);
			else if (hc >= 'A' && hc <= 'F')
			    val = (val << 4) | (unsigned)(hc - 'A' + 10);
			else
			    break;
			s++;
			nd++;
		    }
		    if (!nd)
			goto cache_miss;
		    b = (unsigned char)val;
		    break;
		}
		default:
		    goto cache_miss;
		}
		if (imeta(b)) {
		    if (out + 2 > lim)
			goto cache_miss;
		    *out++ = Meta;
		    *out++ = (char)(b ^ 32);
		} else {
		    *out++ = (char)b;
		}
		continue;
	    }
	    if (c > 0x7f)
		goto cache_miss;
	    *out++ = (char)c;
	    s++;
	}
	if (s[1] != '\0')
	    goto cache_miss;
	*out = '\0';
	{
	    size_t l = (size_t)(out - numbuf);
	    if (ic && l <= sizeof(ic->lit)) {
		ic->pc = site_pc;
		ic->eprog_gen = psh_eprog_gen;
		ic->kind = PSH_WIC_LIT;
		ic->quoted = 1;
		ic->len = (unsigned int)l;
		if (l)
		    memcpy(ic->lit, numbuf, l);
		ic->ptr = NULL;
		ic->flags = 4;
	    }
	    if (quoted_out)
		*quoted_out = 1;
	    if (len_out) {
		*val_out = numbuf;
		*len_out = l;
	    } else {
		*val_out = (l == 0) ? "" : "x";
	    }
	    return 1;
	}
    }

    if (*p == Dnull && p[1] == Qstring) {
	quoted = 1;
	p += 2;
    } else if (*p == String) {
	p += 1;
    } else {
	goto cache_miss;
    }

    if (*p == Inbrace) {
	braced = 1;
	p++;
    }

    /* Length / display-width expansions: ${#1}..${#9}, ${#var}, ${(m)#var} */
    if (braced) {
	const char *lp = p;
	int width_m = 0;
	if ((*lp == '(' || *lp == Inpar) && lp[1] == 'm' &&
	    (lp[2] == ')' || lp[2] == Outpar)) {
	    width_m = 1;
	    lp += 3;
	}
	if (*lp == Pound || *lp == '#') {
	    lp++;
	    if (*lp >= '1' && *lp <= '9' && lp[1] == Outbrace) {
		const char *end = lp + 2;
		if (quoted) {
		    if (*end != Dnull)
			goto cache_miss;
		    end++;
		}
		if (*end != '\0')
		    goto cache_miss;
		{
		    int idx = *lp - '1';
		    char **pp = pparams;
		    char *sv;
		    zlong cnt;
		    if (ic) {
			ic->pc = site_pc;
			ic->eprog_gen = psh_eprog_gen;
			ic->kind = PSH_WIC_POS_LEN;
			ic->quoted = (unsigned char)quoted;
			ic->pos_idx = (unsigned char)idx;
			ic->flags = width_m ? 8 : 0;
		    }
		    while (idx > 0 && pp && *pp) { pp++; idx--; }
		    if (!pp || !*pp) {
			if (unset(UNSET))
			    return 0;
			cnt = 0;
		    } else {
			sv = *pp;
			if (!*sv)
			    cnt = 0;
			else if (!isset(MULTIBYTE))
			    cnt = (zlong)ztrlen(sv);
			else
			    cnt = (zlong)mb_metastrlenend(sv, width_m, NULL);
		    }
		    return psh_peek_fmt_zlong(cnt, quoted, quoted_out,
					      val_out, len_out, numbuf);
		}
	    }
	    if ((unsigned char)*lp <= 0x7f &&
		(typtab[(unsigned char)*lp] & IIDENT) && !idigit(*lp)) {
		char nbuf[28];
		size_t nl = 0;
		while ((unsigned char)*lp <= 0x7f &&
		       (typtab[(unsigned char)*lp] & IIDENT)) {
		    if (nl >= sizeof(nbuf) - 1)
			goto cache_miss;
		    nbuf[nl++] = *lp++;
		}
		if (*lp == Outbrace) {
		    const char *end = lp + 1;
		    if (quoted) {
			if (*end != Dnull)
			    goto cache_miss;
			end++;
		    }
		    if (*end != '\0')
			goto cache_miss;
		    if (paramtab != realparamtab)
			return 0;
		    nbuf[nl] = '\0';
		    {
			Param pm = (Param)gethashnode2(realparamtab, nbuf);
			zlong cnt;
			if (ic) {
			    ic->pc = site_pc;
			    ic->eprog_gen = psh_eprog_gen;
			    ic->param_gen = psh_param_struct_gen;
			    ic->local_lvl = locallevel;
			    ic->pm = pm;
			    ic->kind = PSH_WIC_PARAM_LEN;
			    ic->quoted = (unsigned char)quoted;
			    ic->flags = width_m ? 8 : 0;
			    memcpy(ic->lit, nbuf, nl + 1);
			}
			if (!pm || (pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL|
						      PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
						      PM_LOWER|PM_UPPER)))
			    return 0;
			if (width_m) {
			    char *sv;
			    if (PM_TYPE(pm->node.flags) != PM_SCALAR ||
				pm->gsu.s != &stdscalar_gsu)
				return 0;
			    sv = pm->u.str;
			    cnt = (!sv || !*sv) ? 0 :
				(zlong)mb_metastrlenend(sv, 1, NULL);
			} else if (!psh_fast_param_len(pm, &cnt)) {
			    return 0;
			}
			return psh_peek_fmt_zlong(cnt, quoted, quoted_out,
						  val_out, len_out, numbuf);
		    }
		}
	    }
	    goto cache_miss;
	}
    }

    /* Positional parameter $1..$9, ${1}..${9}, ${1:-def}, ${1-def} */
    if (*p >= '1' && *p <= '9') {
	int idx = *p - '1';
	const char *end = p + 1;
	const char *def_start = NULL;
	size_t def_len = 0;
	int has_def = 0, def_colon = 0;
	char **pp;

	if (braced) {
	    if (*end == ':' && (end[1] == '-' || end[1] == Dash)) {
		has_def = 1;
		def_colon = 1;
		end += 2;
	    } else if (*end == '-' || *end == Dash) {
		has_def = 1;
		end += 1;
	    }
	    if (has_def) {
		def_start = end;
		while (*end != Outbrace) {
		    if (!*end || *end == Meta || itok(*end))
			goto cache_miss;
		    end++;
		}
		def_len = (size_t)(end - def_start);
	    }
	    if (*end != Outbrace)
		goto cache_miss;
	    end++;
	}
	if (quoted) {
	    if (*end != Dnull)
		goto cache_miss;
	    end++;
	}
	if (*end != '\0')
	    goto cache_miss;
	if (ic) {
	    ic->pc = site_pc;
	    ic->eprog_gen = psh_eprog_gen;
	    ic->kind = PSH_WIC_POS;
	    ic->quoted = (unsigned char)quoted;
	    ic->pos_idx = (unsigned char)idx;
	    ic->flags = (unsigned char)((has_def ? 1 : 0) | (def_colon ? 2 : 0));
	    ic->ptr = def_start;
	    ic->len = (unsigned int)def_len;
	}
	pp = pparams;
	while (idx > 0 && pp && *pp) {
	    pp++;
	    idx--;
	}
	if (pp && *pp && (!def_colon || **pp != '\0')) {
	    *val_out = *pp;
	    if (len_out)
		*len_out = strlen(*pp);
	} else if (has_def) {
	    if (len_out) {
		*val_out = def_start;
		*len_out = def_len;
	    } else {
		*val_out = def_len ? "x" : "";
	    }
	} else {
	    if (unset(UNSET))
		return 0;
	    *val_out = "";
	    if (len_out)
		*len_out = 0;
	}
	if (quoted_out)
	    *quoted_out = quoted;
	return 1;
    }

    /* Plain ASCII parameter name [A-Za-z_][A-Za-z0-9_]*, optional :-def/-def,
     * or trailing ASCII scalar slice [-K,-1]. */
    {
	char namebuf[64];
	int nlen = 0;
	unsigned char c = (unsigned char)*p;
	const char *def_start = NULL;
	size_t def_len = 0;
	int has_def = 0, def_colon = 0;
	size_t tail_k = 0;
	Param pm;

	if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'))
	    goto cache_miss;
	namebuf[nlen++] = (char)c;
	p++;
	while ((c = (unsigned char)*p) &&
	       ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		(c >= '0' && c <= '9') || c == '_')) {
	    if (nlen >= 63)
		goto cache_miss;
	    namebuf[nlen++] = (char)c;
	    p++;
	}
	namebuf[nlen] = '\0';
	/* Indexed/scalar single element $var[idx] / ${var[idx]} / "${var[idx]}"
	 * or 1-2 var assoc lookup ${map[$k]-def} / $map[$x,$y] */
	if (*p == '[' || *p == Inbrack) {
	    char close_br = (*p == Inbrack) ? Outbrack : ']';
	    const char *sp = p + 1;

	    /* Case 1: composite assoc key [$x,$y] or [$k] */
	    if (*sp == String || *sp == Qstring || *sp == '$') {
		char k1[20], k2[20];
		size_t k1l = 0, k2l = 0;
		int sep_ch = 0, has_k2 = 0;
		const char *kp = sp + 1;
		int kbr = (*kp == Inbrace || *kp == '{');
		if (kbr) kp++;
		if ((unsigned char)*kp <= 0x7f &&
		    (typtab[(unsigned char)*kp] & IIDENT) && !idigit(*kp)) {
		    while ((unsigned char)*kp <= 0x7f &&
			   (typtab[(unsigned char)*kp] & IIDENT)) {
			if (k1l >= sizeof(k1) - 1) { k1l = 0; break; }
			k1[k1l++] = *kp++;
		    }
		}
		if (k1l > 0) {
		    if (kbr) {
			if (*kp != Outbrace && *kp != '}') k1l = 0;
			else kp++;
		    }
		}
		if (k1l > 0 && *kp != close_br) {
		    unsigned char sc = (unsigned char)*kp;
		    if (sc == (unsigned char)Comma) { sep_ch = ','; kp++; }
		    else if (sc == (unsigned char)Dash) { sep_ch = '-'; kp++; }
		    else if (sc >= 0x20 && sc <= 0x7e && !itok((char)sc)) {
			sep_ch = (int)sc;
			kp++;
		    } else {
			k1l = 0;
		    }
		    if (k1l > 0 && (*kp == String || *kp == Qstring || *kp == '$')) {
			int kbr2;
			kp++;
			kbr2 = (*kp == Inbrace || *kp == '{');
			if (kbr2) kp++;
			if ((unsigned char)*kp <= 0x7f &&
			    (typtab[(unsigned char)*kp] & IIDENT) && !idigit(*kp)) {
			    while ((unsigned char)*kp <= 0x7f &&
				   (typtab[(unsigned char)*kp] & IIDENT)) {
				if (k2l >= sizeof(k2) - 1) { k2l = 0; break; }
				k2[k2l++] = *kp++;
			    }
			}
			if (k2l > 0 && kbr2) {
			    if (*kp != Outbrace && *kp != '}') k2l = 0;
			    else kp++;
			}
			if (k2l > 0) has_k2 = 1;
			else k1l = 0;
		    }
		}
		if (k1l > 0 && *kp == close_br) {
		    const char *ap = kp + 1;
		    int h_def = 0, h_col = 0;
		    const char *hd_s = NULL;
		    size_t hd_l = 0;
		    int tail_ok = 1;
		    if (braced) {
			if (*ap == ':' && (ap[1] == '-' || ap[1] == Dash)) {
			    h_def = 1; h_col = 1; ap += 2;
			} else if (*ap == '-' || *ap == Dash) {
			    h_def = 1; ap += 1;
			}
			if (h_def) {
			    hd_s = ap;
			    while (*ap != Outbrace) {
				if (!*ap || *ap == Meta || itok(*ap)) {
				    tail_ok = 0; break;
				}
				ap++;
			    }
			    hd_l = (size_t)(ap - hd_s);
			}
			if (!tail_ok || *ap != Outbrace)
			    tail_ok = 0;
			else
			    ap++;
		    }
		    if (tail_ok && quoted) {
			if (*ap != Dnull) tail_ok = 0;
			else ap++;
		    }
		    if (tail_ok && *ap == '\0' && paramtab == realparamtab) {
			Param hpm, k1pm, k2pm = NULL;
			k1[k1l] = '\0';
			k2[k2l] = '\0';
			hpm = (Param)gethashnode2(realparamtab, namebuf);
			k1pm = (Param)gethashnode2(realparamtab, k1);
			if (has_k2)
			    k2pm = (Param)gethashnode2(realparamtab, k2);
			if (ic && nlen < (int)sizeof(ic->lit)) {
			    ic->pc = site_pc;
			    ic->eprog_gen = psh_eprog_gen;
			    ic->param_gen = psh_param_struct_gen;
			    ic->local_lvl = locallevel;
			    ic->pm = hpm;
			    ic->pm2 = k1pm;
			    ic->pm3 = k2pm;
			    ic->kind = PSH_WIC_HASH2;
			    ic->quoted = (unsigned char)quoted;
			    ic->flags = (unsigned char)((h_def ? 1 : 0) |
							(h_col ? 2 : 0) |
							(has_k2 ? 8 : 0));
			    ic->ptr = hd_s;
			    ic->len = (unsigned int)hd_l;
			    ic->tail_k = sep_ch;
			    memcpy(ic->lit, namebuf, (size_t)nlen + 1);
			    memcpy(ic->lit2, k1, k1l + 1);
			    if (has_k2)
				memcpy(ic->lit3, k2, k2l + 1);
			}
			return psh_peek_eval_hash2(hpm, k1pm, k2pm, sep_ch,
						   has_k2, quoted, h_def, h_col,
						   hd_s, hd_l, quoted_out,
						   val_out, len_out);
		    }
		}
	    }

	    /* Case 2: single element $arr[idx] / $str[i] where idx is plain
	     * non-zero int literal or plain ASCII ident variable. */
	    if (!isset(KSHARRAYS) && paramtab == realparamtab) {
		int idx_is_var = 0;
		zlong lit_idx = 0;
		char ivar[20];
		size_t ivlen = 0;
		const char *ep = sp;
		int idx_ok = 0;

		if (*ep == '-' || *ep == Dash ||
		    (unsigned char)(*ep - '0') <= 9U) {
		    int neg = 0, dig = 0;
		    if (*ep == '-' || *ep == Dash) { neg = 1; ep++; }
		    while ((unsigned char)(*ep - '0') <= 9U && dig < 9) {
			lit_idx = lit_idx * 10 + (*ep - '0');
			ep++; dig++;
		    }
		    if (dig > 0 && *ep == close_br && lit_idx > 0) {
			if (neg) lit_idx = -lit_idx;
			idx_ok = 1;
		    }
		} else if ((unsigned char)*ep <= 0x7f &&
			   (typtab[(unsigned char)*ep] & IIDENT) && !idigit(*ep)) {
		    while ((unsigned char)*ep <= 0x7f &&
			   (typtab[(unsigned char)*ep] & IIDENT)) {
			if (ivlen >= sizeof(ivar) - 1) { ivlen = 0; break; }
			ivar[ivlen++] = *ep++;
		    }
		    if (ivlen > 0 && *ep == close_br) {
			ivar[ivlen] = '\0';
			idx_is_var = 1;
			idx_ok = 1;
		    }
		}
		if (idx_ok) {
		    const char *ap = ep + 1;
		    int tail_ok = 1;
		    if (braced) {
			if (*ap != Outbrace) tail_ok = 0;
			else ap++;
		    }
		    if (tail_ok && quoted) {
			if (*ap != Dnull) tail_ok = 0;
			else ap++;
		    }
		    if (tail_ok && *ap == '\0') {
			Param epm = (Param)gethashnode2(realparamtab, namebuf);
			Param ipm = idx_is_var ?
			    (Param)gethashnode2(realparamtab, ivar) : NULL;
			zlong idx_val = lit_idx;
			const char *ev = NULL;
			size_t elen = 0;

			if (epm && !(epm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL|
							PM_TIED|PM_LEFT|PM_RIGHT_B|
							PM_RIGHT_Z|PM_LOWER|PM_UPPER)) &&
			    (PM_TYPE(epm->node.flags) == PM_ARRAY ||
			     PM_TYPE(epm->node.flags) == PM_SCALAR)) {
			    if (ic && nlen < (int)sizeof(ic->lit)) {
				ic->pc = site_pc;
				ic->eprog_gen = psh_eprog_gen;
				ic->param_gen = psh_param_struct_gen;
				ic->local_lvl = locallevel;
				ic->pm = epm;
				ic->pm2 = ipm;
				ic->kind = PSH_WIC_ELEM;
				ic->quoted = (unsigned char)quoted;
				ic->flags = idx_is_var ? 8 : 0;
				ic->tail_k = (int)lit_idx;
				memcpy(ic->lit, namebuf, (size_t)nlen + 1);
				if (idx_is_var)
				    memcpy(ic->lit2, ivar, ivlen + 1);
			    }
			    if (idx_is_var && !psh_peek_eval_idx_pm(ipm, &idx_val))
				return 0;
			    if (!psh_fast_param_elem(epm, idx_val, &ev, &elen))
				return 0;
			    if (quoted_out) *quoted_out = quoted;
			    if (len_out) { *val_out = ev; *len_out = elen; }
			    else *val_out = elen ? "x" : "";
			    return 1;
			}
		    }
		}
	    }
	}
	if (braced) {
	    if (*p == ':' && (p[1] == '-' || p[1] == Dash)) {
		has_def = 1;
		def_colon = 1;
		p += 2;
	    } else if (*p == '-' || *p == Dash) {
		has_def = 1;
		p += 1;
	    } else if (*p == '[' || *p == Inbrack) {
		const char *sp = p + 1;
		size_t k = 0;
		if (*sp != '-' && *sp != Dash)
		    goto cache_miss;
		sp++;
		if ((unsigned char)(*sp - '1') > 8U)
		    goto cache_miss;
		while ((unsigned char)(*sp - '0') <= 9U && k < 1000000) {
		    k = k * 10 + (size_t)(*sp - '0');
		    sp++;
		}
		if ((*sp != ',' && *sp != Comma))
		    goto cache_miss;
		sp++;
		if (*sp != '-' && *sp != Dash)
		    goto cache_miss;
		sp++;
		if (*sp != '1')
		    goto cache_miss;
		sp++;
		if (*sp != ']' && *sp != Outbrack)
		    goto cache_miss;
		tail_k = k;
		p = sp + 1;
	    }
	    if (has_def) {
		def_start = p;
		while (*p != Outbrace) {
		    if (!*p || *p == Meta || itok(*p))
			goto cache_miss;
		    p++;
		}
		def_len = (size_t)(p - def_start);
	    }
	    if (*p != Outbrace)
		goto cache_miss;
	    p++;
	}
	if (quoted) {
	    if (*p != Dnull)
		goto cache_miss;
	    p++;
	}
	if (*p != '\0')
	    goto cache_miss;
	if (paramtab != realparamtab)
	    return 0;

	pm = (Param)gethashnode2(realparamtab, namebuf);
	if (ic && nlen < (int)sizeof(ic->lit)) {
	    ic->pc = site_pc;
	    ic->eprog_gen = psh_eprog_gen;
	    ic->param_gen = psh_param_struct_gen;
	    ic->local_lvl = locallevel;
	    ic->pm = pm;
	    ic->kind = PSH_WIC_PARAM;
	    ic->quoted = (unsigned char)quoted;
	    ic->flags = (unsigned char)((has_def ? 1 : 0) | (def_colon ? 2 : 0));
	    ic->ptr = def_start;
	    ic->len = (unsigned int)def_len;
	    ic->tail_k = (int)tail_k;
	    memcpy(ic->lit, namebuf, (size_t)nlen + 1);
	}
	return psh_peek_eval_pm(pm, quoted, has_def, def_colon,
				def_start, def_len, tail_k,
				quoted_out, val_out, len_out, numbuf);
    }

cache_miss:
    if (ic) {
	ic->pc = site_pc;
	ic->eprog_gen = psh_eprog_gen;
	ic->kind = PSH_WIC_MISS;
    }
    return 0;
}

/**/
int
psh_peek_word_value(const char *raw, int *quoted_out,
		    const char **val_out, size_t *len_out, char numbuf[32])
{
    return psh_peek_word_value_site(NULL, raw, quoted_out, val_out, len_out, numbuf);
}

static void invalidate_scalar_cursor(Param pm);
static void invalidate_scalar_cursor_only(Param pm);

/* Parse a plain 1-based positive array subscript inside "[...]" where sub
 * points just past '['. Accepts positive base-10 literals or plain ASCII
 * identifiers referring to an ordinary PM_INTEGER or decimal PM_SCALAR >= 1. */
#ifdef __GNUC__
__attribute__((noinline))
#endif
static int
psh_parse_fast_arr_idx(const char *sub, zlong *idx_out)
{
    unsigned char c0 = (unsigned char)sub[0];

    if (!c0 || c0 > 0x7f)
	return 0;
    if ((unsigned char)(c0 - '1') <= 8U) {
	const char *q = sub;
	zlong iv = 0;
	int digits = 0;
	while ((unsigned char)(*q - '0') <= 9U && digits < 10) {
	    iv = iv * 10 + (*q - '0');
	    q++;
	    digits++;
	}
	if (*q == ']' && q[1] == '\0' && iv >= 1 && iv <= INT_MAX) {
	    *idx_out = iv;
	    return 1;
	}
	return 0;
    }
    if ((typtab[c0] & IIDENT) && !idigit(c0)) {
	const char *q = sub;
	unsigned hv = 0;
	do {
	    hv += (hv << 5) + (unsigned char)*q;
	    q++;
	} while ((unsigned char)*q <= 0x7f &&
		 (typtab[(unsigned char)*q] & IIDENT));
	if (*q == ']' && q[1] == '\0') {
	    size_t nlen = (size_t)(q - sub);
	    unsigned hsize = (unsigned)realparamtab->hsize;
	    unsigned bucket = ((hsize & (hsize - 1)) == 0)
		? (hv & (hsize - 1)) : (hv % hsize);
	    HashNode hp;
	    for (hp = realparamtab->nodes[bucket]; hp; hp = hp->next) {
		if ((unsigned char)hp->nam[0] == c0 &&
		    (nlen == 1 || memcmp(hp->nam + 1, sub + 1, nlen - 1) == 0) &&
		    hp->nam[nlen] == '\0')
		    break;
	    }
	    if (hp) {
		Param ipm = (Param)hp;
		if (!(ipm->node.flags & (PM_UNSET|PM_AUTOLOAD))) {
		    int itype = PM_TYPE(ipm->node.flags);
		    if (itype == PM_INTEGER && ipm->gsu.i == &stdinteger_gsu) {
			if (ipm->u.val >= 1 && ipm->u.val <= INT_MAX) {
			    *idx_out = ipm->u.val;
			    return 1;
			}
		    } else if (itype == PM_SCALAR &&
			       ipm->gsu.s == &stdscalar_gsu &&
			       ipm->u.str &&
			       (unsigned char)(ipm->u.str[0] - '1') <= 8U) {
			const char *vp = ipm->u.str;
			zlong iv = 0;
			int digits = 0;
			while ((unsigned char)(*vp - '0') <= 9U && digits < 10) {
			    iv = iv * 10 + (*vp - '0');
			    vp++;
			    digits++;
			}
			if (*vp == '\0' && iv >= 1 && iv <= INT_MAX) {
			    *idx_out = iv;
			    return 1;
			}
		    }
		}
	    }
	}
    }
    /* Pure side-effect-free ASCII arithmetic subscript (e.g. y*W+x, i+1)
     * evaluated via the Math VM, avoiding parse_subscript/getarg/dquote_fast_tokenize. */
    if (c0 != '(') {
	const char *q = sub;
	int has_op = 0;
	while (*q && *q != ']') {
	    unsigned char ch = (unsigned char)*q;
	    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
		(ch >= '0' && ch <= '9') || ch == '_' || ch == ' ' || ch == '\t') {
		q++;
	    } else if (ch == '+' || ch == '-' || ch == '*' || ch == '/' ||
		       ch == '%' || ch == '(' || ch == ')') {
		if ((ch == '+' && q[1] == '+') || (ch == '-' && q[1] == '-'))
		    return 0;
		has_op = 1;
		q++;
	    } else {
		return 0;
	    }
	}
	if (has_op && *q == ']' && q[1] == '\0') {
	    size_t elen = (size_t)(q - sub);
	    if (elen > 0 && elen < 128) {
		char exprbuf[128];
		zlong iv;
		memcpy(exprbuf, sub, elen);
		exprbuf[elen] = '\0';
		iv = mathevali(exprbuf);
		if (!errflag && iv >= 1 && iv <= INT_MAX) {
		    *idx_out = iv;
		    return 1;
		}
	    }
	}
    }
    return 0;
}

#define PSH_ASSIGN_IC_SIZE 512

struct psh_assign_ic_entry {
    Wordcode pc;
    unsigned long eprog_gen;
    unsigned long param_gen;
    int local_lvl;
    Param pm;
};

static struct psh_assign_ic_entry *psh_assign_ic;

#ifdef __GNUC__
__attribute__((cold, noinline))
#endif
static int
psh_assign_ic_ensure(void)
{
    psh_assign_ic = (struct psh_assign_ic_entry *)
	calloc(PSH_ASSIGN_IC_SIZE, sizeof(*psh_assign_ic));
    return psh_assign_ic != NULL;
}

/* Direct WC_ASSIGN scalar/integer fast path for addvars().
 * Returns 1 if handled directly, 0 to fall back to assignsparam(). */
/**/
int
psh_fast_assign_word_site(Wordcode name_pc, const char *name,
			  const char *rhs, size_t rlen, int augment)
{
    Param pm;

    if (name_pc && (psh_assign_ic || psh_assign_ic_ensure())) {
	size_t slot = (((uintptr_t)name_pc >> 2) ^
		       ((uintptr_t)name_pc >> 11)) & (PSH_ASSIGN_IC_SIZE - 1);
	struct psh_assign_ic_entry *ae = &psh_assign_ic[slot];
	if (ae->pc == name_pc && ae->eprog_gen == psh_eprog_gen &&
	    ae->param_gen == psh_param_struct_gen &&
	    ae->local_lvl == locallevel) {
	    pm = ae->pm;
	} else {
	    pm = (Param)gethashnode2(realparamtab, name);
	    ae->pc = name_pc;
	    ae->eprog_gen = psh_eprog_gen;
	    ae->param_gen = psh_param_struct_gen;
	    ae->local_lvl = locallevel;
	    ae->pm = pm;
	}
    } else {
	pm = (Param)gethashnode2(realparamtab, name);
    }

    if (!pm || pm->env)
	return 0;
    if (pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			  PM_UNSET | PM_EXPORTED | PM_LEFT | PM_RIGHT_B |
			  PM_RIGHT_Z | PM_LOWER | PM_UPPER | PM_NAMEDDIR))
	return 0;
    if (isset(WARNNESTEDVAR) && pm->level < locallevel)
	return 0;

    if (PM_TYPE(pm->node.flags) == PM_SCALAR && pm->gsu.s == &stdscalar_gsu) {
	pm->node.flags &= ~PM_DEFAULTED;
	if (!augment) {
	    if (rlen == 0) {
		if (pm->u.str) {
		    queue_signals();
#ifndef ZSH_MEM
		    if (psh_scalar_caps) {
			struct psh_scalar_cap *sc =
			    &psh_scalar_caps[((uintptr_t)pm >> 4) &
					     (PSH_SCALAR_CAP_SIZE - 1)];
			if (sc->gen == psh_scalar_cap_gen && sc->pm == pm &&
			    sc->ptr == pm->u.str && sc->cap <= 256) {
			    invalidate_scalar_cursor_only(pm);
			    pm->u.str[0] = '\0';
			    sc->len = 0;
			    sc->ascii = 1;
			    unqueue_signals();
			    return 1;
			}
		    }
#endif
		    invalidate_scalar_cursor(pm);
		    zsfree(pm->u.str);
		    pm->u.str = NULL;
		    unqueue_signals();
		}
		return 1;
	    }
	    if (rhs == pm->u.str && pm->u.str[rlen] == '\0')
		return 1;
#ifndef ZSH_MEM
	    if (pm->u.str && psh_scalar_caps) {
		struct psh_scalar_cap *sc;
		queue_signals();
		sc = &psh_scalar_caps[((uintptr_t)pm >> 4) &
				      (PSH_SCALAR_CAP_SIZE - 1)];
		if (sc->gen == psh_scalar_cap_gen && sc->pm == pm &&
		    sc->ptr == pm->u.str && sc->cap >= rlen + 1) {
		    invalidate_scalar_cursor_only(pm);
		    memmove(pm->u.str, rhs, rlen);
		    pm->u.str[rlen] = '\0';
		    sc->len = rlen;
		    sc->ascii = psh_is_plain_ascii(pm->u.str, rlen);
		    unqueue_signals();
		    return 1;
		}
		unqueue_signals();
	    }
#endif
	    {
		size_t alloc_cap = (rlen < 32) ? 32 : (rlen + 1);
		char *ns = (char *)zalloc(alloc_cap);
		memcpy(ns, rhs, rlen);
		ns[rlen] = '\0';
		queue_signals();
		invalidate_scalar_cursor(pm);
		zsfree(pm->u.str);
		pm->u.str = ns;
#ifndef ZSH_MEM
		if (!psh_scalar_caps)
		    psh_scalar_caps = (struct psh_scalar_cap *)
			zshcalloc(PSH_SCALAR_CAP_SIZE * sizeof(*psh_scalar_caps));
		if (psh_scalar_caps) {
		    struct psh_scalar_cap *sc =
			&psh_scalar_caps[((uintptr_t)pm >> 4) &
					 (PSH_SCALAR_CAP_SIZE - 1)];
		    sc->pm = pm;
		    sc->ptr = ns;
		    sc->len = rlen;
		    sc->cap = alloc_cap;
		    sc->gen = psh_scalar_cap_gen;
		    sc->ascii = psh_is_plain_ascii(ns, rlen);
		}
#endif
		unqueue_signals();
	    }
	    return 1;
	} else {
	    if (rlen == 0)
		return 1;
	    queue_signals();
	    if (!pm->u.str || !*pm->u.str) {
		char *ns = (char *)zalloc(rlen + 1);
		memcpy(ns, rhs, rlen);
		ns[rlen] = '\0';
		invalidate_scalar_cursor(pm);
		zsfree(pm->u.str);
		pm->u.str = ns;
#ifndef ZSH_MEM
		psh_record_scalar_exact(pm, ns, rlen);
#endif
		unqueue_signals();
		return 1;
	    }
#ifndef ZSH_MEM
	    invalidate_scalar_cursor_only(pm);
	    psh_append_scalar_owned(pm, rhs, rlen);
#else
	    invalidate_scalar_cursor(pm);
	    {
		size_t olen = strlen(pm->u.str);
		if (rhs >= pm->u.str && rhs <= pm->u.str + olen) {
		    char *ns = (char *)zalloc(olen + rlen + 1);
		    memcpy(ns, pm->u.str, olen);
		    memcpy(ns + olen, rhs, rlen);
		    ns[olen + rlen] = '\0';
		    zsfree(pm->u.str);
		    pm->u.str = ns;
		} else {
		    char *ns = (char *)zrealloc(pm->u.str, olen + rlen + 1);
		    memcpy(ns + olen, rhs, rlen);
		    ns[olen + rlen] = '\0';
		    pm->u.str = ns;
		}
	    }
#endif
	    unqueue_signals();
	    return 1;
	}
    }

    if (!augment && pm->gsu.i == &stdinteger_gsu) {
	zlong iv = 0;
	if (rlen == 0) {
	    pm->u.val = 0;
	    lastbase = -1;
	    return 1;
	}
	{
	    const unsigned char *p = (const unsigned char *)rhs;
	    const unsigned char *end = p + rlen;
	    int neg = 0, len = 0;
	    if (*p == '-') {
		neg = 1;
		p++;
	    } else if (*p == '+') {
		p++;
	    }
	    if (p < end && !(*p == '0' && p + 1 < end)) {
		while (p < end && *p >= '0' && *p <= '9' && len < 18) {
		    iv = iv * 10 + (zlong)(*p - '0');
		    p++;
		    len++;
		}
		if (p == end && len > 0) {
		    pm->u.val = neg ? -iv : iv;
		    lastbase = -1;
		    return 1;
		}
	    }
	}
    }

    return 0;
}

/**/
int
psh_fast_assign_word(const char *name, const char *rhs, size_t rlen,
		     int augment)
{
    return psh_fast_assign_word_site(NULL, name, rhs, rlen, augment);
}

/* Direct associative-array element assignment/append for map[key]=val / +=val.
 * If owned_val != NULL, consumes owned_val on success (returning pm) and leaves
 * it untouched on failure. Otherwise reads (rhs, rlen) with zero intermediate dup. */
#ifdef __GNUC__
__attribute__((noinline))
#endif
static Param
psh_try_fast_hash_assign(const char *s, size_t slen, unsigned hv,
			 const char *sub, char *owned_val,
			 const char *rhs, size_t rlen, int augment)
{
    const char *q;
    size_t klen;
    unsigned hsize = (unsigned)realparamtab->hsize;
    unsigned bucket = ((hsize & (hsize - 1)) == 0)
	? (hv & (hsize - 1)) : (hv % hsize);
    unsigned char c0 = (unsigned char)s[0];
    HashNode hp;
    Param pm, epm;
    HashTable ht;
    char keybuf[256];
    const char *key;

    if (!sub[0] || sub[0] == '(')
	return NULL;
    {
	size_t out_n = 0;
	const char *p = sub;
	int queued = 0;
	while (*p && *p != ']') {
	    unsigned char ch = (unsigned char)*p;
	    if (ch == '$') {
		const char *kp = p + 1;
		const char *idbeg;
		unsigned khv = 0;
		size_t idlen;
		unsigned khsize, kbucket;
		HashNode khp;
		Param kpm;
		int braced = 0;
		if (*kp == '{') {
		    braced = 1;
		    kp++;
		}
		if (!((unsigned char)*kp <= 0x7f &&
		      (typtab[(unsigned char)*kp] & IIDENT) && !idigit(*kp))) {
		    if (queued) unqueue_signals();
		    return NULL;
		}
		idbeg = kp;
		do {
		    khv += (khv << 5) + (unsigned char)*kp;
		    kp++;
		} while ((unsigned char)*kp <= 0x7f &&
			 (typtab[(unsigned char)*kp] & IIDENT));
		idlen = (size_t)(kp - idbeg);
		if (braced) {
		    if (*kp != '}') {
			if (queued) unqueue_signals();
			return NULL;
		    }
		    kp++;
		}
		if (!queued) {
		    queue_signals();
		    queued = 1;
		}
		khsize = (unsigned)realparamtab->hsize;
		kbucket = ((khsize & (khsize - 1)) == 0)
		    ? (khv & (khsize - 1)) : (khv % khsize);
		for (khp = realparamtab->nodes[kbucket]; khp; khp = khp->next) {
		    if ((unsigned char)khp->nam[0] == (unsigned char)idbeg[0] &&
			(idlen == 1 || memcmp(khp->nam + 1, idbeg + 1, idlen - 1) == 0) &&
			khp->nam[idlen] == '\0')
			break;
		}
		if (!khp) {
		    unqueue_signals();
		    return NULL;
		}
		kpm = (Param)khp;
		if (kpm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_SPECIAL|
				       PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
				       PM_LOWER|PM_UPPER)) {
		    unqueue_signals();
		    return NULL;
		}
		if (PM_TYPE(kpm->node.flags) == PM_SCALAR &&
		    kpm->gsu.s == &stdscalar_gsu) {
		    const char *ks = kpm->u.str ? kpm->u.str : "";
		    size_t kl = strlen(ks);
		    if (out_n + kl >= sizeof(keybuf)) {
			unqueue_signals();
			return NULL;
		    }
		    if (kl) {
			memcpy(keybuf + out_n, ks, kl);
			out_n += kl;
		    }
		} else if (PM_TYPE(kpm->node.flags) == PM_INTEGER &&
			   kpm->gsu.i == &stdinteger_gsu &&
			   (kpm->base == 0 || kpm->base == 10 || kpm->base == -10)) {
		    char nbuf[32];
		    char *np = nbuf + sizeof(nbuf);
		    zlong v = kpm->u.val;
		    zulong uv = (v < 0) ? (zulong)(-(v + 1)) + 1 : (zulong)v;
		    size_t kl;
		    do {
			*--np = (char)('0' + (uv % 10));
			uv /= 10;
		    } while (uv);
		    if (v < 0)
			*--np = '-';
		    kl = (size_t)((nbuf + sizeof(nbuf)) - np);
		    if (out_n + kl >= sizeof(keybuf)) {
			unqueue_signals();
			return NULL;
		    }
		    memcpy(keybuf + out_n, np, kl);
		    out_n += kl;
		} else {
		    unqueue_signals();
		    return NULL;
		}
		p = kp;
		continue;
	    }
	    if (ch == '[' || ch == '\\' || ch == '\'' || ch == '"' ||
		ch == '`' || ch == Meta || itok((char)ch) ||
		out_n + 1 >= sizeof(keybuf)) {
		if (queued) unqueue_signals();
		return NULL;
	    }
	    keybuf[out_n++] = (char)ch;
	    p++;
	}
	if (*p != ']' || p[1] != '\0' || out_n == 0 ||
	    (out_n == 1 && (keybuf[0] == '*' || keybuf[0] == '@'))) {
	    if (queued) unqueue_signals();
	    return NULL;
	}
	keybuf[out_n] = '\0';
	klen = out_n;
	key = keybuf;
	if (!queued)
	    queue_signals();
    }

    for (hp = realparamtab->nodes[bucket]; hp; hp = hp->next) {
	if ((unsigned char)hp->nam[0] == c0 &&
	    (slen == 1 || memcmp(hp->nam + 1, s + 1, slen - 1) == 0) &&
	    hp->nam[slen] == '\0')
	    break;
    }
    if (!hp) {
	unqueue_signals();
	return NULL;
    }
    pm = (Param)hp;
    if (PM_TYPE(pm->node.flags) != PM_HASHED || pm->gsu.h != &stdhash_gsu ||
	!pm->u.hash || pm->env ||
	(pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_READONLY|PM_RESTRICTED|
			   PM_EXPORTED|PM_NAMEDDIR|PM_TIED|PM_SPECIAL|
			   PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|PM_LOWER|PM_UPPER))) {
	unqueue_signals();
	return NULL;
    }
    ht = pm->u.hash;
    if (ht->getnode != getparamnode || ht->addnode != addhashnode ||
	ht->hash != hasher || ht->cmpnodes != strcmp) {
	unqueue_signals();
	return NULL;
    }

    epm = (Param)gethashnode2(ht, key);
    if (epm) {
	if ((epm->node.flags & (PM_READONLY|PM_RESTRICTED|PM_SPECIAL|
				PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z|
				PM_LOWER|PM_UPPER)) ||
	    PM_TYPE(epm->node.flags) != PM_SCALAR ||
	    epm->gsu.s != &stdscalar_gsu) {
	    unqueue_signals();
	    return NULL;
	}
	if (owned_val) {
	    if (epm->node.flags & PM_UNSET) {
		epm->node.flags &= ~PM_UNSET;
		invalidate_scalar_cursor(epm);
		zsfree(epm->u.str);
		epm->u.str = owned_val;
	    } else if (!augment) {
		invalidate_scalar_cursor(epm);
		zsfree(epm->u.str);
		epm->u.str = owned_val;
	    } else if (!*owned_val) {
		zsfree(owned_val);
	    } else if (!epm->u.str || !*epm->u.str) {
		invalidate_scalar_cursor(epm);
		zsfree(epm->u.str);
		epm->u.str = owned_val;
#ifndef ZSH_MEM
		psh_record_scalar_exact(epm, owned_val,
					owned_val[1] ? strlen(owned_val) : 1);
#endif
	    } else {
		size_t vlen = owned_val[1] ? strlen(owned_val) : 1;
#ifndef ZSH_MEM
		invalidate_scalar_cursor_only(epm);
		psh_append_scalar_owned(epm, owned_val, vlen);
#else
		size_t olen = strlen(epm->u.str);
		char *ns = (char *)zrealloc(epm->u.str, olen + vlen + 1);
		memcpy(ns + olen, owned_val, vlen + 1);
		invalidate_scalar_cursor(epm);
		epm->u.str = ns;
#endif
		zsfree(owned_val);
	    }
	} else {
	    if ((epm->node.flags & PM_UNSET) || !augment) {
		char *ns = (char *)zalloc(rlen + 1);
		if (rlen)
		    memcpy(ns, rhs, rlen);
		ns[rlen] = '\0';
		epm->node.flags &= ~PM_UNSET;
		invalidate_scalar_cursor(epm);
		zsfree(epm->u.str);
		epm->u.str = ns;
	    } else if (rlen == 0) {
		/* nothing to append */
	    } else if (!epm->u.str || !*epm->u.str) {
		char *ns = (char *)zalloc(rlen + 1);
		memcpy(ns, rhs, rlen);
		ns[rlen] = '\0';
		invalidate_scalar_cursor(epm);
		zsfree(epm->u.str);
		epm->u.str = ns;
#ifndef ZSH_MEM
		psh_record_scalar_exact(epm, ns, rlen);
#endif
	    } else {
#ifndef ZSH_MEM
		invalidate_scalar_cursor_only(epm);
		psh_append_scalar_owned(epm, rhs, rlen);
#else
		size_t olen = strlen(epm->u.str);
		if (rhs >= epm->u.str && rhs <= epm->u.str + olen) {
		    char *ns = (char *)zalloc(olen + rlen + 1);
		    memcpy(ns, epm->u.str, olen);
		    memcpy(ns + olen, rhs, rlen);
		    ns[olen + rlen] = '\0';
		    invalidate_scalar_cursor(epm);
		    zsfree(epm->u.str);
		    epm->u.str = ns;
		} else {
		    char *ns = (char *)zrealloc(epm->u.str, olen + rlen + 1);
		    memcpy(ns + olen, rhs, rlen);
		    ns[olen + rlen] = '\0';
		    invalidate_scalar_cursor(epm);
		    epm->u.str = ns;
		}
#endif
	    }
	}
	unqueue_signals();
	return pm;
    }

    if (param_pool) {
	epm = param_pool;
	param_pool = (Param)epm->node.next;
	param_pool_count--;
	memset(epm, 0, sizeof(*epm));
    } else {
	epm = (Param)zshcalloc(sizeof(*epm));
    }
    epm->node.flags = PM_SCALAR | PM_HASHELEM;
    epm->gsu.s = &stdscalar_gsu;
    if (owned_val) {
	epm->u.str = owned_val;
    } else {
	char *ns = (char *)zalloc(rlen + 1);
	if (rlen)
	    memcpy(ns, rhs, rlen);
	ns[rlen] = '\0';
	epm->u.str = ns;
    }
    {
	char *kdup = (char *)zalloc(klen + 1);
	memcpy(kdup, key, klen + 1);
	addhashnode(ht, kdup, epm);
    }
    unqueue_signals();
    return pm;
}

static Param psh_try_fast_arr_assign(const char *s, size_t slen, unsigned hv,
				     const char *sub, char *owned_val,
				     const char *rhs, size_t rlen, int augment);

/* Direct WC_ASSIGN subscripted arr[idx]=val / map[key]=val fast path for addvars(). */
/**/
int
psh_fast_subscript_assign(const char *nm, const char *rhs, size_t rlen,
			  int augment)
{
    const char *p = nm;
    unsigned hv = 0;
    size_t slen;

    if (unset(EXECOPT) || isset(WARNCREATEGLOBAL) || isset(WARNNESTEDVAR) ||
	paramtab != realparamtab ||
	paramtab->getnode != getparamnode ||
	paramtab->hash != hasher ||
	paramtab->cmpnodes != strcmp)
	return 0;
    if (!((unsigned char)*p <= 0x7f &&
	  (typtab[(unsigned char)*p] & IIDENT) && !idigit(*p)))
	return 0;
    do {
	hv += (hv << 5) + (unsigned char)*p;
	p++;
    } while ((unsigned char)*p <= 0x7f &&
	     (typtab[(unsigned char)*p] & IIDENT));
    if (*p != '[')
	return 0;
    slen = (size_t)(p - nm);
    if (!isset(KSHARRAYS) &&
	psh_try_fast_arr_assign(nm, slen, hv, p + 1, NULL, rhs, rlen, augment))
	return 1;
    if (psh_try_fast_hash_assign(nm, slen, hv, p + 1, NULL, rhs, rlen, augment))
	return 1;
    return 0;
}

/* Shared fast path for 1-based in-bounds array element assignment/append.
 * If owned_val != NULL, consumes owned_val on success (returning pm) and
 * leaves it untouched on failure (returning NULL). Otherwise reads (rhs, rlen). */
#ifdef __GNUC__
__attribute__((noinline))
#endif
static Param
psh_try_fast_arr_assign(const char *s, size_t slen, unsigned hv,
			const char *sub, char *owned_val,
			const char *rhs, size_t rlen, int augment)
{
    unsigned hsize = (unsigned)realparamtab->hsize;
    unsigned bucket = ((hsize & (hsize - 1)) == 0)
	? (hv & (hsize - 1)) : (hv % hsize);
    unsigned char c0 = (unsigned char)s[0];
    HashNode hp;

    queue_signals();
    for (hp = realparamtab->nodes[bucket]; hp; hp = hp->next) {
	if ((unsigned char)hp->nam[0] == c0 &&
	    (slen == 1 || memcmp(hp->nam + 1, s + 1, slen - 1) == 0) &&
	    hp->nam[slen] == '\0')
	    break;
    }
    if (hp) {
	Param pm = (Param)hp;
	zlong idx = 0;
	if (!pm->env && !pm->ename &&
	    PM_TYPE(pm->node.flags) == PM_ARRAY &&
	    pm->gsu.a == &stdarray_gsu &&
	    !(pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_READONLY|
				PM_RESTRICTED|PM_SPECIAL|PM_TIED|
				PM_UNIQUE|PM_ARRAY_EXPOSED)) &&
	    pm->u.arr &&
	    psh_parse_fast_arr_idx(sub, &idx) &&
	    array_length_ge(pm, pm->u.arr, (unsigned)idx)) {
	    char **slotp;
	    char *slab_dup = NULL;
	    if (!owned_val && psh_arr_slab_mask && psh_slab_find_slot(pm) >= 0) {
		slab_dup = (char *)zalloc(rlen + 1);
		if (rlen) memcpy(slab_dup, rhs, rlen);
		slab_dup[rlen] = '\0';
		rhs = slab_dup;
	    }
	    psh_slab_materialize(pm);
	    psh_num_arr_touch_elem(pm, (size_t)(idx - 1), augment);
	    slotp = &pm->u.arr[idx - 1];
	    pm->node.flags &= ~PM_DEFAULTED;
	    if (!augment) {
		psh_invalidate_elem_cap_one(pm, (size_t)idx);
		if (owned_val) {
		    zsfree(*slotp);
		    *slotp = owned_val;
		} else if (slab_dup) {
		    zsfree(*slotp);
		    *slotp = slab_dup;
		} else if (rhs == *slotp && (*slotp)[rlen] == '\0') {
		    /* Exact self-assignment a[i]="${a[i]}" is a no-op */
		} else {
		    char *ns = (char *)zalloc(rlen + 1);
		    if (rlen) memcpy(ns, rhs, rlen);
		    ns[rlen] = '\0';
		    zsfree(*slotp);
		    *slotp = ns;
		}
		unqueue_signals();
		return pm;
	    }
	    if (owned_val) {
		rhs = owned_val;
		rlen = owned_val[0] ? (owned_val[1] ? strlen(owned_val) : 1) : 0;
	    }
	    if (rlen == 0) {
		if (owned_val)
		    zsfree(owned_val);
		if (slab_dup)
		    zsfree(slab_dup);
		unqueue_signals();
		return pm;
	    }
	    if (!*slotp || !**slotp) {
		psh_invalidate_elem_cap_one(pm, (size_t)idx);
		if (owned_val) {
		    zsfree(*slotp);
		    *slotp = owned_val;
		} else if (slab_dup) {
		    zsfree(*slotp);
		    *slotp = slab_dup;
		} else {
		    char *ns = (char *)zalloc(rlen + 1);
		    memcpy(ns, rhs, rlen);
		    ns[rlen] = '\0';
		    zsfree(*slotp);
		    *slotp = ns;
		}
		unqueue_signals();
		return pm;
	    }
#ifndef ZSH_MEM
	    psh_append_elem_owned(pm, (size_t)idx, slotp, rhs, rlen);
#else
	    {
		size_t olen = strlen(*slotp);
		char *ns = (char *)zalloc(olen + rlen + 1);
		memcpy(ns, *slotp, olen);
		memcpy(ns + olen, rhs, rlen);
		ns[olen + rlen] = '\0';
		zsfree(*slotp);
		*slotp = ns;
	    }
#endif
	    if (owned_val)
		zsfree(owned_val);
	    if (slab_dup)
		zsfree(slab_dup);
	    unqueue_signals();
	    return pm;
	}
    }
    unqueue_signals();
    return NULL;
}

/* Zero-copy append fast path for addvars() after prefork() (handles both
 * plain scalars s+=... and 1-based in-bounds array elements arr[idx]+=...).
 * Avoids throwaway ztrdup()+zsfree() and full assignsparam/setarrvalue path. */
/**/
int
psh_fast_append_word(const char *s, const char *rhs, size_t rlen)
{
    const char *p;
    unsigned hv = 0;
    unsigned char c0;

    if (!isset(EXECOPT) || paramtab != realparamtab ||
	paramtab->getnode != getparamnode || paramtab->hash != hasher ||
	paramtab->cmpnodes != strcmp ||
	isset(ALLEXPORT) || isset(AUTONAMEDIRS) ||
	isset(WARNCREATEGLOBAL) || isset(WARNNESTEDVAR))
	return 0;
    c0 = (unsigned char)s[0];
    if (c0 > 0x7f || !(typtab[c0] & IIDENT) || idigit(c0))
	return 0;

    p = s;
    do {
	hv += (hv << 5) + (unsigned char)*p;
	p++;
    } while ((unsigned char)*p <= 0x7f &&
	     (typtab[(unsigned char)*p] & IIDENT));

    if (*p == '\0')
	return psh_fast_assign_word(s, rhs, rlen, 1);
    if (*p == '[' && !isset(KSHARRAYS))
	return psh_try_fast_arr_assign(s, (size_t)(p - s), hv, p + 1,
				       NULL, rhs, rlen, 1) != NULL;
    return 0;
}

/**/
void
psh_fast_local_commit_int(const char *name, Param oldpm, int mode,
			  zlong val, int base, int recheck)
{
    if (recheck) {
	mode = psh_fast_local_check(name, PM_INTEGER, 1, &oldpm);
	if (!mode) {
	    Param pm = setiparam((char *)name, val);
	    if (pm && !pm->base && base)
		pm->base = base;
	    return;
	}
    }
    if (mode == 2) {
	oldpm->u.val = val;
	if (!oldpm->base && base)
	    oldpm->base = base;
	return;
    }
    {
	Param pm = psh_fast_local_alloc(PM_INTEGER);
	pm->gsu.i = &stdinteger_gsu;
	pm->u.val = val;
	pm->base = base;
	pm->old = oldpm;
	queue_signals();
	(void)addhashnode2(realparamtab, ztrdup(name), pm);
	unqueue_signals();
    }
}

/**/
void
psh_fast_local_commit_array(const char *name, Param oldpm, int mode,
			    char **arr, int recheck)
{
    if (recheck) {
	mode = psh_fast_local_check(name, PM_ARRAY, 1, &oldpm);
	if (!mode) {
	    assignaparam((char *)name, arr ? arr : mkarray(NULL), 0);
	    return;
	}
    }
    if (mode == 2) {
	arrsetfn(oldpm, arr);
	return;
    }
    {
	Param pm = psh_fast_local_alloc(PM_ARRAY);
	pm->gsu.a = &stdarray_gsu;
	pm->u.arr = arr;
	pm->old = oldpm;
	queue_signals();
	(void)addhashnode2(realparamtab, ztrdup(name), pm);
	unqueue_signals();
    }
}

/* Recognize "${(@s::)var}" or "${(@s::)1}"..9 and return borrowed scalar bytes. */
/**/
int
psh_try_charsplit_raw(const char *raw, const char **src_out, size_t *slen_out)
{
    const char *p = raw;

    if (p[0] != Dnull || p[1] != Qstring || p[2] != Inbrace)
	return 0;
    p += 3;
    if ((p[0] != '(' && p[0] != Inpar) ||
	p[1] != '@' || p[2] != 's' || p[3] != ':' || p[4] != ':' ||
	(p[5] != ')' && p[5] != Outpar))
	return 0;
    p += 6;

    if ((unsigned char)(*p - '1') <= 8U && p[1] == Outbrace &&
	p[2] == Dnull && p[3] == '\0') {
	int idx = *p - '1';
	const char *sv;
	if (!pparams || !arrlen_ge(pparams, (unsigned)(idx + 1)))
	    return 0;
	sv = pparams[idx];
	if (!sv || !*sv)
	    return 0;
	*src_out = sv;
	*slen_out = strlen(sv);
	return 1;
    }

    if ((unsigned char)*p <= 0x7f && (typtab[(unsigned char)*p] & IIDENT) &&
	!idigit(*p)) {
	const char *idbeg = p;
	unsigned hv = 0;
	size_t idlen;
	unsigned hsize, bucket;
	HashNode hp;
	Param pm;

	do {
	    hv += (hv << 5) + (unsigned char)*p;
	    p++;
	} while ((unsigned char)*p <= 0x7f &&
		 (typtab[(unsigned char)*p] & IIDENT));
	if (*p != Outbrace || p[1] != Dnull || p[2] != '\0')
	    return 0;
	if (!psh_paramtab_is_standard())
	    return 0;
	idlen = (size_t)(p - idbeg);
	hsize = (unsigned)realparamtab->hsize;
	bucket = ((hsize & (hsize - 1)) == 0)
	    ? (hv & (hsize - 1)) : (hv % hsize);
	for (hp = realparamtab->nodes[bucket]; hp; hp = hp->next) {
	    if ((unsigned char)hp->nam[0] == (unsigned char)idbeg[0] &&
		(idlen == 1 || memcmp(hp->nam + 1, idbeg + 1, idlen - 1) == 0) &&
		hp->nam[idlen] == '\0')
		break;
	}
	if (!hp)
	    return 0;
	pm = (Param)hp;
	if (PM_TYPE(pm->node.flags) != PM_SCALAR ||
	    pm->gsu.s != &stdscalar_gsu ||
	    (pm->node.flags & (PM_UNSET | PM_AUTOLOAD | PM_SPECIAL |
			       PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z |
			       PM_LOWER | PM_UPPER)))
	    return 0;
	if (!pm->u.str || !*pm->u.str)
	    return 0;
	*src_out = pm->u.str;
	*slen_out = strlen(pm->u.str);
	return 1;
    }
    return 0;
}

/**/
int
psh_fast_local_commit_charsplit(const char *name, Param oldpm, int mode,
				const char *src, size_t slen)
{
    char **arr = NULL, *slab = NULL;
    size_t slab_bytes = 0, count = 0;
    unsigned char ascii = 0;
    Param pm;

    if (!psh_build_charsplit_slab(src, slen, &arr, &slab,
				  &slab_bytes, &count, &ascii))
	return 0;
    queue_signals();
    if (mode == 2) {
	pm = oldpm;
	arrsetfn(pm, arr);
    } else {
	pm = psh_fast_local_alloc(PM_ARRAY);
	pm->gsu.a = &stdarray_gsu;
	pm->u.arr = arr;
	pm->old = oldpm;
	(void)addhashnode2(realparamtab, ztrdup(name), pm);
    }
    if (!psh_slab_register(pm, arr, slab, slab_bytes, count, ascii)) {
	/* Extremely unlikely OOM: materialize immediately into individual strings */
	size_t i;
	for (i = 0; i < count; i++)
	    arr[i] = ztrdup(arr[i]);
	zfree(slab, slab_bytes);
    }
    if (count >= 64) {
	unsigned aslot = ((size_t)pm >> 4) & 63;
	array_lengths[aslot].pm = pm;
	array_lengths[aslot].array = arr;
	array_lengths[aslot].bound = (unsigned)count;
    }
    unqueue_signals();
    return 1;
}

/**/
int
psh_fast_assign_charsplit(Wordcode name_pc, const char *name,
			  const char *src, size_t slen)
{
    Param pm;
    char **arr = NULL, *slab = NULL;
    size_t slab_bytes = 0, count = 0;
    unsigned char ascii = 0;
    int was_scalar = 0;

    if (slen == 0 || !psh_paramtab_is_standard())
	return 0;
    if (name_pc && (psh_assign_ic || psh_assign_ic_ensure())) {
	size_t slot = (((uintptr_t)name_pc >> 2) ^
		       ((uintptr_t)name_pc >> 11)) & (PSH_ASSIGN_IC_SIZE - 1);
	struct psh_assign_ic_entry *ae = &psh_assign_ic[slot];
	if (ae->pc == name_pc && ae->eprog_gen == psh_eprog_gen &&
	    ae->param_gen == psh_param_struct_gen &&
	    ae->local_lvl == locallevel) {
	    pm = ae->pm;
	} else {
	    pm = (Param)gethashnode2(realparamtab, name);
	    ae->pc = name_pc;
	    ae->eprog_gen = psh_eprog_gen;
	    ae->param_gen = psh_param_struct_gen;
	    ae->local_lvl = locallevel;
	    ae->pm = pm;
	}
    } else {
	pm = (Param)gethashnode2(realparamtab, name);
    }

    if (!pm || pm->env || pm->ename)
	return 0;
    if (pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			  PM_EXPORTED | PM_UNIQUE | PM_LEFT | PM_RIGHT_B |
			  PM_RIGHT_Z | PM_LOWER | PM_UPPER | PM_NAMEDDIR))
	return 0;
    if (isset(WARNNESTEDVAR) && pm->level < locallevel)
	return 0;
    if (PM_TYPE(pm->node.flags) == PM_ARRAY) {
	if (pm->gsu.a != &stdarray_gsu || (pm->node.flags & PM_UNSET))
	    return 0;
    } else if (PM_TYPE(pm->node.flags) == PM_SCALAR) {
	if (pm->gsu.s != &stdscalar_gsu)
	    return 0;
	if ((pm->node.flags & PM_UNSET) && pm->level < locallevel)
	    return 0;
	was_scalar = 1;
    } else {
	return 0;
    }

    if (!psh_build_charsplit_slab(src, slen, &arr, &slab,
				  &slab_bytes, &count, &ascii))
	return 0;

    queue_signals();
    if (was_scalar) {
	invalidate_scalar_cursor(pm);
	zsfree(pm->u.str);
	pm->u.arr = arr;
	pm->node.flags = (pm->node.flags & ~(PM_SCALAR | PM_UNSET | PM_DEFAULTED)) |
			 PM_ARRAY;
	pm->gsu.a = &stdarray_gsu;
	psh_param_struct_gen++;
    } else {
	pm->node.flags &= ~PM_DEFAULTED;
	arrsetfn(pm, arr);
    }
    if (!psh_slab_register(pm, arr, slab, slab_bytes, count, ascii)) {
	size_t i;
	for (i = 0; i < count; i++)
	    arr[i] = ztrdup(arr[i]);
	zfree(slab, slab_bytes);
    }
    if (count >= 64) {
	unsigned aslot = ((size_t)pm >> 4) & 63;
	array_lengths[aslot].pm = pm;
	array_lengths[aslot].array = arr;
	array_lengths[aslot].bound = (unsigned)count;
    }
    unqueue_signals();
    return 1;
}

/* Fast arr=() clear for WC_ASSIGN_ARRAY with 0 elements. */
/**/
int
psh_fast_arr_clear(Wordcode name_pc, const char *name)
{
    Param pm;

    if (!psh_paramtab_is_standard())
	return 0;
    if (name_pc && (psh_assign_ic || psh_assign_ic_ensure())) {
	size_t slot = (((uintptr_t)name_pc >> 2) ^
		       ((uintptr_t)name_pc >> 11)) & (PSH_ASSIGN_IC_SIZE - 1);
	struct psh_assign_ic_entry *ae = &psh_assign_ic[slot];
	if (ae->pc == name_pc && ae->eprog_gen == psh_eprog_gen &&
	    ae->param_gen == psh_param_struct_gen &&
	    ae->local_lvl == locallevel) {
	    pm = ae->pm;
	} else {
	    pm = (Param)gethashnode2(realparamtab, name);
	    ae->pc = name_pc;
	    ae->eprog_gen = psh_eprog_gen;
	    ae->param_gen = psh_param_struct_gen;
	    ae->local_lvl = locallevel;
	    ae->pm = pm;
	}
    } else {
	pm = (Param)gethashnode2(realparamtab, name);
    }
    if (!pm || pm->env || pm->ename ||
	PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu ||
	(pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			   PM_UNSET | PM_EXPORTED | PM_UNIQUE | PM_LEFT |
			   PM_RIGHT_B | PM_RIGHT_Z | PM_LOWER | PM_UPPER |
			   PM_NAMEDDIR)))
	return 0;
    if (isset(WARNNESTEDVAR) && pm->level < locallevel)
	return 0;

    queue_signals();
    pm->node.flags &= ~PM_DEFAULTED;
    if (!pm->u.arr || !pm->u.arr[0]) {
	psh_num_arr_discard(pm);
	unqueue_signals();
	return 1;
    }
    {
	char **empty = (char **)zalloc(sizeof(char *));
	*empty = NULL;
	arrsetfn(pm, empty);
    }
    unqueue_signals();
    return 1;
}

/* Fast arr+=("$x") / arr+=(lit) single-element append for WC_ASSIGN_ARRAY. */
/**/
int
psh_fast_arr_push_one(Wordcode name_pc, const char *name,
		      const char *rhs, size_t rlen)
{
    Param pm;
    char **old, **new_arr;
    char *elem;
    size_t len;

    if (!psh_paramtab_is_standard())
	return 0;
    if (name_pc && (psh_assign_ic || psh_assign_ic_ensure())) {
	size_t slot = (((uintptr_t)name_pc >> 2) ^
		       ((uintptr_t)name_pc >> 11)) & (PSH_ASSIGN_IC_SIZE - 1);
	struct psh_assign_ic_entry *ae = &psh_assign_ic[slot];
	if (ae->pc == name_pc && ae->eprog_gen == psh_eprog_gen &&
	    ae->param_gen == psh_param_struct_gen &&
	    ae->local_lvl == locallevel) {
	    pm = ae->pm;
	} else {
	    pm = (Param)gethashnode2(realparamtab, name);
	    ae->pc = name_pc;
	    ae->eprog_gen = psh_eprog_gen;
	    ae->param_gen = psh_param_struct_gen;
	    ae->local_lvl = locallevel;
	    ae->pm = pm;
	}
    } else {
	pm = (Param)gethashnode2(realparamtab, name);
    }
    if (!pm || pm->env || pm->ename ||
	PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu ||
	(pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			   PM_UNSET | PM_EXPORTED | PM_UNIQUE | PM_ARRAY_EXPOSED |
			   PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z | PM_LOWER |
			   PM_UPPER | PM_NAMEDDIR)))
	return 0;
    if (isset(WARNNESTEDVAR) && pm->level < locallevel)
	return 0;

    queue_signals();
    /* Copy rhs BEFORE psh_slab_materialize(pm) in case rhs aliases pm's slab */
    elem = (char *)zalloc(rlen + 1);
    if (rlen)
	memcpy(elem, rhs, rlen);
    elem[rlen] = '\0';
    if (psh_arr_slab_mask)
	psh_slab_materialize(pm);
    if (psh_num_arr_mask)
	psh_num_arr_flush_and_drop(pm);
    pm->node.flags &= ~PM_DEFAULTED;
    old = pm->u.arr;
#ifndef ZSH_MEM
    if (psh_arr_caps || psh_arr_caps_ensure()) {
	struct psh_arr_cap *ac =
	    &psh_arr_caps[((uintptr_t)pm >> 4) & (PSH_ARR_CAP_SIZE - 1)];
	size_t cur_cap;
	if (old && ac->pm == pm && ac->arr == old) {
	    len = ac->len;
	    cur_cap = ac->cap;
	} else {
	    len = old ? (size_t)(array_length_owned(pm) ?
				 array_length_full(pm, old) : arrlen(old)) : 0;
	    cur_cap = 0;
	}
	if (cur_cap >= len + 2) {
	    new_arr = old;
	} else {
	    size_t ncap = cur_cap ? cur_cap : 16;
	    while (ncap < len + 2)
		ncap = (ncap < 65536) ? (ncap << 1) : (ncap + (ncap >> 1));
	    new_arr = old ? (char **)zrealloc(old, ncap * sizeof(char *)) :
			    (char **)zalloc(ncap * sizeof(char *));
	    pm->u.arr = new_arr;
	    cur_cap = ncap;
	}
	new_arr[len] = elem;
	new_arr[len + 1] = NULL;
	ac->pm = pm;
	ac->arr = new_arr;
	ac->len = len + 1;
	ac->cap = cur_cap;
    } else
#endif
    {
	len = old ? (size_t)arrlen(old) : 0;
	new_arr = old ? (char **)zrealloc(old, (len + 2) * sizeof(char *)) :
			(char **)zalloc((len + 2) * sizeof(char *));
	new_arr[len] = elem;
	new_arr[len + 1] = NULL;
	pm->u.arr = new_arr;
    }
    if (len + 1 >= 64) {
	unsigned aslot = ((size_t)pm >> 4) & 63;
	array_lengths[aslot].pm = pm;
	array_lengths[aslot].array = pm->u.arr;
	array_lengths[aslot].bound = (unsigned)(len + 1);
    }
    unqueue_signals();
    return 1;
}

/**/
void
psh_fast_local_commit_hash(const char *name, Param oldpm, int mode,
			   int has_val, int recheck)
{
    if (recheck) {
	mode = psh_fast_local_check(name, PM_HASHED, has_val, &oldpm);
	if (!mode) {
	    if (has_val)
		assignaparam((char *)name, mkarray(NULL), 0);
	    return;
	}
    }
    if (mode == 2) {
	hashsetfn(oldpm, newparamtable(17, oldpm->node.nam));
	return;
    }
    {
	Param pm = psh_fast_local_alloc(PM_HASHED);
	pm->gsu.h = &stdhash_gsu;
	pm->u.hash = has_val ? newparamtable(17, name) : NULL;
	pm->old = oldpm;
	queue_signals();
	(void)addhashnode2(realparamtab, ztrdup(name), pm);
	unqueue_signals();
    }
}

/* =========================================================================
 * Direct Param* fast helpers for Whole-Function JIT (Src/psh_fjit.c)
 * ========================================================================= */

/**/
Param
psh_pm_resolve_std(const char *name, size_t nlen, unsigned hv)
{
    unsigned hsize, bucket;
    HashNode hp;
    unsigned char c0;

    if (!nlen || !psh_paramtab_is_standard())
	return NULL;
    c0 = (unsigned char)name[0];
    hsize = (unsigned)realparamtab->hsize;
    bucket = ((hsize & (hsize - 1)) == 0) ? (hv & (hsize - 1)) : (hv % hsize);
    for (hp = realparamtab->nodes[bucket]; hp; hp = hp->next) {
	if ((unsigned char)hp->nam[0] == c0 &&
	    (nlen == 1 || memcmp(hp->nam + 1, name + 1, nlen - 1) == 0) &&
	    hp->nam[nlen] == '\0')
	    return (Param)hp;
    }
    return NULL;
}

/**/
int
psh_pm_scalar_get(Param pm, const char **ptr_out, size_t *len_out,
		  unsigned char *ascii_out)
{
    const char *sv;
    if (!pm || PM_TYPE(pm->node.flags) != PM_SCALAR ||
	pm->gsu.s != &stdscalar_gsu ||
	(pm->node.flags & (PM_UNSET | PM_AUTOLOAD | PM_SPECIAL |
			   PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z |
			   PM_LOWER | PM_UPPER)))
	return 0;
    sv = pm->u.str;
    if (!sv || !*sv) {
	*ptr_out = "";
	*len_out = 0;
	if (ascii_out) *ascii_out = 1;
	return 1;
    }
#ifndef ZSH_MEM
    if (psh_scalar_caps) {
	struct psh_scalar_cap *sc =
	    &psh_scalar_caps[((uintptr_t)pm >> 4) & (PSH_SCALAR_CAP_SIZE - 1)];
	if (sc->gen == psh_scalar_cap_gen && sc->pm == pm && sc->ptr == sv) {
	    *ptr_out = sv;
	    *len_out = sc->len;
	    if (ascii_out) *ascii_out = sc->ascii;
	    return 1;
	}
    }
    {
	size_t slen = strlen(sv);
	unsigned char asc = 0;
	if (slen >= 64 && !(pm->node.flags & PM_TIED)) {
	    queue_signals();
	    psh_record_scalar_exact(pm, pm->u.str, slen);
	    if (psh_scalar_caps) {
		struct psh_scalar_cap *sc =
		    &psh_scalar_caps[((uintptr_t)pm >> 4) &
				     (PSH_SCALAR_CAP_SIZE - 1)];
		asc = sc->ascii;
	    }
	    unqueue_signals();
	} else if (ascii_out) {
	    asc = psh_is_plain_ascii(sv, slen);
	}
	*ptr_out = sv;
	*len_out = slen;
	if (ascii_out) *ascii_out = asc;
	return 1;
    }
#else
    *ptr_out = sv;
    *len_out = strlen(sv);
    if (ascii_out) *ascii_out = 0;
    return 1;
#endif
}

/**/
int
psh_pm_scalar_set(Param pm, const char *s, size_t len, unsigned char ascii_hint)
{
    if (!pm || pm->env || PM_TYPE(pm->node.flags) != PM_SCALAR ||
	pm->gsu.s != &stdscalar_gsu ||
	(pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			   PM_UNSET | PM_EXPORTED | PM_LEFT | PM_RIGHT_B |
			   PM_RIGHT_Z | PM_LOWER | PM_UPPER | PM_NAMEDDIR)))
	return 0;
    pm->node.flags &= ~PM_DEFAULTED;
    if (len == 0) {
	if (pm->u.str) {
	    queue_signals();
#ifndef ZSH_MEM
	    if (psh_scalar_caps) {
		struct psh_scalar_cap *sc =
		    &psh_scalar_caps[((uintptr_t)pm >> 4) &
				     (PSH_SCALAR_CAP_SIZE - 1)];
		if (sc->gen == psh_scalar_cap_gen && sc->pm == pm &&
		    sc->ptr == pm->u.str && sc->cap <= 65536) {
		    invalidate_scalar_cursor_only(pm);
		    pm->u.str[0] = '\0';
		    sc->len = 0;
		    sc->ascii = 1;
		    unqueue_signals();
		    return 1;
		}
	    }
#endif
	    invalidate_scalar_cursor(pm);
	    zsfree(pm->u.str);
	    pm->u.str = NULL;
	    unqueue_signals();
	}
	return 1;
    }
    if (s == pm->u.str && pm->u.str[len] == '\0')
	return 1;
#ifndef ZSH_MEM
    if (pm->u.str && psh_scalar_caps) {
	struct psh_scalar_cap *sc;
	queue_signals();
	sc = &psh_scalar_caps[((uintptr_t)pm >> 4) & (PSH_SCALAR_CAP_SIZE - 1)];
	if (sc->gen == psh_scalar_cap_gen && sc->pm == pm &&
	    sc->ptr == pm->u.str && sc->cap >= len + 1) {
	    invalidate_scalar_cursor_only(pm);
	    memmove(pm->u.str, s, len);
	    pm->u.str[len] = '\0';
	    sc->len = len;
	    sc->ascii = ascii_hint ? 1 : psh_is_plain_ascii(pm->u.str, len);
	    unqueue_signals();
	    return 1;
	}
	unqueue_signals();
    }
    {
	size_t alloc_cap = len + 1 < 64 ? 64 : (len + 1);
	char *ns = (char *)zalloc(alloc_cap);
	struct psh_scalar_cap *sc;
	memcpy(ns, s, len);
	ns[len] = '\0';
	queue_signals();
	invalidate_scalar_cursor(pm);
	zsfree(pm->u.str);
	pm->u.str = ns;
	if (!psh_scalar_caps)
	    psh_scalar_caps = (struct psh_scalar_cap *)
		zshcalloc(PSH_SCALAR_CAP_SIZE * sizeof(*psh_scalar_caps));
	if (psh_scalar_caps) {
	    sc = &psh_scalar_caps[((uintptr_t)pm >> 4) &
				  (PSH_SCALAR_CAP_SIZE - 1)];
	    sc->pm = pm;
	    sc->ptr = ns;
	    sc->len = len;
	    sc->cap = alloc_cap;
	    sc->gen = psh_scalar_cap_gen;
	    sc->ascii = ascii_hint ? 1 : psh_is_plain_ascii(ns, len);
	}
	unqueue_signals();
    }
#else
    {
	char *ns = (char *)zalloc(len + 1);
	memcpy(ns, s, len);
	ns[len] = '\0';
	queue_signals();
	invalidate_scalar_cursor(pm);
	zsfree(pm->u.str);
	pm->u.str = ns;
	unqueue_signals();
    }
#endif
    return 1;
}

/**/
int
psh_pm_scalar_append(Param pm, const char *s, size_t len, unsigned char ascii_hint)
{
    if (!pm || pm->env || PM_TYPE(pm->node.flags) != PM_SCALAR ||
	pm->gsu.s != &stdscalar_gsu ||
	(pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			   PM_UNSET | PM_EXPORTED | PM_LEFT | PM_RIGHT_B |
			   PM_RIGHT_Z | PM_LOWER | PM_UPPER | PM_NAMEDDIR)))
	return 0;
    pm->node.flags &= ~PM_DEFAULTED;
    if (len == 0)
	return 1;
    if (!pm->u.str || !pm->u.str[0])
	return psh_pm_scalar_set(pm, s, len, ascii_hint);
    queue_signals();
#ifndef ZSH_MEM
    invalidate_scalar_cursor_only(pm);
    psh_append_scalar_owned(pm, s, len);
#else
    {
	size_t olen = strlen(pm->u.str);
	char *ns = (char *)zalloc(olen + len + 1);
	memcpy(ns, pm->u.str, olen);
	memcpy(ns + olen, s, len);
	ns[olen + len] = '\0';
	invalidate_scalar_cursor(pm);
	zsfree(pm->u.str);
	pm->u.str = ns;
    }
#endif
    unqueue_signals();
    return 1;
}

/**/
zlong
psh_pm_arr_len(Param pm)
{
    size_t sl_cnt;
    if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD)))
	return 0;
    if (PM_TYPE(pm->node.flags) == PM_ARRAY) {
	char **arr;
	if (pm->gsu.a == &stdarray_gsu && !pm->env && !pm->ename &&
	    !(pm->node.flags & (PM_SPECIAL | PM_TIED))) {
	    arr = pm->u.arr;
	    if (!arr || !arr[0])
		return 0;
	    if (psh_arr_slab_mask && psh_slab_count(pm, &sl_cnt))
		return (zlong)sl_cnt;
#ifndef ZSH_MEM
	    if (psh_arr_caps) {
		struct psh_arr_cap *ac =
		    &psh_arr_caps[((uintptr_t)pm >> 4) & (PSH_ARR_CAP_SIZE - 1)];
		if (ac->pm == pm && ac->arr == arr)
		    return (zlong)ac->len;
	    }
#endif
	    if (array_length_owned(pm)) {
		zlong r;
		queue_signals();
		r = (zlong)array_length_full(pm, arr);
		unqueue_signals();
		return r;
	    }
	    return (zlong)arrlen(arr);
	}
	arr = getarrayreadonly(pm);
	return arr ? (zlong)arrlen(arr) : 0;
    }
    if (PM_TYPE(pm->node.flags) == PM_HASHED) {
	HashTable ht = pm->gsu.h->getfn(pm);
	return ht ? (zlong)ht->ct : 0;
    }
    return 0;
}

/**/
int
psh_pm_arr_elem_get(Param pm, zlong idx1, const char **ptr_out, size_t *len_out,
		    unsigned char *asc_out)
{
    const char *slab;
    size_t count;
    char **arr;
    zlong alen, pos;

    if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD)) ||
	PM_TYPE(pm->node.flags) != PM_ARRAY)
	return 0;
    if (pm->gsu.a == &stdarray_gsu && !pm->env && !pm->ename &&
	!(pm->node.flags & (PM_SPECIAL | PM_TIED | PM_LEFT | PM_RIGHT_B |
			    PM_RIGHT_Z | PM_LOWER | PM_UPPER))) {
	if (psh_arr_slab_mask && psh_slab_get_ascii_raw(pm, &slab, &count)) {
	    pos = (idx1 < 0) ? ((zlong)count + idx1) : (idx1 - 1);
	    if (pos < 0 || (size_t)pos >= count) {
		*ptr_out = "";
		*len_out = 0;
		if (asc_out) *asc_out = 1;
		return 1;
	    }
	    *ptr_out = slab + (size_t)pos * 2;
	    *len_out = 1;
	    if (asc_out) *asc_out = 1;
	    return 1;
	}
	if (psh_num_arr_mask)
	    psh_num_arr_flush(pm);
	arr = pm->u.arr;
	alen = psh_pm_arr_len(pm);
	pos = (idx1 < 0) ? (alen + idx1) : (idx1 - 1);
	if (!arr || pos < 0 || pos >= alen || !arr[pos]) {
	    *ptr_out = "";
	    *len_out = 0;
	    if (asc_out) *asc_out = 1;
	    return 1;
	}
	*ptr_out = arr[pos];
	*len_out = arr[pos][0] ? (arr[pos][1] ? strlen(arr[pos]) : 1) : 0;
	if (asc_out)
	    *asc_out = (*len_out == 0 || (*len_out == 1 && (unsigned char)arr[pos][0] < 0x80))
		? 1 : 0;
	return 1;
    }
    arr = getarrayreadonly(pm);
    alen = arr ? (zlong)arrlen(arr) : 0;
    pos = (idx1 < 0) ? (alen + idx1) : (idx1 - 1);
    if (!arr || pos < 0 || pos >= alen || !arr[pos]) {
	*ptr_out = "";
	*len_out = 0;
	if (asc_out) *asc_out = 1;
	return 1;
    }
    *ptr_out = arr[pos];
    *len_out = strlen(arr[pos]);
    if (asc_out) *asc_out = 0;
    return 1;
}

/**/
zlong
psh_pm_arr_revsearch_bm(Param pm, zlong start1, const uint64_t bm[4], int negated)
{
    const char *slab;
    size_t count, i;
    char **arr;
    zlong alen;

    if (!pm || (pm->node.flags & (PM_UNSET | PM_AUTOLOAD)) ||
	PM_TYPE(pm->node.flags) != PM_ARRAY)
	return 1;
    if (start1 < 1) start1 = 1;
    if (pm->gsu.a == &stdarray_gsu && !pm->env && !pm->ename &&
	!(pm->node.flags & (PM_SPECIAL | PM_TIED)) &&
	psh_arr_slab_mask && psh_slab_get_ascii_raw(pm, &slab, &count)) {
	for (i = (size_t)(start1 - 1); i < count; i++) {
	    unsigned char b = (unsigned char)slab[i * 2];
	    int hit = (int)((bm[b >> 6] >> (b & 63)) & 1ULL) ^ negated;
	    if (hit)
		return (zlong)(i + 1);
	}
	return (zlong)(count + 1);
    }
    if (psh_num_arr_mask)
	psh_num_arr_flush(pm);
    arr = getarrayreadonly(pm);
    alen = psh_pm_arr_len(pm);
    for (i = (size_t)(start1 - 1); (zlong)i < alen; i++) {
	const char *e = arr[i];
	unsigned char b;
	int hit;
	if (!e || !e[0])
	    continue;
	if (e[0] == Meta && e[1] && !e[2]) {
	    b = (unsigned char)(e[1] ^ 32);
	    hit = (int)((bm[b >> 6] >> (b & 63)) & 1ULL) ^ negated;
	} else if (!e[1]) {
	    b = (unsigned char)e[0];
	    hit = (int)((bm[b >> 6] >> (b & 63)) & 1ULL) ^ negated;
	} else {
	    hit = negated ? 1 : 0;
	}
	if (hit)
	    return (zlong)(i + 1);
    }
    return alen + 1;
}

/**/
int
psh_pm_arr_clear(Param pm)
{
    if (!pm || pm->env || pm->ename ||
	PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu ||
	(pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			   PM_UNSET | PM_EXPORTED | PM_UNIQUE | PM_LEFT |
			   PM_RIGHT_B | PM_RIGHT_Z | PM_LOWER | PM_UPPER |
			   PM_NAMEDDIR)))
	return 0;
    queue_signals();
    pm->node.flags &= ~PM_DEFAULTED;
    if (!pm->u.arr || !pm->u.arr[0]) {
	psh_num_arr_discard(pm);
	unqueue_signals();
	return 1;
    }
    {
	char **empty = (char **)zalloc(sizeof(char *));
	*empty = NULL;
	arrsetfn(pm, empty);
    }
    unqueue_signals();
    return 1;
}

/**/
int
psh_pm_arr_push(Param pm, const char *s, size_t len)
{
    char **old, **new_arr;
    char *elem;
    size_t alen;

    if (!pm || pm->env || pm->ename ||
	PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu ||
	(pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			   PM_UNSET | PM_EXPORTED | PM_UNIQUE | PM_ARRAY_EXPOSED |
			   PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z | PM_LOWER |
			   PM_UPPER | PM_NAMEDDIR)))
	return 0;
    queue_signals();
    /* Copy s BEFORE psh_slab_materialize(pm) in case s aliases pm's slab */
    elem = (char *)zalloc(len + 1);
    if (len)
	memcpy(elem, s, len);
    elem[len] = '\0';
    if (psh_arr_slab_mask)
	psh_slab_materialize(pm);
    if (psh_num_arr_mask)
	psh_num_arr_flush_and_drop(pm);
    pm->node.flags &= ~PM_DEFAULTED;
    old = pm->u.arr;
#ifndef ZSH_MEM
    if (psh_arr_caps || psh_arr_caps_ensure()) {
	struct psh_arr_cap *ac =
	    &psh_arr_caps[((uintptr_t)pm >> 4) & (PSH_ARR_CAP_SIZE - 1)];
	size_t cur_cap;
	if (old && ac->pm == pm && ac->arr == old) {
	    alen = ac->len;
	    cur_cap = ac->cap;
	} else {
	    alen = old ? (size_t)(array_length_owned(pm) ?
				  array_length_full(pm, old) : arrlen(old)) : 0;
	    cur_cap = 0;
	}
	if (cur_cap >= alen + 2) {
	    new_arr = old;
	} else {
	    size_t ncap = cur_cap ? cur_cap : 16;
	    while (ncap < alen + 2)
		ncap = (ncap < 65536) ? (ncap << 1) : (ncap + (ncap >> 1));
	    new_arr = old ? (char **)zrealloc(old, ncap * sizeof(char *)) :
			    (char **)zalloc(ncap * sizeof(char *));
	    pm->u.arr = new_arr;
	    cur_cap = ncap;
	}
	new_arr[alen] = elem;
	new_arr[alen + 1] = NULL;
	ac->pm = pm;
	ac->arr = new_arr;
	ac->len = alen + 1;
	ac->cap = cur_cap;
    } else
#endif
    {
	alen = old ? (size_t)arrlen(old) : 0;
	new_arr = old ? (char **)zrealloc(old, (alen + 2) * sizeof(char *)) :
			(char **)zalloc((alen + 2) * sizeof(char *));
	new_arr[alen] = elem;
	new_arr[alen + 1] = NULL;
	pm->u.arr = new_arr;
    }
    if (alen + 1 >= 64) {
	unsigned aslot = ((size_t)pm >> 4) & 63;
	array_lengths[aslot].pm = pm;
	array_lengths[aslot].array = pm->u.arr;
	array_lengths[aslot].bound = (unsigned)(alen + 1);
    }
    unqueue_signals();
    return 1;
}

/**/
int
psh_pm_arr_elem_set(Param pm, zlong idx1, const char *s, size_t len, int augment)
{
    size_t alen, pos;
    char **old, **new_arr;

    if (idx1 <= 0 || idx1 > INT_MAX || !pm || pm->env || pm->ename ||
	PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu ||
	(pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			   PM_UNSET | PM_EXPORTED | PM_UNIQUE | PM_ARRAY_EXPOSED |
			   PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z | PM_LOWER |
			   PM_UPPER | PM_NAMEDDIR)))
	return 0;
    queue_signals();
    {
	char *slab_dup = NULL;
	if (psh_arr_slab_mask && psh_slab_find_slot(pm) >= 0) {
	    slab_dup = (char *)zalloc(len + 1);
	    if (len) memcpy(slab_dup, s, len);
	    slab_dup[len] = '\0';
	    s = slab_dup;
	    psh_slab_materialize(pm);
	}
	pos = (size_t)(idx1 - 1);
	old = pm->u.arr;
	alen = old ? (size_t)(array_length_owned(pm) ?
			      array_length_full(pm, old) : arrlen(old)) : 0;
	if (pos >= alen) {
	    size_t new_len = pos + 1, i;
	    if (new_len > alen + 4096) {
		if (slab_dup) zsfree(slab_dup);
		unqueue_signals();
		return 0;
	    }
	    if (psh_num_arr_mask)
		psh_num_arr_flush_and_drop(pm);
#ifndef ZSH_MEM
	    if (psh_arr_caps || psh_arr_caps_ensure()) {
		struct psh_arr_cap *ac =
		    &psh_arr_caps[((uintptr_t)pm >> 4) & (PSH_ARR_CAP_SIZE - 1)];
		size_t cur_cap = (old && ac->pm == pm && ac->arr == old) ? ac->cap : 0;
		if (cur_cap >= new_len + 1) {
		    new_arr = old;
		} else {
		    size_t ncap = cur_cap ? cur_cap : 16;
		    while (ncap < new_len + 1)
			ncap = (ncap < 65536) ? (ncap << 1) : (ncap + (ncap >> 1));
		    new_arr = old ? (char **)zrealloc(old, ncap * sizeof(char *)) :
				    (char **)zalloc(ncap * sizeof(char *));
		    pm->u.arr = new_arr;
		    cur_cap = ncap;
		}
		for (i = alen; i < pos; i++)
		    new_arr[i] = ztrdup("");
		if (slab_dup) {
		    new_arr[pos] = slab_dup;
		    slab_dup = NULL;
		} else {
		    char *ns = (char *)zalloc(len + 1);
		    if (len) memcpy(ns, s, len);
		    ns[len] = '\0';
		    new_arr[pos] = ns;
		}
		new_arr[new_len] = NULL;
		ac->pm = pm;
		ac->arr = new_arr;
		ac->len = new_len;
		ac->cap = cur_cap;
	    } else
#endif
	    {
		new_arr = old ? (char **)zrealloc(old, (new_len + 1) * sizeof(char *)) :
				(char **)zalloc((new_len + 1) * sizeof(char *));
		for (i = alen; i < pos; i++)
		    new_arr[i] = ztrdup("");
		if (slab_dup) {
		    new_arr[pos] = slab_dup;
		    slab_dup = NULL;
		} else {
		    char *ns = (char *)zalloc(len + 1);
		    if (len) memcpy(ns, s, len);
		    ns[len] = '\0';
		    new_arr[pos] = ns;
		}
		new_arr[new_len] = NULL;
		pm->u.arr = new_arr;
	    }
	    pm->node.flags &= ~PM_DEFAULTED;
	    if (new_len >= 64) {
		unsigned aslot = ((size_t)pm >> 4) & 63;
		array_lengths[aslot].pm = pm;
		array_lengths[aslot].array = pm->u.arr;
		array_lengths[aslot].bound = (unsigned)new_len;
	    }
	    unqueue_signals();
	    return 1;
	}

	psh_num_arr_touch_elem(pm, pos, augment);
	pm->node.flags &= ~PM_DEFAULTED;
	if (!augment) {
	    char *ns = slab_dup;
	    if (!ns) {
		ns = (char *)zalloc(len + 1);
		if (len) memcpy(ns, s, len);
		ns[len] = '\0';
	    }
	    psh_invalidate_elem_cap_one(pm, (size_t)idx1);
	    zsfree(pm->u.arr[pos]);
	    pm->u.arr[pos] = ns;
	} else if (len > 0) {
	    if (!pm->u.arr[pos] || !pm->u.arr[pos][0]) {
		char *ns = slab_dup;
		if (!ns) {
		    ns = (char *)zalloc(len + 1);
		    memcpy(ns, s, len);
		    ns[len] = '\0';
		}
		psh_invalidate_elem_cap_one(pm, (size_t)idx1);
		zsfree(pm->u.arr[pos]);
		pm->u.arr[pos] = ns;
	    } else {
#ifndef ZSH_MEM
		psh_append_elem_owned(pm, (size_t)idx1, &pm->u.arr[pos], s, len);
#else
		size_t olen = strlen(pm->u.arr[pos]);
		char *ns = (char *)zalloc(olen + len + 1);
		memcpy(ns, pm->u.arr[pos], olen);
		memcpy(ns + olen, s, len);
		ns[olen + len] = '\0';
		zsfree(pm->u.arr[pos]);
		pm->u.arr[pos] = ns;
#endif
		if (slab_dup) zsfree(slab_dup);
	    }
	} else if (slab_dup) {
	    zsfree(slab_dup);
	}
    }
    unqueue_signals();
    return 1;
}

/**/
int
psh_pm_assoc_clear(Param pm)
{
    HashTable ht;
    if (!pm || pm->env ||
	PM_TYPE(pm->node.flags) != PM_HASHED ||
	pm->gsu.h != &stdhash_gsu ||
	(pm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL | PM_TIED |
			   PM_UNSET | PM_EXPORTED | PM_LEFT | PM_RIGHT_B |
			   PM_RIGHT_Z | PM_LOWER | PM_UPPER | PM_NAMEDDIR)))
	return 0;
    queue_signals();
    pm->node.flags &= ~PM_DEFAULTED;
    ht = pm->u.hash;
    if (!ht) {
	pm->u.hash = newparamtable(17, pm->node.nam);
    } else if (ht->freenode == freeparamnode && ht->hsize <= 8192) {
	/* Empty in place preserving bucket table size (avoids repeated rehashes) */
	if (ht->ct > 0) {
	    int i;
	    for (i = 0; i < ht->hsize; i++) {
		HashNode hn = ht->nodes[i], nxt;
		ht->nodes[i] = NULL;
		while (hn) {
		    nxt = hn->next;
		    freeparamnode(hn);
		    hn = nxt;
		}
	    }
	    ht->ct = 0;
	}
    } else {
	hashsetfn(pm, newparamtable(17, pm->node.nam));
    }
    unqueue_signals();
    return 1;
}

/**/
int
psh_pm_assoc_get(Param pm, const char *key, size_t klen,
		 const char **val_out, size_t *vlen_out)
{
    HashTable ht;
    unsigned hv = 0, hsize, bucket;
    const unsigned char *p = (const unsigned char *)key;
    size_t i;
    HashNode hp;
    Param epm;

    if (!pm || PM_TYPE(pm->node.flags) != PM_HASHED ||
	pm->gsu.h != &stdhash_gsu || !pm->u.hash ||
	(pm->node.flags & (PM_UNSET | PM_AUTOLOAD | PM_SPECIAL |
			   PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z |
			   PM_LOWER | PM_UPPER)))
	return -1;
    ht = pm->u.hash;
    if (ht->getnode != getparamnode || ht->hash != hasher ||
	ht->cmpnodes != strcmp)
	return -1;
    for (i = 0; i < klen; i++)
	hv += (hv << 5) + p[i];
    hsize = (unsigned)ht->hsize;
    bucket = ((hsize & (hsize - 1)) == 0) ? (hv & (hsize - 1)) : (hv % hsize);
    for (hp = ht->nodes[bucket]; hp; hp = hp->next) {
	if (memcmp(hp->nam, key, klen) == 0 && hp->nam[klen] == '\0')
	    break;
    }
    if (!hp)
	return 0; /* absent */
    epm = (Param)hp;
    if ((epm->node.flags & (PM_UNSET | PM_SPECIAL | PM_LEFT | PM_RIGHT_B |
			    PM_RIGHT_Z | PM_LOWER | PM_UPPER)) ||
	PM_TYPE(epm->node.flags) != PM_SCALAR ||
	epm->gsu.s != &stdscalar_gsu)
	return -1;
    *val_out = epm->u.str ? epm->u.str : "";
    *vlen_out = (*val_out)[0] ? ((*val_out)[1] ? strlen(*val_out) : 1) : 0;
    return 1; /* found */
}

/**/
int
psh_pm_assoc_set(Param pm, const char *key, size_t klen,
		 const char *val, size_t vlen)
{
    HashTable ht;
    unsigned hv = 0, hsize, bucket;
    const unsigned char *p = (const unsigned char *)key;
    size_t i;
    HashNode hp;
    Param epm;

    if (!pm || pm->env || PM_TYPE(pm->node.flags) != PM_HASHED ||
	pm->gsu.h != &stdhash_gsu ||
	(pm->node.flags & (PM_UNSET | PM_AUTOLOAD | PM_READONLY | PM_RESTRICTED |
			   PM_EXPORTED | PM_NAMEDDIR | PM_TIED | PM_SPECIAL |
			   PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z | PM_LOWER |
			   PM_UPPER)))
	return 0;
    ht = pm->u.hash;
    if (!ht) {
	queue_signals();
	ht = pm->u.hash = newparamtable(17, pm->node.nam);
	unqueue_signals();
    }
    if (ht->getnode != getparamnode || ht->addnode != addhashnode ||
	ht->hash != hasher || ht->cmpnodes != strcmp)
	return 0;

    for (i = 0; i < klen; i++)
	hv += (hv << 5) + p[i];
    queue_signals();
    hsize = (unsigned)ht->hsize;
    bucket = ((hsize & (hsize - 1)) == 0) ? (hv & (hsize - 1)) : (hv % hsize);
    for (hp = ht->nodes[bucket]; hp; hp = hp->next) {
	if (memcmp(hp->nam, key, klen) == 0 && hp->nam[klen] == '\0')
	    break;
    }
    if (hp) {
	epm = (Param)hp;
	if ((epm->node.flags & (PM_READONLY | PM_RESTRICTED | PM_SPECIAL |
				PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z |
				PM_LOWER | PM_UPPER)) ||
	    PM_TYPE(epm->node.flags) != PM_SCALAR ||
	    epm->gsu.s != &stdscalar_gsu) {
	    unqueue_signals();
	    return 0;
	}
	{
	    char *ns = (char *)zalloc(vlen + 1);
	    if (vlen) memcpy(ns, val, vlen);
	    ns[vlen] = '\0';
	    epm->node.flags &= ~PM_UNSET;
	    invalidate_scalar_cursor(epm);
	    zsfree(epm->u.str);
	    epm->u.str = ns;
	}
	unqueue_signals();
	return 1;
    }

    if (param_pool) {
	epm = param_pool;
	param_pool = (Param)epm->node.next;
	param_pool_count--;
	memset(epm, 0, sizeof(*epm));
    } else {
	epm = (Param)zshcalloc(sizeof(*epm));
    }
    epm->node.flags = PM_SCALAR | PM_HASHELEM;
    epm->gsu.s = &stdscalar_gsu;
    {
	char *ns = (char *)zalloc(vlen + 1);
	if (vlen) memcpy(ns, val, vlen);
	ns[vlen] = '\0';
	epm->u.str = ns;
    }
    {
	char *kdup = (char *)zalloc(klen + 1);
	memcpy(kdup, key, klen);
	kdup[klen] = '\0';
	if (ht->ct + 1 < ht->hsize * 2) {
	    epm->node.nam = kdup;
	    epm->node.next = ht->nodes[bucket];
	    ht->nodes[bucket] = &epm->node;
	    ht->ct++;
	} else {
	    addhashnode(ht, kdup, epm);
	}
    }
    unqueue_signals();
    return 1;
}

/* Empty dummy function for special hash parameters. */

/**/
static void
shempty(void)
{
}

/*
 * Create a simple special hash parameter.
 *
 * This is for hashes added internally --- it's not possible to add
 * special hashes from shell commands.  It's currently used
 * - by addparamdef() for special parameters in the zsh/parameter
 *   module
 * - by ztie for special parameters tied to databases.
 */

/**/
mod_export Param
createspecialhash(char *name, GetNodeFunc get, ScanTabFunc scan, int flags)
{
    Param pm;
    HashTable ht;

    if (!(pm = createparam(name, PM_SPECIAL|PM_HASHED|flags)))
	return NULL;

    /*
     * If there's an old parameter, we'll put the new one at
     * the current locallevel, so that the old parameter is
     * exposed again after leaving the function.  Otherwise,
     * we'll leave it alone.  Usually this means the parameter
     * will stay in place until explicitly unloaded, however
     * if the parameter was previously unset within a function
     * we'll inherit the level of that function and follow the
     * standard convention that the parameter remains local
     * even if unset.
     *
     * These semantics are similar to those of a normal parameter set
     * within a function without a local definition.
     */
    if (pm->old)
	psh_scope_setlevel(pm, locallevel);
    pm->gsu.h = (flags & PM_READONLY) ? &stdhash_gsu :
	&nullsethash_gsu;
    pm->u.hash = ht = newhashtable(0, name, NULL);

    ht->hash        = hasher;
    ht->emptytable  = (TableFunc) shempty;
    ht->filltable   = NULL;
    ht->addnode     = (AddNodeFunc) shempty;
    ht->getnode     = ht->getnode2 = get;
    ht->removenode  = (RemoveNodeFunc) shempty;
    ht->disablenode = NULL;
    ht->enablenode  = NULL;
    ht->freenode    = (FreeNodeFunc) shempty;
    ht->printnode   = printparamnode;
    ht->scantab     = scan;

    return pm;
}


/*
 * Copy a parameter
 *
 * If fakecopy is set, we are just saving the details of a special
 * parameter.  Otherwise, the result will be used as a real parameter
 * and we need to do more work.
 */

/**/
void
copyparam(Param tpm, Param pm, int fakecopy)
{
    /*
     * Note that tpm, into which we're copying, may not be in permanent
     * storage.  However, the values themselves are later used directly
     * to set the parameter, so must be permanently allocated (in accordance
     * with sets.?fn() usage).
     */
    tpm->node.flags = pm->node.flags;
    tpm->base = pm->base;
    tpm->width = pm->width;
    tpm->level = pm->level;
    if (!fakecopy) {
	tpm->old = pm->old;
	tpm->node.flags &= ~PM_SPECIAL;
    }
    switch (PM_TYPE(pm->node.flags)) {
    case PM_SCALAR:
	tpm->u.str = ztrdup(pm->gsu.s->getfn(pm));
	break;
    case PM_INTEGER:
	tpm->u.val = pm->gsu.i->getfn(pm);
	break;
    case PM_EFLOAT:
    case PM_FFLOAT:
	tpm->u.dval = pm->gsu.f->getfn(pm);
	break;
    case PM_ARRAY:
	tpm->u.arr = zarrdup(getarrayreadonly(pm));
	break;
    case PM_HASHED:
	tpm->u.hash = copyparamtable(pm->gsu.h->getfn(pm), pm->node.nam);
	break;
    }
    /*
     * If the value is going to be passed as a real parameter (e.g. this is
     * called from inside an associative array), we need the gets and sets
     * functions to be useful.
     *
     * In this case we assume the saved parameter is not itself special,
     * so we just use the standard functions.  This is also why we switch off
     * PM_SPECIAL.
     */
    if (!fakecopy)
	assigngetset(tpm);
}

/* Return 1 if the string s is a valid identifier, else return 0. */

/**/
mod_export int
isident(char *s)
{
    char *ss;

    if (!*s)			/* empty string is definitely not valid */
	return 0;

    if (idigit(*s)) {
	/* If the first character is `s' is a digit, then all must be */
	for (ss = ++s; *ss; ss++)
	    if (!idigit(*ss))
		break;
    } else {
	/* Find the first character in `s' not in the iident type table */
	ss = itype_end(s, IIDENT, 0);
    }

    /* If the next character is not [, then it is *
     * definitely not a valid identifier.         */
    if (!*ss)
	return 1;
    if (s == ss)
	return 0;
    if (*ss != '[')
	return 0;

    /* Require balanced [ ] pairs with something between */
    if (!(ss = parse_subscript(++ss, 1, ']')))
	return 0;
    untokenize(s);
    return !ss[1];
}

/*
 * Parse a single argument to a parameter subscript.
 * The subscripts starts at *str; *str is updated (input/output)
 *
 * *inv is set to indicate if the subscript is reversed (output)
 * v is the Value for the parameter being accessed (input; note
 *  v->isarr may be modified, and if v is a hash the parameter will
 *  be updated to the element of the hash)
 * a2 is 1 if this is the second subscript of a range (input)
 * *w is only set if we need to find the end of a word (input; should
 *  be set to 0 by the caller).
 *
 * The final two arguments are to support multibyte characters.
 * If supplied they are set to the length of the character before
 * the index position and the one at the index position.  If
 * multibyte characters are not in use they are set to 1 for
 * consistency.  Note they aren't fully handled if a2 is non-zero,
 * since they aren't needed.
 *
 * Returns a raw offset into the value from the start or end (i.e.
 * after the arithmetic for Meta and possible multibyte characters has
 * been taken into account).  This actually gives the offset *after*
 * the character in question; subtract *prevcharlen if necessary.
 */

/* Short-circuit in address order: a NUL or non-ASCII byte stops the probe
 * before any later byte is read.  No allocation padding is required. */
#define ASCII_INDEX8(p) \
    ((unsigned char)(p)[0] - 1U < 127U && \
     (unsigned char)(p)[1] - 1U < 127U && \
     (unsigned char)(p)[2] - 1U < 127U && \
     (unsigned char)(p)[3] - 1U < 127U && \
     (unsigned char)(p)[4] - 1U < 127U && \
     (unsigned char)(p)[5] - 1U < 127U && \
     (unsigned char)(p)[6] - 1U < 127U && \
     (unsigned char)(p)[7] - 1U < 127U)

/* Bounded sequential cursor cache for scalar character indexing in getarg().
 * Active only for standard PM_SCALAR values in stateless modes (NO_MULTIBYTE
 * or UTF-8 MULTIBYTE) and invalidated on scalar mutation, unsetting, freeing,
 * or getsparam() external pointer exposure. */
#define SCALAR_INDEX_CACHE_SIZE 8

struct scalar_index_cursor {
    Param pm;
    const char *str;
    zlong char_pos;
    zlong byte_off;
    zlong char_len;
    zlong byte_len;
    int lastcharlen;
    unsigned char mb;
    unsigned char has_len;
    unsigned long gen;
};

static struct scalar_index_cursor scalar_index_cache[SCALAR_INDEX_CACHE_SIZE];
static unsigned long scalar_index_gen = 1;

static inline void
invalidate_scalar_cursor_only(Param pm)
{
    struct scalar_index_cursor *e =
	&scalar_index_cache[((uintptr_t)pm >> 4) & (SCALAR_INDEX_CACHE_SIZE - 1)];
    if (e->pm == pm)
	e->pm = NULL;
}

static inline void
invalidate_scalar_cursor(Param pm)
{
    invalidate_scalar_cursor_only(pm);
    psh_invalidate_scalar_cap(pm);
}

static inline void
invalidate_all_scalar_cursors(void)
{
    if (!++scalar_index_gen) {
	memset(scalar_index_cache, 0, sizeof(scalar_index_cache));
	scalar_index_gen = 1;
    }
    psh_invalidate_all_scalar_caps();
}

/* Walk backwards k > 0 characters from endp = s + slen.
 * In byte mode (!mb): exact for all bytes including Meta pairs (Meta 0x83
 * never appears as the second byte of a Meta escape).
 * In UTF-8 mode (mb): handles pure-ASCII non-Meta tails and returns 0 if any
 * non-ASCII or Meta byte is reached so the caller falls back to forward scan.
 * Returns:
 *   1: stepped k chars cleanly; *pos_out = start of k-th char from end,
 *      *charlen_out = byte length of char at *pos_out.
 *  -1: fewer than k chars before endp; *pos_out = s.
 *   0: mb mode encountered non-ASCII or Meta; caller must fall back. */
static inline int
scalar_step_back(const char *s, const char *endp, zlong k,
		 unsigned char mb, const char **pos_out, int *charlen_out)
{
    const char *p = endp;
    int clen = 1;

    if (!mb) {
	while (k > 0 && p > s) {
	    if (k >= 8 && p - s >= 9 && p[-9] != Meta &&
		ASCII_INDEX8(p - 8)) {
		p -= 8;
		k -= 8;
		clen = 1;
	    } else if (p - s >= 2 && p[-2] == Meta) {
		p -= 2;
		k--;
		clen = 2;
	    } else {
		p--;
		k--;
		clen = 1;
	    }
	}
	*pos_out = p;
	if (charlen_out)
	    *charlen_out = clen;
	return k == 0 ? 1 : -1;
    }

    while (k > 0 && p > s) {
	if (k >= 8 && p - s >= 9 && p[-9] != Meta &&
	    ASCII_INDEX8(p - 8)) {
	    p -= 8;
	    k -= 8;
	    clen = 1;
	} else if ((unsigned char)p[-1] <= 0x7f &&
		   (p - s < 2 || p[-2] != Meta)) {
	    p--;
	    k--;
	    clen = 1;
	} else {
	    return 0;
	}
    }
    *pos_out = p;
    if (charlen_out)
	*charlen_out = clen;
    return k == 0 ? 1 : -1;
}

static void
scalar_get_cached_len(Param pm, const char *s, unsigned char mb,
		      zlong *char_len_out, zlong *byte_len_out)
{
    struct scalar_index_cursor *ce;
    zlong clen, blen;

    queue_signals();
    ce = &scalar_index_cache[((uintptr_t)pm >> 4) &
			     (SCALAR_INDEX_CACHE_SIZE - 1)];
    if (ce->gen == scalar_index_gen && ce->pm == pm &&
	ce->str == s && ce->mb == mb && ce->has_len) {
	clen = ce->char_len;
	blen = ce->byte_len;
	unqueue_signals();
	if (char_len_out)
	    *char_len_out = clen;
	if (byte_len_out)
	    *byte_len_out = blen;
	return;
    }
    unqueue_signals();

    if (!mb) {
	const char *t = s;
	clen = 0;
	while (*t) {
	    if (ASCII_INDEX8(t)) {
		t += 8;
		clen += 8;
	    } else {
		t += 1 + (*t == Meta);
		clen++;
	    }
	}
	blen = (zlong)(t - s);
    } else {
	clen = (zlong)MB_METASTRLEN((char *)s);
	blen = (zlong)strlen(s);
    }

    queue_signals();
    ce = &scalar_index_cache[((uintptr_t)pm >> 4) &
			     (SCALAR_INDEX_CACHE_SIZE - 1)];
    if (ce->gen != scalar_index_gen || ce->pm != pm ||
	ce->str != s || ce->mb != mb) {
	ce->pm = pm;
	ce->str = s;
	ce->char_pos = 0;
	ce->byte_off = 0;
	ce->lastcharlen = 1;
	ce->mb = mb;
	ce->gen = scalar_index_gen;
    }
    ce->char_len = clen;
    ce->byte_len = blen;
    ce->has_len = 1;
    unqueue_signals();

    if (char_len_out)
	*char_len_out = clen;
    if (byte_len_out)
	*byte_len_out = blen;
}

static inline void
scalar_store_cursor(Param pm, const char *s, unsigned char mb,
		    zlong char_pos, zlong byte_off, int lastcharlen)
{
    struct scalar_index_cursor *ce =
	&scalar_index_cache[((uintptr_t)pm >> 4) &
			    (SCALAR_INDEX_CACHE_SIZE - 1)];
    if (ce->gen != scalar_index_gen || ce->pm != pm ||
	ce->str != s || ce->mb != mb) {
	ce->pm = pm;
	ce->str = s;
	ce->mb = mb;
	ce->has_len = 0;
	ce->gen = scalar_index_gen;
    }
    ce->char_pos = char_pos;
    ce->byte_off = byte_off;
    ce->lastcharlen = lastcharlen;
}

/* Advance forward by target_chars > 0 from start (using cursor cache if hit).
 * Returns byte pointer after target_chars (or at '\0' if shorter), storing
 * remaining unconsumed chars in *rem_out and last char byte length in *lastlen_out. */
static const char *
scalar_walk_forward(Param pm, const char *s, unsigned char mb,
		    zlong target_chars, zlong *rem_out, int *lastlen_out)
{
    const char *t = s;
    zlong nchars = target_chars;
    int lastcharlen = 1;
    struct scalar_index_cursor *ce;

    queue_signals();
    ce = &scalar_index_cache[((uintptr_t)pm >> 4) &
			     (SCALAR_INDEX_CACHE_SIZE - 1)];
    if (ce->gen == scalar_index_gen && ce->pm == pm &&
	ce->str == s && ce->mb == mb && target_chars >= ce->char_pos) {
	t = s + ce->byte_off;
	nchars = target_chars - ce->char_pos;
	lastcharlen = ce->lastcharlen;
    }
    unqueue_signals();

    if (mb)
	MB_METACHARINIT();
    for (; nchars && *t;) {
	if (nchars >= 8 && ASCII_INDEX8(t)) {
	    t += 8;
	    nchars -= 8;
	    lastcharlen = 1;
	} else {
	    t += (lastcharlen = (unsigned char)*t <= 0x7f ?
		  1 : !mb ? 1 + (*t == Meta) :
		  MB_METACHARLEN((char *)t));
	    nchars--;
	}
    }
    if (!nchars) {
	queue_signals();
	scalar_store_cursor(pm, s, mb, target_chars, (zlong)(t - s),
			    lastcharlen);
	unqueue_signals();
    }
    if (rem_out)
	*rem_out = nchars;
    if (lastlen_out)
	*lastlen_out = lastcharlen;
    return t;
}

/* Fast length lookup for ${#var} in try_simple_paramsubst(). */
/**/
int
psh_fast_param_len(Param pm, zlong *out)
{
    switch (PM_TYPE(pm->node.flags)) {
    case PM_SCALAR:
	if (pm->gsu.s != &stdscalar_gsu)
	    return 0;
	{
	    char *sv = pm->u.str;
	    unsigned char mb;
	    if (!sv || !*sv) {
		*out = 0;
		return 1;
	    }
	    mb = isset(MULTIBYTE) ? 1 : 0;
	    if (!mb || psh_ctype_is_utf8()) {
		struct scalar_index_cursor *ce;
		queue_signals();
#ifndef ZSH_MEM
		if (psh_scalar_caps) {
		    struct psh_scalar_cap *sc =
			&psh_scalar_caps[((uintptr_t)pm >> 4) &
					 (PSH_SCALAR_CAP_SIZE - 1)];
		    if (sc->gen == psh_scalar_cap_gen && sc->pm == pm &&
			sc->ptr == sv && sc->ascii) {
			*out = (zlong)sc->len;
			unqueue_signals();
			return 1;
		    }
		}
#endif
		ce = &scalar_index_cache[((uintptr_t)pm >> 4) &
					 (SCALAR_INDEX_CACHE_SIZE - 1)];
		if (ce->gen == scalar_index_gen && ce->pm == pm &&
		    ce->str == sv && ce->mb == mb && ce->has_len) {
		    *out = ce->char_len;
		    unqueue_signals();
		    return 1;
		}
		unqueue_signals();
		scalar_get_cached_len(pm, sv, mb, out, NULL);
	    } else {
		*out = (zlong)MB_METASTRLEN(sv);
	    }
	    return 1;
	}
    case PM_ARRAY:
	if (isset(KSHARRAYS) || pm->gsu.a != &stdarray_gsu)
	    return 0;
	{
	    size_t scount;
	    if (psh_slab_count(pm, &scount)) {
		*out = (zlong)scount;
		return 1;
	    }
	}
	*out = pm->u.arr ? (zlong)(array_length_owned(pm) ?
				   array_length_full(pm, pm->u.arr) :
				   arrlen(pm->u.arr)) : 0;
	return 1;
    case PM_INTEGER:
	if (pm->gsu.i != &stdinteger_gsu ||
	    (pm->base != 0 && pm->base != 10 && pm->base != -10))
	    return 0;
	{
	    zlong iv = pm->u.val;
	    zulong uv = (iv < 0) ? (zulong)0 - (zulong)iv : (zulong)iv;
	    zlong digits = (iv < 0) ? 1 : 0;
	    do {
		digits++;
		uv /= 10;
	    } while (uv);
	    *out = digits;
	    return 1;
	}
    default:
	return 0;
    }
}

/* Fast 1-based (positive or negative) single-element lookup for $var[idx] /
 * ${var[idx]} in try_simple_paramsubst(). Reuses array_lengths[] and
 * scalar_index_cache[]. */
/**/
int
psh_fast_param_elem(Param pm, zlong idx, const char **val_out, size_t *len_out)
{
    if (idx == 0 || idx > (zlong)0x7fffffff || idx < -(zlong)0x7fffffff ||
	isset(KSHARRAYS))
	return 0;

    switch (PM_TYPE(pm->node.flags)) {
    case PM_ARRAY: {
	char **arr;
	zlong pos;
	int owned;
	if (pm->gsu.a != &stdarray_gsu)
	    return 0;
	psh_num_arr_flush(pm);
	owned = array_length_owned(pm);
	arr = pm->u.arr;
	if (idx > 0) {
	    if (!arr || !(owned ? array_length_ge(pm, arr, (unsigned)idx)
				: arrlen_ge(arr, (unsigned)idx))) {
		if (unset(UNSET))
		    return 0;
		*val_out = "";
		*len_out = 0;
		return 1;
	    }
	    pos = idx - 1;
	} else {
	    zlong alen = arr ? (zlong)(owned ? array_length_full(pm, arr)
					     : arrlen(arr)) : 0;
	    pos = alen + idx;
	    if (pos < 0 || pos >= alen) {
		if (unset(UNSET))
		    return 0;
		*val_out = "";
		*len_out = 0;
		return 1;
	    }
	}
	*val_out = arr[pos];
	*len_out = strlen(*val_out);
	return 1;
    }
    case PM_SCALAR: {
	const char *s, *t;
	int lastcharlen = 1;
	unsigned char mb = isset(MULTIBYTE) ? 1 : 0;

	if (pm->gsu.s != &stdscalar_gsu)
	    return 0;
	if (mb && !psh_ctype_is_utf8())
	    return 0;
	s = pm->u.str;
	if (!s || !*s) {
	    *val_out = "";
	    *len_out = 0;
	    return 1;
	}
	if (idx > 0) {
	    zlong nchars = idx;
	    struct scalar_index_cursor *ce;

	    queue_signals();
	    ce = &scalar_index_cache[((uintptr_t)pm >> 4) &
				     (SCALAR_INDEX_CACHE_SIZE - 1)];
	    t = s;
	    if (ce->gen == scalar_index_gen && ce->pm == pm &&
		ce->str == s && ce->mb == mb && idx >= ce->char_pos) {
		t = s + ce->byte_off;
		nchars = idx - ce->char_pos;
		lastcharlen = ce->lastcharlen;
	    }
	    if (mb)
		MB_METACHARINIT();
	    for (; nchars && *t;) {
		if (nchars >= 8 && ASCII_INDEX8(t)) {
		    t += 8;
		    nchars -= 8;
		    lastcharlen = 1;
		} else {
		    t += (lastcharlen = (unsigned char)*t <= 0x7f ?
			  1 : !mb ? 1 + (*t == Meta) :
			  MB_METACHARLEN((char *)t));
		    nchars--;
		}
	    }
	    if (nchars) {
		unqueue_signals();
		*val_out = "";
		*len_out = 0;
		return 1;
	    }
	    if (ce->gen != scalar_index_gen || ce->pm != pm ||
		ce->str != s || ce->mb != mb) {
		ce->pm = pm;
		ce->str = s;
		ce->mb = mb;
		ce->has_len = 0;
		ce->gen = scalar_index_gen;
	    }
	    ce->char_pos = idx;
	    ce->byte_off = (zlong)(t - s);
	    ce->lastcharlen = lastcharlen;
	    unqueue_signals();

	    *val_out = t - lastcharlen;
	    *len_out = (size_t)lastcharlen;
	    return 1;
	} else {
	    struct scalar_index_cursor *ce;
	    zlong slen = -1, clen = -1, rem = 0;
	    const char *pos;
	    int rc;

	    queue_signals();
	    ce = &scalar_index_cache[((uintptr_t)pm >> 4) &
				     (SCALAR_INDEX_CACHE_SIZE - 1)];
	    if (ce->gen == scalar_index_gen && ce->pm == pm &&
		ce->str == s && ce->mb == mb && ce->has_len) {
		clen = ce->char_len;
		slen = ce->byte_len;
	    }
	    unqueue_signals();

	    if (slen < 0)
		slen = (zlong)strlen(s);
	    rc = scalar_step_back(s, s + slen, -idx, mb, &pos, &lastcharlen);
	    if (rc > 0) {
		*val_out = pos;
		*len_out = (size_t)lastcharlen;
		return 1;
	    }
	    if (rc < 0) {
		*val_out = "";
		*len_out = 0;
		return 1;
	    }
	    if (clen < 0)
		scalar_get_cached_len(pm, s, mb, &clen, &slen);
	    if (clen + idx + 1 < 1) {
		*val_out = "";
		*len_out = 0;
		return 1;
	    }
	    t = scalar_walk_forward(pm, s, mb, clen + idx + 1, &rem,
				    &lastcharlen);
	    if (rem) {
		*val_out = "";
		*len_out = 0;
		return 1;
	    }
	    *val_out = t - lastcharlen;
	    *len_out = (size_t)lastcharlen;
	    return 1;
	}
    }
    default:
	return 0;
    }
}

/* Fast scalar slice lookup for $var[idx1,idx2] / ${var[idx1,idx2]} in
 * try_simple_paramsubst(). Handles positive and negative indices in O(|idx|)
 * for tail slices and single-pass with scalar_index_cache[] for forward slices. */
/**/
int
psh_fast_param_slice(Param pm, zlong idx1, zlong idx2,
		     const char **val_out, size_t *len_out)
{
    const char *s, *startp, *stopp;
    unsigned char mb;
    zlong slen = -1, clen = -1;
    struct scalar_index_cursor *ce;

    if (idx1 == 0 || idx2 == 0 ||
	idx1 > (zlong)0x7fffffff || idx1 < -(zlong)0x7fffffff ||
	idx2 > (zlong)0x7fffffff || idx2 < -(zlong)0x7fffffff ||
	isset(KSHARRAYS) ||
	PM_TYPE(pm->node.flags) != PM_SCALAR ||
	pm->gsu.s != &stdscalar_gsu)
	return 0;

    mb = isset(MULTIBYTE) ? 1 : 0;
    if (mb && !psh_ctype_is_utf8())
	return 0;

    s = pm->u.str;
    if (!s || !*s) {
	*val_out = "";
	*len_out = 0;
	return 1;
    }

    if (idx1 > 0 && idx2 > 0) {
	zlong rem = 0;
	int lastcharlen = 1;
	const char *t;
	zlong span;

	if (idx1 > idx2) {
	    *val_out = "";
	    *len_out = 0;
	    return 1;
	}
	if (idx1 == 1) {
	    startp = s;
	    t = s;
	} else {
	    t = scalar_walk_forward(pm, s, mb, idx1 - 1, &rem, &lastcharlen);
	    if (rem || !*t) {
		*val_out = "";
		*len_out = 0;
		return 1;
	    }
	    startp = t;
	}
	span = idx2 - idx1 + 1;
	if (mb)
	    MB_METACHARINIT();
	while (span && *t) {
	    if (span >= 8 && ASCII_INDEX8(t)) {
		t += 8;
		span -= 8;
		lastcharlen = 1;
	    } else {
		t += (lastcharlen = (unsigned char)*t <= 0x7f ?
		      1 : !mb ? 1 + (*t == Meta) :
		      MB_METACHARLEN((char *)t));
		span--;
	    }
	}
	if (!span) {
	    queue_signals();
	    scalar_store_cursor(pm, s, mb, idx2, (zlong)(t - s), lastcharlen);
	    unqueue_signals();
	}
	*val_out = startp;
	*len_out = (size_t)(t - startp);
	return 1;
    }

    /* Check cached byte_len / char_len for negative-index paths. */
    queue_signals();
    ce = &scalar_index_cache[((uintptr_t)pm >> 4) &
			     (SCALAR_INDEX_CACHE_SIZE - 1)];
    if (ce->gen == scalar_index_gen && ce->pm == pm &&
	ce->str == s && ce->mb == mb && ce->has_len) {
	clen = ce->char_len;
	slen = ce->byte_len;
    }
    unqueue_signals();

    if (idx1 < 0 && idx2 < 0) {
	const char *endp;
	int rc2 = 1, rc1;

	if (idx1 > idx2) {
	    *val_out = "";
	    *len_out = 0;
	    return 1;
	}
	if (slen < 0)
	    slen = (zlong)strlen(s);
	endp = s + slen;
	if (idx2 == -1) {
	    stopp = endp;
	} else {
	    rc2 = scalar_step_back(s, endp, -idx2 - 1, mb, &stopp, NULL);
	    if (rc2 < 0 || (rc2 > 0 && stopp == s)) {
		*val_out = "";
		*len_out = 0;
		return 1;
	    }
	}
	if (rc2 > 0) {
	    rc1 = scalar_step_back(s, stopp, idx2 - idx1 + 1, mb, &startp, NULL);
	    if (rc1 != 0) {
		*val_out = startp;
		*len_out = (size_t)(stopp - startp);
		return 1;
	    }
	}
    } else if (idx1 > 0 && idx2 < 0) {
	const char *endp;
	int rc2 = 1;

	if (slen < 0)
	    slen = (zlong)strlen(s);
	endp = s + slen;
	if (idx2 == -1) {
	    stopp = endp;
	} else {
	    rc2 = scalar_step_back(s, endp, -idx2 - 1, mb, &stopp, NULL);
	    if (rc2 < 0 || (rc2 > 0 && stopp == s)) {
		*val_out = "";
		*len_out = 0;
		return 1;
	    }
	}
	if (rc2 > 0) {
	    if (idx1 == 1) {
		startp = s;
	    } else {
		zlong rem = 0;
		startp = scalar_walk_forward(pm, s, mb, idx1 - 1, &rem, NULL);
		if (rem || startp >= stopp) {
		    *val_out = "";
		    *len_out = 0;
		    return 1;
		}
	    }
	    *val_out = startp;
	    *len_out = (size_t)(stopp - startp);
	    return 1;
	}
    }

    /* General fallback (idx1 < 0 && idx2 > 0, or UTF-8 non-ASCII tail). */
    {
	zlong cs, ce_idx, rem = 0, span;
	int lastcharlen = 1;
	const char *t;

	if (clen < 0)
	    scalar_get_cached_len(pm, s, mb, &clen, &slen);
	cs = (idx1 < 0) ? (clen + 1 + idx1) : idx1;
	if (cs < 1)
	    cs = 1;
	ce_idx = (idx2 < 0) ? (clen + 1 + idx2) : idx2;
	if (ce_idx > clen)
	    ce_idx = clen;
	if (cs > clen || ce_idx < 1 || cs > ce_idx) {
	    *val_out = "";
	    *len_out = 0;
	    return 1;
	}
	if (cs == 1) {
	    startp = s;
	    t = s;
	} else {
	    t = scalar_walk_forward(pm, s, mb, cs - 1, &rem, &lastcharlen);
	    startp = t;
	}
	if (ce_idx == clen) {
	    stopp = s + slen;
	} else {
	    span = ce_idx - cs + 1;
	    if (mb)
		MB_METACHARINIT();
	    while (span && *t) {
		if (span >= 8 && ASCII_INDEX8(t)) {
		    t += 8;
		    span -= 8;
		    lastcharlen = 1;
		} else {
		    t += (lastcharlen = (unsigned char)*t <= 0x7f ?
			  1 : !mb ? 1 + (*t == Meta) :
			  MB_METACHARLEN((char *)t));
		    span--;
		}
	    }
	    if (!span) {
		queue_signals();
		scalar_store_cursor(pm, s, mb, ce_idx, (zlong)(t - s),
				    lastcharlen);
		unqueue_signals();
	    }
	    stopp = t;
	}
	*val_out = startp;
	*len_out = (size_t)(stopp - startp);
	return 1;
    }
}

/* Fast reverse-index search for ${arr[(i)CLASS]} and ${arr[(ib:beg:)CLASS]}
 * where CLASS is a single-character ASCII bracket class encoded in 128-bit
 * mask[2].  Returns 1 with 1-based match index (or alen + 1 if not found) in
 * *res_out, or 0 to fall back to paramsubst(). */
/**/
int
psh_fast_arr_revsearch_class(Param pm, zlong beg, const uint64_t mask[2],
			     int negated, int has_posix, zlong *res_out)
{
    char **arr, **p;
    zlong r;
    const char *slab;
    size_t scount;

    if (beg < 0 || isset(KSHARRAYS) ||
	PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu)
	return 0;

    if (psh_slab_get_ascii_raw(pm, &slab, &scount)) {
	size_t idx = ((size_t)beg < scount) ? (size_t)beg : scount;
	for (; idx < scount; idx++) {
	    unsigned char c0 = (unsigned char)slab[idx << 1];
	    if ((mask[c0 >> 6] >> (c0 & 63)) & 1ULL) {
		*res_out = (zlong)idx + 1;
		return 1;
	    }
	}
	*res_out = (zlong)scount + 1;
	return 1;
    }

    psh_num_arr_flush(pm);
    arr = pm->u.arr;
    if (!arr || !*arr) {
	*res_out = 1;
	return 1;
    }
    if (beg >= 64 && queue_signal_level() && array_length_owned(pm)) {
	r = array_search_start(pm, arr, beg);
	p = arr + r;
    } else {
	for (r = 0, p = arr; r < beg && *p; r++, p++)
	    ;
    }
    for (; *p; r++, p++) {
	const char *e = *p;
	unsigned char c0 = (unsigned char)e[0];
	if (c0 == 0)
	    continue;
	if (e[1] == 0 && c0 <= 0x7f) {
	    if ((mask[c0 >> 6] >> (c0 & 63)) & 1ULL) {
		*res_out = r + 1;
		return 1;
	    }
	    continue;
	}
	if (!negated && !has_posix)
	    continue;
	return 0;
    }
    *res_out = r + 1;
    return 1;
}

/* Fast reverse-index search for ${arr[(i)lit]} / ${arr[(ib:beg:)$var]} where
 * needle is a plain literal string without glob metacharacters. */
/**/
int
psh_fast_arr_revsearch_lit(Param pm, zlong beg, const char *needle,
			   size_t nlen, zlong *res_out)
{
    char **arr, **p;
    zlong r;
    const char *slab;
    size_t scount;

    if (beg < 0 || isset(KSHARRAYS) ||
	PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu)
	return 0;

    if (nlen == 1 && psh_slab_get_ascii_raw(pm, &slab, &scount)) {
	char c0 = needle[0];
	size_t idx = ((size_t)beg < scount) ? (size_t)beg : scount;
	for (; idx < scount; idx++) {
	    if (slab[idx << 1] == c0) {
		*res_out = (zlong)idx + 1;
		return 1;
	    }
	}
	*res_out = (zlong)scount + 1;
	return 1;
    }

    psh_num_arr_flush(pm);
    arr = pm->u.arr;
    if (!arr || !*arr) {
	*res_out = 1;
	return 1;
    }
    if (beg >= 64 && queue_signal_level() && array_length_owned(pm)) {
	r = array_search_start(pm, arr, beg);
	p = arr + r;
    } else {
	for (r = 0, p = arr; r < beg && *p; r++, p++)
	    ;
    }
    if (nlen == 1) {
	char c0 = needle[0];
	for (; *p; r++, p++) {
	    const char *e = *p;
	    if (e[0] == c0 && e[1] == '\0') {
		*res_out = r + 1;
		return 1;
	    }
	}
    } else if (nlen == 0) {
	for (; *p; r++, p++) {
	    if ((*p)[0] == '\0') {
		*res_out = r + 1;
		return 1;
	    }
	}
    } else {
	char c0 = needle[0];
	for (; *p; r++, p++) {
	    const char *e = *p;
	    if (e[0] == c0 && strncmp(e + 1, needle + 1, nlen - 1) == 0 &&
		e[nlen] == '\0') {
		*res_out = r + 1;
		return 1;
	    }
	}
    }
    *res_out = r + 1;
    return 1;
}

/* Compute clamped 0-based [s0, e0] bounds and total joined byte length for
 * ${(j::)arr} or ${(j::)arr[idx1,idx2]}.  Returns 1 on success (with
 * *s0_out > *e0_out when empty), 0 to fall back. */
/**/
int
psh_fast_arr_join_prep(Param pm, int has_slice, zlong idx1, zlong idx2,
		       char ***arr_out, zlong *s0_out, zlong *e0_out,
		       size_t *len_out)
{
    char **arr;
    zlong alen, s0, e0, k;
    size_t total = 0;
    const char *slab;
    size_t scount;

    if (isset(KSHARRAYS) ||
	PM_TYPE(pm->node.flags) != PM_ARRAY ||
	pm->gsu.a != &stdarray_gsu)
	return 0;

    if (psh_slab_get_ascii_raw(pm, &slab, &scount)) {
	alen = (zlong)scount;
	if (alen == 0) {
	    *arr_out = pm->u.arr;
	    *s0_out = 1;
	    *e0_out = 0;
	    *len_out = 0;
	    return 1;
	}
	if (!has_slice) {
	    s0 = 0;
	    e0 = alen - 1;
	} else {
	    if (idx1 == 0 || idx2 == 0)
		return 0;
	    s0 = (idx1 < 0) ? (alen + idx1) : (idx1 - 1);
	    e0 = (idx2 < 0) ? (alen + idx2) : (idx2 - 1);
	    if (e0 >= alen)
		e0 = alen - 1;
	}
	if (s0 < 0 || s0 >= alen || e0 < 0 || s0 > e0) {
	    *arr_out = pm->u.arr;
	    *s0_out = 1;
	    *e0_out = 0;
	    *len_out = 0;
	    return 1;
	}
	*arr_out = pm->u.arr;
	*s0_out = s0;
	*e0_out = e0;
	*len_out = (size_t)(e0 - s0 + 1);
	return 1;
    }

    psh_num_arr_flush(pm);
    arr = pm->u.arr;
    if (!arr || !*arr) {
	*arr_out = arr;
	*s0_out = 1;
	*e0_out = 0;
	*len_out = 0;
	return 1;
    }
    if (has_slice && idx1 > 0 && idx2 > 0) {
	zlong r;
	if (idx1 > idx2) {
	    *arr_out = arr;
	    *s0_out = 1;
	    *e0_out = 0;
	    *len_out = 0;
	    return 1;
	}
	s0 = idx1 - 1;
	if (s0 >= 64 && queue_signal_level() && array_length_owned(pm)) {
	    r = array_search_start(pm, arr, s0);
	} else {
	    for (r = 0; r < s0 && arr[r]; r++)
		;
	}
	if (r < s0 || !arr[s0]) {
	    *arr_out = arr;
	    *s0_out = 1;
	    *e0_out = 0;
	    *len_out = 0;
	    return 1;
	}
	e0 = s0 - 1;
	for (k = s0; k < idx2 && arr[k]; k++) {
	    const char *e = arr[k];
	    e0 = k;
	    if (e[0])
		total += e[1] ? strlen(e) : 1;
	}
	*arr_out = arr;
	*s0_out = s0;
	*e0_out = e0;
	*len_out = total;
	return 1;
    }

    alen = (zlong)(array_length_owned(pm) ? array_length_full(pm, arr)
					  : arrlen(arr));
    if (!has_slice) {
	s0 = 0;
	e0 = alen - 1;
    } else {
	if (idx1 == 0 || idx2 == 0)
	    return 0;
	s0 = (idx1 < 0) ? (alen + idx1) : (idx1 - 1);
	e0 = (idx2 < 0) ? (alen + idx2) : (idx2 - 1);
	if (e0 >= alen)
	    e0 = alen - 1;
    }
    if (alen == 0 || s0 < 0 || s0 >= alen || e0 < 0 || s0 > e0) {
	*arr_out = arr;
	*s0_out = 1;
	*e0_out = 0;
	*len_out = 0;
	return 1;
    }
    for (k = s0; k <= e0; k++) {
	const char *e = arr[k];
	if (e[0])
	    total += e[1] ? strlen(e) : 1;
    }
    *arr_out = arr;
    *s0_out = s0;
    *e0_out = e0;
    *len_out = total;
    return 1;
}

/**/
static zlong
getarg(char **str, int *inv, Value v, int a2, zlong *w,
       int *prevcharlen, int *nextcharlen, int flags)
{
    int hasbeg = 0, word = 0, rev = 0, ind = 0, down = 0, l, i, ishash;
    int keymatch = 0, needtok = 0, arglen, len, inpar = 0, cache_start = 0;
    char *s = *str, *sep = NULL, *t, sav, *d, **ta, **p, *tt, c;
    zlong num = 1, beg = 0, r = 0, quote_arg = 0;
    Patprog pprog = NULL;

    /*
     * If in NO_EXEC mode, the parameters won't be set up properly,
     * so just pretend everything is a hash for subscript parsing
     */

    ishash = (unset(EXECOPT) ||
	      (v->pm && PM_TYPE(v->pm->node.flags) == PM_HASHED));
    if (prevcharlen)
	*prevcharlen = 1;
    if (nextcharlen)
	*nextcharlen = 1;

    /* first parse any subscription flags */
    if (v->pm && (*s == '(' || *s == Inpar)) {
	int escapes = 0;
	for (s++; *s != ')' && *s != Outpar && s != *str; s++) {
	    switch (*s) {
	    case 'r':
		rev = 1;
		keymatch = down = ind = 0;
		break;
	    case 'R':
		rev = down = 1;
		keymatch = ind = 0;
		break;
	    case 'k':
		keymatch = ishash;
		rev = 1;
		down = ind = 0;
		break;
	    case 'K':
		keymatch = ishash;
		rev = down = 1;
		ind = 0;
		break;
	    case 'i':
		rev = ind = 1;
		down = keymatch = 0;
		break;
	    case 'I':
		rev = ind = down = 1;
		keymatch = 0;
		break;
	    case 'w':
		/* If the parameter is a scalar, then make subscription *
		 * work on a per-word basis instead of characters.      */
		word = 1;
		break;
	    case 'f':
		word = 1;
		sep = "\n";
		break;
	    case 'e':
		quote_arg = 1;
		break;
	    case 'n':
		t = get_strarg(++s, &arglen);
		if (!*t)
		    goto flagerr;
		sav = *t;
		*t = '\0';
		num = mathevalarg(s + arglen, &d);
		if (!num)
		    num = 1;
		*t = sav;
		s = t + arglen - 1;
		break;
	    case 'b':
		hasbeg = 1;
		t = get_strarg(++s, &arglen);
		if (!*t)
		    goto flagerr;
		sav = *t;
		*t = '\0';
		if ((beg = mathevalarg(s + arglen, &d)) > 0)
		    beg--;
		*t = sav;
		s = t + arglen - 1;
		break;
	    case 'p':
		escapes = 1;
		break;
	    case 's':
		/* This gives the string that separates words *
		 * (for use with the `w' flag).               */
		t = get_strarg(++s, &arglen);
		if (!*t)
		    goto flagerr;
		sav = *t;
		*t = '\0';
		s += arglen;
		if (escapes) {
		    int len;
		    sep = getkeystring(s, &len, GETKEYS_SEP, NULL);
		    sep = metafy(sep, len, META_HREALLOC);
		}
		else
		    sep = dupstring(s);
		*t = sav;
		s = t + arglen - 1;
		break;
	    default:
	      flagerr:
		num = 1;
		word = rev = ind = down = keymatch = 0;
		sep = NULL;
		s = *str - 1;
	    }
	}
	if (s != *str)
	    s++;
    }
    if (num < 0) {
	down = !down;
	num = -num;
    }
    if (v->isarr & SCANPM_WANTKEYS)
	*inv = (ind || !(v->isarr & SCANPM_WANTVALS));
    else if (v->isarr & SCANPM_WANTVALS)
	*inv = 0;
    else {
	if (v->isarr) {
	    if (ind) {
		v->isarr |= SCANPM_WANTKEYS;
		v->isarr &= ~SCANPM_WANTVALS;
	    } else if (rev)
		v->isarr |= SCANPM_WANTVALS;
	    /*
	     * This catches the case where we are using "k" (rather
	     * than "K") on a hash.
	     */
	    if (!down && keymatch && ishash)
		v->isarr &= ~SCANPM_MATCHMANY;
	}
	*inv = ind;
    }

    for (t = s, i = 0;
	 (c = *t) &&
	     ((c != Outbrack && (ishash || c != ',')) || i || inpar);
	 t++) {
	/* Untokenize inull() except before brackets and double-quotes */
	if (inull(c)) {
	    c = t[1];
	    if (c == '[' || c == ']' ||
		c == '(' || c == ')' ||
		c == '{' || c == '}') {
		/* This test handles nested subscripts in hash keys */
		if (ishash && i)
		    *t = ztokens[*t - Pound];
		needtok = 1;
		++t;
	    } else if (c != '"')
		*t = ztokens[*t - Pound];
	    continue;
	}
	/* Inbrack and Outbrack are probably never found here ... */
	if (c == '[' || c == Inbrack)
	    i++;
	else if (c == ']' || c == Outbrack)
	    i--;
	if (c == '(' || c == Inpar)
	    inpar++;
	else if (c == ')' || c == Outpar)
	    inpar--;
	if (ispecial(c))
	    needtok = 1;
    }
    if (!c)
	return 0;
    *str = tt = t;

    /*
     * If in NO_EXEC mode, the parameters won't be set up properly,
     * so there's no additional sanity checking we can do.
     * Just return 0 now.
     */
    if (unset(EXECOPT))
	return 0;

    s = dupstrpfx(s, t - s);

    /* If we're NOT reverse subscripting, strip the inull()s so brackets *
     * are not backslashed after parsestr().  Otherwise leave them alone *
     * so that the brackets will be escaped when we patcompile() or when *
     * subscript arithmetic is performed (for nested subscripts).        */
    if (ishash && (keymatch || !rev))
	remnulargs(s);
    if (needtok) {
	s = dupstring(s);
	if (parsestr(&s))
	    return 0;
	singsub(&s);
    } else if (rev)
	remnulargs(s);	/* This is probably always a no-op, but ... */
    if (!rev) {
	if (ishash) {
	    HashTable ht = v->pm->gsu.h->getfn(v->pm);
	    if (!ht) {
		if (flags & SCANPM_CHECKING)
		    return 0;
		ht = newparamtable(32, v->pm->node.nam);
		v->pm->gsu.h->setfn(v->pm, ht);
	    }
	    untokenize(s);
	    if (!(v->pm = (Param) ht->getnode(ht, s))) {
		HashTable tht = paramtab;
		paramtab = ht;
		v->pm = createparam(s, PM_SCALAR|PM_UNSET);
		paramtab = tht;
	    }
	    v->isarr = (*inv ? SCANPM_WANTINDEX : 0);
	    v->start = 0;
	    *inv = 0;	/* We've already obtained the "index" (key) */
	    *w = v->end = -1;
	    r = isset(KSHARRAYS) ? 1 : 0;
	} else {
	    r = mathevalarg(s, &s);
	    if (isset(KSHARRAYS) && r >= 0)
		r++;
	}
	if (word && !v->isarr) {
	    s = t = getstrvalue(v);
	    i = wordcount(s, sep, 0);
	    if (r < 0)
		r += i + 1;
	    if (r < 1)
		r = 1;
	    if (r > i)
		r = i;
	    if (!s || !*s)
		return 0;
	    while ((d = findword(&s, sep)) && --r);
	    if (!d)
		return 0;

	    if (!a2 && *tt != ',')
		*w = (zlong)(s - t);

	    return (a2 ? s : d + 1) - t;
	} else if (!v->isarr && !word) {
	    int lastcharlen = 1;
	    s = getstrvalue(v);
	    /*
	     * Note for the confused (= pws):  the index r we
	     * have so far is that specified by the user.  The value
	     * passed back is an offset from the start or end of
	     * the string.  Hence it needs correcting at least
	     * for Meta characters and maybe for multibyte characters.
	     */
	    if (r > 0) {
		zlong nchars = r;
		unsigned char mb = isset(MULTIBYTE) ? 1 : 0;
		int can_cache = (v->pm && v->start == 0 && v->end == -1 &&
				 PM_TYPE(v->pm->node.flags) == PM_SCALAR &&
				 v->pm->gsu.s == &stdscalar_gsu &&
				 s == v->pm->u.str &&
				 (!mb || psh_ctype_is_utf8()));
		struct scalar_index_cursor *ce = NULL;

		t = s;
		if (can_cache) {
		    queue_signals();
		    ce = &scalar_index_cache[((uintptr_t)v->pm >> 4) &
					     (SCALAR_INDEX_CACHE_SIZE - 1)];
		    if (ce->gen == scalar_index_gen && ce->pm == v->pm &&
			ce->str == s && ce->mb == mb && r >= ce->char_pos) {
			t = s + ce->byte_off;
			nchars = r - ce->char_pos;
			lastcharlen = ce->lastcharlen;
		    }
		    unqueue_signals();
		}

		if (mb)
		    MB_METACHARINIT();
		/* Match mb_metacharlenconv()'s ASCII and byte-mode widths,
		 * which do not change conversion state.  Keep other characters
		 * on its existing multibyte path. */
		for (; nchars && *t;) {
		    if (nchars >= 8 && ASCII_INDEX8(t)) {
			t += 8;
			nchars -= 8;
			lastcharlen = 1;
		    } else {
			t += (lastcharlen = (unsigned char)*t <= 0x7f ?
			      1 : !mb ? 1 + (*t == Meta) :
			      MB_METACHARLEN(t));
			nchars--;
		    }
		}
		if (can_cache && !nchars) {
		    queue_signals();
		    scalar_store_cursor(v->pm, s, mb, r, (zlong)(t - s),
					lastcharlen);
		    unqueue_signals();
		}
		/* for consistency, keep any remainder off the end */
		r = (zlong)(t - s) + nchars;
		if (prevcharlen && !nchars /* ignore if off the end */)
		    *prevcharlen = lastcharlen;
		if (nextcharlen && *t)
		    *nextcharlen = !mb ? (1 + (*t == Meta)) : MB_METACHARLEN(t);
	    } else if (r == 0) {
		if (prevcharlen)
		    *prevcharlen = 0;
		if (nextcharlen && *s) {
		    MB_METACHARINIT();
		    *nextcharlen = MB_METACHARLEN(s);
		}
	    } else {
		unsigned char mb = isset(MULTIBYTE) ? 1 : 0;
		int can_cache = (v->pm && v->start == 0 && v->end == -1 &&
				 PM_TYPE(v->pm->node.flags) == PM_SCALAR &&
				 v->pm->gsu.s == &stdscalar_gsu &&
				 s == v->pm->u.str &&
				 (!mb || psh_ctype_is_utf8()));
		zlong slen = -1, clen = -1;

		if (!mb || psh_ctype_is_utf8()) {
		    const char *endp, *pos;
		    int charlen = 1;
		    int rc;

		    if (can_cache) {
			struct scalar_index_cursor *ce;
			queue_signals();
			ce = &scalar_index_cache[((uintptr_t)v->pm >> 4) &
						 (SCALAR_INDEX_CACHE_SIZE - 1)];
			if (ce->gen == scalar_index_gen && ce->pm == v->pm &&
			    ce->str == s && ce->mb == mb && ce->has_len) {
			    clen = ce->char_len;
			    slen = ce->byte_len;
			}
			unqueue_signals();
		    }
		    if (slen < 0)
			slen = (zlong)strlen(s);
		    endp = s + slen;
		    rc = scalar_step_back(s, endp, -r, mb, &pos, &charlen);
		    if (rc < 0) {
			r -= slen;
			goto neg_scalar_done;
		    }
		    if (rc > 0) {
			int prev_ok = 1;
			int prev_len = 1;
			if (prevcharlen && pos > s) {
			    if (!mb)
				prev_len = (pos - s >= 2 &&
					    pos[-2] == Meta) ? 2 : 1;
			    else if ((unsigned char)pos[-1] <= 0x7f &&
				     (pos - s < 2 || pos[-2] != Meta))
				prev_len = 1;
			    else
				prev_ok = 0;
			}
			if (prev_ok) {
			    r = -(zlong)(endp - pos);
			    if (prevcharlen)
				*prevcharlen = prev_len;
			    if (nextcharlen && *pos)
				*nextcharlen = charlen;
			    goto neg_scalar_done;
			}
		    }
		}
		{
		    zlong nchars;
		    if (clen < 0) {
			if (can_cache)
			    scalar_get_cached_len(v->pm, s, mb, &clen, &slen);
			else
			    clen = (zlong)MB_METASTRLEN(s);
		    }
		    nchars = clen + r;

		    if (nchars < 0) {
			/* make sure this isn't valid as a raw pointer */
			r -= (slen >= 0 ? slen : (zlong)strlen(s));
		    } else {
			MB_METACHARINIT();
			for (t = s; nchars && *t;) {
			    if (nchars >= 8 && ASCII_INDEX8(t)) {
				t += 8;
				nchars -= 8;
				lastcharlen = 1;
			    } else {
				t += (lastcharlen = (unsigned char)*t <= 0x7f ?
				      1 : !mb ? 1 + (*t == Meta) :
				      MB_METACHARLEN(t));
				nchars--;
			    }
			}
			r = - (zlong)(slen >= 0 ? (s + slen) - t : (zlong)strlen(t));
			if (prevcharlen)
			    *prevcharlen = lastcharlen;
			if (nextcharlen && *t)
			    *nextcharlen = MB_METACHARLEN(t);
		    }
		}
	      neg_scalar_done: ;
	    }
	}
    } else {
	if (!v->isarr && !word && !quote_arg) {
	    l = strlen(s);
	    if (a2) {
		if (!l || *s != '*') {
		    d = (char *) hcalloc(l + 2);
		    *d = '*';
		    strcpy(d + 1, s);
		    s = d;
		}
	    } else {
		if (!l || s[l - 1] != '*' || (l > 1 && s[l - 2] == '\\')) {
		    d = (char *) hcalloc(l + 2);
		    strcpy(d, s);
		    strcat(d, "*");
		    s = d;
		}
	    }
	}
	if (!keymatch) {
	    if (quote_arg) {
		untokenize(s);
		/* Scalar (e) needs implicit asterisk tokens */
		if (!v->isarr && !word) {
		    l = strlen(s);
		    d = (char *) hcalloc(l + 2);
		    if (a2) {
			*d = Star;
			strcpy(d + 1, s);
		    } else {
			strcpy(d, s);
			d[l] = Star;
			d[l + 1] = '\0';
		    }
		    s = d;
		}
	    } else
		tokenize(s);
	    remnulargs(s);
	    pprog = patcompile(s, 0, NULL);
	} else
	    pprog = NULL;

	if (v->isarr) {
	    if (ishash) {
		scanprog = pprog;
		scanstr = s;
		if (keymatch)
		    v->isarr |= SCANPM_KEYMATCH;
		else {
		    if (!pprog)
			return 1;
		    if (ind)
			v->isarr |= SCANPM_MATCHKEY;
		    else
			v->isarr |= SCANPM_MATCHVAL;
		}
		if (down)
		    v->isarr |= SCANPM_MATCHMANY;
		if ((ta = getvaluearr(v)) &&
		    (*ta || ((v->isarr & SCANPM_MATCHMANY) &&
			     (v->isarr & (SCANPM_MATCHKEY | SCANPM_MATCHVAL |
					  SCANPM_KEYMATCH))))) {
		    *inv = (v->flags & VALFLAG_INV) ? 1 : 0;
		    *w = v->end;
		    scanprog = NULL;
		    return 1;
		}
		scanprog = NULL;
	    } else {
		/* Capture eligibility before any custom getter can replace or
		 * remove the parameter. Small starts retain the original walk. */
		cache_start = !down && beg >= 64 && queue_signal_level() &&
		    array_length_owned(v->pm);
		ta = getarrvaluereadonly(v);
	    }
	    if (!ta || !*ta)
		return !down;
	    if (!ishash && !down && beg >= 0) {
		/* A forward search can stop at its match without first
		 * counting the unused suffix.  Walk to the start safely;
		 * reaching the terminator also gives the missing index. */
		if (cache_start && queue_signal_level() && ta == v->pm->u.arr) {
		    r = array_search_start(v->pm, ta, beg);
		    p = ta + r;
		    r++;
		} else
		    for (r = 1, p = ta; r <= beg && *p; r++, p++);
		for (; *p; r++, p++)
		    if (pprog && pattry(pprog, *p) && !--num)
			return r;
		return r;
	    }
	    len = arrlen(ta);
	    if (beg < 0)
		beg += len;
	    if (down) {
		if (beg < 0)
		    return 0;
	    } else if (beg >= len)
		return len + 1;
	    if (beg >= 0 && beg < len) {
		if (down) {
		    if (!hasbeg)
			beg = len - 1;
		    for (r = 1 + beg, p = ta + beg; p >= ta; r--, p--) {
			if (pprog && pattry(pprog, *p) && !--num)
			    return r;
		    }
		} else
		    for (r = 1 + beg, p = ta + beg; *p; r++, p++)
			if (pprog && pattry(pprog, *p) && !--num)
			    return r;
	    }
	} else if (word) {
	    ta = sepsplit(d = s = getstrvalue(v), sep, 1, 1);
	    len = arrlen(ta);
	    if (beg < 0)
		beg += len;
	    if (down) {
		if (beg < 0)
		    return 0;
	    } else if (beg >= len)
		return len + 1;
	    if (beg >= 0 && beg < len) {
		if (down) {
		    if (!hasbeg)
			beg = len - 1;
		    for (r = 1 + beg, p = ta + beg; p >= ta; p--, r--)
			if (pprog && pattry(pprog, *p) && !--num)
			    break;
		    if (p < ta)
			return 0;
		} else {
		    for (r = 1 + beg, p = ta + beg; *p; r++, p++)
			if (pprog && pattry(pprog, *p) && !--num)
			    break;
		    if (!*p)
			return 0;
		}
	    }
	    if (a2)
		r++;
	    for (i = 0; (t = findword(&d, sep)) && *t; i++)
		if (!--r) {
		    r = (zlong)(t - s + (a2 ? -1 : 1));
		    if (!a2 && *tt != ',')
			*w = r + strlen(ta[i]) - 1;
		    return r;
		}
	    return a2 ? -1 : 0;
	} else {
	    /* Searching characters */
	    int slen;
	    d = getstrvalue(v);
	    if (!d || !*d)
		return 0;
	    /*
	     * beg and len are character counts, not raw offsets.
	     * Remember we need to return a raw offset.
	     */
	    /* A forward search from the beginning only needs to know that
	     * the string is nonempty.  Other starts and backward searches
	     * still need the full character count. */
	    len = (!down && beg == 0) ? 1 : MB_METASTRLEN(d);
	    slen = strlen(d);
	    if (beg < 0)
		beg += len;
	    MB_METACHARINIT();
	    if (beg >= 0 && beg < len) {
		char *de = d + slen;

		if (a2) {
		    /*
		     * Second argument: we don't need to
		     * handle prevcharlen or nextcharlen, but
		     * we do need to handle characters appropriately.
		     */
		    if (down) {
			int nmatches = 0;
			char *lastpos = NULL;

			if (!hasbeg)
			    beg = len;

			/*
			 * See below: we have to move forward,
			 * but need to count from the end.
			 */
			for (t = d, r = 0; r <= beg; r++) {
			    sav = *t;
			    *t = '\0';
			    if (pprog && pattry(pprog, d)) {
				nmatches++;
				lastpos = t;
			    }
			    *t = sav;
			    if (t == de)
				break;
			    t += MB_METACHARLEN(t);
			}

			if (nmatches >= num) {
			    if (num > 1) {
				nmatches -= num;
				MB_METACHARINIT();
				for (t = d, r = 0; ; r++) {
				    sav = *t;
				    *t = '\0';
				    if (pprog && pattry(pprog, d) &&
					nmatches-- == 0) {
					lastpos = t;
					*t = sav;
					break;
				    }
				    *t = sav;
				    t += MB_METACHARLEN(t);
				}
			    }
			    /* else lastpos is already OK */

			    return lastpos - d;
			}
		    } else {
			/*
			 * This handling of the b flag
			 * gives odd results, but this is the
			 * way it's always worked.
			 */
			for (t = d; beg && t <= de; beg--)
			    t += MB_METACHARLEN(t);
			for (;;) {
			    sav = *t;
			    *t = '\0';
			    if (pprog && pattry(pprog, d) && !--num) {
				*t = sav;
				/*
				 * This time, don't increment
				 * pointer, since it's already
				 * after everything we matched.
				 */
				return t - d;
			    }
			    *t = sav;
			    if (t == de)
				break;
			    t += MB_METACHARLEN(t);
			}
		    }
		} else {
		    /*
		     * First argument: this is the only case
		     * where we need prevcharlen and nextcharlen.
		     */
		    int lastcharlen;

		    if (down) {
			int nmatches = 0;
			char *lastpos = NULL;

			if (!hasbeg)
			    beg = len;

			/*
			 * We can only move forward through
			 * multibyte strings, so record the
			 * matches.
			 * Unfortunately the count num works
			 * from the end, so it's easy to get the
			 * last one but we need to repeat if
			 * we want another one.
			 */
			for (t = d, r = 0; r <= beg; r++) {
			    if (pprog && pattry(pprog, t)) {
				nmatches++;
				lastpos = t;
			    }
			    if (t == de)
				break;
			    t += MB_METACHARLEN(t);
			}

			if (nmatches >= num) {
			    if (num > 1) {
				/*
				 * Need to start again and repeat
				 * to get the right match.
				 */
				nmatches -= num;
				MB_METACHARINIT();
				for (t = d, r = 0; ; r++) {
				    if (pprog && pattry(pprog, t) &&
					nmatches-- == 0) {
					lastpos = t;
					break;
				    }
				    t += MB_METACHARLEN(t);
				}
			    }
			    /* else lastpos is already OK */

			    /* return pointer after matched char */
			    lastpos +=
				(lastcharlen = MB_METACHARLEN(lastpos));
			    if (lastpos <= de) {
				if (prevcharlen)
				    *prevcharlen = lastcharlen;
				if (nextcharlen)
				    *nextcharlen = MB_METACHARLEN(lastpos);
			    }
			    return lastpos - d;
			}

			for (r = beg + 1, t = d + beg; t >= d; r--, t--) {
			    if (pprog && pattry(pprog, t) &&
				!--num)
				return r;
			}
		    } else {
			for (t = d; beg && t <= de; beg--)
			    t += MB_METACHARLEN(t);
			for (;;) {
			    if (pprog && pattry(pprog, t) && !--num) {
				/* return pointer after matched char */
				t += (lastcharlen = MB_METACHARLEN(t));
				if (t <= de) {
				    if (prevcharlen)
					*prevcharlen = lastcharlen;
				    if (nextcharlen)
					*nextcharlen = MB_METACHARLEN(t);
				}
				return t - d;
			    }
			    if (t == de)
				break;
			    t += MB_METACHARLEN(t);
			}
		    }
		}
	    }
	    return down ? 0 : slen + 1;
	}
    }
    return r;
}

#undef ASCII_INDEX8

/*
 * Parse a subscript.
 *
 * pptr: In/Out parameter.  On entry, *ptr points to a "[foo]" string.  On exit
 * it will point one past the closing bracket.
 *
 * v: In/Out parameter.  Its .start and .end members (at least) will be updated
 * with the parsed indices.
 *
 * flags: can be either SCANPM_DQUOTED or zero.  Other bits are not used.
 */

/**/
int
getindex(char **pptr, Value v, int flags)
{
    int start, end, inv = 0;
    char *s = *pptr, *tbrack;

    *s++ = '[';
    /* Error handled after untokenizing */
    s = parse_subscript(s, flags & SCANPM_DQUOTED, ']');
    /* Now we untokenize everything except inull() markers so we can check *
     * for the '*' and '@' special subscripts.  The inull()s are removed  *
     * in getarg() after we know whether we're doing reverse indexing.    */
    for (tbrack = *pptr + 1; *tbrack && tbrack != s; tbrack++) {
	if (inull(*tbrack) && !*++tbrack)
	    break;
	if (itok(*tbrack))	/* Need to check for Nularg here? */
	    *tbrack = ztokens[*tbrack - Pound];
    }
    /* If we reached the end of the string (s == NULL) we have an error */
    if (*tbrack)
	*tbrack = Outbrack;
    else {
	zerr("invalid subscript");
	*pptr = tbrack;
	return 1;
    }
    s = *pptr + 1;
    if ((s[0] == '*' || s[0] == '@') && s + 1 == tbrack) {
	if ((v->isarr || IS_UNSET_VALUE(v)) && s[0] == '@')
	    v->isarr |= SCANPM_ISVAR_AT;
	v->start = 0;
	v->end = -1;
	s += 2;
    } else {
	zlong we = 0, dummy;
	int startprevlen, startnextlen;

	start = getarg(&s, &inv, v, 0, &we, &startprevlen, &startnextlen,
		       flags);

	if (inv) {
	    if (!v->isarr && start != 0) {
		char *t, *p;
		t = getstrvalue(v);
		/*
		 * Note for the confused (= pws): this is an inverse
		 * offset so at this stage we need to convert from
		 * the immediate offset into the value that we have
		 * into a logical character position.
		 */
		if (start > 0) {
		    int nstart = 0;
		    char *target = t + start - startprevlen;

		    p = t;
		    MB_METACHARINIT();
		    while (*p) {
			/*
			 * move up characters, counting how many we
			 * found
			 */
			p += MB_METACHARLEN(p);
			if (p < target)
			    nstart++;
			else {
			    if (p == target)
				nstart++;
			    else
				p = target; /* pretend we hit exactly */
			    break;
			}
		    }
		    /* if start was too big, keep the difference */
		    start = nstart + (target - p) + 1;
		} else {
		    zlong startoff = start + strlen(t);
#ifdef DEBUG
		    dputs("BUG: can't have negative inverse offsets???");
#endif
		    if (startoff < 0) {
			/* invalid: keep index but don't dereference */
			start = startoff;
		    } else {
			/* find start in full characters */
			MB_METACHARINIT();
			for (p = t; p < t + startoff;)
			    p += MB_METACHARLEN(p);
			start = - MB_METASTRLEN(p);
		    }
		}
	    }
	    if (start > 0 && (isset(KSHARRAYS) || (v->pm->node.flags & PM_HASHED)))
		start--;
	    if (v->isarr != SCANPM_WANTINDEX) {
		v->flags |= VALFLAG_INV;
		v->isarr = 0;
		v->start = start;
		v->end = start + 1;
	    }
	    if (*s == ',') {
		zerr("invalid subscript");
		*tbrack = ']';
		*pptr = tbrack+1;
		return 1;
	    }
	    if (s == tbrack)
		s++;
	} else {
	    int com;

	    if ((com = (*s == ','))) {
		s++;
		end = getarg(&s, &inv, v, 1, &dummy, NULL, NULL, flags);
	    } else {
		end = we ? we : start;
	    }
	    if (start != end)
		com = 1;
	    /*
	     * Somehow the logic sometimes forces us to use the previous
	     * or next character to what we would expect, which is
	     * why we had to calculate them in getarg().
	     */
	    if (start > 0)
		start -= startprevlen;
	    else if (start == 0 && end == 0)
	    {
		/*
		 * Strictly, this range is entirely off the
		 * start of the available index range.
		 * This can't happen with KSH_ARRAYS; we already
		 * altered the start index in getarg().
		 * Are we being strict?
		 */
		if (isset(KSHZEROSUBSCRIPT)) {
		    /*
		     * We're not.
		     * Treat this as accessing the first element of the
		     * array.
		     */
		    end = startnextlen;
		} else {
		    /*
		     * We are.  Flag that this range is invalid
		     * for setting elements.  Set the indexes
		     * to a range that returns empty for other accesses.
		     */
		    v->flags |= VALFLAG_EMPTY;
		    start = -1;
		    com = 1;
		}
	    }
	    if (s == tbrack) {
		s++;
		if (v->isarr && !com &&
		    (!(v->isarr & SCANPM_MATCHMANY) ||
		     !(v->isarr & (SCANPM_MATCHKEY | SCANPM_MATCHVAL |
				   SCANPM_KEYMATCH))))
		    v->isarr = 0;
		v->start = start;
		v->end = end;
	    } else
		s = *pptr;
	}
    }
    *tbrack = ']';
    *pptr = s;
    return 0;
}


/**/
mod_export Value
getvalue(Value v, char **pptr, int bracks)
{
  return fetchvalue(v, pptr, bracks, 0);
}

/**/
mod_export Value
fetchvalue(Value v, char **pptr, int bracks, int flags)
{
    char *s, *t, *ie;
    char sav, c;
    int ppar = 0;

    s = t = *pptr;

    if (idigit(c = *s)) {
	if (bracks >= 0)
	    ppar = zstrtol(s, &s, 10);
	else
	    ppar = *s++ - '0';
    }
    else if ((ie = itype_end(s, IIDENT, 0)) != s)
	s = ie;
    else if (c == Quest)
	*s++ = '?';
    else if (c == Pound)
	*s++ = '#';
    else if (c == String)
	*s++ = '$';
    else if (c == Qstring)
	*s++ = '$';
    else if (c == Star)
	*s++ = '*';
    else if (IS_DASH(c))
	*s++ = '-';
    else if (c == '#' || c == '?' || c == '$' ||
	     c == '!' || c == '@' || c == '*')
	s++;
    else
	return NULL;

    if ((sav = *s))
	*s = '\0';
    if (ppar) {
	if (v)
	    memset(v, 0, sizeof(*v));
	else
	    v = (Value) hcalloc(sizeof *v);
	v->pm = argvparam;
	v->flags = 0;
	v->start = ppar - 1;
	v->end = ppar;
	if (sav)
	    *s = sav;
    } else {
	Param pm;
	int isvarat;

        isvarat = (t[0] == '@' && !t[1]);
	pm = (Param) paramtab->getnode(paramtab, *t == '0' ? "0" : t);
	if (sav)
	    *s = sav;
	*pptr = s;
	if (!pm || ((pm->node.flags & PM_UNSET) &&
		    !(pm->node.flags & PM_DECLARED)))
	    return NULL;
	if (v)
	    memset(v, 0, sizeof(*v));
	else
	    v = (Value) hcalloc(sizeof *v);
	if (PM_TYPE(pm->node.flags) & (PM_ARRAY|PM_HASHED)) {
	    /* Overload v->isarr as the flag bits for hashed arrays. */
	    v->isarr = flags | (isvarat ? SCANPM_ISVAR_AT : 0);
	    /* If no flags were passed, we need something to represent *
	     * `true' yet differ from an explicit WANTVALS.  Use a     *
	     * special flag for this case.                             */
	    if (!v->isarr)
		v->isarr = SCANPM_ARRONLY;
	}
	v->pm = pm;
	v->flags = 0;
	v->start = 0;
	v->end = -1;
	if (bracks > 0 && (*s == '[' || *s == Inbrack)) {
	    if (getindex(&s, v, flags)) {
		*pptr = s;
		return v;
	    }
	} else if (!(flags & SCANPM_ASSIGNING) && v->isarr &&
		   itype_end(t, IIDENT, 1) != t && isset(KSHARRAYS))
	    v->end = 1, v->isarr = 0;
    }
    if (!bracks && *s)
	return NULL;
    *pptr = s;
#if 0
    /*
     * Check for large subscripts that might be erroneous.
     * This code is too gross in several ways:
     * - the limit is completely arbitrary
     * - the test vetoes operations on existing arrays
     * - it's not at all clear a general test on large arrays of
     *   this kind is any use.
     *
     * Until someone comes up with workable replacement code it's
     * therefore commented out.
     */
    if (v->start > MAX_ARRLEN) {
	zerr("subscript too %s: %d", "big", v->start + !isset(KSHARRAYS));
	return NULL;
    }
    if (v->start < -MAX_ARRLEN) {
	zerr("subscript too %s: %d", "small", v->start);
	return NULL;
    }
    if (v->end > MAX_ARRLEN+1) {
	zerr("subscript too %s: %d", "big", v->end - !!isset(KSHARRAYS));
	return NULL;
    }
    if (v->end < -MAX_ARRLEN) {
	zerr("subscript too %s: %d", "small", v->end);
	return NULL;
    }
#endif
    return v;
}

/**/
mod_export char *
getstrvalue(Value v)
{
    char *s, **ss;
    char buf[BDIGBUFSIZE];
    int len, array_owned;

    if (!v)
	return hcalloc(1);

    if ((v->flags & VALFLAG_INV) && !(v->pm->node.flags & PM_HASHED)) {
	char *np = buf + sizeof(buf) - 1;
	unsigned int uv = (v->start < 0) ? (0U - (unsigned int)v->start)
					 : (unsigned int)v->start;
	*np = '\0';
	do {
	    *--np = (char)('0' + (uv % 10));
	    uv /= 10;
	} while (uv);
	if (v->start < 0)
	    *--np = '-';
	return dupstring_wlen(np, (size_t)((buf + sizeof(buf) - 1) - np));
    }

    switch(PM_TYPE(v->pm->node.flags)) {
    case PM_HASHED:
	/* (!v->isarr) should be impossible unless emulating ksh */
	if (!v->isarr && EMULATION(EMULATE_KSH)) {
	    s = dupstring("[0]");
	    if (getindex(&s, v, 0) == 0)
		s = getstrvalue(v);
	    return s;
	} /* else fall through */
    case PM_ARRAY:
	array_owned = PM_TYPE(v->pm->node.flags) == PM_ARRAY && array_length_owned(v->pm);
	ss = getvaluearr(v);
	if (v->isarr)
	    s = sepjoin(ss, NULL, 1);
	else {
	    if (v->start < 0)
		v->start += arrlen(ss);
	    s = (!(array_owned ? array_length_ge(v->pm, ss, (unsigned)v->start + 1) :
		   arrlen_ge(ss, (unsigned)v->start + 1)) || v->start < 0) ?
		(char *) hcalloc(1) : ss[v->start];
	}
	return s;
    case PM_INTEGER:
	convbase(buf, v->pm->gsu.i->getfn(v->pm), v->pm->base);
	s = dupstring(buf);
	break;
    case PM_EFLOAT:
    case PM_FFLOAT:
	s = convfloat(v->pm->gsu.f->getfn(v->pm),
		      v->pm->base, v->pm->node.flags, NULL);
	break;
    case PM_SCALAR:
	s = v->pm->gsu.s->getfn(v->pm);
	break;
    default:
	s = "";
	DPUTS(1, "BUG: param node without valid type");
	break;
    }

    if (v->flags & VALFLAG_SUBST) {
	if (v->pm->node.flags & (PM_LEFT|PM_RIGHT_B|PM_RIGHT_Z)) {
	    size_t fwidth = v->pm->width ? (unsigned int)v->pm->width : MB_METASTRLEN(s);
	    switch (v->pm->node.flags & (PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z)) {
		char *t, *tend;
		size_t t0;

	    case PM_LEFT:
	    case PM_LEFT | PM_RIGHT_Z:
		t = s;
		if (v->pm->node.flags & PM_RIGHT_Z)
		    while (*t == '0')
			t++;
		else
		    while (iblank(*t))
			t++;
		MB_METACHARINIT();
		for (tend = t, t0 = 0; t0 < fwidth && *tend; t0++)
		    tend += MB_METACHARLEN(tend);
		/*
		 * t0 is the number of characters from t used,
		 * hence (fwidth - t0) is the number of padding
		 * characters.  fwidth is a misnomer: we use
		 * character counts, not character widths.
		 *
		 * (tend - t) is the number of bytes we need
		 * to get fwidth characters or the entire string;
		 * the characters may be multiple bytes.
		 */
		fwidth -= t0; /* padding chars remaining */
		t0 = tend - t; /* bytes to copy from string */
		s = (char *) hcalloc(t0 + fwidth + 1);
		memcpy(s, t, t0);
		if (fwidth)
		    memset(s + t0, ' ', fwidth);
		s[t0 + fwidth] = '\0';
		break;
	    case PM_RIGHT_B:
	    case PM_RIGHT_Z:
	    case PM_RIGHT_Z | PM_RIGHT_B:
		{
		    int zero = 1;
		    /* Calculate length in possibly multibyte chars */
		    unsigned int charlen = MB_METASTRLEN(s);

		    if (charlen < fwidth) {
			char *valprefend = s;
			int preflen;
			if (v->pm->node.flags & PM_RIGHT_Z) {
			    /*
			     * This is a documented feature: when deciding
			     * whether to pad with zeroes, ignore
			     * leading blanks already in the value;
			     * only look for numbers after that.
			     * Not sure how useful this really is.
			     * It's certainly confusing to code around.
			     */
			    for (t = s; iblank(*t); t++)
				;
			    /*
			     * Allow padding after initial minus
			     * for numeric variables.
			     */
			    if ((v->pm->node.flags &
				 (PM_INTEGER|PM_EFLOAT|PM_FFLOAT)) &&
				*t == '-')
				t++;
			    /*
			     * Allow padding after initial 0x or
			     * base# for integer variables.
			     */
			    if (v->pm->node.flags & PM_INTEGER) {
				if (isset(CBASES) &&
				    t[0] == '0' && t[1] == 'x')
				    t += 2;
				else if ((valprefend = strchr(t, '#')))
				    t = valprefend + 1;
			    }
			    valprefend = t;
			    if (!*t)
				zero = 0;
			    else if (v->pm->node.flags &
				     (PM_INTEGER|PM_EFLOAT|PM_FFLOAT)) {
				/* zero always OK */
			    } else if (!idigit(*t))
				zero = 0;
			}
			/* number of characters needed for padding */
			fwidth -= charlen;
			/* bytes from original string */
			t0 = strlen(s);
			t = (char *) hcalloc(fwidth + t0 + 1);
			/* prefix guaranteed to be single byte chars */
			preflen = valprefend - s;
			memset(t + preflen, 
			       (((v->pm->node.flags & PM_RIGHT_B)
				 || !zero) ?       ' ' : '0'), fwidth);
			/*
			 * Copy - or 0x or base# before any padding
			 * zeroes.
			 */
			if (preflen)
			    memcpy(t, s, preflen);
			memcpy(t + preflen + fwidth,
			       valprefend, t0 - preflen);
			t[fwidth + t0] = '\0';
			s = t;
		    } else {
			/* Need to skip (charlen - fwidth) chars */
			for (t0 = charlen - fwidth; t0; t0--)
			    s += MB_METACHARLEN(s);
		    }
		}
		break;
	    }
	}
	switch (v->pm->node.flags & (PM_LOWER | PM_UPPER)) {
	case PM_LOWER:
	    s = casemodify(s, CASMOD_LOWER);
	    break;
	case PM_UPPER:
	    s = casemodify(s, CASMOD_UPPER);
	    break;
	}
    }
    if (v->start == 0 && v->end == -1)
	return s;

    len = strlen(s);
    if (v->start < 0) {
	v->start += len;
	if (v->start < 0)
	    v->start = 0;
    }
    if (v->end < 0) {
	v->end += len;
	if (v->end >= 0) {
	    char *eptr = s + v->end;
	    if (*eptr)
		v->end += MB_METACHARLEN(eptr);
	}
    }

    if (v->start > len || v->end <= v->start)
	return dupstring("");

    /* The indices are byte offsets now.  Copy only the selected range,
     * rather than the entire suffix followed by truncation. */
    len -= v->start;
    if (v->end - v->start < len)
	len = v->end - v->start;
    return dupstring_wlen(s + v->start, len);
}

static char *nular[] = {"", NULL};

/**/
static char **
getarrvalue_internal(Value v, int expose)
{
    char **s;
    int array_owned;

    if (!v)
	return arrdup(nular);
    else if (IS_UNSET_VALUE(v))
	return arrdup(&nular[1]);
    if (v->flags & VALFLAG_INV) {
	char buf[DIGBUFSIZE];

	s = arrdup(nular);
	sprintf(buf, "%d", v->start);
	s[0] = dupstring(buf);
	return s;
    }
    if (expose && PM_TYPE(v->pm->node.flags) == PM_ARRAY &&
	v->start == 0 && v->end == -1)
	v->pm->node.flags |= PM_ARRAY_EXPOSED;
    array_owned = PM_TYPE(v->pm->node.flags) == PM_ARRAY && array_length_owned(v->pm);
    s = getvaluearr(v);
    if (v->start == 0 && v->end == -1)
	return s;
    if (v->start < 0)
	v->start += arrlen(s);
    if (v->end < 0)
	v->end += arrlen(s) + 1;

    /* Null if 1) array too short, 2) index still negative */
    if (v->end <= v->start) {
	s = arrdup_max(nular, 0);
    }
    else if (v->start < 0) {
	s = arrdup_max(nular, 1);
    }
    else if (!(array_owned ? array_length_ge(v->pm, s, (unsigned)v->start + 1) :
	       arrlen_ge(s, (unsigned)v->start + 1))) {
	/* Handle $ary[i,i] consistently for any $i > $#ary
	 * and $ary[i,j] consistently for any $j > $i > $#ary
	 */
	s = arrdup_max(nular, v->end - (v->start + 1));
    }
    else {
        /* Copy to a point before the end of the source array:
         * arrdup_max will copy at most v->end - v->start elements,
         * starting from v->start element. Original code said:
	 *  s[v->end - v->start] = NULL
         * which means that there are exactly the same number of
         * elements as the value of the above *0-based* index.
         */
	s = arrdup_max(s + v->start, v->end - v->start);
    }

    return s;
}

/**/
mod_export char **
getarrvalue(Value v)
{
    return getarrvalue_internal(v, 1);
}

/**/
char **
getarrvaluereadonly(Value v)
{
    return getarrvalue_internal(v, 0);
}

/**/
mod_export zlong
getintvalue(Value v)
{
    if (!v)
	return 0;
    if (v->flags & VALFLAG_INV)
	return v->start;
    if (v->isarr) {
	char **arr = getarrvaluereadonly(v);
	if (arr) {
	    char *scal = sepjoin(arr, NULL, 1);
	    return mathevali(scal);
	} else
	    return 0;
    }
    if (PM_TYPE(v->pm->node.flags) == PM_INTEGER)
	return v->pm->gsu.i->getfn(v->pm);
    if (v->pm->node.flags & (PM_EFLOAT|PM_FFLOAT))
	return (zlong)v->pm->gsu.f->getfn(v->pm);
    return mathevali(getstrvalue(v));
}

/**/
mnumber
getnumvalue(Value v)
{
    mnumber mn;
    mn.type = MN_INTEGER;


    if (!v) {
	mn.u.l = 0;
    } else if (v->flags & VALFLAG_INV) {
	mn.u.l = v->start;
    } else if (v->isarr) {
	char **arr = getarrvaluereadonly(v);
	if (arr) {
	    char *scal = sepjoin(arr, NULL, 1);
	    return matheval(scal);
	} else
	    mn.u.l = 0;
    } else if (PM_TYPE(v->pm->node.flags) == PM_INTEGER) {
	mn.u.l = v->pm->gsu.i->getfn(v->pm);
    } else if (v->pm->node.flags & (PM_EFLOAT|PM_FFLOAT)) {
	mn.type = MN_FLOAT;
	mn.u.d = v->pm->gsu.f->getfn(v->pm);
    } else
	return matheval(getstrvalue(v));
    return mn;
}

/**/
void
export_param(Param pm)
{
    char buf[BDIGBUFSIZE], *val;

    if (PM_TYPE(pm->node.flags) & (PM_ARRAY|PM_HASHED)) {
#if 0	/* Requires changes elsewhere in params.c and builtin.c */
	if (EMULATION(EMULATE_KSH) /* isset(KSHARRAYS) */) {
	    struct value v;
	    v.isarr = 1;
	    v.flags = 0;
	    v.start = 0;
	    v.end = -1;
	    val = getstrvalue(&v);
	} else
#endif
	    return;
    } else if (PM_TYPE(pm->node.flags) == PM_INTEGER)
	convbase(val = buf, pm->gsu.i->getfn(pm), pm->base);
    else if (pm->node.flags & (PM_EFLOAT|PM_FFLOAT))
	val = convfloat(pm->gsu.f->getfn(pm), pm->base,
			pm->node.flags, NULL);
    else
	val = pm->gsu.s->getfn(pm);

    addenv(pm, val);
}

/**/
mod_export void
setstrvalue(Value v, char *val)
{
    assignstrvalue(v, val, 0);
}

/**/
static void
assignstrvalue(Value v, char *val, int flags)
{
    if (unset(EXECOPT))
	return;
    if (v->pm->node.flags & PM_READONLY) {
	zerr("read-only variable: %s", v->pm->node.nam);
	zsfree(val);
	return;
    }
    if ((v->pm->node.flags & PM_RESTRICTED) && isset(RESTRICTED)) {
	zerr("%s: restricted", v->pm->node.nam);
	zsfree(val);
	return;
    }
    if ((v->pm->node.flags & PM_HASHED) &&
	(v->isarr & (SCANPM_MATCHMANY|SCANPM_ARRONLY))) {
	zerr("%s: attempt to set slice of associative array", v->pm->node.nam);
	zsfree(val);
	return;
    }
    if (v->flags & VALFLAG_EMPTY) {
	zerr("%s: assignment to invalid subscript range", v->pm->node.nam);
	zsfree(val);
	return;
    }
    v->pm->node.flags &= ~PM_UNSET;
    switch (PM_TYPE(v->pm->node.flags)) {
    case PM_SCALAR:
	if (v->start == 0 && v->end == -1) {
	    v->pm->gsu.s->setfn(v->pm, val);
	    if ((v->pm->node.flags & (PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z)) &&
		!v->pm->width)
		v->pm->width = strlen(val);
	} else {
	    char *z, *x;
            int zlen, vlen, newsize;
	    size_t prefixlen;

            z = v->pm->gsu.s->getfn(v->pm);
	    prefixlen = strlen(z);
            zlen = prefixlen;

	    if ((v->flags & VALFLAG_INV) && unset(KSHARRAYS))
		v->start--, v->end--;
	    if (v->start < 0) {
		v->start += zlen;
		if (v->start < 0)
		    v->start = 0;
	    }
	    if (v->start > zlen)
		v->start = zlen;
	    if (v->end < 0) {
		v->end += zlen;
		if (v->end < 0) {
		    v->end = 0;
		} else if (v->end >= zlen) {
		    v->end = zlen;
		} else {
#ifdef MULTIBYTE_SUPPORT
		    if (isset(MULTIBYTE)) {
			v->end += MB_METACHARLEN(z + v->end);
		    } else {
			v->end++;
		    }
#else
		    v->end++;
#endif
		}
	    }
	    else if (v->end > zlen)
		v->end = zlen;

	    /* Grow a large owned prefix under the assignment's signal queue.
	     * The ordinary setter still performs named-directory maintenance. */
	    if (prefixlen >= 4096 && prefixlen <= INT_MAX && *val &&
		v->start == zlen && v->end == zlen &&
		(flags & ASSPM_AUGMENT) && queue_signal_level() &&
		v->pm->gsu.s == &stdscalar_gsu && z == v->pm->u.str &&
		!(v->pm->node.flags & ~(PM_DECLARED | PM_LOCAL | PM_EXPORTED |
					PM_NAMEDDIR))) {
		size_t tailbytes = strlen(val) + 1;
		x = zrealloc(z, prefixlen + tailbytes);
		memcpy(x + prefixlen, val, tailbytes);
		v->pm->u.str = NULL;
		strsetfn(v->pm, x);
		zsfree(val);
		break;
	    }
            vlen = strlen(val);
            /* Characters preceding start index +
               characters of what is assigned +
               characters following end index */
            newsize = v->start + vlen + (zlen - v->end);

            /* Does new size differ? */
            if (newsize != zlen || v->pm->gsu.s->setfn != strsetfn) {
		size_t tail = (size_t)(zlen - v->end);
                x = (char *) zalloc(newsize + 1);
                if (v->start)
                    memcpy(x, z, (size_t)v->start);
                if (vlen)
                    memcpy(x + v->start, val, (size_t)vlen);
                memcpy(x + v->start + vlen, z + v->end, tail + 1);
                v->pm->gsu.s->setfn(v->pm, x);
            } else {
		Param pm = v->pm;
                /* Size doesn't change, can limit actions to only
                 * overwriting bytes in already allocated string */
		invalidate_scalar_cursor(pm);
		memcpy(z + v->start, val, vlen);
		/* Implement remainder of strsetfn */
		if (!(pm->node.flags & PM_HASHELEM) &&
		    ((pm->node.flags & PM_NAMEDDIR) ||
		     isset(AUTONAMEDIRS))) {
		    pm->node.flags |= PM_NAMEDDIR;
		    adduserdir(pm->node.nam, z, 0, 0);
		}
            }
            zsfree(val);
	}
	break;
    case PM_INTEGER:
	if (val) {
	    zlong ival;
	    if (flags & ASSPM_ENV_IMPORT) {
		char *ptr;
		ival = zstrtol_underscore(val, &ptr, 0, 1);
	    } else
		ival = mathevali(val);
	    v->pm->gsu.i->setfn(v->pm, ival);
	    if ((v->pm->node.flags & (PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z)) &&
		!v->pm->width)
		v->pm->width = strlen(val);
	    zsfree(val);
	}
	if (!v->pm->base && lastbase != -1)
	    v->pm->base = lastbase;
	break;
    case PM_EFLOAT:
    case PM_FFLOAT:
	if (val) {
	    mnumber mn;
	    if (flags & ASSPM_ENV_IMPORT) {
		char *ptr;
		mn.type = MN_FLOAT;
		mn.u.d = strtod(val, &ptr);
	    } else
		mn = matheval(val);
	    v->pm->gsu.f->setfn(v->pm, (mn.type & MN_FLOAT) ? mn.u.d :
			       (double)mn.u.l);
	    if ((v->pm->node.flags & (PM_LEFT | PM_RIGHT_B | PM_RIGHT_Z)) &&
		!v->pm->width)
		v->pm->width = strlen(val);
	    zsfree(val);
	}
	break;
    case PM_ARRAY:
	{
	    char **ss = (char **) zalloc(2 * sizeof(char *));

	    ss[0] = val;
	    ss[1] = NULL;
	    setarrvalue(v, ss);
	}
	break;
    case PM_HASHED:
        {
	    if (foundparam == NULL)
	    {
		zerr("%s: attempt to set associative array to scalar",
		     v->pm->node.nam);
		zsfree(val);
		return;
	    }
	    else
		foundparam->gsu.s->setfn(foundparam, val);
        }
	break;
    }
    if ((!v->pm->env && !(v->pm->node.flags & PM_EXPORTED) &&
	 !(isset(ALLEXPORT) && !(v->pm->node.flags & PM_HASHELEM))) ||
	(v->pm->node.flags & PM_ARRAY) || v->pm->ename)
	return;
    export_param(v->pm);
}

/**/
void
setnumvalue(Value v, mnumber val)
{
    char buf[BDIGBUFSIZE], *p;

    if (unset(EXECOPT))
	return;
    if (v->pm->node.flags & PM_READONLY) {
	zerr("read-only variable: %s", v->pm->node.nam);
	return;
    }
    if ((v->pm->node.flags & PM_RESTRICTED) && isset(RESTRICTED)) {
	zerr("%s: restricted", v->pm->node.nam);
	return;
    }
    switch (PM_TYPE(v->pm->node.flags)) {
    case PM_SCALAR:
    case PM_ARRAY:
	if ((val.type & MN_INTEGER) || outputradix) {
	    if (!(val.type & MN_INTEGER))
		val.u.l = (zlong) val.u.d;
	    p = convbase_underscore(buf, val.u.l, outputradix,
				    outputunderscore);
	} else
	    p = convfloat_underscore(val.u.d, outputunderscore);
	setstrvalue(v, ztrdup(p));
	break;
    case PM_INTEGER:
	v->pm->gsu.i->setfn(v->pm, (val.type & MN_INTEGER) ? val.u.l :
			    (zlong) val.u.d);
	setstrvalue(v, NULL);
	break;
    case PM_EFLOAT:
    case PM_FFLOAT:
	v->pm->gsu.f->setfn(v->pm, (val.type & MN_INTEGER) ?
			    (double)val.u.l : val.u.d);
	setstrvalue(v, NULL);
	break;
    }
}

/**/
mod_export void
setarrvalue(Value v, char **val)
{
    setarrvalue_len(v, val, -1);
}

/* A nonnegative length is supplied only for an ordinary whole-array append,
 * with signals queued and no intervening callbacks that can change the array.
 * Public callers always take the existing unknown-length path. */

/**/
static void
setarrvalue_len(Value v, char **val, int pre_assignment_length)
{
    if (unset(EXECOPT))
	return;
    if (v->pm->node.flags & PM_READONLY) {
	zerr("read-only variable: %s", v->pm->node.nam);
	freearray(val);
	return;
    }
    if ((v->pm->node.flags & PM_RESTRICTED) && isset(RESTRICTED)) {
	zerr("%s: restricted", v->pm->node.nam);
	freearray(val);
	return;
    }
    if (!(PM_TYPE(v->pm->node.flags) & (PM_ARRAY|PM_HASHED))) {
	freearray(val);
	zerr("%s: attempt to assign array value to non-array",
	     v->pm->node.nam);
	return;
    }
    if (v->flags & VALFLAG_EMPTY) {
	zerr("%s: assignment to invalid subscript range", v->pm->node.nam);
	freearray(val);
	return;
    }

    if (v->start == 0 && v->end == -1) {
	if (PM_TYPE(v->pm->node.flags) == PM_HASHED)
	    arrhashsetfn(v->pm, val, 0);
	else
	    v->pm->gsu.a->setfn(v->pm, val);
    } else if (v->start == -1 && v->end == 0 &&
    	    PM_TYPE(v->pm->node.flags) == PM_HASHED) {
    	arrhashsetfn(v->pm, val, ASSPM_AUGMENT);
    } else if ((PM_TYPE(v->pm->node.flags) == PM_HASHED)) {
	freearray(val);
	zerr("%s: attempt to set slice of associative array",
	     v->pm->node.nam);
	return;
    } else {
	int cache_length;
	char **old;
	char **new;
	char **p, **q, **r; /* index variables */
	const int value_length = arrlen(val);
	int post_assignment_length;
	int i;

	psh_slab_materialize(v->pm);
	psh_num_arr_flush_and_drop(v->pm);
	cache_length = queue_signal_level() && array_length_owned(v->pm) &&
	    !(v->pm->node.flags & PM_UNIQUE);
	old = getarrayreadonly(v->pm);

	/* For a size-preserving replacement at nonnegative indices, it is
	 * enough to check that the old array reaches the end of the slice.
	 * Reuse the confirmed-prefix cache for owned arrays of any length,
	 * and retain the short bounded prefix check otherwise. */
	if (pre_assignment_length < 0 &&
	    v->start >= 0 && v->end > v->start &&
	    !(v->flags & VALFLAG_INV) &&
	    value_length == v->end - v->start &&
	    v->pm->gsu.a->setfn == arrsetfn &&
	    !(v->pm->node.flags & (PM_SPECIAL|PM_UNIQUE)) &&
	    !v->pm->ename) {
	    if (cache_length && (zulong)v->end <= (unsigned)-1 &&
		array_length_ge(v->pm, old, (unsigned)v->end)) {
		psh_invalidate_elem_caps_for(v->pm);
		p = old + v->start;
		for (r = val; *r;) {
		    zsfree(*p);
		    *p++ = *r++;
		}
		free(val);
		return;
	    } else if (v->end <= 32) {
		for (i = 0; i < v->end && old[i]; i++);
		if (i == v->end) {
		    psh_invalidate_elem_caps_for(v->pm);
		    p = old + v->start;
		    for (r = val; *r;) {
			zsfree(*p);
			*p++ = *r++;
		    }
		    free(val);
		    return;
		}
		/* The slice extends past the array: the bounded scan has already
		 * found its full length, so do not scan it again below. */
		pre_assignment_length = i;
	    }
	}

	if (pre_assignment_length < 0)
	    pre_assignment_length = cache_length ?
		array_length_full(v->pm, old) : arrlen(old);
	q = old;

	if ((v->flags & VALFLAG_INV) && unset(KSHARRAYS)) {
	    if (v->start > 0)
		v->start--;
	    v->end--;
	}
	if (v->start < 0) {
	    v->start += pre_assignment_length;
	    if (v->start < 0)
		v->start = 0;
	}
	if (v->end < 0) {
	    v->end += pre_assignment_length + 1;
	    if (v->end < 0)
		v->end = 0;
	}
	if (v->end < v->start)
	    v->end = v->start;

	post_assignment_length = v->start + value_length;
	if (v->end < pre_assignment_length) {
	    /* 
	     * Allocate room for array elements between the end of the slice `v'
	     * and the original array's end.
	     */
	    post_assignment_length += pre_assignment_length - v->end;
	}

	if (pre_assignment_length == post_assignment_length
	    && v->pm->gsu.a->setfn == arrsetfn
	    /* ... and isn't something that arrsetfn() treats specially */
	    && 0 == (v->pm->node.flags & (PM_SPECIAL|PM_UNIQUE))
	    && NULL == v->pm->ename)
	{
	    psh_invalidate_elem_caps_for(v->pm);
	    /* v->start is 0-based */
	    p = old + v->start;
	    for (r = val; *r;) {
		/* Free previous string */
		zsfree(*p);
		/* Give away ownership of the string */
		*p++ = *r++;
	    }
	} else {
            /* arr+=( ... )
             * arr[${#arr}+x,...]=( ... ) */
            if (post_assignment_length > pre_assignment_length &&
                    pre_assignment_length <= v->start &&
                    pre_assignment_length > 0 &&
                    v->pm->gsu.a->setfn == arrsetfn)
            {
#ifndef ZSH_MEM
                if (cache_length && !v->pm->ename &&
                    !(v->pm->node.flags & (PM_SPECIAL|PM_TIED)) &&
                    v->pm->gsu.a == &stdarray_gsu &&
                    old == v->pm->u.arr && old != &nullarray &&
                    (psh_arr_caps || psh_arr_caps_ensure())) {
                    struct psh_arr_cap *ac =
                        &psh_arr_caps[((uintptr_t)v->pm >> 4) &
                                      (PSH_ARR_CAP_SIZE - 1)];
                    size_t need = (size_t)post_assignment_length + 1;
                    size_t cur_cap = (ac->pm == v->pm && ac->arr == old) ?
                                     ac->cap : 0;
                    if (cur_cap >= need) {
                        new = old;
                    } else {
                        size_t ncap = cur_cap ? cur_cap : 16;
                        while (ncap < need) {
                            if (ncap < 65536)
                                ncap <<= 1;
                            else
                                ncap += (ncap >> 1);
                        }
                        new = (char **)zrealloc(old, sizeof(char *) * ncap);
                        v->pm->u.arr = new;
                        cur_cap = ncap;
                    }
                    p = new + pre_assignment_length;
                    if (pre_assignment_length < v->start) {
                        for (i = pre_assignment_length; i < v->start; i++)
                            *p++ = ztrdup("");
                    }
                    for (r = val; *r;)
                        *p++ = *r++;
                    *p = NULL;
                    ac->pm = v->pm;
                    ac->arr = new;
                    ac->len = (size_t)post_assignment_length;
                    ac->cap = cur_cap;
                } else
#endif
                {
                    p = new = (char **) zrealloc(old, sizeof(char *)
                                               * (post_assignment_length + 1));

                    p += pre_assignment_length; /* after old elements */

                    /* Consider 1 < 0, case for a=( 1 ); a[1,..] =
                     *          1 < 1, case for a=( 1 ); a[2,..] = */
                    if (pre_assignment_length < v->start) {
                        for (i = pre_assignment_length; i < v->start; i++) {
                            *p++ = ztrdup("");
                        }
                    }

                    for (r = val; *r;) {
                        /* Give away ownership of the string */
                        *p++ = *r++;
                    }

                    /* v->end doesn't matter:
                     * a=( 1 2 ); a[4,100]=( a b ); echo "${(q@)a}"
                     * 1 2 '' a b */
                    *p = NULL;

                    v->pm->u.arr = NULL;
                    v->pm->gsu.a->setfn(v->pm, new);
                }
            } else {
                p = new = (char **) zalloc(sizeof(char *)
                                           * (post_assignment_length + 1));
                for (i = 0; i < v->start; i++)
                    *p++ = i < pre_assignment_length ? ztrdup(*q++) : ztrdup("");
                for (r = val; *r;) {
                    /* Give away ownership of the string */
                    *p++ = *r++;
                }
                if (v->end < pre_assignment_length)
                    for (q = old + v->end; *q;)
                        *p++ = ztrdup(*q++);
                *p = NULL;

                v->pm->gsu.a->setfn(v->pm, new);
            }

	    DPUTS2(p - new != post_assignment_length, "setarrvalue: wrong allocation: %d 1= %lu",
		   post_assignment_length, (unsigned long)(p - new));
	}

        /* The ordinary setter has no callbacks or length-changing effects
         * under these ownership/uniqueness restrictions. Its invalidation is
         * complete, so publish only the prefix constructed by this write. */
	if (cache_length && post_assignment_length >= 64) {
	    unsigned slot = ((size_t)v->pm >> 4) & 63;
	    array_lengths[slot].pm = v->pm;
	    array_lengths[slot].array = v->pm->u.arr;
	    array_lengths[slot].bound = post_assignment_length;
	}

        /* Ownership of all strings has been
         * given away, can plainly free */
	free(val);
    }
}

/* Retrieve an integer parameter */

/**/
mod_export zlong
getiparam(char *s)
{
    struct value vbuf;
    Value v;

    if (!(v = getvalue(&vbuf, &s, 1)))
	return 0;
    return getintvalue(v);
}

/* Retrieve a numerical parameter, either integer or floating */

/**/
mnumber
getnparam(char *s)
{
    struct value vbuf;
    Value v;

    if (!(v = getvalue(&vbuf, &s, 1))) {
	mnumber mn;
	mn.type = MN_INTEGER;
	mn.u.l = 0;
	return mn;
    }
    return getnumvalue(v);
}

/* Retrieve a scalar (string) parameter */

/**/
mod_export char *
getsparam(char *s)
{
    struct value vbuf;
    Value v;

    if (!(v = getvalue(&vbuf, &s, 0)))
	return NULL;
    invalidate_all_scalar_cursors();
    return getstrvalue(v);
}

/**/
mod_export char *
getsparam_u(char *s)
{
    /* getsparam() returns pointer into global params table, so ... */
    if ((s = getsparam(s)))
	return unmeta(s);	/* returns static pointer to copy */
    return s;
}

/* Retrieve an array parameter */

/**/
mod_export char **
getaparam(char *s)
{
    struct value vbuf;
    Value v;

    if (!idigit(*s) && (v = getvalue(&vbuf, &s, 0)) &&
	PM_TYPE(v->pm->node.flags) == PM_ARRAY) {
	v->pm->node.flags |= PM_ARRAY_EXPOSED;
	return v->pm->gsu.a->getfn(v->pm);
    }
    return NULL;
}

/* Shift one element from an ordinary, unexposed whole array.  The caller
 * queues signals.  Leave all getter, setter and diagnostic cases to shift. */

/**/
GetNodeFunc psh_std_getparamnode = getparamnode;

/**/
int
psh_paramtab_is_standard(void)
{
    return paramtab == realparamtab &&
	paramtab->getnode == getparamnode &&
	paramtab->hash == hasher &&
	paramtab->cmpnodes == strcmp;
}

/**/
int
shiftownedarray(char *name, int back)
{
    Param pm;
    char **old, **kept;
    size_t length;

    if (paramtab != realparamtab || paramtab->getnode != getparamnode ||
	paramtab->hash != hasher || paramtab->cmpnodes != strcmp ||
	unset(EXECOPT) || isset(WARNNESTEDVAR) || !*name ||
	*name == '0' || idigit(*name) || strchr(name, '[') ||
	*itype_end(name, IIDENT, 0))
	return 0;
    pm = (Param)gethashnode2(paramtab, name);
    if (!pm || (pm->node.flags & ~PM_LOCAL) != PM_ARRAY ||
	!array_length_owned(pm) || !(old = pm->u.arr) || !*old)
	return 0;

    psh_slab_materialize(pm);
    psh_num_arr_flush_and_drop(pm);
    old = pm->u.arr;
    length = arrlen(old);
    kept = zalloc(length * sizeof(*kept));
    if (back) {
	memcpy(kept, old, (length - 1) * sizeof(*kept));
	kept[length-1] = NULL;
	old[0] = old[length-1];
    } else
	memcpy(kept, old + 1, length * sizeof(*kept));
    /* The setter frees the old vector and the single discarded string. */
    old[1] = NULL;
    arrsetfn(pm, kept);
    return 1;
}

/* Retrieve an assoc array parameter as an array */

/**/
mod_export char **
gethparam(char *s)
{
    struct value vbuf;
    Value v;

    if (!idigit(*s) && (v = getvalue(&vbuf, &s, 0)) &&
	PM_TYPE(v->pm->node.flags) == PM_HASHED)
	return paramvalarr(v->pm->gsu.h->getfn(v->pm), SCANPM_WANTVALS);
    return NULL;
}

/* Retrieve the keys of an assoc array parameter as an array */

/**/
mod_export char **
gethkparam(char *s)
{
    struct value vbuf;
    Value v;

    if (!idigit(*s) && (v = getvalue(&vbuf, &s, 0)) &&
	PM_TYPE(v->pm->node.flags) == PM_HASHED)
	return paramvalarr(v->pm->gsu.h->getfn(v->pm), SCANPM_WANTKEYS);
    return NULL;
}

/*
 * Function behind WARNCREATEGLOBAL and WARNNESTEDVAR option.
 *
 * For WARNNESTEDVAR:
 * Called when the variable is created.
 * Apply heuristics to see if this variable was just created
 * globally but in a local context.
 *
 * For WARNNESTEDVAR:
 * Called when the variable already exists and is set.
 * Apply heuristics to see if this variable is setting
 * a variable that was created in a less nested function
 * or globally.
 */

/**/
static void
check_warn_pm(Param pm, const char *pmtype, int created,
	      int may_warn_about_nested_vars)
{
    Funcstack i;

    if (!may_warn_about_nested_vars && !created)
	return;

    if (created && isset(WARNCREATEGLOBAL)) {
	if (locallevel <= forklevel || pm->level != 0)
	    return;
    } else if (!created && isset(WARNNESTEDVAR)) {
	if (pm->level >= locallevel)
	    return;
    } else
	return;

    if (pm->node.flags & PM_SPECIAL)
	return;

    for (i = funcstack; i; i = i->prev) {
	if (i->tp == FS_FUNC) {
	    char *msg;
	    DPUTS(!i->name, "funcstack entry with no name");
	    msg = created ?
		"%s parameter %s created globally in function %s" :
		"%s parameter %s set in enclosing scope in function %s";
	    zwarn(msg, pmtype, pm->node.nam, i->name);
	    break;
	}
    }
}

/**/
mod_export Param
assignsparam(char *s, char *val, int flags)
{
    struct value vbuf;
    Value v;
    char *t = s;
    char *ss, *copy, *var;
    size_t lvar;
    mnumber lhs, rhs;
    int sstart, created = 0;

    /* Fast path for plain ASCII identifier assignments to existing ordinary
     * PM_SCALAR (set or += append) or PM_INTEGER (plain base-10 literal). */
    if (val && isset(EXECOPT) &&
	paramtab == realparamtab &&
	paramtab->getnode == getparamnode &&
	paramtab->hash == hasher &&
	paramtab->cmpnodes == strcmp &&
	!isset(ALLEXPORT) && !isset(AUTONAMEDIRS) &&
	(!(flags & ASSPM_WARN) ||
	 (!isset(WARNCREATEGLOBAL) && !isset(WARNNESTEDVAR))) &&
	(unsigned char)s[0] <= 0x7f &&
	(typtab[(unsigned char)s[0]] & IIDENT) && !idigit(s[0])) {
	const char *p = s;
	unsigned hv = 0;
	do {
	    hv += (hv << 5) + (unsigned char)*p;
	    p++;
	} while ((unsigned char)*p <= 0x7f &&
		 (typtab[(unsigned char)*p] & IIDENT));
	if (*p == '\0') {
	    size_t slen = (size_t)(p - s);
	    unsigned hsize = (unsigned)paramtab->hsize;
	    unsigned bucket = ((hsize & (hsize - 1)) == 0)
		? (hv & (hsize - 1)) : (hv % hsize);
	    unsigned char c0 = (unsigned char)s[0];
	    HashNode hp;

	    queue_signals();
	    for (hp = paramtab->nodes[bucket]; hp; hp = hp->next) {
		if ((unsigned char)hp->nam[0] == c0 &&
		    (slen == 1 || memcmp(hp->nam + 1, s + 1, slen - 1) == 0) &&
		    hp->nam[slen] == '\0')
		    break;
	    }
	    if (hp) {
		Param pm = (Param)hp;
		if (!pm->env &&
		    !(pm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_READONLY|
					PM_RESTRICTED|PM_EXPORTED|PM_NAMEDDIR|
					PM_TIED|PM_SPECIAL|PM_LEFT|PM_RIGHT_B|
					PM_RIGHT_Z|PM_LOWER|PM_UPPER))) {
		    int ptype = PM_TYPE(pm->node.flags);
		    if (ptype == PM_SCALAR && pm->gsu.s == &stdscalar_gsu) {
			pm->node.flags &= ~PM_DEFAULTED;
			if (!(flags & ASSPM_AUGMENT)) {
			    invalidate_scalar_cursor(pm);
			    zsfree(pm->u.str);
			    pm->u.str = val;
			    unqueue_signals();
			    return pm;
			} else if (!*val) {
			    zsfree(val);
			    unqueue_signals();
			    return pm;
			} else if (!pm->u.str || !*pm->u.str) {
			    invalidate_scalar_cursor(pm);
			    zsfree(pm->u.str);
			    pm->u.str = val;
#ifndef ZSH_MEM
			    psh_record_scalar_exact(pm, val,
						    val[1] ? strlen(val) : 1);
#endif
			    unqueue_signals();
			    return pm;
			} else {
			    size_t vlen = val[1] ? strlen(val) : 1;
#ifndef ZSH_MEM
			    invalidate_scalar_cursor_only(pm);
			    psh_append_scalar_owned(pm, val, vlen);
#else
			    char *z = pm->u.str;
			    size_t zlen = strlen(z);
			    char *x;
			    if (zlen >= 4096 && zlen <= INT_MAX) {
				invalidate_scalar_cursor(pm);
				x = (char *)zrealloc(z, zlen + vlen + 1);
				memcpy(x + zlen, val, vlen + 1);
				pm->u.str = x;
			    } else {
				x = (char *)zalloc(zlen + vlen + 1);
				memcpy(x, z, zlen);
				memcpy(x + zlen, val, vlen + 1);
				invalidate_scalar_cursor(pm);
				zsfree(z);
				pm->u.str = x;
			    }
#endif
			    zsfree(val);
			    unqueue_signals();
			    return pm;
			}
		    } else if (ptype == PM_INTEGER &&
			       pm->gsu.i == &stdinteger_gsu &&
			       !(flags & (ASSPM_AUGMENT|ASSPM_ENV_IMPORT))) {
			const char *vp = val;
			int neg = 0;
			if (*vp == '-') {
			    neg = 1;
			    vp++;
			}
			if ((vp[0] == '0' && vp[1] == '\0') ||
			    ((unsigned char)(vp[0] - '1') <= 8U)) {
			    zlong ival = 0;
			    int digits = 0;
			    while ((unsigned char)(*vp - '0') <= 9U &&
				   digits < 18) {
				ival = ival * 10 + (*vp - '0');
				vp++;
				digits++;
			    }
			    if (*vp == '\0') {
				pm->node.flags &= ~PM_DEFAULTED;
				lastbase = -1;
				pm->u.val = neg ? -ival : ival;
				zsfree(val);
				unqueue_signals();
				return pm;
			    }
			}
		    }
		}
	    }
	    unqueue_signals();
	} else if (*p == '[') {
	    Param apm = NULL;
	    if (!isset(KSHARRAYS))
		apm = psh_try_fast_arr_assign(s, (size_t)(p - s), hv, p + 1,
					      val, NULL, 0,
					      (flags & ASSPM_AUGMENT) != 0);
	    if (!apm)
		apm = psh_try_fast_hash_assign(s, (size_t)(p - s), hv, p + 1,
					       val, NULL, 0,
					       (flags & ASSPM_AUGMENT) != 0);
	    if (apm)
		return apm;
	}
    }

    if (!isident(s)) {
	zerr("not an identifier: %s", s);
	zsfree(val);
	errflag |= ERRFLAG_ERROR;
	return NULL;
    }
    queue_signals();
    if ((ss = strchr(s, '['))) {
	*ss = '\0';
	if (!(v = getvalue(&vbuf, &s, 1))) {
	    createparam(t, PM_ARRAY);
	    created = 1;
	} else {
	    if (v->pm->node.flags & PM_READONLY) {
		zerr("read-only variable: %s", v->pm->node.nam);
		*ss = '[';
		zsfree(val);
		unqueue_signals();
		return NULL;
	    }
	    /*
	     * Parameter defined here is a temporary bogus one.
	     * Don't warn about anything.
	     */
	    flags &= ~ASSPM_WARN;
	    v->pm->node.flags &= ~PM_DEFAULTED;
	}
	*ss = '[';
	v = NULL;
    } else {
	if (!(v = getvalue(&vbuf, &s, 1))) {
	    createparam(t, PM_SCALAR);
	    created = 1;
	} else if ((((v->pm->node.flags & PM_ARRAY) && !(flags & ASSPM_AUGMENT)) ||
	    	 (v->pm->node.flags & PM_HASHED)) &&
		 !(v->pm->node.flags & (PM_SPECIAL|PM_TIED)) && 
		 unset(KSHARRAYS)) {
	    unsetparam(t);
	    createparam(t, PM_SCALAR);
	    /* not regarded as a new creation */
	    v = NULL;
	}
    }
    if (!v && !(v = getvalue(&vbuf, &t, 1))) {
	unqueue_signals();
	zsfree(val);
	/* errflag |= ERRFLAG_ERROR; */
	return NULL;
    }
    if (flags & ASSPM_WARN)
	check_warn_pm(v->pm, "scalar", created, 1);
    v->pm->node.flags &= ~PM_DEFAULTED;
    if (flags & ASSPM_AUGMENT) {
	if (v->start == 0 && v->end == -1) {
	    switch (PM_TYPE(v->pm->node.flags)) {
	    case PM_SCALAR:
		v->start = INT_MAX;  /* just append to scalar value */
		break;
	    case PM_INTEGER:
	    case PM_EFLOAT:
	    case PM_FFLOAT:
		rhs = matheval(val);
		lhs = getnumvalue(v);
		if (lhs.type == MN_FLOAT) {
		    if ((rhs.type) == MN_FLOAT)
        		lhs.u.d = lhs.u.d + rhs.u.d;
		    else
			lhs.u.d = lhs.u.d + (double)rhs.u.l;
		} else {
        	    if ((rhs.type) == MN_INTEGER)
			lhs.u.l = lhs.u.l + rhs.u.l;
		    else
			lhs.u.l = lhs.u.l + (zlong)rhs.u.d;
		}
		setnumvalue(v, lhs);
    	    	unqueue_signals();
		zsfree(val);
		return v->pm; /* avoid later setstrvalue() call */
	    case PM_ARRAY:
	    	if (unset(KSHARRAYS)) {
		    v->start = arrlen(getarrayreadonly(v->pm));
		    v->end = v->start + 1;
		} else {
		    /* ksh appends scalar to first element */
		    v->end = 1;
		    goto kshappend;
		}
		break;
	    }
	} else {
	    switch (PM_TYPE(v->pm->node.flags)) {
	    case PM_SCALAR:
    		if (v->end > 0)
		    v->start = v->end;
		else
		    v->start = v->end = strlen(v->pm->gsu.s->getfn(v->pm)) +
			v->end + 1;
	    	break;
	    case PM_INTEGER:
	    case PM_EFLOAT:
	    case PM_FFLOAT:
		unqueue_signals();
		zerr("attempt to add to slice of a numeric variable");
		zsfree(val);
		return NULL;
	    case PM_ARRAY:
	      kshappend:
		/* treat slice as the end element */
		v->start = sstart = v->end > 0 ? v->end - 1 : v->end;
		v->isarr = 0;
		var = getstrvalue(v);
		v->start = sstart;
		copy = val;
		lvar = strlen(var);
		val = (char *)zalloc(lvar + strlen(val) + 1);
		strcpy(val, var);
		strcpy(val + lvar, copy);
		zsfree(copy);
		break;
	    }
	}
    }

    assignstrvalue(v, val, flags);
    unqueue_signals();
    return v->pm;
}

/**/
mod_export Param
setsparam(char *s, char *val)
{
    return assignsparam(s, val, ASSPM_WARN);
}

/**/
mod_export Param
assignaparam(char *s, char **val, int flags)
{
    struct value vbuf;
    Value v;
    char *t = s;
    char *ss;
    int created = 0;
    int may_warn_about_nested_vars = 1;
    int pre_assignment_length = -1;

    if (!isident(s)) {
	zerr("not an identifier: %s", s);
	freearray(val);
	errflag |= ERRFLAG_ERROR;
	return NULL;
    }
    queue_signals();
    if ((ss = strchr(s, '['))) {
	*ss = '\0';
	if (!(v = getvalue(&vbuf, &s, 1))) {
	    createparam(t, PM_ARRAY);
	    created = 1;
	} else {
	    may_warn_about_nested_vars = 0;
	}
	*ss = '[';
	if (v && PM_TYPE(v->pm->node.flags) == PM_HASHED) {
	    unqueue_signals();
	    zerr("%s: attempt to set slice of associative array",
		 v->pm->node.nam);
	    freearray(val);
	    errflag |= ERRFLAG_ERROR;
	    return NULL;
	}
	v = NULL;
    } else {
	if (!(v = fetchvalue(&vbuf, &s, 1, SCANPM_ASSIGNING))) {
	    createparam(t, PM_ARRAY);
	    created = 1;
	} else if (!(PM_TYPE(v->pm->node.flags) & (PM_ARRAY|PM_HASHED)) &&
		 !(v->pm->node.flags & (PM_SPECIAL|PM_TIED))) {
	    int uniq = v->pm->node.flags & PM_UNIQUE;
	    if (flags & ASSPM_AUGMENT) {
	    	/* insert old value at the beginning of the val array */
		char **new;
		int lv = arrlen(val);

		new = (char **) zalloc(sizeof(char *) * (lv + 2));
		*new = ztrdup(getstrvalue(v));
		memcpy(new+1, val, sizeof(char *) * (lv + 1));
		free(val);
		val = new;
	    }
	    unsetparam(t);
	    createparam(t, PM_ARRAY | uniq);
	    v = NULL;
	}
    }
    if (!v)
	if (!(v = fetchvalue(&vbuf, &t, 1, SCANPM_ASSIGNING))) {
	    unqueue_signals();
	    freearray(val);
	    /* errflag |= ERRFLAG_ERROR; */
	    return NULL;
	}

    if (flags & ASSPM_WARN)
	check_warn_pm(v->pm, "array", created, may_warn_about_nested_vars);
    v->pm->node.flags &= ~PM_DEFAULTED;

    /*
     * At this point, we may have array entries consisting of
     * - a Marker element --- normally allocated array entry but
     *   with just Marker char and null
     * - an array index element --- as normal for associative array,
     *   but non-standard for normal array which we handle now.
     * - a value for the indexed element.
     * This only applies if the flag ASSPM_KEY_VALUE is passed in,
     * indicating prefork() detected this syntax.
     *
     * For associative arrays we just junk the Marker elements.
     */
    if (flags & ASSPM_KEY_VALUE) {
	char **aptr;
	if (PM_TYPE(v->pm->node.flags) & PM_ARRAY) {
	    /*
	     * This is an ordinary array with key / value pairs.
	     */
	    int maxlen, origlen, nextind;
	    char **fullval, **origptr;
	    zlong *subscripts = (zlong *)zhalloc(arrlen(val) * sizeof(zlong));
	    zlong *iptr = subscripts;
	    if (flags & ASSPM_AUGMENT) {
		origptr = getarrayreadonly(v->pm);
		maxlen = origlen = arrlen(origptr);
	    } else {
		maxlen = origlen = 0;
		origptr = NULL;
	    }
	    nextind = 0;
	    for (aptr = val; *aptr; ) {
		if (**aptr == Marker) {
		    *iptr = mathevali(*++aptr);
		    if (*iptr < 0 ||
			(!isset(KSHARRAYS) && *iptr == 0)) {
			unqueue_signals();
			zerr("bad subscript for direct array assignment: %s", *aptr);
			freearray(val);
			return NULL;
		    }
		    if (!isset(KSHARRAYS))
			--*iptr;
		    nextind = *iptr + 1;
		    ++iptr;
		    aptr += 2;
		} else {
		    ++nextind;
		    ++aptr;
		}
		if (nextind > maxlen)
		    maxlen = nextind;
	    }
	    fullval = zshcalloc((maxlen+1) * sizeof(char *));
	    if (!fullval) {
		zerr("array too large");
		freearray(val);
		return NULL;
	    }
	    fullval[maxlen] = NULL;
	    if (flags & ASSPM_AUGMENT) {
		char **srcptr = origptr;
		for (aptr = fullval; aptr <= fullval + origlen; aptr++) {
		    *aptr = ztrdup(*srcptr);
		    srcptr++;
		}
	    }
	    iptr = subscripts;
	    nextind = 0;
	    for (aptr = val; *aptr; ++aptr) {
		char *old;
		if (**aptr == Marker) {
		    int augment = ((*aptr)[1] == '+');
		    zsfree(*aptr);
		    zsfree(*++aptr); /* Index, no longer needed */
		    old = fullval[*iptr];
		    if (augment && old) {
			fullval[*iptr] = bicat(old, *++aptr);
			zsfree(*aptr);
		    } else {
			fullval[*iptr] = *++aptr;
		    }
		    nextind = *iptr + 1;
		    ++iptr;
		} else {
		    old = fullval[nextind];
		    fullval[nextind] = *aptr;
		    ++nextind;
		}
		if (old)
		    zsfree(old);
		/* aptr now on value in both cases */
	    }
	    if (*aptr) {		/* Shouldn't be possible */
		DPUTS(1, "Extra element in key / value array");
		zsfree(*aptr);
	    }
	    free(val);
	    for (aptr = fullval; aptr < fullval + maxlen; aptr++) {
		/*
		 * Remember we don't have sparse arrays but and they're null
		 * terminated --- so any value we don't set has to be an
		 * empty string.
		 */
		if (!*aptr)
		    *aptr = ztrdup("");
	    }
	    setarrvalue(v, fullval);
	    unqueue_signals();
	    return v->pm;
	} else if (PM_TYPE(v->pm->node.flags & PM_HASHED)) {
	    /*
	     * We strictly enforce [key]=value syntax for associative
	     * arrays.  Marker can only indicate a Marker / key / value
	     * triad; it cannot be there by accident.
	     *
	     * It's too inefficient to strip Markers here, and they
	     * can't be there in the other form --- so just ignore
	     * them willy nilly lower down.
	     */
	    for (aptr = val; *aptr; aptr += 3) {
		if (**aptr != Marker) {
		    unqueue_signals();
		    freearray(val);
		    zerr("bad [key]=value syntax for associative array");
		    return NULL;
		}
	    }
	} else {
	    unqueue_signals();
	    freearray(val);
	    zerr("invalid use of [key]=value assignment syntax");
	    return NULL;
	}
    }

    if (flags & ASSPM_AUGMENT) {
    	if (v->start == 0 && v->end == -1) {
	    if (PM_TYPE(v->pm->node.flags) & PM_ARRAY) {
		/* Decide before invoking a possibly self-modifying getter. */
		int reuse_length = v->pm->gsu.a == &stdarray_gsu &&
		    !(v->pm->node.flags & (PM_SPECIAL|PM_TIED)) &&
		    !v->pm->ename;
		int cache_length = array_length_owned(v->pm);
		char **arr = getarrayreadonly(v->pm);
		v->start = cache_length ? array_length_full(v->pm, arr) : arrlen(arr);
	    	v->end = v->start + 1;
		if (reuse_length)
		    pre_assignment_length = v->start;
	    } else if (PM_TYPE(v->pm->node.flags) & PM_HASHED)
	    	v->start = -1, v->end = 0;
	} else {
	    if (v->end > 0)
		v->start = v->end--;
	    else if (PM_TYPE(v->pm->node.flags) & PM_ARRAY) {
		v->end = arrlen(getarrayreadonly(v->pm)) + v->end;
		v->start = v->end + 1;
	    }
	}
    }

    setarrvalue_len(v, val, pre_assignment_length);
    unqueue_signals();
    return v->pm;
}


/**/
mod_export Param
setaparam(char *s, char **aval)
{
    return assignaparam(s, aval, ASSPM_WARN);
}

/**/
mod_export Param
sethparam(char *s, char **val)
{
    struct value vbuf;
    Value v;
    char *t = s;
    int checkcreate = 0;

    if (!isident(s)) {
	zerr("not an identifier: %s", s);
	freearray(val);
	errflag |= ERRFLAG_ERROR;
	return NULL;
    }
    if (strchr(s, '[')) {
	freearray(val);
	zerr("nested associative arrays not yet supported");
	errflag |= ERRFLAG_ERROR;
	return NULL;
    }
    if (unset(EXECOPT))
	return NULL;
    queue_signals();
    if (!(v = fetchvalue(&vbuf, &s, 1, SCANPM_ASSIGNING))) {
	createparam(t, PM_HASHED);
	checkcreate = 1;
    } else if (!(PM_TYPE(v->pm->node.flags) & PM_HASHED)) {
	if (!(v->pm->node.flags & PM_SPECIAL)) {
	    unsetparam(t);
	    /* no WARNCREATEGLOBAL check here as parameter already existed */
	    createparam(t, PM_HASHED);
	    v = NULL;
	} else {
	    zerr("%s: can't change type of a special parameter", t);
	    unqueue_signals();
	    return NULL;
	}
    }
    if (!v)
	if (!(v = fetchvalue(&vbuf, &t, 1, SCANPM_ASSIGNING))) {
	    unqueue_signals();
	    /* errflag |= ERRFLAG_ERROR; */
	    return NULL;
	}
    check_warn_pm(v->pm, "associative array", checkcreate, 1);
    v->pm->node.flags &= ~PM_DEFAULTED;
    setarrvalue(v, val);
    unqueue_signals();
    return v->pm;
}


/*
 * Set a generic shell number, floating point or integer.
 * Option to warn on setting.
 */

/**/
static Param
assignnparam(char *s, mnumber val, int flags)
{
    struct value vbuf;
    Value v;
    char *t = s, *ss;
    Param pm;
    int was_unset = 0;

    /* Fast path for plain ASCII identifier numeric assignments to existing
     * ordinary PM_INTEGER / PM_EFLOAT / PM_FFLOAT parameters. */
    if (isset(EXECOPT) &&
	paramtab == realparamtab &&
	paramtab->getnode == getparamnode &&
	paramtab->hash == hasher &&
	paramtab->cmpnodes == strcmp &&
	!isset(ALLEXPORT) &&
	(!(flags & ASSPM_WARN) ||
	 (!isset(WARNCREATEGLOBAL) && !isset(WARNNESTEDVAR))) &&
	(unsigned char)s[0] <= 0x7f &&
	(typtab[(unsigned char)s[0]] & IIDENT) && !idigit(s[0])) {
	const char *p = s;
	unsigned hv = 0;
	do {
	    hv += (hv << 5) + (unsigned char)*p;
	    p++;
	} while ((unsigned char)*p <= 0x7f &&
		 (typtab[(unsigned char)*p] & IIDENT));
	if (*p == '\0') {
	    size_t slen = (size_t)(p - s);
	    unsigned hsize = (unsigned)paramtab->hsize;
	    unsigned bucket = ((hsize & (hsize - 1)) == 0)
		? (hv & (hsize - 1)) : (hv % hsize);
	    unsigned char c0 = (unsigned char)s[0];
	    HashNode hp;

	    queue_signals();
	    for (hp = paramtab->nodes[bucket]; hp; hp = hp->next) {
		if ((unsigned char)hp->nam[0] == c0 &&
		    (slen == 1 || memcmp(hp->nam + 1, s + 1, slen - 1) == 0) &&
		    hp->nam[slen] == '\0')
		    break;
	    }
	    if (hp) {
		Param fpm = (Param)hp;
		if (!fpm->env && !fpm->ename &&
		    !(fpm->node.flags & (PM_UNSET|PM_AUTOLOAD|PM_READONLY|
					 PM_RESTRICTED|PM_EXPORTED|PM_TIED|
					 PM_SPECIAL|PM_UNIQUE))) {
		    int ptype = PM_TYPE(fpm->node.flags);
		    if (ptype == PM_INTEGER && fpm->gsu.i == &stdinteger_gsu) {
			fpm->node.flags &= ~PM_DEFAULTED;
			fpm->u.val = (val.type & MN_INTEGER) ? val.u.l :
			    (zlong)val.u.d;
			if (!fpm->base && lastbase != -1)
			    fpm->base = lastbase;
			unqueue_signals();
			return fpm;
		    } else if ((ptype == PM_EFLOAT || ptype == PM_FFLOAT) &&
			       fpm->gsu.f == &stdfloat_gsu) {
			fpm->node.flags &= ~PM_DEFAULTED;
			fpm->u.dval = (val.type & MN_INTEGER) ?
			    (double)val.u.l : val.u.d;
			unqueue_signals();
			return fpm;
		    }
		}
	    }
	    unqueue_signals();
	}
    }

    if (!isident(s)) {
	zerr("not an identifier: %s", s);
	errflag |= ERRFLAG_ERROR;
	return NULL;
    }
    if (unset(EXECOPT))
	return NULL;
    queue_signals();
    ss = strchr(s, '[');
    v = getvalue(&vbuf, &s, 1);
    if (v && (v->pm->node.flags & (PM_ARRAY|PM_HASHED)) &&
	!(v->pm->node.flags & (PM_SPECIAL|PM_TIED)) &&
	/*
	 * not sure what KSHARRAYS has got to do with this...
	 * copied this from assignsparam().
	 */
	unset(KSHARRAYS) && !ss) {
	unsetparam_pm(v->pm, 0, 1);
	was_unset = 1;
	s = t;
	v = NULL;
    }
    if (!v) {
	/* s has been updated by getvalue, so check again */
	ss = strchr(s, '[');
	if (ss)
	    *ss = '\0';
	pm = createparam(t, ss ? PM_ARRAY :
			 isset(POSIXIDENTIFIERS) ? PM_SCALAR :
			 (val.type & MN_INTEGER) ? PM_INTEGER : PM_FFLOAT);
	if (!pm)
	    pm = (Param) paramtab->getnode(paramtab, t);
	DPUTS(!pm, "BUG: parameter not created");
	if (ss) {
	    *ss = '[';
	} else if (val.type & MN_INTEGER) {
	    pm->base = outputradix;
	}
	if (!(v = getvalue(&vbuf, &t, 1))) {
	    DPUTS(!v, "BUG: value not found for new parameter");
	    /* errflag |= ERRFLAG_ERROR; */
	    unqueue_signals();
	    return NULL;
	}
	if (flags & ASSPM_WARN)
	    check_warn_pm(v->pm, "numeric", !was_unset, 1);
    } else {
	if (flags & ASSPM_WARN)
	    check_warn_pm(v->pm, "numeric", 0, 1);
    }
    v->pm->node.flags &= ~PM_DEFAULTED;
    setnumvalue(v, val);
    unqueue_signals();
    return v->pm;
}

/*
 * Set a generic shell number, floating point or integer.
 * Warn on setting based on option.
 */

/**/
mod_export Param
setnparam(char *s, mnumber val)
{
    return assignnparam(s, val, ASSPM_WARN);
}

/* Simplified interface to assignnparam */

/**/
mod_export Param
assigniparam(char *s, zlong val, int flags)
{
    mnumber mnval;
    mnval.type = MN_INTEGER;
    mnval.u.l = val;
    return assignnparam(s, mnval, flags);
}

/* Simplified interface to setnparam */

/**/
mod_export Param
setiparam(char *s, zlong val)
{
    mnumber mnval;
    mnval.type = MN_INTEGER;
    mnval.u.l = val;
    return assignnparam(s, mnval, ASSPM_WARN);
}

/*
 * Set an integer parameter without forcing creation of an integer type.
 * This is useful if the integer is going to be set to a parameter which
 * would usually be scalar but may not exist.
 */

/**/
mod_export Param
setiparam_no_convert(char *s, zlong val)
{
    /*
     * If the target is already an integer, thisgets converted
     * back.  Low technology rules.
     */
    char buf[BDIGBUFSIZE];
    convbase(buf, val, 10);
    return assignsparam(s, ztrdup(buf), ASSPM_WARN);
}

/* Unset a parameter */

/**/
mod_export void
unsetparam(char *s)
{
    Param pm;

    queue_signals();
    if ((pm = (Param) (paramtab == realparamtab ?
		       /* getnode2() to avoid autoloading */
		       paramtab->getnode2(paramtab, s) :
		       paramtab->getnode(paramtab, s))))
	unsetparam_pm(pm, 0, 1);
    unqueue_signals();
}

/* Unset a parameter
 *
 * altflag: if true, don't remove pm->ename from the environment
 * exp: See stdunsetfn()
 */

/**/
mod_export int
unsetparam_pm(Param pm, int altflag, int exp)
{
    Param oldpm, altpm;
    char *altremove;

    if ((pm->node.flags & PM_READONLY) && pm->level <= locallevel) {
	zerr("read-only variable: %s", pm->node.nam);
	return 1;
    }
    if (paramtab == realparamtab)
	psh_param_struct_gen++;
    if ((pm->node.flags & PM_RESTRICTED) && isset(RESTRICTED)) {
	zerr("%s: restricted", pm->node.nam);
	return 1;
    }

    if (pm->ename && !altflag)
	altremove = ztrdup(pm->ename);
    else
	altremove = NULL;

    pm->node.flags &= ~PM_DECLARED;	/* like ksh, not like bash */
    if (!(pm->node.flags & PM_UNSET) || (pm->node.flags & PM_REMOVABLE))
	pm->gsu.s->unsetfn(pm, exp);
    if (pm->env)
	delenv(pm);

    /* remove it under its alternate name if necessary */
    if (altremove) {
	altpm = (Param) paramtab->getnode(paramtab, altremove);
	/* tied parameters are at the same local level as each other */
	oldpm = NULL;
	/*
	 * Look for param under alternate name hidden by a local.
	 * If this parameter is special, however, the visible
	 * parameter is the special and the hidden one is keeping
	 * an old value --- we just mark the visible one as unset.
	 */
	if (altpm && !(altpm->node.flags & PM_SPECIAL))
	{
	    while (altpm && altpm->level > pm->level) {
		oldpm = altpm;
		altpm = altpm->old;
	    }
	}
	if (altpm) {
	    if (oldpm && !altpm->level) {
		oldpm->old = NULL;
		/* fudge things so removenode isn't called */
		altpm->level = 1;
	    }
	    unsetparam_pm(altpm, 1, exp); /* This resets pm to empty */
	    pm->node.flags |= PM_UNSET;   /* so we must repeat this */
	}

	zsfree(altremove);
	if (!(pm->node.flags & PM_SPECIAL)) {
	    pm->gsu.s = &stdscalar_gsu;
	    pm->node.flags &= ~PM_ARRAY;
	}
    }

    /*
     * If this was a local variable, we need to keep the old
     * struct so that it is resurrected at the right level.
     * This is partly because when an array/scalar value is set
     * and the parameter used to be the other sort, unsetparam()
     * is called.  Beyond that, there is an ambiguity:  should
     * foo() { local bar; unset bar; } make the global bar
     * available or not?  The following makes the answer "no".
     *
     * Some specials, such as those used in zle, still need removing
     * from the parameter table; they have the PM_REMOVABLE flag.
     */
    if ((pm->level && locallevel >= pm->level) ||
	(pm->node.flags & (PM_SPECIAL|PM_REMOVABLE)) == PM_SPECIAL)
	return 0;

    /* remove parameter node from table */
    paramtab->removenode(paramtab, pm->node.nam);

    if (pm->old) {
	oldpm = pm->old;
	paramtab->addnode(paramtab, oldpm->node.nam, oldpm);
	if ((PM_TYPE(oldpm->node.flags) == PM_SCALAR) &&
	    !(pm->node.flags & PM_HASHELEM) &&
	    (oldpm->node.flags & PM_NAMEDDIR) &&
	    oldpm->gsu.s == &stdscalar_gsu)
	    adduserdir(oldpm->node.nam, oldpm->u.str, 0, 0);
	if (oldpm->node.flags & PM_EXPORTED) {
	    /*
	     * Re-export the old value which we removed in typeset_single().
	     * I don't think we need to test for ALL_EXPORT here, since if
	     * it was used to export the parameter originally the parameter
	     * should still have the PM_EXPORTED flag.
	     */
	    export_param(oldpm);
	}
    }

    paramtab->freenode(&pm->node); /* free parameter node */

    return 0;
}

/* Standard function to unset a parameter.  This is mostly delegated to *
 * the specific set function.
 *
 * This could usefully be made type-specific, but then we need
 * to be more careful when calling the unset method directly.
 *
 * The "exp"licit parameter should be nonzero for assignments and the
 * unset command, and zero for implicit unset (e.g., end of scope).
 * Currently this is used only by some modules.
 */

/**/
mod_export void
stdunsetfn(Param pm, UNUSED(int exp))
{
    switch (PM_TYPE(pm->node.flags)) {
	case PM_SCALAR:
	    if (pm->gsu.s->setfn)
		pm->gsu.s->setfn(pm, NULL);
	    break;

	case PM_ARRAY:
	    if (pm->gsu.a->setfn)
		pm->gsu.a->setfn(pm, NULL);
	    break;

	case PM_HASHED:
	    if (pm->gsu.h->setfn)
		pm->gsu.h->setfn(pm, NULL);
	    break;

	default:
	    if (!(pm->node.flags & PM_SPECIAL))
	    	pm->u.str = NULL;
	    break;
    }
    if ((pm->node.flags & (PM_SPECIAL|PM_TIED)) == PM_TIED) {
	if (pm->ename) {
	    zsfree(pm->ename);
	    pm->ename = NULL;
	}
	pm->node.flags &= ~PM_TIED;
    }
    pm->node.flags |= PM_UNSET;
}

/* Function to get value of an integer parameter */

/**/
mod_export zlong
intgetfn(Param pm)
{
    return pm->u.val;
}

/* Function to set value of an integer parameter */

/**/
static void
intsetfn(Param pm, zlong x)
{
    pm->u.val = x;
}

/* Function to get value of a floating point parameter */

/**/
static double
floatgetfn(Param pm)
{
    return pm->u.dval;
}

/* Function to set value of an integer parameter */

/**/
static void
floatsetfn(Param pm, double x)
{
    pm->u.dval = x;
}

/* Function to get value of a scalar (string) parameter */

/**/
mod_export char *
strgetfn(Param pm)
{
    return pm->u.str ? pm->u.str : (char *) hcalloc(1);
}

/* Function to set value of a scalar (string) parameter */

/**/
mod_export void
strsetfn(Param pm, char *x)
{
    invalidate_scalar_cursor(pm);
    zsfree(pm->u.str);
    pm->u.str = x;
    if (!(pm->node.flags & PM_HASHELEM) &&
	((pm->node.flags & PM_NAMEDDIR) || isset(AUTONAMEDIRS))) {
	pm->node.flags |= PM_NAMEDDIR;
	adduserdir(pm->node.nam, x, 0, 0);
    }
    /* If you update this function, you may need to update the
     * `Implement remainder of strsetfn' block in assignstrvalue(). */
}

/* Function to get value of an array parameter */

/**/
mod_export char **
arrgetfn(Param pm)
{
    psh_slab_materialize(pm);
    psh_num_arr_flush_and_drop(pm);
    pm->node.flags |= PM_ARRAY_EXPOSED;
    psh_invalidate_elem_caps_for(pm);
    return pm->u.arr ? pm->u.arr : &nullarray;
}

/* Function to set value of an array parameter */

/**/
mod_export void
arrsetfn(Param pm, char **x)
{
    invalidate_array_length(pm);
    psh_num_arr_discard(pm);
    if (!x || (pm->u.arr && pm->u.arr != x))
	pm->node.flags &= ~PM_ARRAY_EXPOSED;
    if (pm->u.arr && pm->u.arr != x) {
	if (!psh_slab_free_arr(pm, pm->u.arr))
	    freearray(pm->u.arr);
    }
    if (pm->node.flags & PM_UNIQUE)
	uniqarray(x);
    pm->u.arr = x;
    /* Arrays tied to colon-arrays may need to fix the environment */
    if (pm->ename && x)
	arrfixenv(pm->ename, x);
    /* If you extend this function, update the list of conditions in
     * setarrvalue_len(). */
}

/* Function to get value of an association parameter */

/**/
mod_export HashTable
hashgetfn(Param pm)
{
    return pm->u.hash;
}

/* Function to set value of an association parameter */

/**/
mod_export void
hashsetfn(Param pm, HashTable x)
{
    if (pm->u.hash && pm->u.hash != x)
	deleteparamtable(pm->u.hash);
    pm->u.hash = x;
}

/* Function to dispose of setting of an unsettable hash */

/**/
mod_export void
nullsethashfn(UNUSED(Param pm), HashTable x)
{
    deleteparamtable(x);
}

/* Function to set value of an association parameter using key/value pairs */

/**/
static void
arrhashsetfn(Param pm, char **val, int flags)
{
    /* Best not to shortcut this by using the existing hash table,   *
     * since that could cause trouble for special hashes.  This way, *
     * it's up to pm->gsu.h->setfn() what to do.                     */
    int alen = 0;
    HashTable opmtab = paramtab, ht = 0;
    char **aptr;
    Value v = (Value) hcalloc(sizeof *v);
    v->end = -1;

    for (aptr = val; *aptr; ++aptr) {
	if (**aptr != Marker)
	    ++alen;
    }

    if (alen % 2) {
	freearray(val);
	zerr("bad set of key/value pairs for associative array");
	return;
    }
    if (flags & ASSPM_AUGMENT) {
	ht = paramtab = pm->gsu.h->getfn(pm);
    }
    if (alen && (!(flags & ASSPM_AUGMENT) || !paramtab)) {
	ht = paramtab = newparamtable(32, pm->node.nam);
    }
    for (aptr = val; *aptr; ) {
	int eltflags = 0;
	if (**aptr == Marker) {
	    /* Either all elements have Marker or none. Checked in caller. */
	    if ((*aptr)[1] == '+') {
		/* Actually, assignstrvalue currently doesn't handle this... */
		eltflags = ASSPM_AUGMENT;
		/* ...so we'll use the trick from setsparam(). */
		v->start = INT_MAX;
	    } else {
		v->start = 0;
	    }
	    v->end = -1;
	    zsfree(*aptr++);
	}
	/* The parameter name is ztrdup'd... */
	v->pm = createparam(*aptr, PM_SCALAR|PM_UNSET);
	/*
	 * createparam() doesn't return anything if the parameter
	 * already existed.
	 */
	if (!v->pm)
	    v->pm = (Param) paramtab->getnode(paramtab, *aptr);
	zsfree(*aptr++);
	/* ...but we can use the value without copying. */
	assignstrvalue(v, *aptr++, eltflags);
    }
    paramtab = opmtab;
    pm->gsu.h->setfn(pm, ht);
    free(val);		/* not freearray() */
}

/*
 * These functions are used as the set function for special parameters that
 * cannot be set by the user.  The set is incomplete as the only such
 * parameters are scalar and integer.
 */

/**/
mod_export void
nullstrsetfn(UNUSED(Param pm), char *x)
{
    zsfree(x);
}

/**/
mod_export void
nullintsetfn(UNUSED(Param pm), UNUSED(zlong x))
{}

/**/
mod_export void
nullunsetfn(UNUSED(Param pm), UNUSED(int exp))
{}


/* Function to get value of generic special integer *
 * parameter.  data is pointer to global variable   *
 * containing the integer value.                    */

/**/
mod_export zlong
intvargetfn(Param pm)
{
    return *pm->u.valptr;
}

/* Function to set value of generic special integer *
 * parameter.  data is pointer to global variable   *
 * where the value is to be stored.                 */

/**/
mod_export void
intvarsetfn(Param pm, zlong x)
{
    *pm->u.valptr = x;
}

/* Function to set value of any ZLE-related integer *
 * parameter.  data is pointer to global variable   *
 * where the value is to be stored.                 */

/**/
void
zlevarsetfn(Param pm, zlong x)
{
    zlong *p = pm->u.valptr;

    *p = x;
    if (p == &zterm_lines || p == &zterm_columns)
	adjustwinsize(2 + (p == &zterm_columns));
}


/* Implements gsu_integer.unsetfn for ZLE_RPROMPT_INDENT; see stdunsetfn() */

static void
rprompt_indent_unsetfn(Param pm, int exp)
{
    stdunsetfn(pm, exp);
    rprompt_indent = 1; /* Keep this in sync with init_term() */
}

/* Function to set value of generic special scalar    *
 * parameter.  data is pointer to a character pointer *
 * representing the scalar (string).                  */

/**/
mod_export void
strvarsetfn(Param pm, char *x)
{
    char **q = ((char **)pm->u.data);

    zsfree(*q);
    *q = x;
}

/* Function to get value of generic special scalar    *
 * parameter.  data is pointer to a character pointer *
 * representing the scalar (string).                  */

/**/
mod_export char *
strvargetfn(Param pm)
{
    char *s = *((char **)pm->u.data);

    if (!s)
	return hcalloc(1);
    return s;
}

/* Function to get value of generic special array  *
 * parameter.  data is a pointer to the pointer to *
 * a pointer (a pointer to a variable length array *
 * of pointers).                                   */

/**/
mod_export char **
arrvargetfn(Param pm)
{
    char **arrptr = *((char ***)pm->u.data);

    return arrptr ? arrptr : &nullarray;
}

/* Function to set value of generic special array parameter.    *
 * data is pointer to a variable length array of pointers which *
 * represents this array of scalars (strings).  If pm->ename is *
 * non NULL, then it is a colon separated environment variable  *
 * version of this array which will need to be updated.         */

/**/
mod_export void
arrvarsetfn(Param pm, char **x)
{
    char ***dptr = (char ***)pm->u.data;

    if (*dptr != x)
	freearray(*dptr);
    if (pm->node.flags & PM_UNIQUE)
	uniqarray(x);
    /*
     * Special tied arrays point to variables accessible in other
     * ways which need to be set to NULL.  We can't do this
     * with user tied variables since we can leak memory.
     */
    if ((pm->node.flags & PM_SPECIAL) && !x)
	*dptr = mkarray(NULL);
    else
	*dptr = x;
    if (pm->ename) {
	if (x)
	    arrfixenv(pm->ename, x);
	else if (*dptr == path)
	    pathchecked = path;
    }
}

/**/
char *
colonarrgetfn(Param pm)
{
    char ***dptr = (char ***)pm->u.data;
    return *dptr ? zjoin(*dptr, ':', 1) : "";
}

/**/
void
colonarrsetfn(Param pm, char *x)
{
    char ***dptr = (char ***)pm->u.data;
    /*
     * We have to make sure this is never NULL, since that
     * can cause problems.
     */
    if (*dptr)
	freearray(*dptr);
    if (x)
	*dptr = colonsplit(x, pm->node.flags & PM_UNIQUE);
    else
	*dptr = mkarray(NULL);
    arrfixenv(pm->node.nam, *dptr);
    zsfree(x);
}

/**/
char *
tiedarrgetfn(Param pm)
{
    struct tieddata *dptr = (struct tieddata *)pm->u.data;
    return *dptr->arrptr ?
	    zjoin(*dptr->arrptr, (unsigned char) dptr->joinchar, 1) : "";
}

/**/
void
tiedarrsetfn(Param pm, char *x)
{
    struct tieddata *dptr = (struct tieddata *)pm->u.data;

    if (*dptr->arrptr)
	freearray(*dptr->arrptr);
    else if (pm->ename) {
	Param altpm = (Param) paramtab->getnode(paramtab, pm->ename);
	if (altpm)
	    altpm->node.flags &= ~PM_DEFAULTED;
    }
    if (x) {
	char sepbuf[3];
	if (imeta(dptr->joinchar))
	{
	    sepbuf[0] = Meta;
	    sepbuf[1] = dptr->joinchar ^ 32;
	    sepbuf[2] = '\0';
	}
	else
	{
	    sepbuf[0] = dptr->joinchar;
	    sepbuf[1] = '\0';
	}
	*dptr->arrptr = sepsplit(x, sepbuf, 0, 0);
	if (pm->node.flags & PM_UNIQUE)
	    uniqarray(*dptr->arrptr);
	zsfree(x);
    } else
	*dptr->arrptr = NULL;
    if (pm->ename)
	arrfixenv(pm->node.nam, *dptr->arrptr);
}

/**/
void
tiedarrunsetfn(Param pm, UNUSED(int exp))
{
    /*
     * Special unset function because we allocated a struct tieddata
     * in typeset_single to hold the special data which we now
     * need to delete.
     */
    pm->gsu.s->setfn(pm, NULL);
    zfree(pm->u.data, sizeof(struct tieddata));
    /* paranoia -- shouldn't need these, but in case we reuse the struct... */
    pm->u.data = NULL;
    zsfree(pm->ename);
    pm->ename = NULL;
    pm->node.flags &= ~PM_TIED;
    pm->node.flags |= PM_UNSET;
}

/**/
static void
simple_arrayuniq(char **x, int freeok)
{
    char **t, **p = x;
    char *hole = "";

    /* Find duplicates and replace them with holes */
    while (*++p)
	for (t = x; t < p; t++)
	    if (*t != hole && !strcmp(*p, *t)) {
		if (freeok)
		    zsfree(*p);
		*p = hole;
		break;
	    }
    /* Swap non-holes into holes in optimal jumps */
    for (p = t = x; *t != NULL; t++) {
	if (*t == hole) {
	    while (*p == hole)
		++p;
	    if ((*t = *p) != NULL)
		*p++ = hole;
	} else if (p == t)
	    p++;
    }
    /* Erase all the remaining holes, just in case */
    while (++t < p)
	*t = NULL;
}

/**/
static void
arrayuniq_freenode(HashNode hn)
{
    (void)hn;
}

/**/
HashTable
newuniqtable(zlong size)
{
    HashTable ht = newhashtable((int)size, "arrayuniq", NULL);
    /* ??? error checking */

    ht->hash        = hasher;
    ht->emptytable  = emptyhashtable;
    ht->filltable   = NULL;
    ht->cmpnodes    = strcmp;
    ht->addnode     = addhashnode;
    ht->getnode     = gethashnode2;
    ht->getnode2    = gethashnode2;
    ht->removenode  = removehashnode;
    ht->disablenode = disablehashnode;
    ht->enablenode  = enablehashnode;
    ht->freenode    = arrayuniq_freenode;
    ht->printnode   = NULL;

    return ht;
}

/**/
static void
arrayuniq(char **x, int freeok)
{
    char **it, **write_it;
    zlong array_size = arrlen(x);
    HashTable ht;

    if (array_size == 0)
	return;
    if (array_size < 10 || !(ht = newuniqtable(array_size + 1))) {
	/* fallback to simpler routine */
	simple_arrayuniq(x, freeok);
	return;
    }

    for (it = x, write_it = x; *it;) {
	if (! gethashnode2(ht, *it)) {
	    HashNode new_node = zhalloc(sizeof(struct hashnode));
	    if (!new_node) {
		/* Oops, out of heap memory, no way to recover */
		zerr("out of memory in arrayuniq");
		break;
	    }
	    (void) addhashnode2(ht, *it, new_node);
	    *write_it = *it;
	    if (it != write_it)
		*it = NULL;
	    ++write_it;
	}
	else {
	    if (freeok)
		zsfree(*it);
	    *it = NULL;
	}
	++it;
    }
    
    deletehashtable(ht);
}

/**/
void
uniqarray(char **x)
{
    if (!x || !*x)
	return;
    arrayuniq(x, !zheapptr(*x));
}

/**/
void
zhuniqarray(char **x)
{
    if (!x || !*x)
	return;
    arrayuniq(x, 0);
}

/* Function to get value of special parameter `#' and `ARGC' */

/**/
zlong
poundgetfn(UNUSED(Param pm))
{
    return arrlen(pparams);
}

/* Function to get value for special parameter `RANDOM' */

/**/
zlong
randomgetfn(UNUSED(Param pm))
{
    return rand() & 0x7fff;
}

/* Function to set value of special parameter `RANDOM' */

/**/
void
randomsetfn(UNUSED(Param pm), zlong v)
{
    srand((unsigned int)v);
}

/* Function to get value for special parameter `SECONDS' */

/**/
zlong
intsecondsgetfn(UNUSED(Param pm))
{
    struct timeval now;
    struct timezone dummy_tz;

    gettimeofday(&now, &dummy_tz);

    return (zlong)(now.tv_sec - shtimer.tv_sec -
		  (now.tv_usec < shtimer.tv_usec ? 1 : 0));
}

/* Function to set value of special parameter `SECONDS' */

/**/
void
intsecondssetfn(UNUSED(Param pm), zlong x)
{
    struct timeval now;
    struct timezone dummy_tz;
    zlong diff;

    gettimeofday(&now, &dummy_tz);
    diff = (zlong)now.tv_sec - x;
    shtimer.tv_sec = diff;
    if ((zlong)shtimer.tv_sec != diff)
	zwarn("SECONDS truncated on assignment");
    shtimer.tv_usec = now.tv_usec;
}

/**/
double
floatsecondsgetfn(UNUSED(Param pm))
{
    struct timeval now;
    struct timezone dummy_tz;

    gettimeofday(&now, &dummy_tz);

    return (double)(now.tv_sec - shtimer.tv_sec) +
	(double)(now.tv_usec - shtimer.tv_usec) / 1000000.0;
}

/**/
void
floatsecondssetfn(UNUSED(Param pm), double x)
{
    struct timeval now;
    struct timezone dummy_tz;

    gettimeofday(&now, &dummy_tz);
    shtimer.tv_sec = now.tv_sec - (zlong)x;
    shtimer.tv_usec = now.tv_usec - (zlong)((x - (zlong)x) * 1000000.0);
}

/**/
double
getrawseconds(void)
{
    return (double)shtimer.tv_sec + (double)shtimer.tv_usec / 1000000.0;
}

/**/
void
setrawseconds(double x)
{
    shtimer.tv_sec = (zlong)x;
    shtimer.tv_usec = (zlong)((x - (zlong)x) * 1000000.0);
}

/**/
int
setsecondstype(Param pm, int on, int off)
{
    int newflags = (pm->node.flags | on) & ~off;
    int tp = PM_TYPE(newflags);
    /* Only one of the numeric types is allowed. */
    if (tp == PM_EFLOAT || tp == PM_FFLOAT)
    {
	pm->gsu.f = &floatseconds_gsu;
    }
    else if (tp == PM_INTEGER)
    {
	pm->gsu.i = &intseconds_gsu;
    }
    else
	return 1;
    pm->node.flags = newflags;
    return 0;
}

/* Function to get value for special parameter `USERNAME' */

/**/
char *
usernamegetfn(UNUSED(Param pm))
{
    return get_username();
}

/* Function to set value of special parameter `USERNAME' */

/**/
void
usernamesetfn(UNUSED(Param pm), char *x)
{
#if defined(HAVE_SETUID) && defined(USE_GETPWNAM)
    struct passwd *pswd;

    if (x && (pswd = getpwnam(x)) && (pswd->pw_uid != cached_uid)) {
# ifdef USE_INITGROUPS
	initgroups(x, pswd->pw_gid);
# endif
	if (setgid(pswd->pw_gid))
	    zwarn("failed to change group ID: %e", errno);
	else if (setuid(pswd->pw_uid))
	    zwarn("failed to change user ID: %e", errno);
	else {
	    zsfree(cached_username);
	    cached_username = ztrdup(pswd->pw_name);
	    cached_uid = pswd->pw_uid;
	}
    }
#endif /* HAVE_SETUID && USE_GETPWNAM */
    zsfree(x);
}

/* Function to get value for special parameter `UID' */

/**/
zlong
uidgetfn(UNUSED(Param pm))
{
    return getuid();
}

/* Function to set value of special parameter `UID' */

/**/
void
uidsetfn(UNUSED(Param pm), zlong x)
{
#ifdef HAVE_SETUID
    if (setuid((uid_t)x))
	zerr("failed to change user ID: %e", errno);
#endif
}

/* Function to get value for special parameter `EUID' */

/**/
zlong
euidgetfn(UNUSED(Param pm))
{
    return geteuid();
}

/* Function to set value of special parameter `EUID' */

/**/
void
euidsetfn(UNUSED(Param pm), zlong x)
{
#ifdef HAVE_SETEUID
    if (seteuid((uid_t)x))
	zerr("failed to change effective user ID: %e", errno);
#endif
}

/* Function to get value for special parameter `GID' */

/**/
zlong
gidgetfn(UNUSED(Param pm))
{
    return getgid();
}

/* Function to set value of special parameter `GID' */

/**/
void
gidsetfn(UNUSED(Param pm), zlong x)
{
#ifdef HAVE_SETUID
    if (setgid((gid_t)x))
	zerr("failed to change group ID: %e", errno);
#endif
}

/* Function to get value for special parameter `EGID' */

/**/
zlong
egidgetfn(UNUSED(Param pm))
{
    return getegid();
}

/* Function to set value of special parameter `EGID' */

/**/
void
egidsetfn(UNUSED(Param pm), zlong x)
{
#ifdef HAVE_SETEUID
    if (setegid((gid_t)x))
	zerr("failed to change effective group ID: %e", errno);
#endif
}

/**/
zlong
ttyidlegetfn(UNUSED(Param pm))
{
    struct stat ttystat;

    if (SHTTY == -1 || fstat(SHTTY, &ttystat))
	return -1;
    return time(NULL) - ttystat.st_atime;
}

/* Function to get value for special parameter `IFS' */

/**/
char *
ifsgetfn(UNUSED(Param pm))
{
    return ifs;
}

/* Function to set value of special parameter `IFS' */

/**/
void
ifssetfn(UNUSED(Param pm), char *x)
{
    zsfree(ifs);
    ifs = x;
    inittyptab();
}

/* Functions to set value of special parameters `LANG' and `LC_*' */

#ifdef USE_LOCALE
static struct localename {
    char *name;
    int category;
} lc_names[] = {
#ifdef LC_COLLATE
    {"LC_COLLATE", LC_COLLATE},
#endif
#ifdef LC_CTYPE
    {"LC_CTYPE", LC_CTYPE},
#endif
#ifdef LC_MESSAGES
    {"LC_MESSAGES", LC_MESSAGES},
#endif
#ifdef LC_NUMERIC
    {"LC_NUMERIC", LC_NUMERIC},
#endif
#ifdef LC_TIME
    {"LC_TIME", LC_TIME},
#endif
    {NULL, 0}
};

/* On some systems (at least on NetBSD-9), when LC_CTYPE changes,
 * global variables (type mbstate_t) used by mbrtowc() etc. need be
 * reset by clear_mbstate() */

/**/
static void
clear_mbstate(void) {
#ifdef MULTIBYTE_SUPPORT
    mb_charinit();	/* utils.c */
    clear_shiftstate();	/* pattern.c */
#endif
}

/**/
static void
setlang(char *x)
{
    struct localename *ln;
    char *x2;

    if ((x2 = getsparam_u("LC_ALL")) && *x2)
	return;

    /*
     * Set the global locale to the value passed, but override
     * this with any non-empty definitions for specific
     * categories.
     *
     * We only use non-empty definitions because empty values aren't
     * valid as locales; when passed to setlocale() they mean "use the
     * environment variable", but if that's what we're setting the value
     * from this is meaningless.  So just all $LANG to show through in
     * that case.
     */
    setlocale(LC_ALL, x ? unmeta(x) : "");
    clear_mbstate();
    queue_signals();
    for (ln = lc_names; ln->name; ln++)
	if ((x = getsparam_u(ln->name)) && *x)
	    setlocale(ln->category, x);
    unqueue_signals();
    inittyptab();
}

/**/
void
lc_allsetfn(Param pm, char *x)
{
    strsetfn(pm, x);
    /*
     * Treat an empty LC_ALL the same as an unset one,
     * namely by using LANG as the default locale but overriding
     * that with any LC_* that are set.
     */
    if (!x || !*x) {
	x = getsparam_u("LANG");
	if (x && *x) {
	    queue_signals();
	    setlang(x);
	    unqueue_signals();
	}
    }
    else {
	setlocale(LC_ALL, unmeta(x));
	clear_mbstate();
	inittyptab();
    }
}

/**/
void
langsetfn(Param pm, char *x)
{
    strsetfn(pm, x);
    setlang(unmeta(x));
}

/**/
void
lcsetfn(Param pm, char *x)
{
    char *x2;
    struct localename *ln;

    strsetfn(pm, x);
    if ((x2 = getsparam("LC_ALL")) && *x2)
	return;
    queue_signals();
    /* Treat empty LC_* the same as unset. */
    if (!x || !*x)
	x = getsparam("LANG");

    /*
     * If we've got no non-empty string at this
     * point (after checking $LANG, too),
     * we shouldn't bother setting anything.
     */
    if (x && *x) {
	for (ln = lc_names; ln->name; ln++)
	    if (!strcmp(ln->name, pm->node.nam))
		setlocale(ln->category, unmeta(x));
    }
    unqueue_signals();
    clear_mbstate();	/* LC_CTYPE may have changed */
    inittyptab();
}
#endif /* USE_LOCALE */

/* Function to set value for special parameter `0' */

/**/
static void
argzerosetfn(UNUSED(Param pm), char *x)
{
    if (x) {
	if (isset(POSIXARGZERO))
	    zerr("read-only variable: 0");
	else {
	    if (argzero != psh_borrowed_argzero)
		zsfree(argzero);
	    else
		psh_borrowed_argzero = NULL;
	    argzero = ztrdup(x);
	}
	zsfree(x);
    }
}

/* Function to get value for special parameter `0' */

/**/
static char *
argzerogetfn(UNUSED(Param pm))
{
    if (isset(POSIXARGZERO))
	return posixzero;
    return argzero;
}

/* Function to get value for special parameter `HISTSIZE' */

/**/
zlong
histsizegetfn(UNUSED(Param pm))
{
    return histsiz;
}

/* Function to set value of special parameter `HISTSIZE' */

/**/
void
histsizesetfn(UNUSED(Param pm), zlong v)
{
    if ((histsiz = v) < 1)
	histsiz = 1;
    resizehistents();
}

/* Function to get value for special parameter `SAVEHIST' */

/**/
zlong
savehistsizegetfn(UNUSED(Param pm))
{
    return savehistsiz;
}

/* Function to set value of special parameter `SAVEHIST' */

/**/
void
savehistsizesetfn(UNUSED(Param pm), zlong v)
{
    if ((savehistsiz = v) < 0)
	savehistsiz = 0;
}

/* Function to set value for special parameter `ERRNO' */

/**/
void
errnosetfn(UNUSED(Param pm), zlong x)
{
    errno = (int)x;
    if ((zlong)errno != x)
	zwarn("errno truncated on assignment");
}

/* Function to get value for special parameter `ERRNO' */

/**/
zlong
errnogetfn(UNUSED(Param pm))
{
    return errno;
}

/* Function to get value for special parameter `KEYBOARD_HACK' */

/**/
char *
keyboardhackgetfn(UNUSED(Param pm))
{
    static char buf[2];

    buf[0] = keyboardhackchar;
    buf[1] = '\0';
    return buf;
}


/* Function to set value of special parameter `KEYBOARD_HACK' */

/**/
void
keyboardhacksetfn(UNUSED(Param pm), char *x)
{
    if (x) {
	int len, i;

	unmetafy(x, &len);
	if (len > 1) {
	    len = 1;
	    zwarn("Only one KEYBOARD_HACK character can be defined");  /* could be changed if needed */
	}
	for (i = 0; i < len; i++) {
	    if (!isascii((unsigned char) x[i])) {
		zwarn("KEYBOARD_HACK can only contain ASCII characters");
		return;
	    }
	}
	keyboardhackchar = len ? (unsigned char) x[0] : '\0';
	free(x);
    } else
	keyboardhackchar = '\0';
}

/* Function to get value for special parameter `histchar' */

/**/
char *
histcharsgetfn(UNUSED(Param pm))
{
    static char buf[4];

    buf[0] = bangchar;
    buf[1] = hatchar;
    buf[2] = hashchar;
    buf[3] = '\0';
    return buf;
}

/* Function to set value of special parameter `histchar' */

/**/
void
histcharssetfn(UNUSED(Param pm), char *x)
{
    if (x) {
	int len, i;

	unmetafy(x, &len);
	if (len > 3)
	    len = 3;
	for (i = 0; i < len; i++) {
	    if (!isascii((unsigned char) x[i])) {
		zwarn("HISTCHARS can only contain ASCII characters");
		return;
	    }
	}
	bangchar = len ? (unsigned char) x[0] : '\0';
	hatchar =  len > 1 ? (unsigned char) x[1] : '\0';
	hashchar = len > 2 ? (unsigned char) x[2] : '\0';
	free(x);
    } else {
	bangchar = '!';
	hashchar = '#';
	hatchar = '^';
    }
    inittyptab();
}

/* Function to get value for special parameter `HOME' */

/**/
char *
homegetfn(UNUSED(Param pm))
{
    return home;
}

/* Function to set value of special parameter `HOME' */

/**/
void
homesetfn(UNUSED(Param pm), char *x)
{
    zsfree(home);
    if (x && isset(CHASELINKS) && (home = xsymlink(x, 0)))
	zsfree(x);
    else
	home = x ? x : ztrdup("");
    finddir(NULL);
}

/* Function to get value for special parameter `WORDCHARS' */

/**/
char *
wordcharsgetfn(UNUSED(Param pm))
{
    return wordchars;
}

/* Function to set value of special parameter `WORDCHARS' */

/**/
void
wordcharssetfn(UNUSED(Param pm), char *x)
{
    zsfree(wordchars);
    wordchars = x;
    inittyptab();
}

/* Function to get value for special parameter `_' */

/**/
char *
underscoregetfn(UNUSED(Param pm))
{
    char *u = dupstring(zunderscore);

    untokenize(u);
    return u;
}

/* Function used when we need to reinitialise the terminal */

static void
term_reinit_from_pm(void)
{
    /* If non-interactive, delay setting up term till we need it. */
    if (unset(INTERACTIVE) || !*term)
	termflags |= TERM_UNKNOWN;
    else
	init_term();
}

/* Function to get value for special parameter `TERM' */

/**/
char *
termgetfn(UNUSED(Param pm))
{
    return term;
}

/* Function to set value of special parameter `TERM' */

/**/
void
termsetfn(UNUSED(Param pm), char *x)
{
    zsfree(term);
    term = x ? x : ztrdup("");
    term_reinit_from_pm();
}

/* Function to get value of special parameter `TERMINFO' */

/**/
char *
terminfogetfn(UNUSED(Param pm))
{
    return zsh_terminfo ? zsh_terminfo : dupstring("");
}

/* Function to set value of special parameter `TERMINFO' */

/**/
void
terminfosetfn(Param pm, char *x)
{
    zsfree(zsh_terminfo);
    zsh_terminfo = x;

    /*
     * terminfo relies on the value being exported before
     * we reinitialise the terminal.  This is a bit inefficient.
     */
    if ((pm->node.flags & PM_EXPORTED) && x)
	addenv(pm, x);

    term_reinit_from_pm();
}

/* Function to get value of special parameter `TERMINFO_DIRS' */

/**/
char *
terminfodirsgetfn(UNUSED(Param pm))
{
    return zsh_terminfodirs ? zsh_terminfodirs : dupstring("");
}

/* Function to set value of special parameter `TERMINFO_DIRS' */

/**/
void
terminfodirssetfn(Param pm, char *x)
{
    zsfree(zsh_terminfodirs);
    zsh_terminfodirs = x;

    /*
     * terminfo relies on the value being exported before
     * we reinitialise the terminal.  This is a bit inefficient.
     */
    if ((pm->node.flags & PM_EXPORTED) && x)
	addenv(pm, x);

    term_reinit_from_pm();
}
/* Function to get value for special parameter `pipestatus' */

/**/
static char **
pipestatgetfn(UNUSED(Param pm))
{
    char **x = (char **) zhalloc((numpipestats + 1) * sizeof(char *));
    char buf[DIGBUFSIZE], **p;
    int *q, i;

    for (p = x, q = pipestats, i = numpipestats; i--; p++, q++) {
	sprintf(buf, "%d", *q);
	*p = dupstring(buf);
    }
    *p = NULL;

    return x;
}

/* Function to get value for special parameter `pipestatus' */

/**/
static void
pipestatsetfn(UNUSED(Param pm), char **x)
{
    if (x) {
        int i;

        for (i = 0; *x && i < MAX_PIPESTATS; i++, x++)
            pipestats[i] = atoi(*x);
        numpipestats = i;
    }
    else
        numpipestats = 0;
}

/**/
void
arrfixenv(char *s, char **t)
{
    Param pm;
    int joinchar;

    if (t == path)
	cmdnamtab->emptytable(cmdnamtab);

    pm = (Param) paramtab->getnode(paramtab, s);
    
    /*
     * Only one level of a parameter can be exported.  Unless
     * ALLEXPORT is set, this must be global.
     */

    if (pm->node.flags & PM_HASHELEM)
	return;

    if (isset(ALLEXPORT))
	pm->node.flags |= PM_EXPORTED;
    pm->node.flags &= ~PM_DEFAULTED;

    /*
     * Do not "fix" parameters that were not exported
     */

    if (!(pm->node.flags & PM_EXPORTED))
	return;

    if (pm->node.flags & PM_SPECIAL)
	joinchar = ':';
    else
	joinchar = (unsigned char) ((struct tieddata *)pm->u.data)->joinchar;

    addenv(pm, t ? zjoin(t, joinchar, 1) : "");
}


/**/
int
zputenv(char *str)
{
    DPUTS(!str, "Attempt to put null string into environment.");
#ifdef USE_SET_UNSET_ENV
    /*
     * If we are using unsetenv() to remove values from the
     * environment, which is the safe thing to do, we
     * need to use setenv() to put them there in the first place.
     * Unfortunately this is a slightly different interface
     * from what zputenv() assumes.
     */
    char *ptr;
    int ret;

    for (ptr = str; *ptr && (unsigned char) *ptr < 128 && *ptr != '='; ptr++)
	;
    if ((unsigned char) *ptr >= 128) {
	/*
	 * Environment variables not in the portable character
	 * set are non-standard and we don't really know of
	 * a use for them.
	 *
	 * We'll disable until someone complains.
	 */
	return 1;
    } else if (*ptr) {
	*ptr = '\0';
	ret = setenv(str, ptr+1, 1);
	*ptr = '=';
    } else {
	/* safety first */
	DPUTS(1, "bad environment string");
	ret = setenv(str, ptr, 1);
    }
    return ret;
#else
#ifdef HAVE_PUTENV
    return putenv(str);
#else
    char **ep;
    int num_env;


    /* First check if there is already an environment *
     * variable matching string `name'.               */
    if (findenv(str, &num_env)) {
	environ[num_env] = str;
    } else {
    /* Else we have to make room and add it */
	num_env = arrlen(environ);
	environ = (char **) zrealloc(environ, (sizeof(char *)) * (num_env + 2));

	/* Now add it at the end */
	ep = environ + num_env;
	*ep = str;
	*(ep + 1) = NULL;
    }
    return 0;
#endif
#endif
}

/**/
#ifndef USE_SET_UNSET_ENV
/**/
static int
findenv(char *name, int *pos)
{
    char **ep, *eq;
    int  nlen;


    eq = strchr(name, '=');
    nlen = eq ? eq - name : (int)strlen(name);
    for (ep = environ; *ep; ep++) 
	if (!strncmp (*ep, name, nlen) && *((*ep)+nlen) == '=') {
	    if (pos)
		*pos = ep - environ;
	    return 1;
	}
    
    return 0;
}
/**/
#endif

/* Given *name = "foo", it searches the environment for string *
 * "foo=bar", and returns a pointer to the beginning of "bar"  */

/**/
mod_export char *
zgetenv(char *name)
{
#ifdef HAVE_GETENV
    return getenv(name);
#else
    char **ep, *s, *t;
 
    for (ep = environ; *ep; ep++) {
       for (s = *ep, t = name; *s && *s == *t; s++, t++);
       if (*s == '=' && !*t)
           return s + 1;
    }
    return NULL;
#endif
}

/**/
static void
copyenvstr(char *s, char *value, int flags)
{
    while (*s++) {
	if ((*s = *value++) == Meta)
	    *s = *value++ ^ 32;
	if (flags & PM_LOWER)
	    *s = tulower(*s);
	else if (flags & PM_UPPER)
	    *s = tuupper(*s);
    }
}

/**/
void
addenv(Param pm, char *value)
{
    char *newenv = 0;
#ifndef USE_SET_UNSET_ENV
    char *oldenv = 0, *env = 0;
    int pos;

    /*
     * First check if there is already an environment
     * variable matching string `name'.
     */
    if (findenv(pm->node.nam, &pos))
	oldenv = environ[pos];
#endif

     newenv = mkenvstr(pm->node.nam, value, pm->node.flags);
     if (zputenv(newenv)) {
        zsfree(newenv);
	pm->env = NULL;
	return;
    }
#ifdef USE_SET_UNSET_ENV
     /*
      * If we are using setenv/unsetenv to manage the environment,
      * we simply store the string we created in pm->env since
      * memory management of the environment is handled entirely
      * by the system.
      *
      * TODO: is this good enough to fix problem cases from
      * the other branch?  If so, we don't actually need to
      * store pm->env at all, just a flag that the value was set.
      */
     if (pm->env)
         zsfree(pm->env);
     pm->env = newenv;
     pm->node.flags |= PM_EXPORTED;
#else
    /*
     * Under Cygwin we must use putenv() to maintain consistency.
     * Unfortunately, current version (1.1.2) copies argument and may
     * silently reuse existing environment string. This tries to
     * check for both cases
     */
    if (findenv(pm->node.nam, &pos)) {
	env = environ[pos];
	if (env != oldenv)
	    zsfree(oldenv);
	if (env != newenv)
	    zsfree(newenv);
	pm->node.flags |= PM_EXPORTED;
	pm->env = env;
	return;
    }

    DPUTS(1, "addenv should never reach the end");
    pm->env = NULL;
#endif
}


/* Given strings *name = "foo", *value = "bar", *
 * return a new string *str = "foo=bar".        */

/**/
static char *
mkenvstr(char *name, char *value, int flags)
{
    char *str, *s = value;
    int len_name, len_value = 0;

    len_name = strlen(name);
    if (s)
	while (*s && (*s++ != Meta || *s++ != 32))
	    len_value++;
    s = str = (char *) zalloc(len_name + len_value + 2);
    strcpy(s, name);
    s += len_name;
    *s = '=';
    if (value)
	copyenvstr(s, value, flags);
    else
	*++s = '\0';
    return str;
}

/* Given *name = "foo", *value = "bar", add the    *
 * string "foo=bar" to the environment.  Return a  *
 * pointer to the location of this new environment *
 * string.                                         */


#ifndef USE_SET_UNSET_ENV
/**/
void
delenvvalue(char *x)
{
    char **ep;

    for (ep = environ; *ep; ep++) {
	if (*ep == x)
	    break;
    }
    if (*ep) {
	for (; (ep[0] = ep[1]); ep++);
    }
    zsfree(x);
}
#endif


/* Delete a pointer from the list of pointers to environment *
 * variables by shifting all the other pointers up one slot. */

/**/
void
delenv(Param pm)
{
#ifdef USE_SET_UNSET_ENV
    unsetenv(pm->node.nam);
    zsfree(pm->env);
#else
    delenvvalue(pm->env);
#endif
    pm->env = NULL;
    /*
     * Note we don't remove PM_EXPORT from the flags.  This
     * may be asking for trouble but we need to know later
     * if we restore this parameter to its old value.
     */
}

/*
 * Guts of convbase: this version can return the number of digits
 * sans any base discriminator.
 */

/**/
void
convbase_ptr(char *s, zlong v, int base, int *ndigits)
{
    int digs = 0;
    zulong x;

    if (v < 0)
	*s++ = '-', v = -v;
    if (base >= -1 && base <= 1)
	base = -10;

    if (base > 0) {
	if (isset(CBASES) && base == 16)
	    sprintf(s, "0x");
	else if (isset(CBASES) && base == 8 && isset(OCTALZEROES))
	    sprintf(s, "0");
	else if (base != 10)
	    sprintf(s, "%d#", base);
	else
	    *s = 0;
	s += strlen(s);
    } else
	base = -base;
    for (x = v; x; digs++)
	x /= base;
    if (!digs)
	digs = 1;
    if (ndigits)
	*ndigits = digs;
    s[digs--] = '\0';
    x = v;
    while (digs >= 0) {
	int dig = x % base;

	s[digs--] = (dig < 10) ? '0' + dig : dig - 10 + 'A';
	x /= base;
    }
}

/*
 * Basic conversion of integer to a string given a base.
 * If 0 base is 10.
 * If negative no base discriminator is output.
 */

/**/
mod_export void
convbase(char *s, zlong v, int base)
{
    convbase_ptr(s, v, base, NULL);
}

/*
 * Add underscores to converted integer for readability with given spacing.
 * s is as for convbase: at least BDIGBUFSIZE.
 * If underscores were added, returned value with underscores comes from
 * heap, else the returned value is s.
 */

/**/
char *
convbase_underscore(char *s, zlong v, int base, int underscore)
{
    char *retptr, *sptr, *dptr;
    int ndigits, nunderscore, mod, len;

    convbase_ptr(s, v, base, &ndigits);

    if (underscore <= 0)
	return s;

    nunderscore = (ndigits - 1) / underscore;
    if (!nunderscore)
	return s;
    len = strlen(s);
    retptr = zhalloc(len + nunderscore + 1);
    mod = 0;
    memcpy(retptr, s, len - ndigits);
    sptr = s + len;
    dptr = retptr + len + nunderscore;
    /* copy the null */
    *dptr-- = *sptr--;
    for (;;) {
	*dptr = *sptr;
	if (!--ndigits)
	    break;
	dptr--;
	sptr--;
	if (++mod == underscore) {
	    mod = 0;
	    *dptr-- = '_';
	}
    }

    return retptr;
}

/*
 * Convert a floating point value for output.
 * Unlike convbase(), this has its own internal storage and returns
 * a value from the heap.
 */

#if defined(__GLIBC__) && defined(__linux__) && defined(__SIZEOF_INT128__)
struct psh_phdr_gen {
    unsigned long long adds;
    unsigned long long subs;
};

static int
psh_phdr_gen_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    struct psh_phdr_gen *out = (struct psh_phdr_gen *)data;
    if (size >= offsetof(struct dl_phdr_info, dlpi_subs) +
		sizeof(info->dlpi_subs)) {
	out->adds = info->dlpi_adds;
	out->subs = info->dlpi_subs;
    } else {
	out->adds = (unsigned long long)-1;
	out->subs = (unsigned long long)-1;
    }
    return 1;
}

static unsigned long long psh_cf_adds = (unsigned long long)-1;
static unsigned long long psh_cf_subs = (unsigned long long)-1;
static int psh_cf_clean = 0;

#ifdef __GNUC__
__attribute__((cold, noinline))
#endif
static int
psh_cf_reprobe_hooks(unsigned long long adds, unsigned long long subs)
{
    int saved_errno = errno;
    char probe[64];
    int n;
    int clean = 0;
#ifdef USE_LOCALE
    const char *cur = setlocale(LC_NUMERIC, NULL);
    char prev[128];
    int restore = 0;

    if (cur && !((cur[0] == 'C' && cur[1] == '\0') ||
		 strcmp(cur, "POSIX") == 0)) {
	size_t clen = strlen(cur);
	if (clen < sizeof(prev)) {
	    memcpy(prev, cur, clen + 1);
	    if (setlocale(LC_NUMERIC, "POSIX"))
		restore = 1;
	}
    }
#endif
    n = snprintf(probe, sizeof(probe), "%.1f|%.1e|%.1g", 2.0, 2.0, 2.0);
    if (n == 13 && memcmp(probe, "2.0|2.0e+00|2", 13) == 0)
	clean = 1;
#ifdef USE_LOCALE
    if (restore)
	setlocale(LC_NUMERIC, prev);
#endif
    psh_cf_adds = adds;
    psh_cf_subs = subs;
    psh_cf_clean = clean;
    errno = saved_errno;
    return clean;
}

static inline int
psh_cf_hooks_clean(void)
{
    struct psh_phdr_gen g;

#ifdef USE_LOCALE
    if (uselocale((locale_t)0) != LC_GLOBAL_LOCALE)
	return 0;
#endif
    g.adds = (unsigned long long)-1;
    g.subs = (unsigned long long)-1;
    queue_signals();
    dl_iterate_phdr(psh_phdr_gen_cb, &g);
    if (g.adds == (unsigned long long)-1) {
	unqueue_signals();
	return 0;
    }
    if (g.adds == psh_cf_adds && g.subs == psh_cf_subs) {
	unqueue_signals();
	return psh_cf_clean;
    }
    {
	int clean = psh_cf_reprobe_hooks(g.adds, g.subs);
	unqueue_signals();
	return clean;
    }
}

static const uint64_t psh_pow5_u64[28] = {
    UINT64_C(1),
    UINT64_C(5),
    UINT64_C(25),
    UINT64_C(125),
    UINT64_C(625),
    UINT64_C(3125),
    UINT64_C(15625),
    UINT64_C(78125),
    UINT64_C(390625),
    UINT64_C(1953125),
    UINT64_C(9765625),
    UINT64_C(48828125),
    UINT64_C(244140625),
    UINT64_C(1220703125),
    UINT64_C(6103515625),
    UINT64_C(30517578125),
    UINT64_C(152587890625),
    UINT64_C(762939453125),
    UINT64_C(3814697265625),
    UINT64_C(19073486328125),
    UINT64_C(95367431640625),
    UINT64_C(476837158203125),
    UINT64_C(2384185791015625),
    UINT64_C(11920928955078125),
    UINT64_C(59604644775390625),
    UINT64_C(298023223876953125),
    UINT64_C(1490116119384765625),
    UINT64_C(7450580596923828125)
};

static const uint64_t psh_pow10_u64[20] = {
    UINT64_C(1),
    UINT64_C(10),
    UINT64_C(100),
    UINT64_C(1000),
    UINT64_C(10000),
    UINT64_C(100000),
    UINT64_C(1000000),
    UINT64_C(10000000),
    UINT64_C(100000000),
    UINT64_C(1000000000),
    UINT64_C(10000000000),
    UINT64_C(100000000000),
    UINT64_C(1000000000000),
    UINT64_C(10000000000000),
    UINT64_C(100000000000000),
    UINT64_C(1000000000000000),
    UINT64_C(10000000000000000),
    UINT64_C(100000000000000000),
    UINT64_C(1000000000000000000),
    UINT64_C(10000000000000000000)
};

/* Exact IEEE-754 round-to-nearest-even of (m * 2^e * 10^k) into uint64_t. */
static inline int
psh_scale_round_u64(uint64_t m, int e, int k, uint64_t *out)
{
    if (k >= 0) {
	__uint128_t prod;
	int sh;
	if (k > 27)
	    return 0;
	prod = (__uint128_t)m * psh_pow5_u64[k];
	sh = e + k;
	if (sh >= 0) {
	    if (sh >= 64 || prod > ((__uint128_t)UINT64_MAX >> sh))
		return 0;
	    *out = (uint64_t)(prod << sh);
	    return 1;
	} else {
	    int rsh = -sh;
	    __uint128_t q, rem, half;
	    if (rsh >= 128) {
		*out = 0;
		return 1;
	    }
	    q = prod >> rsh;
	    rem = prod & (((__uint128_t)1 << rsh) - 1);
	    half = (__uint128_t)1 << (rsh - 1);
	    if (rem > half || (rem == half && (q & 1)))
		q++;
	    if (q > UINT64_MAX)
		return 0;
	    *out = (uint64_t)q;
	    return 1;
	}
    } else {
	int nk = -k;
	int sh;
	if (nk > 27)
	    return 0;
	sh = e + k;
	if (sh >= 0) {
	    __uint128_t num, q;
	    uint64_t den, rem, twice;
	    if (sh > 74)
		return 0;
	    num = ((__uint128_t)m) << sh;
	    den = psh_pow5_u64[nk];
	    q = num / den;
	    rem = (uint64_t)(num % den);
	    twice = rem << 1;
	    if (twice > den || (twice == den && (q & 1)))
		q++;
	    if (q > UINT64_MAX)
		return 0;
	    *out = (uint64_t)q;
	    return 1;
	} else {
	    int rsh = -sh;
	    __uint128_t den, q, rem, twice;
	    if (rsh > 63) {
		*out = 0;
		return 1;
	    }
	    den = ((__uint128_t)psh_pow5_u64[nk]) << rsh;
	    q = (__uint128_t)m / den;
	    rem = (__uint128_t)m % den;
	    twice = rem << 1;
	    if (twice > den || (twice == den && (q & 1)))
		q++;
	    *out = (uint64_t)q;
	    return 1;
	}
    }
}

static inline int
psh_u64_to_digits(uint64_t v, char d[24])
{
    char tmp[24];
    int n = 0, i;
    if (v == 0) {
	d[0] = '0';
	return 1;
    }
    while (v) {
	tmp[n++] = (char)('0' + (v % 10));
	v /= 10;
    }
    for (i = 0; i < n; i++)
	d[i] = tmp[n - 1 - i];
    return n;
}

static char *
psh_convfloat_fast(double dval, int digits, char spec)
{
    uint64_t bits, mant_raw, m, q;
    int neg, exp_raw, e;
    char buf[96];
    char *p = buf;

    if (psh_params_fegetround() != FE_TONEAREST)
	return NULL;
    if (digits < 0 || digits > 18)
	return NULL;

    memcpy(&bits, &dval, sizeof(bits));
    neg = (int)(bits >> 63);
    bits &= ~(UINT64_C(1) << 63);
    exp_raw = (int)(bits >> 52);
    mant_raw = bits & ((UINT64_C(1) << 52) - 1);

    if (exp_raw == 0x7ff)
	return NULL;

    if (neg)
	*p++ = '-';

    if (bits == 0) {
	*p++ = '0';
	if (spec == 'g') {
	    *p++ = '.';
	} else if (spec == 'f') {
	    *p++ = '.';
	    if (digits > 0) {
		memset(p, '0', (size_t)digits);
		p += digits;
	    }
	} else {
	    if (digits > 0) {
		*p++ = '.';
		memset(p, '0', (size_t)digits);
		p += digits;
	    }
	    *p++ = 'e';
	    *p++ = '+';
	    *p++ = '0';
	    *p++ = '0';
	}
	*p = '\0';
	return dupstring(buf);
    }

    if (exp_raw == 0) {
	m = mant_raw;
	e = -1074;
    } else {
	m = (UINT64_C(1) << 52) | mant_raw;
	e = exp_raw - 1075;
    }

    if (spec == 'f') {
	char d[24];
	int nd;
	if (!psh_scale_round_u64(m, e, digits, &q))
	    return NULL;
	nd = psh_u64_to_digits(q, d);
	if (digits == 0) {
	    memcpy(p, d, (size_t)nd);
	    p += nd;
	    *p++ = '.';
	} else if (nd <= digits) {
	    *p++ = '0';
	    *p++ = '.';
	    if (digits > nd) {
		memset(p, '0', (size_t)(digits - nd));
		p += digits - nd;
	    }
	    memcpy(p, d, (size_t)nd);
	    p += nd;
	} else {
	    int int_len = nd - digits;
	    memcpy(p, d, (size_t)int_len);
	    p += int_len;
	    *p++ = '.';
	    memcpy(p, d + int_len, (size_t)digits);
	    p += digits;
	}
	*p = '\0';
	{
	    size_t len = (size_t)(p - buf);
	    char *ret = (char *)zhalloc(len + 1);
	    memcpy(ret, buf, len + 1);
	    return ret;
	}
    } else {
	int sig = (spec == 'e') ? (digits + 1) : (digits == 0 ? 1 : digits);
	int msb, dec_exp, k, nd;
	char d[24];
	if (sig < 1 || sig > 18)
	    return NULL;
	msb = 63 - __builtin_clzll(m);
	dec_exp = (int)(((int64_t)(e + msb) * 1262611LL) >> 22);
	k = (sig - 1) - dec_exp;
	if (!psh_scale_round_u64(m, e, k, &q))
	    return NULL;
	if (q >= psh_pow10_u64[sig]) {
	    dec_exp++;
	    k--;
	    if (!psh_scale_round_u64(m, e, k, &q))
		return NULL;
	    if (q >= psh_pow10_u64[sig]) {
		q = psh_pow10_u64[sig - 1];
		dec_exp++;
	    }
	} else if (q < psh_pow10_u64[sig - 1]) {
	    dec_exp--;
	    k++;
	    if (!psh_scale_round_u64(m, e, k, &q))
		return NULL;
	    if (q >= psh_pow10_u64[sig]) {
		q = psh_pow10_u64[sig - 1];
		dec_exp++;
	    }
	}
	nd = psh_u64_to_digits(q, d);
	if (spec == 'g') {
	    while (nd > 1 && d[nd - 1] == '0')
		nd--;
	    if (dec_exp >= -4 && dec_exp < sig) {
		if (dec_exp < 0) {
		    int z = -dec_exp - 1;
		    *p++ = '0';
		    *p++ = '.';
		    if (z > 0) {
			memset(p, '0', (size_t)z);
			p += z;
		    }
		    memcpy(p, d, (size_t)nd);
		    p += nd;
		} else if (dec_exp + 1 >= nd) {
		    int z = dec_exp + 1 - nd;
		    memcpy(p, d, (size_t)nd);
		    p += nd;
		    if (z > 0) {
			memset(p, '0', (size_t)z);
			p += z;
		    }
		    *p++ = '.';
		} else {
		    int int_len = dec_exp + 1;
		    memcpy(p, d, (size_t)int_len);
		    p += int_len;
		    *p++ = '.';
		    memcpy(p, d + int_len, (size_t)(nd - int_len));
		    p += nd - int_len;
		}
		*p = '\0';
		{
		    size_t len = (size_t)(p - buf);
		    char *ret = (char *)zhalloc(len + 1);
		    memcpy(ret, buf, len + 1);
		    return ret;
		}
	    }
	}
	/* Scientific notation ('e', or 'g' outside [-4, sig)) */
	*p++ = d[0];
	if (nd > 1) {
	    *p++ = '.';
	    memcpy(p, d + 1, (size_t)(nd - 1));
	    p += nd - 1;
	}
	*p++ = 'e';
	if (dec_exp < 0) {
	    *p++ = '-';
	    dec_exp = -dec_exp;
	} else {
	    *p++ = '+';
	}
	if (dec_exp >= 100) {
	    *p++ = (char)('0' + (dec_exp / 100));
	    dec_exp %= 100;
	}
	*p++ = (char)('0' + (dec_exp / 10));
	*p++ = (char)('0' + (dec_exp % 10));
	*p = '\0';
	{
	    size_t len = (size_t)(p - buf);
	    char *ret = (char *)zhalloc(len + 1);
	    memcpy(ret, buf, len + 1);
	    return ret;
	}
    }
}
#endif

/**/
char *
convfloat(double dval, int digits, int flags, FILE *fout)
{
    char fmt[] = "%.*e";
    char *prev_locale, *ret;

    /*
     * The difficulty with the buffer size is that a %f conversion
     * prints all digits before the decimal point: with 64 bit doubles,
     * that's around 310.  We can't check without doing some quite
     * serious floating point operations we'd like to avoid.
     * Then we are liable to get all the digits
     * we asked for after the decimal point, or we should at least
     * bargain for it.  So we just allocate 512 + digits.  This
     * should work until somebody decides on 128-bit doubles.
     */
    if (!(flags & (PM_EFLOAT|PM_FFLOAT))) {
	/*
	 * Conversion from a floating point expression without using
	 * a variable.  The best bet in this case just seems to be
	 * to use the general %g format with something like the maximum
	 * double precision.
	 */
	fmt[3] = 'g';
	if (!digits)
	    digits = 17;
    } else {
	if (flags & PM_FFLOAT)
	    fmt[3] = 'f';
	if (digits <= 0)
	    digits = 10;
	if (flags & PM_EFLOAT) {
	    /*
	     * Here, we are given the number of significant figures, but
	     * %e wants the number of decimal places (unlike %g)
	     */
	    digits--;
	}
    }
#if defined(__GLIBC__) && defined(__linux__) && defined(__SIZEOF_INT128__)
    if (!fout && psh_cf_hooks_clean()) {
	char *fast = psh_convfloat_fast(dval, digits, fmt[3]);
	if (fast)
	    return fast;
    }
#endif
#ifdef USE_LOCALE
    {
	const char *cur = setlocale(LC_NUMERIC, NULL);
	if (cur && ((cur[0] == 'C' && cur[1] == '\0') ||
		    strcmp(cur, "POSIX") == 0)) {
	    prev_locale = NULL;
	} else {
	    prev_locale = cur ? dupstring(cur) : NULL;
	    setlocale(LC_NUMERIC, "POSIX");
	}
    }
#endif
    if (fout) {
	fprintf(fout, fmt, digits, dval);
	ret = NULL;
    } else {
	VARARR(char, buf, 512 + digits);
	if (isinf(dval))
	    ret = dupstring((dval < 0.0) ? "-Inf" : "Inf");
	else if (isnan(dval))
	    ret = dupstring("NaN");
	else {
	    sprintf(buf, fmt, digits, dval);
	    if (!strchr(buf, 'e') && !strchr(buf, '.'))
		strcat(buf, ".");
	    ret = dupstring(buf);
	}
    }
#ifdef USE_LOCALE
    if (prev_locale) setlocale(LC_NUMERIC, prev_locale);
#endif
    return ret;
}

/*
 * convert float to string with basic options but inserting underscores
 * for readability.
 */

/**/
char *convfloat_underscore(double dval, int underscore)
{
    int ndigits_int = 0, ndigits_frac = 0, nunderscore, len;
    char *s, *retptr, *sptr, *dptr;

    s = convfloat(dval, 0, 0, NULL);
    if (underscore <= 0)
	return s;

    /*
     * Count the number of digits before and after the decimal point, if any.
     */
    sptr = s;
    if (*sptr == '-')
	sptr++;
    while (idigit(*sptr)) {
	ndigits_int++;
	sptr++;
    }
    if (*sptr == '.') {
	sptr++;
	while (idigit(*sptr)) {
	    ndigits_frac++;
	    sptr++;
	}
    }

    /*
     * Work out how many underscores to insert --- remember we
     * put them in integer and fractional parts separately.
     */
    nunderscore = (ndigits_int-1) / underscore + (ndigits_frac-1) / underscore;
    if (!nunderscore)
	return s;
    len = strlen(s);
    dptr = retptr = zhalloc(len + nunderscore + 1);

    /*
     * Insert underscores in integer part.
     * Grouping starts from the point in both directions.
     */
    sptr = s;
    if (*sptr == '-')
	*dptr++ = *sptr++;
    while (ndigits_int) {
	*dptr++ = *sptr++;
	if (--ndigits_int && !(ndigits_int % underscore))
	    *dptr++ = '_';
    }
    if (ndigits_frac) {
	/*
	 * Insert underscores in the fractional part.
	 */
	int mod = 0;
	/* decimal point, we already checked */
	*dptr++ = *sptr++;
	while (ndigits_frac) {
	    *dptr++ = *sptr++;
	    mod++;
	    if (--ndigits_frac && mod == underscore) {
		*dptr++ = '_';
		mod = 0;
	    }
	}
    }
    /* Copy exponent and anything else up to null */
    while ((*dptr++ = *sptr++))
	;
    return retptr;
}

/* Start a parameter scope */

/**/
mod_export void
startparamscope(void)
{
    locallevel++;
}

#ifdef USE_LOCALE
/*
 * Flag that one of the special LC_ functions or LANG changed on scope
 * end
 */
static int lc_update_needed;
#endif /* USE_LOCALE */

/* End a parameter scope: delete the parameters local to the scope. */

/**/
mod_export void
endparamscope(void)
{
    queue_signals();
    locallevel--;
    /* This pops anything from a higher locallevel */
    saveandpophiststack(0, HFILE_USE_OPTIONS);
#ifdef USE_LOCALE
    lc_update_needed = 0;
#endif
    psh_scanparamscope(paramtab, scanendscope);
#ifdef USE_LOCALE
    if (lc_update_needed)
    {
	/* Locale changed --- ensure it is restored. */
	char *val;
	if ((val = getsparam_u("LC_ALL")) && *val) {
	    setlocale(LC_ALL, val);
	} else {
	    struct localename *ln;
	    if ((val = getsparam_u("LANG")) && *val)
		setlang(val);
	    for (ln = lc_names; ln->name; ln++) {
		if ((val = getsparam_u(ln->name)) && *val)
		    setlocale(ln->category, val);
	    }
	}
	clear_mbstate();    /* LC_CTYPE may have changed */
    }
#endif /* USE_LOCALE */
    unqueue_signals();
}

/**/
static void
scanendscope(HashNode hn, UNUSED(int flags))
{
    Param pm = (Param)hn;
    if (pm->level > locallevel) {
	psh_param_struct_gen++;
	if ((pm->node.flags & (PM_SPECIAL|PM_REMOVABLE)) == PM_SPECIAL) {
	    /*
	     * Removable specials are normal in that they can be removed
	     * to reveal an ordinary parameter beneath.  Here we handle
	     * non-removable specials, which were made local by stealth
	     * (see newspecial code in typeset_single()).  In fact the
	     * visible pm is always the same struct; the pm->old is
	     * just a place holder for old data and flags.
	     */
	    Param tpm = pm->old;

#ifdef USE_LOCALE
	    if (!strncmp(pm->node.nam, "LC_", 3) ||
		!strcmp(pm->node.nam, "LANG"))
		lc_update_needed = 1;
#endif
	    if (!strcmp(pm->node.nam, "SECONDS"))
	    {
		setsecondstype(pm, PM_TYPE(tpm->node.flags), PM_TYPE(pm->node.flags));
		/*
		 * We restore SECONDS by restoring its raw internal value
		 * that we cached off into tpm->u.dval.
		 */
		setrawseconds(tpm->u.dval);
		tpm->node.flags |= PM_NORESTORE;
	    }
	    DPUTS(!tpm || PM_TYPE(pm->node.flags) != PM_TYPE(tpm->node.flags) ||
		  !(tpm->node.flags & PM_SPECIAL),
		  "BUG: in restoring scope of special parameter");
	    pm->old = tpm->old;
	    pm->node.flags = (tpm->node.flags & ~PM_NORESTORE);
	    pm->level = tpm->level;
	    if (pm->level > 0)
		psh_scope_mark(pm);
	    pm->base = tpm->base;
	    pm->width = tpm->width;
	    if (pm->env)
		delenv(pm);

	    if (!(tpm->node.flags & (PM_NORESTORE|PM_READONLY)))
		switch (PM_TYPE(pm->node.flags)) {
		case PM_SCALAR:
		    pm->gsu.s->setfn(pm, tpm->u.str);
		    break;
		case PM_INTEGER:
		    pm->gsu.i->setfn(pm, tpm->u.val);
		    break;
		case PM_EFLOAT:
		case PM_FFLOAT:
		    pm->gsu.f->setfn(pm, tpm->u.dval);
		    break;
		case PM_ARRAY:
		    pm->gsu.a->setfn(pm, tpm->u.arr);
		    break;
		case PM_HASHED:
		    pm->gsu.h->setfn(pm, tpm->u.hash);
		    break;
		}
	    zfree(tpm, sizeof(*tpm));

	    if (pm->node.flags & PM_EXPORTED)
		export_param(pm);
	} else
	    unsetparam_pm(pm, 0, 0);
    }
}


/**********************************/
/* Parameter Hash Table Functions */
/**********************************/

/**/
void
freeparamnode(HashNode hn)
{
    Param pm = (Param) hn;
    invalidate_array_length(pm);
    invalidate_scalar_cursor(pm);
 
    /* The second argument of unsetfn() is used by modules to
     * differentiate "exp"licit unset from implicit unset, as when
     * a parameter is going out of scope.  It's not clear which
     * of these applies here, but passing 1 has always worked.
     */
    if (delunset) {
	pm->gsu.s->unsetfn(pm, 1);
    } else {
	psh_slab_materialize(pm);
	psh_num_arr_flush_and_drop(pm);
    }
    zsfree(pm->node.nam);
    /* If this variable was tied by the user, ename was ztrdup'd */
    if (!(pm->node.flags & PM_SPECIAL))
	zsfree(pm->ename);
    queue_signals();
    if (param_pool_count < PARAM_POOL_MAX) {
	pm->node.next = (HashNode)param_pool;
	param_pool = pm;
	param_pool_count++;
	unqueue_signals();
    } else {
	unqueue_signals();
	zfree(pm, sizeof(struct param));
    }
}

/* Print a parameter */

enum paramtypes_flags {
    PMTF_USE_BASE	= (1<<0),
    PMTF_USE_WIDTH	= (1<<1),
    PMTF_TEST_LEVEL	= (1<<2)
};

struct paramtypes {
    int binflag;	/* The relevant PM_FLAG(S) */
    const char *string;	/* String for verbose output */
    int typeflag;	/* Flag for typeset -? */
    int flags;		/* The enum above */
};

static const struct paramtypes pmtypes[] = {
    { PM_AUTOLOAD, "undefined", 0, 0},
    { PM_INTEGER, "integer", 'i', PMTF_USE_BASE},
    { PM_EFLOAT, "float", 'E', 0},
    { PM_FFLOAT, "float", 'F', 0},
    { PM_ARRAY, "array", 'a', 0},
    { PM_HASHED, "association", 'A', 0},
    { 0, "local", 0, PMTF_TEST_LEVEL},
    { PM_LEFT, "left justified", 'L', PMTF_USE_WIDTH},
    { PM_RIGHT_B, "right justified", 'R', PMTF_USE_WIDTH},
    { PM_RIGHT_Z, "zero filled", 'Z', PMTF_USE_WIDTH},
    { PM_LOWER, "lowercase", 'l', 0},
    { PM_UPPER, "uppercase", 'u', 0},
    { PM_READONLY, "readonly", 'r', 0},
    { PM_TAGGED, "tagged", 't', 0},
    { PM_EXPORTED, "exported", 'x', 0},
    { PM_UNIQUE, "unique", 'U', 0},
    { PM_TIED, "tied", 'T', 0}
};

#define PMTYPES_SIZE ((int)(sizeof(pmtypes)/sizeof(struct paramtypes)))

static void
printparamvalue(Param p, int printflags)
{
    char *t, **u;

    if (!(printflags & PRINT_KV_PAIR))
	putchar('=');

    /* How the value is displayed depends *
     * on the type of the parameter       */
    switch (PM_TYPE(p->node.flags)) {
    case PM_SCALAR:
	/* string: simple output */
	if (p->gsu.s->getfn && (t = p->gsu.s->getfn(p)))
	    quotedzputs(t, stdout);
	break;
    case PM_INTEGER:
	/* integer */
#ifdef ZSH_64_BIT_TYPE
	fputs(output64(p->gsu.i->getfn(p)), stdout);
#else
	printf("%ld", p->gsu.i->getfn(p));
#endif
	break;
    case PM_EFLOAT:
    case PM_FFLOAT:
	/* float */
	convfloat(p->gsu.f->getfn(p), p->base, p->node.flags, stdout);
	break;
    case PM_ARRAY:
	/* array */
	if (!(printflags & PRINT_KV_PAIR)) {
	    putchar('(');
	    if (!(printflags & PRINT_LINE))
		putchar(' ');
	}
	u = getarrayreadonly(p);
	if(*u) {
	    if (printflags & PRINT_LINE) {
		if (printflags & PRINT_KV_PAIR)
		    printf("  ");
		else
		    printf("\n  ");
	    }
	    quotedzputs(*u++, stdout);
	    while (*u) {
		if (printflags & PRINT_LINE)
		    printf("\n  ");
		else
		    putchar(' ');
		quotedzputs(*u++, stdout);
	    }
	    if ((printflags & (PRINT_LINE|PRINT_KV_PAIR)) == PRINT_LINE)
		putchar('\n');
	}
	if (!(printflags & PRINT_KV_PAIR)) {
	    if (!(printflags & PRINT_LINE))
		putchar(' ');
	    putchar(')');
	}
	break;
    case PM_HASHED:
	/* association */
	{
	    HashTable ht;
	    int found = 0;
	    if (!(printflags & PRINT_KV_PAIR)) {
		putchar('(');
		if (!(printflags & PRINT_LINE))
		    putchar(' ');
	    }
            ht = p->gsu.h->getfn(p);
            if (ht)
		found = scanhashtable(ht, 1, 0, PM_UNSET,
				      ht->printnode, PRINT_KV_PAIR |
				      (printflags & PRINT_LINE));
	    if (!(printflags & PRINT_KV_PAIR)) {
		if (found && (printflags & PRINT_LINE))
		    putchar('\n');
		putchar(')');
	    }
	}
	break;
    }
}

/**/
mod_export void
printparamnode(HashNode hn, int printflags)
{
    Param p = (Param) hn;
    Param peer = NULL;
    int altname = 0;

    if (p->node.flags & PM_UNSET) {
	if ((printflags & (PRINT_POSIX_READONLY|PRINT_POSIX_EXPORT) &&
	     p->node.flags & (PM_READONLY|PM_EXPORTED)) ||
	    (p->node.flags & PM_DEFAULTED) == PM_DEFAULTED) {
	    /*
	     * Special POSIX rules: show the parameter as readonly/exported
	     * even though it's unset, but with no value.
	     */
	    printflags |= PRINT_NAMEONLY;
	}
	else
	    return;
    }
    if (p->node.flags & PM_AUTOLOAD)
	printflags |= PRINT_NAMEONLY;

    if (printflags & (PRINT_TYPESET|PRINT_POSIX_READONLY|PRINT_POSIX_EXPORT)) {
	if (p->node.flags & (PM_RO_BY_DESIGN|PM_AUTOLOAD)) {
	    /*
	     * It's not possible to restore the state of
	     * these, so don't output.
	     */
	    return;
	}
	/*
	 * The zsh variants of export -p/readonly -p also report other
	 * flags to indicate other attributes or scope. The POSIX variants
	 * don't.
	 */
	if (printflags & PRINT_POSIX_EXPORT) {
	    if (!(p->node.flags & PM_EXPORTED))
		return;
	    altname = 'x';
	    printf("export ");
	} else if (printflags & PRINT_POSIX_READONLY) {
	    if (!(p->node.flags & PM_READONLY))
		return;
	    altname = 'r';
	    printf("readonly ");
	} else if ((p->node.flags & PM_EXPORTED) &&
		   !(p->node.flags & (PM_ARRAY|PM_HASHED))) {
	  if (p->level && p->level >= locallevel)
		printf("local ");
	    else {
		altname = 'x';
		printf("export ");
	    }
	} else if (locallevel && p->level >= locallevel) {
	    if (p->node.flags & PM_EXPORTED)
		printf("local ");
	    else
		printf("typeset ");	    /* printf("local "); */
	} else if (locallevel) {
	    printf("typeset -g ");
	} else
	    printf("typeset ");
    }

    /* Print the attributes of the parameter */
    if (printflags & (PRINT_TYPE|PRINT_TYPESET)) {
	int doneminus = 0, i;
	const struct paramtypes *pmptr;

	for (pmptr = pmtypes, i = 0; i < PMTYPES_SIZE; i++, pmptr++) {
	    int doprint = 0;

	    if (altname && altname == pmptr->typeflag)
		continue;

	    if (pmptr->flags & PMTF_TEST_LEVEL) {
		if (p->level)
		    doprint = 1;
	    } else if ((pmptr->binflag != PM_EXPORTED || p->level ||
			(p->node.flags & (PM_LOCAL|PM_ARRAY|PM_HASHED))) &&
		       (p->node.flags & pmptr->binflag))
		doprint = 1;

	    if (doprint) {
		if (printflags & PRINT_TYPESET) {
		    if (pmptr->typeflag) {
			if (!doneminus) {
			    putchar('-');
			    doneminus = 1;
			}
			putchar(pmptr->typeflag);
		    }
		} else
		    printf("%s ", pmptr->string);
		if ((pmptr->flags & PMTF_USE_BASE) && p->base) {
		    printf("%d ", p->base);
		    doneminus = 0;
		}
		if ((pmptr->flags & PMTF_USE_WIDTH) && p->width) {
		    printf("%u ", p->width);
		    doneminus = 0;
		}
	    }
	}
	if (doneminus)
	    putchar(' ');

	if (p->node.flags & PM_TIED) {
	    /*
	     * For scalars tied to arrays,s
	     *   * typeset +m outputs
	     *      array tied SCALAR array
	     *      tied array SCALAR
	     *   * typeset -p outputs:
	     *      typeset -T SCALAR array  (for hidden values)
	     *      typeset -T SCALAR array=(values)
	     *      for both scalar and array (flags may be different)
	     *
	     * We choose to print the value for the array instead of the scalar
	     * as scalars can't disambiguate between
	     * typeset -T SCALAR array=()
	     * and
	     * typeset -T SCALAR array=('')
	     * (same for (a b:c)...)
	     */
	    Param tmp = (Param) paramtab->getnode(paramtab, p->ename);

	    /*
	     * Swap param and tied peer for typeset -p output
	     */
	    if (!(printflags & PRINT_TYPESET) || (p->node.flags & PM_ARRAY))
		peer = tmp;
	    else {
		peer = p;
		p = tmp;
	    }

	    quotedzputs(peer->node.nam, stdout);
	    putchar(' ');
	}
    }

    if ((printflags & PRINT_NAMEONLY) ||
	((p->node.flags & PM_HIDEVAL) && !(printflags & PRINT_INCLUDEVALUE)))
	quotedzputs(p->node.nam, stdout);
    else {
	if (printflags & PRINT_KV_PAIR) {
	    if (printflags & PRINT_LINE)
		printf("\n  ");
	    putchar('[');
	}
	quotedzputs(p->node.nam, stdout);
	if (printflags & PRINT_KV_PAIR)
	    printf("]=");

	printparamvalue(p, printflags);
    }
    if (peer && (printflags & PRINT_TYPESET) && !(p->node.flags & PM_SPECIAL)) {
	/*
	 * append the join char for tied parameters if different from colon
	 * for typeset -p output.
	 */
	unsigned char joinchar = (unsigned char) ((struct tieddata *)peer->u.data)->joinchar;
	if (joinchar != ':') {
	    char buf[2];
	    buf[0] = joinchar;
	    buf[1] = '\0';
	    putchar(' ');
	    quotedzputs(buf, stdout);
	}
    }
    if ((printflags & (PRINT_KV_PAIR|PRINT_LINE)) == PRINT_KV_PAIR)
	putchar(' ');
    else if (!(printflags & PRINT_KV_PAIR))
	putchar('\n');
}

/* ABI compatibility with the withdrawn round-39 locale-borrowing experiment.
 * Formatting always retains the original global/thread locale sequence. */
/**/
mod_export int
psh_float_locale_tracking(void)
{
    return 0;
}

/**/
mod_export void
psh_float_locale_disable(void)
{
}

/**/
void
psh_float_native_begin(void)
{
}

/**/
void
psh_float_native_end(UNUSED(int aware))
{
}
