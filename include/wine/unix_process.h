/*
 * One record for each Windows process on the Unix side, for Paneport
 *
 * Copyright 2026 recelilious and the Paneport contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#if 0
#pragma makedep install
#endif

#ifndef __WINE_WINE_UNIX_PROCESS_H
#define __WINE_WINE_UNIX_PROCESS_H

#include <pthread.h>

#ifdef __APPLE__
# include <os/lock.h>
#endif

/* In single-process mode several Windows processes share one Unix process, and with it the
 * globals of every Unix library. What a library keeps for one Windows process therefore lives in
 * that process's record. Outside of single-process mode there is one record. */

/* the Unix libraries that keep state of a process, beside ntdll, which owns the record */
enum unix_process_lib
{
    UNIX_PROCESS_WIN32U,
    UNIX_PROCESS_DISPLAY,    /* the display driver */
    UNIX_PROCESS_AUDIO,      /* the audio driver */
    UNIX_PROCESS_OPENGL,
    UNIX_PROCESS_WINEMETAL,
    UNIX_PROCESS_CRYPT32,
    UNIX_PROCESS_SECUR32,
    UNIX_PROCESS_DWRITE,
    UNIX_PROCESS_LIB_COUNT
};

/* the part of the record that every Unix library sees; ntdll's part follows it */
struct unix_process
{
    unsigned int slot;                          /* index in the table of processes */
    void        *libs[UNIX_PROCESS_LIB_COUNT];  /* the state of each library, or NULL */
};

/* The record of the calling thread's process. ntdll's Unix library exports it. A thread that
 * belongs to no Windows process, such as one of the host's, has none and must not ask. */
extern struct unix_process *__wine_unix_process(void);

/* The same without a call where it matters: from its first PE code on, a thread of Apple's arm64
 * keeps its TEB in slot 6 of the thread-specific data that TPIDRRO_EL0 points at, and the TEB's
 * GdiTebBatch keeps the record at offset 0x388 (struct teb_data in ntdll's unix_private.h). */
static inline struct unix_process *get_unix_process(void)
{
#if defined(__APPLE__) && defined(__aarch64__)
    char **tsd;

    __asm__( "mrs %0, tpidrro_el0" : "=r" (tsd) );
    tsd = (char **)((unsigned long)tsd & ~7ul);
    if (tsd[6]) return *(struct unix_process **)(tsd[6] + 0x388);
#endif
    return __wine_unix_process();
}


/* What a Unix library may export for its state of a process, beside __wine_unix_call_funcs or
 * __wine_unix_lib_init, of which ntdll calls the second once for the library.
 *
 * __wine_unix_process_init runs once for each process that loads the library, on the thread that
 * loads it and before the first Unix call of the process. It makes the library's state of the
 * process and stores it in the library's slot of the record. It returns an NTSTATUS.
 *
 * __wine_unix_process_reap runs at the end of each process in single-process mode, on a thread that
 * belongs to no process. It takes the state from the record that it is given, does nothing when the
 * process has none, and must not ask for the current process nor call the wineserver. It never waits
 * for a lock: it tries, and returns 0 when a lock was held, and is then called again a little later.
 * It returns 1 when the step is done. */
typedef int unix_process_init_t( struct unix_process *process );

enum unix_process_reap
{
    /* The process is about to end: stop what would keep a thread of it inside the host. The
     * process may still run its own code, and the step may run more than once. */
    UNIX_PROCESS_REAP_STOP,
    /* The process has ended for Windows: take away what others see of it, such as its layer and
     * its sound. Its threads may still run the library's code. */
    UNIX_PROCESS_REAP_ENDED,
    /* The last thread has left, and the process's memory is still there: free its objects. */
    UNIX_PROCESS_REAP_FREE
};
typedef int unix_process_reap_t( struct unix_process *process, enum unix_process_reap step );

extern unix_process_init_t __wine_unix_process_init;
extern unix_process_reap_t __wine_unix_process_reap;


