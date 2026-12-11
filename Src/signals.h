/*
 * signals.h - header file for signals handling code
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

#ifndef HAVE_KILLPG
# define killpg(pgrp,sig) kill(-(pgrp),sig)
#endif

#define SIGZERR   (SIGCOUNT+1)
#define SIGDEBUG  (SIGCOUNT+2)
#define VSIGCOUNT (SIGCOUNT+3)
#if defined(SIGRTMIN) && defined(SIGRTMAX)
# define TRAPCOUNT (VSIGCOUNT + SIGRTMAX - SIGRTMIN + 1)
# define SIGNUM(x) ((x) >= VSIGCOUNT ? (x) - VSIGCOUNT + SIGRTMIN : (x))
# define SIGIDX(x) ((x) >= SIGRTMIN && (x) <= SIGRTMAX ? (x) - SIGRTMIN + VSIGCOUNT : (x))
#else
# define TRAPCOUNT VSIGCOUNT
# define SIGNUM(x) (x)
# define SIGIDX(x) (x)
#endif
#define SIGEXIT    0

#ifdef SV_BSDSIG
# define SV_INTERRUPT SV_BSDSIG
#endif

#define child_block()      signal_block(sigchld_mask)
#define child_unblock()    signal_unblock(sigchld_mask)

#ifdef SIGWINCH
# define winch_block()      signal_block(signal_mask(SIGWINCH))
# define winch_unblock()    signal_unblock(signal_mask(SIGWINCH))
#else
# define winch_block()      0
# define winch_unblock()    0
#endif

/* ignore a signal */
#define signal_ignore(S)   signal(S, SIG_IGN)

/* return a signal to it default action */
#define signal_default(S)  signal(S, SIG_DFL)

/* Use a circular queue to save signals caught during    *
 * critical sections of code.  You call queue_signals to *
 * start queueing, and unqueue_signals to process the    *
 * queue and stop queueing.  Since the kernel doesn't    *
 * queue signals, it is probably overkill for zsh to do  *
 * this, but it shouldn't hurt anything to do it anyway. */

#define MAX_QUEUE_SIZE 128

#if defined(__GNUC__) || defined(__clang__)
extern void run_queued_signals_slow(void) __attribute__((cold, noinline));
# define PSH_SIGNAL_BARRIER() __asm__ volatile("" ::: "memory")
# define PSH_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
extern void run_queued_signals_slow(void);
# define PSH_SIGNAL_BARRIER() ((void)0)
# define PSH_UNLIKELY(x) (x)
#endif

#define run_queued_signals() do { \
    if (PSH_UNLIKELY(queue_front != queue_rear)) \
	run_queued_signals_slow(); \
} while (0)

#ifdef DEBUG

#define queue_signals() do { \
    queue_in++; \
    queueing_enabled++; \
    PSH_SIGNAL_BARRIER(); \
} while (0)

#define unqueue_signals() do { \
    PSH_SIGNAL_BARRIER(); \
    DPUTS(!queueing_enabled, "BUG: unqueue_signals called but not queueing"); \
    --queue_in; \
    if (!--queueing_enabled) { \
	PSH_SIGNAL_BARRIER(); \
	run_queued_signals(); \
    } \
} while (0)

#define dont_queue_signals() do { \
    PSH_SIGNAL_BARRIER(); \
    queue_in = queueing_enabled; \
    queueing_enabled = 0; \
    PSH_SIGNAL_BARRIER(); \
    run_queued_signals(); \
} while (0)

#define restore_queue_signals(q) do { \
    PSH_SIGNAL_BARRIER(); \
    DPUTS2(queueing_enabled && queue_in != q, \
         "BUG: q = %d != queue_in = %d", q, queue_in); \
    queue_in = (queueing_enabled = (q)); \
    PSH_SIGNAL_BARRIER(); \
} while (0)

#else /* !DEBUG */

#define queue_signals() do { \
    queueing_enabled++; \
    PSH_SIGNAL_BARRIER(); \
} while (0)

#define unqueue_signals() do { \
    PSH_SIGNAL_BARRIER(); \
    if (!--queueing_enabled) { \
	PSH_SIGNAL_BARRIER(); \
	run_queued_signals(); \
    } \
} while (0)

#define dont_queue_signals() do { \
    PSH_SIGNAL_BARRIER(); \
    queueing_enabled = 0; \
    PSH_SIGNAL_BARRIER(); \
    run_queued_signals(); \
} while (0)

#define restore_queue_signals(q) do { \
    PSH_SIGNAL_BARRIER(); \
    queueing_enabled = (q); \
    PSH_SIGNAL_BARRIER(); \
} while (0)

#endif /* DEBUG */

#define queue_signal_level() queueing_enabled

#ifdef BSD_SIGNALS
#define signal_block(S) sigblock(S)
#else
extern sigset_t signal_block (sigset_t);
#endif  /* BSD_SIGNALS   */

extern sigset_t signal_unblock (sigset_t);