/* The locks of the Unix libraries. Several Windows processes share them in single-process mode, so
 * no thread may end while it holds one: ntdll counts the locks that a thread holds, and ends the
 * thread only where it holds none. A Unix library takes every lock through these functions, a mutex
 * of one process too. A thread that is no Windows thread is not counted.
 *
 * A suspension does not look at the locks. A thread that is suspended with one keeps it until it is
 * resumed, and threads of other processes that need the lock wait as long.
 *
 * ntdll also keeps which locks they are: when a system call crashes with one, for instance on a bad
 * pointer of the program, the call goes back to the program and ntdll gives the lock back for it. */
enum unix_lock_type
{
    UNIX_LOCK_SECTION,  /* no lock, but steps that a thread must not leave half done */
    UNIX_LOCK_MUTEX,    /* a pthread_mutex_t */
    UNIX_LOCK_UNFAIR    /* an os_unfair_lock */
};
extern void __wine_unix_lock_enter_type( enum unix_lock_type type, void *lock );  /* before the thread takes a lock */
extern void __wine_unix_lock_leave_type( void *lock );                            /* after it gave the lock back */
extern void __wine_unix_lock_enter(void);  /* the same for a section */
extern void __wine_unix_lock_leave(void);
/* how often the calling thread holds a lock, as far as ntdll knows them: it keeps the first eight */
extern int  __wine_unix_lock_held( void *lock );

/* A thread that the server has ended leaves where it holds no lock: when it would go back to its
 * program, at a failed server call, or in a wait between the first two of these, which must leave
 * nothing behind that somebody misses. begin_wait returns 0 when the thread has been ended and
 * holds a lock, and must then not wait. A loop that holds a lock over calls that may fail or call the
 * program asks thread_killed. */
extern int  __wine_unix_begin_wait(void);
extern void __wine_unix_end_wait(void);
extern int  __wine_unix_thread_killed(void);

static inline void unix_mutex_lock( pthread_mutex_t *mutex )
{
    __wine_unix_lock_enter_type( UNIX_LOCK_MUTEX, mutex );
    pthread_mutex_lock( mutex );
}

static inline int unix_mutex_trylock( pthread_mutex_t *mutex )
{
    int ret;

    __wine_unix_lock_enter_type( UNIX_LOCK_MUTEX, mutex );
    if ((ret = pthread_mutex_trylock( mutex ))) __wine_unix_lock_leave_type( mutex );
    return !ret;
}

static inline void unix_mutex_unlock( pthread_mutex_t *mutex )
{
    pthread_mutex_unlock( mutex );
    __wine_unix_lock_leave_type( mutex );
}

#ifdef __APPLE__
static inline void unix_unfair_lock( os_unfair_lock_t lock )
{
    __wine_unix_lock_enter_type( UNIX_LOCK_UNFAIR, lock );
    os_unfair_lock_lock( lock );
}

static inline int unix_unfair_trylock( os_unfair_lock_t lock )
{
    __wine_unix_lock_enter_type( UNIX_LOCK_UNFAIR, lock );
    if (os_unfair_lock_trylock( lock )) return 1;
    __wine_unix_lock_leave_type( lock );
    return 0;
}

static inline void unix_unfair_unlock( os_unfair_lock_t lock )
{
    os_unfair_lock_unlock( lock );
    __wine_unix_lock_leave_type( lock );
}
#endif /* __APPLE__ */

/* Takes the place of pthread_once, whose guard would stay taken for good by a thread that ended in
 * its routine. The routine returns whether it succeeded; after a failure the next caller runs it
 * again, so it must bear a second run. */
struct unix_once
{
    pthread_mutex_t mutex;
    int             done;
};
#define UNIX_ONCE_INIT { PTHREAD_MUTEX_INITIALIZER, 0 }

static inline int unix_once( struct unix_once *once, int (*func)(void) )
{
    if (__atomic_load_n( &once->done, __ATOMIC_ACQUIRE )) return 1;
    unix_mutex_lock( &once->mutex );
    if (!once->done && func()) __atomic_store_n( &once->done, 1, __ATOMIC_RELEASE );
    unix_mutex_unlock( &once->mutex );
    return __atomic_load_n( &once->done, __ATOMIC_ACQUIRE );
}

#endif /* __WINE_WINE_UNIX_PROCESS_H */
