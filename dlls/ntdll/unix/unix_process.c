/*
 * The records of the Windows processes that share one Unix process, for Paneport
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
#pragma makedep unix
#endif

#include "config.h"

#include <assert.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#elif defined(__linux__)
#include <malloc.h>
#endif

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "ntuser.h"
#include "unix_private.h"
#include "wine/list.h"
#include "wine/paneport.h"
#include "wine/server_paneport.h"
#include "wine/unix_paneport.h"

/* The record of the one Windows process outside of single-process mode, and of the code that runs
 * before the first thread has its data, such as the parsing of the command line. In single-process
 * mode it is the session's own: a thread that belongs to no process works for all of them. */
struct ntdll_process first_process =
{
    .unix_process.slot = 0,
    .threads = LIST_INIT( first_process.threads ),
    .background_sends = LIST_INIT( first_process.background_sends ),
    NTDLL_PROCESS_INIT
};

/* set once thread_data_key exists: a key that nobody made may name another library's data */
BOOL thread_data_key_valid;

/* A Unix library that keeps state of a process or that has an entry point of its own. The record
 * holds a reference to the library, so that its state stays while a process has any. */
struct unix_library
{
    struct list          entry;
    void                *handle;     /* as dlopen returns it, one for each library */
    BOOL                 init_done;  /* __wine_unix_lib_init ran */
    unix_process_init_t *init;       /* __wine_unix_process_init, or NULL */
    unix_process_reap_t *reap;       /* __wine_unix_process_reap, or NULL */
    ULONG64              processes;  /* the slots of the processes that have state in it */
};

static struct list unix_libraries = LIST_INIT( unix_libraries );
static pthread_mutex_t unix_library_mutex = PTHREAD_MUTEX_INITIALIZER;


/***********************************************************************
 *           __wine_unix_process
 *
 * The record of the calling thread's process, for a thread that has no TEB in its thread-specific
 * data yet, and on the systems where the TEB is not found there (wine/unix_process.h).
 */
DECLSPEC_EXPORT struct unix_process *__wine_unix_process(void)
{
    struct thread_data *data = thread_data_key_valid ? get_thread_data() : NULL;

    return data ? &data->process->unix_process : &first_process.unix_process;
}


/***********************************************************************
 *           __wine_unix_lock_enter_type
 *
 * Counts a lock that the calling thread is about to take. A thread without thread data is no
 * Windows thread, or runs a process's first steps, where nothing ends it.
 */
DECLSPEC_EXPORT void __wine_unix_lock_enter_type( enum unix_lock_type type, void *lock )
{
    enter_unix_lock_type( type, lock );
}


/***********************************************************************
 *           __wine_unix_lock_leave_type
 */
DECLSPEC_EXPORT void __wine_unix_lock_leave_type( void *lock )
{
    leave_unix_lock_type( lock );
}


/***********************************************************************
 *           __wine_unix_lock_held
 *
 * How often the calling thread holds a lock, as far as the list of its locks reaches. Not for a
 * signal handler, which counts as a lock without a place in the list.
 */
DECLSPEC_EXPORT int __wine_unix_lock_held( void *lock )
{
    struct thread_data *data = thread_data_key_valid ? get_thread_data() : NULL;
    int i, count = 0;

    if (!data) return 0;
    for (i = 0; i < data->lock_depth && i < ARRAY_SIZE(data->locks); i++)
        if (data->locks[i].lock == lock) count++;
    return count;
}


/***********************************************************************
 *           forget_unix_lock
 *
 * Takes a lock that is not the last one off the list of those that the calling thread holds. The
 * caller lowers their number.
 */
void forget_unix_lock( struct thread_data *data, void *lock )
{
    int i, last = min( data->lock_depth, ARRAY_SIZE(data->locks) ) - 1;

    for (i = last; i >= 0; i--) if (data->locks[i].lock == lock) break;
    if (i < 0) return;  /* the list is full, and the lock did not fit */
    for (; i < last; i++) data->locks[i] = data->locks[i + 1];
    /* the next one did not fit either, so that nobody knows it */
    data->locks[last].lock = NULL;
    data->locks[last].type = UNIX_LOCK_SECTION;
}


/***********************************************************************
 *           paneport_fault_in_call
 *
 * A system call of single-process mode crashed, and goes back to its program with the exception's
 * code. The locks that the call holds would stay held for the other processes too, so this gives
 * them back, and takes the signals off mask that the call blocked. What a lock guards may be half
 * changed, as it is upstream after such a crash. A thread that has been ended leaves on its way back
 * to the program, so neither a wait of the call nor its last lock is a place for that any more.
 */
void paneport_fault_in_call( struct thread_data *data, const EXCEPTION_RECORD *rec, sigset_t *mask )
{
    int i, depth = data->lock_depth - data->signal_depth;

    end_parked_wait( data );
    for (i = 1; i < NSIG; i++) if (sigismember( &server_block_set, i ) == 1) sigdelset( mask, i );
    if (depth <= data->guest_lock_depth) return;

    paneport_log( PP_WINE_LOG_ERROR, "a system call of thread %04x crashed with %d locks held: exception %x at %p",
                  (unsigned int)data->tid, depth - data->guest_lock_depth, (unsigned int)rec->ExceptionCode,
                  rec->ExceptionAddress );
    while (depth > data->guest_lock_depth)
    {
        if (--depth >= ARRAY_SIZE(data->locks)) paneport_fatal( "a system call crashed with too many locks" );
        switch (data->locks[depth].type)
        {
        case UNIX_LOCK_MUTEX:
            pthread_mutex_unlock( data->locks[depth].lock );
            break;
#ifdef __APPLE__
        case UNIX_LOCK_UNFAIR:
            os_unfair_lock_unlock( data->locks[depth].lock );
            break;
#endif
        default:
            break;
        }
    }
    data->lock_depth = depth + data->signal_depth;
    data->leaving = FALSE;
}


#ifdef __APPLE__

/***********************************************************************
 *           paneport_abort
 *
 * Raises SIGABRT for the two functions below, and for those that may not write to the log or have
 * written why they end the app: a crash record takes the last error in the log as its message. The
 * mark tells the handler that the signal does not come from the C library's own abort.
 */
void DECLSPEC_NORETURN paneport_abort(void)
{
    struct thread_data *data = thread_data_key_valid ? get_thread_data() : NULL;
    sigset_t set;

    if (data) data->own_abort = TRUE;
    sigemptyset( &set );
    sigaddset( &set, SIGABRT );
    pthread_sigmask( SIG_UNBLOCK, &set, NULL );
    raise( SIGABRT );
    /* the handler of a program's thread does not come back here, so this is the end of the app */
    signal( SIGABRT, SIG_DFL );
    for (;;) raise( SIGABRT );
}


/***********************************************************************
 *           log_abort
 *
 * Says in the log what gave up and where.
 */
static void log_abort( const char *text, char *caller )
{
    struct thread_data *data = thread_data_key_valid ? get_thread_data() : NULL;
    const char *library = NULL;
    Dl_info info = { 0 };

    if (data && data->signal_depth) return;  /* a handler may have interrupted the log or the loader */
    if (dladdr( caller, &info )) library = strrchr( info.dli_fname, '/' );
    paneport_log( PP_WINE_LOG_ERROR, "thread %04x: %s at %s+0x%lx", data ? (unsigned int)data->tid : 0,
                  text, library ? library + 1 : "?", (unsigned long)(caller - (char *)info.dli_fbase) );
}


/***********************************************************************
 *           abort
 *
 * Takes the place of the C library's abort in this library and in every Unix library that links it,
 * winemetal.so of the graphics layer and LLVM in it among them: each finds this one first.
 *
 * Apple's abort blocks the signals of all other threads before it raises its own. Upstream that is
 * the end of one process anyway. In single-process mode the handler sends the thread back to its
 * program, and every other thread would stand still at its next fault, for ever. This one leaves the
 * other threads alone, so only the system call fails in which it was called. A thread of the host or
 * of the server has no call to go back to, and the app ends, as with the C library's. A system thread
 * of Wine, such as the timer thread of the sound driver, ends its process, or the app when it holds a
 * lock.
 */
DECLSPEC_EXPORT void DECLSPEC_NORETURN abort(void)
{
    log_abort( "abort called", __builtin_return_address( 0 ) );
    paneport_abort();
}


/***********************************************************************
 *           __assert_rtn
 *
 * What a failed assertion calls. The C library's ends in its own abort.
 */
DECLSPEC_EXPORT void DECLSPEC_NORETURN __assert_rtn( const char *func, const char *file, int line, const char *expr )
{
    char text[400];

    snprintf( text, sizeof(text), "assertion failed: %s, function %s, %s:%d", expr, func, file, line );
    fprintf( stderr, "wine: %s\n", text );
    log_abort( text, __builtin_return_address( 0 ) );
    paneport_abort();
}

#endif


/***********************************************************************
 *           __wine_unix_begin_wait
 *
 * Starts a wait of the calling thread in which it may be ended. Returns 0 when it has been ended and
 * holds a lock: it must give that back at once then.
 */
DECLSPEC_EXPORT int __wine_unix_begin_wait(void)
{
    struct thread_data *data = thread_data_key_valid ? get_thread_data() : NULL;

    return !data || begin_parked_wait( data );
}


/***********************************************************************
 *           __wine_unix_end_wait
 */
DECLSPEC_EXPORT void __wine_unix_end_wait(void)
{
    struct thread_data *data = thread_data_key_valid ? get_thread_data() : NULL;

    if (data) end_parked_wait( data );
}


/***********************************************************************
 *           __wine_unix_thread_killed
 */
DECLSPEC_EXPORT int __wine_unix_thread_killed(void)
{
    struct thread_data *data = thread_data_key_valid ? get_thread_data() : NULL;

    return data && is_thread_killed( data );
}


/***********************************************************************
 *           __wine_unix_lock_enter
 */
DECLSPEC_EXPORT void __wine_unix_lock_enter(void)
{
    enter_unix_lock();
}


/***********************************************************************
 *           __wine_unix_lock_leave
 */
DECLSPEC_EXPORT void __wine_unix_lock_leave(void)
{
    leave_unix_lock();
}


/***********************************************************************
 *           find_process_hook
 *
 * An entry point that a library has for the start or the end of a process. dlsym also finds those of
 * the libraries that it needs, such as win32u's for a driver: what a record has already stays with
 * that record, so that it runs once. unix_library_mutex must be held by caller.
 */
static void *find_process_hook( void *handle, const char *name )
{
    void *hook = dlsym( handle, name );
    struct unix_library *library;

    LIST_FOR_EACH_ENTRY( library, &unix_libraries, struct unix_library, entry )
        if ((void *)library->init == hook || (void *)library->reap == hook) return NULL;
    return hook;
}


/***********************************************************************
 *           find_unix_library
 *
 * The record of a library that needs one, made at its first use. entry is the library's own entry
 * point, or NULL when it has only one for a process. Returns NULL for a library that needs no
 * record, and for lack of memory with a status. unix_library_mutex must be held by caller.
 */
static struct unix_library *find_unix_library( void *handle, void *entry, NTSTATUS *status )
{
    struct unix_library *library;
    unix_process_init_t *init;
    Dl_info info;

    LIST_FOR_EACH_ENTRY( library, &unix_libraries, struct unix_library, entry )
        if (library->handle == handle) return library;

    init = find_process_hook( handle, "__wine_unix_process_init" );
    if (!entry && !init) return NULL;
    if (!(library = calloc( 1, sizeof(*library) )))
    {
        *status = STATUS_NO_MEMORY;
        return NULL;
    }
    library->handle = handle;
    library->init   = init;
    library->reap   = find_process_hook( handle, "__wine_unix_process_reap" );
    /* a second reference, which nothing gives back: a library that was unloaded and loaded again
     * would have forgotten what its entry point did */
    if (dladdr( library->init ? (void *)library->init : entry, &info )) dlopen( info.dli_fname, RTLD_NOW );
    list_add_tail( &unix_libraries, &library->entry );
    return library;
}


/***********************************************************************
 *           init_unix_library
 *
 * Prepares a Unix library that the calling process has loaded: its own entry point runs once for
 * the library, and its entry point for a process once for each process.
 */
NTSTATUS init_unix_library( void *handle, NTSTATUS (*entry)(void) )
{
    struct unix_process *process = get_unix_process();
    struct unix_library *library;
    NTSTATUS status = STATUS_SUCCESS;

    unix_mutex_lock( &unix_library_mutex );
    if ((library = find_unix_library( handle, entry, &status )) && !library->init_done)
    {
        if (entry) status = entry();
        library->init_done = !status;
    }
    if (!status && library && library->init && !(library->processes & ((ULONG64)1 << process->slot)))
    {
        if (!(status = library->init( process ))) library->processes |= (ULONG64)1 << process->slot;
    }
    unix_mutex_unlock( &unix_library_mutex );
    return status;
}


/* The processes of single-process mode, where every Windows process is a group of threads of the
 * host's process. The table has a slot for each. A slot keeps what the host may ask of a process
 * after its end, until another process needs the slot. The first slot is the session's own record,
 * which a thread that belongs to no process gets.
 *
 * A process has two ends. The first is the server's, which Windows programs see: its last thread is
 * gone for the server, and the server reports the end with the exit code. The second is ours: its
 * last thread has left its stack, which is memory of the process. What upstream leaves to the
 * kernel at the end of a Unix process, the reaper does then: a thread of the session that belongs
 * to no process, takes no part in anything else, and ends no thread. */
struct process_slot
{
    struct ntdll_process *process;   /* the record, or NULL once nothing is left of the process */
    LONG64                handle;    /* the host's handle of the process */
    LONG                  client;    /* the number under which the server reports its end */
    LONG                  state;     /* its WINE_PANEPORT_PROCESS_ state, or 0 before the server has it */
    LONG                  exit_code; /* once the state is _EXITED */
    BOOL                  ending;    /* the host ended it, with end_code, before the server had it */
    unsigned int          end_code;
    unsigned int          reaped;    /* counts the processes that were reaped, to tell the oldest */
};

static struct process_slot process_slots[PROCESS_SLOTS] = { { &first_process } };

C_ASSERT( ARRAY_SIZE(process_slots) == 8 * sizeof(((struct unix_library *)0)->processes) );

/* Held to change what slot belongs to which process. Those who only read a slot take no lock: the
 * host may ask for a process while it holds a lock of its own, and the server's thread waits for no
 * lock that a thread of a program may hold. */
static pthread_mutex_t process_slots_mutex = PTHREAD_MUTEX_INITIALIZER;

static void close_std_fds( struct ntdll_process *process );
static void log_remaining_threads( struct ntdll_process *process, ULONG64 waited );

static int reaper_pipe[2] = { -1, -1 };  /* a byte in it wakes the reaper */
static LONG server_gone;                 /* the server's thread has left its main loop */

/* How often the reaper looks at a process that is ending, or at a thread that was ended by itself,
 * when it says which threads of an ended process remain, and how long it waits for what remains once
 * the server is gone, in milliseconds. */
#define REAPER_TICK      250
#define REAPER_PATIENCE  5000
#define REAPER_LAST_WAIT 2000

/* How long a process that ends itself waits for its other threads, in milliseconds. */
#define EXIT_PATIENCE    2000

/* How long the join of a thread waits for the system to end it, in microseconds: in the next thread of
 * the process that ends, and in the reaper, which comes back on its next tick. */
#define JOIN_PATIENCE        2000000
#define REAPER_JOIN_PATIENCE 100000

/* The stack size of a process's first thread. The stack carries only the process's start-up
 * code: signal_start_thread then switches to the kernel stack in the thread's data. 8 MiB, the
 * size of a main thread's stack, gives that code the room that it has upstream on Linux. */
#define PANEPORT_FIRST_STACK_SIZE (8 * 1024 * 1024)


/***********************************************************************
 *           get_milliseconds
 */
static ULONG64 get_milliseconds(void)
{
    struct timespec now;

    clock_gettime( CLOCK_MONOTONIC, &now );
    return (ULONG64)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}


/***********************************************************************
 *           get_process_slot
 */
static struct process_slot *get_process_slot( const struct ntdll_process *process )
{
    return &process_slots[process->unix_process.slot];
}


/***********************************************************************
 *           get_process_of_slot
 *
 * The caller knows that something of the process is left, such as a view that it found under the
 * lock of the memory: the record goes last.
 */
struct ntdll_process *get_process_of_slot( unsigned int slot )
{
    return ReadPointerAcquire( (void *const volatile *)&process_slots[slot].process );
}


/***********************************************************************
 *           alloc_process
 *
 * Makes the record of a new process, in a slot that no process has, or else in the slot of the
 * process that was reaped first.
 */
static struct ntdll_process *alloc_process( ULONG64 handle, unsigned int role )
{
    static LONG last_client;
    struct process_slot *slot, *found = NULL;
    struct ntdll_process *process;

    if (!(process = malloc( sizeof(*process) ))) return NULL;
    *process = (struct ntdll_process){ NTDLL_PROCESS_INIT, .role = role, .launched = !!handle };
    pthread_mutex_init( &process->fd_mutex, NULL );
    pthread_mutex_init( &process->dir_mutex, NULL );
    pthread_mutex_init( &process->threads_mutex, NULL );
    list_init( &process->threads );
    list_init( &process->background_sends );

    mutex_lock( &process_slots_mutex );
    for (slot = process_slots + 1; slot < process_slots + ARRAY_SIZE(process_slots); slot++)
    {
        if (slot->process) continue;
        if (!found || !slot->reaped || slot->reaped < found->reaped) found = slot;
        if (!slot->reaped) break;
    }
    if (found)
    {
        /* a query that is reading the slot sees that its handle has gone, and gives nothing back */
        __atomic_store_n( &found->handle, 0, __ATOMIC_SEQ_CST );
        InterlockedExchange( &found->state, 0 );
        InterlockedExchange( &found->exit_code, 0 );
        found->ending = FALSE;
        if (!++last_client) ++last_client;
        InterlockedExchange( &found->client, last_client );
        process->unix_process.slot = found - process_slots;
        InterlockedExchangePointer( (void **)&found->process, process );
        __atomic_store_n( &found->handle, handle, __ATOMIC_SEQ_CST );
    }
    mutex_unlock( &process_slots_mutex );

    if (!found)
    {
        paneport_log( PP_WINE_LOG_ERROR, "%u processes run already, and there is no room for another",
                      (unsigned int)ARRAY_SIZE(process_slots) - 1 );
        free( process );
        errno = EBUSY;
        return NULL;
    }
    return process;
}


/***********************************************************************
 *           free_process
 *
 * Frees the record of a process of which nothing else is left. Its slot goes on telling its exit
 * code, unless the server never knew the process.
 */
static void free_process( struct ntdll_process *process )
{
    static unsigned int reaped;
    struct process_slot *slot = get_process_slot( process );

    virtual_retire_process( process );  /* it may never have started */
    free( process->start_data );
    free( process->program_path );
    free( process->working_path );
    free( process->argv );
    free( process->wargv );
    mutex_lock( &process_slots_mutex );
    if (!slot->state) __atomic_store_n( &slot->handle, 0, __ATOMIC_SEQ_CST );
    slot->reaped = ++reaped;
    InterlockedExchangePointer( (void **)&slot->process, NULL );
    mutex_unlock( &process_slots_mutex );
    pthread_mutex_destroy( &process->fd_mutex );
    pthread_mutex_destroy( &process->dir_mutex );
    pthread_mutex_destroy( &process->threads_mutex );
    free( process );
}


/* The programs that the session's configuration names. Its lists are relative to the folder of the
 * title's files. The session's start copies them, and nothing changes them after that. */
static char *program_folder;     /* the folder as a Windows path, or NULL when both lists are empty */
static char *blocked_programs;   /* the programs that no process may start */
static char *helper_programs;    /* those that run as helpers */

/* The programs that Paneport's own rules name, by the name of the file alone, in lists of the same
 * form as those of the configuration. A # stands for a version: digits, with dots between them. */

/* Steam's client, which no session runs */
static const char steam_programs[] =
    "steam.exe\0"
    "steamwebhelper.exe\0";

/* the programs that games start beside themselves to report a crash, by the names on the pages of
 * those who make them (docs/design/pseudo-processes.md section 14 of Paneport's repository) */
static const char crash_reporters[] =
    "BsSndRpt.exe\0"
    "BsSndRpt64.exe\0"
    "BugSplatMonitor.exe\0"
    "BugSplatReporter.exe\0"
    "CrashReportClient.exe\0"
    "CrashSender#.exe\0"
    "crashpad_handler.exe\0"
    "sendrpt.exe\0"
    "sentry-crash.exe\0"
    "Sentry.CrashReporter.exe\0"
    "UnityCrashHandler32.exe\0"
    "UnityCrashHandler64.exe\0";

/* the installers of the runtimes that games carry, which run as helpers, by the names on the pages
 * of those who make them */
static const char installers[] =
    /* Visual C++ */
    "vc_redist.x64.exe\0"
    "vc_redist.x86.exe\0"
    "vcredist_x64.exe\0"
    "vcredist_x86.exe\0"
    /* DirectX */
    "D3D11Install.exe\0"
    "dxsetup.exe\0"
    "dxwebsetup.exe\0"
    /* the .NET Framework */
    "dotnetfx.exe\0"
    "dotnetfx3.exe\0"
    "dotnetfx3_x64.exe\0"
    "dotnetfx3setup.exe\0"
    "dotnetfx30SP1setup.exe\0"
    "dotnetfx35.exe\0"
    "dotnetfx35setup.exe\0"
    "dotNetFx40_Client_setup.exe\0"
    "dotNetFx40_Client_x86.exe\0"
    "dotNetFx40_Client_x86_x64.exe\0"
    "dotNetFx40_Full_setup.exe\0"
    "dotNetFx40_Full_x86.exe\0"
    "dotNetFx40_Full_x86_x64.exe\0"
    "dotNetFx40_Full_x86_x64_SC.exe\0"
    "dotNetFx45_Full_setup.exe\0"
    "dotNetFx45_Full_x86_x64.exe\0"
    "NDP#-KB#-Web.exe\0"
    "NDP#-KB#-x86-x64-AllOS-ENU.exe\0"
    "NDP#-x86-x64-AllOS-ENU.exe\0"
    "NetFx20SP1_x64.exe\0"
    "NetFx20SP1_x86.exe\0"
    /* .NET */
    "dotnet-runtime-#-win-x64.exe\0"
    "dotnet-runtime-#-win-x86.exe\0"
    "windowsdesktop-runtime-#-win-x64.exe\0"
    "windowsdesktop-runtime-#-win-x86.exe\0"
    /* what the Unreal Engine needs */
    "UE3Redist.exe\0"
    "UE4PrereqSetup_x64.exe\0"
    "UEPrereqSetup_x64.exe\0"
    /* PhysX and Windows Media Format */
    "PhysX-#-SystemSoftware.exe\0"
    "PhysX_#_SystemSoftware.exe\0"
    "wmfdist#.exe\0";

/* Wine's own programs in the Windows folder for which single-process mode has no use: the prefix's
 * template, the session's start and the drivers do what they are there for. Nobody could close the
 * window of the debugger on a phone, and a program that crashed ends without it. */
static const char wine_programs[] =
    "conhost.exe\0"
    "plugplay.exe\0"
    "rpcss.exe\0"
    "services.exe\0"
    "wineboot.exe\0"
    "winedbg.exe\0"
    "winedevice.exe\0"
    "winemenubuilder.exe\0";

/* the rules by which a program is refused, in their order */
enum refusal
{
    REFUSED_STEAM,
    REFUSED_ENTRY,
    REFUSED_REPORTER,
    REFUSED_WINE,
    REFUSAL_COUNT
};

static const char * const refusal_reasons[REFUSAL_COUNT] =
{
    "a program of Steam's client",
    "blocked by the title's entry",
    "a crash reporter",
    "of no use in single-process mode",
};

static LONG refusals[REFUSAL_COUNT];  /* how many programs each rule has refused */


/***********************************************************************
 *           copy_program_list
 */
static BOOL copy_program_list( char **ret, const char *list )
{
    const char *end = list;

    if (!list) return TRUE;
    while (*end) end += strlen( end ) + 1;
    if (!(*ret = malloc( end + 1 - list ))) return FALSE;
    memcpy( *ret, list, end + 1 - list );
    return TRUE;
}


/***********************************************************************
 *           paneport_set_program_lists
 *
 * Copies the lists of the session's configuration, when the session starts.
 */
BOOL paneport_set_program_lists( const struct wine_paneport_session *session )
{
    if (session->struct_size < sizeof(*session) || !session->install_folder) return TRUE;
    return (program_folder = strdup( session->install_folder )) &&
           copy_program_list( &blocked_programs, session->blocked_programs ) &&
           copy_program_list( &helper_programs, session->helper_programs );
}


/***********************************************************************
 *           get_program_folder
 *
 * The folder of the title's files as a real Unix path, or NULL. A program is compared by its real
 * path too, so that it is the same one through another drive, a link or a short name.
 */
static char *get_program_folder(void)
{
    static const char prefix[] = "\\??\\";
    UNICODE_STRING nt_name, true_name = { 0 };
    char *path, *unix_name = NULL, *ret = NULL;
    OBJECT_ATTRIBUTES attr;
    size_t len;

    if (!program_folder) return NULL;
    len = strlen( prefix ) + strlen( program_folder );
    if (!(path = malloc( len + 1 ))) return NULL;
    strcpy( path, prefix );
    strcat( path, program_folder );
    if ((nt_name.Buffer = malloc( (len + 1) * sizeof(WCHAR) )))
    {
        nt_name.Length = ntdll_umbstowcs( path, len, nt_name.Buffer, len ) * sizeof(WCHAR);
        nt_name.MaximumLength = nt_name.Length;
        InitializeObjectAttributes( &attr, &nt_name, OBJ_CASE_INSENSITIVE, 0, 0 );
        if (!get_nt_and_unix_names( &attr, &true_name, &unix_name, FILE_OPEN, FALSE ))
            ret = realpath( unix_name, NULL );
        free( nt_name.Buffer );
    }
    /* without the path, which would tell the host's log of the user's folders */
    if (!ret) paneport_log( PP_WINE_LOG_ERROR, "the folder of the title's files was not found, so its entry "
                            "names programs by the name of the file alone" );
    free( path );
    free( unix_name );
    free( true_name.Buffer );
    return ret;
}


/***********************************************************************
 *           is_listed_program
 *
 * Whether a list holds a program, given by its path below the folder with slashes, or by the name
 * of its file alone. The names differ from those in the list at most in the case of their letters.
 */
static BOOL is_listed_program( const char *list, const char *program, BOOL name_only )
{
    DWORD len = strlen( program ) + 1, list_len, i;
    WCHAR *name, *listed, *start;
    BOOL ret = FALSE;

    if (!list || !*list) return FALSE;
    if (!(name = malloc( len * sizeof(WCHAR) ))) return FALSE;
    ntdll_umbstowcs( program, len, name, len );
    for ( ; *list && !ret; list += strlen( list ) + 1)
    {
        list_len = strlen( list ) + 1;
        if (!(listed = malloc( list_len * sizeof(WCHAR) ))) break;
        ntdll_umbstowcs( list, list_len, listed, list_len );
        for (i = 0; listed[i]; i++) if (listed[i] == '\\') listed[i] = '/';
        start = name_only ? wcsrchr( listed, '/' ) : NULL;
        ret = !wcsicmp( name, start ? start + 1 : listed );
        free( listed );
    }
    free( name );
    return ret;
}


/***********************************************************************
 *           get_file_name
 */
static const char *get_file_name( const char *path )
{
    const char *name = strrchr( path, '/' );

    return name ? name + 1 : path;
}


/***********************************************************************
 *           to_ascii_lower
 */
static char to_ascii_lower( char c )
{
    return c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c;
}


/***********************************************************************
 *           is_ascii_digit
 */
static BOOL is_ascii_digit( char c )
{
    return c >= '0' && c <= '9';
}


/***********************************************************************
 *           is_listed_name
 *
 * Whether a list of our own, whose names are ASCII, holds the name of a file, without regard to
 * case. It needs no process, unlike is_listed_program, so that the host's launch can ask.
 */
static BOOL is_listed_name( const char *list, const char *name )
{
    const char *entry, *p;

    for ( ; *list; list += strlen( list ) + 1)
    {
        for (entry = list, p = name; *entry; entry++)
        {
            if (*entry == '#')
            {
                while (is_ascii_digit( *p ) || (*p == '.' && is_ascii_digit( p[1] ))) p++;
            }
            else if (to_ascii_lower( *entry ) != to_ascii_lower( *p )) break;
            else p++;
        }
        if (!*entry && !*p) return TRUE;
    }
    return FALSE;
}


/***********************************************************************
 *           has_option
 *
 * Whether a command line has an option, which begins with a slash and may go on with a value. It
 * does not count in a longer word, such as a path.
 */
static BOOL has_option( const UNICODE_STRING *cmdline, const char *option )
{
    unsigned int i, j, len = cmdline ? cmdline->Length / sizeof(WCHAR) : 0;

    for (i = 1; i < len; i++)
    {
        if (cmdline->Buffer[i - 1] != ' ' && cmdline->Buffer[i - 1] != '\t') continue;
        for (j = 0; option[j] && i + j < len; j++)
        {
            WCHAR c = cmdline->Buffer[i + j];

            if (c >= 0x80 || to_ascii_lower( c ) != option[j]) break;
        }
        if (!option[j]) return TRUE;
    }
    return FALSE;
}


/***********************************************************************
 *           is_refused_wine_program
 *
 * Whether a program is one of Wine's own, in the Windows folder, that a session has no use for.
 */
static BOOL is_refused_wine_program( const UNICODE_STRING *nt_name, const char *name,
                                     const UNICODE_STRING *cmdline )
{
    static const unsigned int folder_len = 15;  /* of \??\C:\windows\, with which system_dir begins */

    if (nt_name->Length < folder_len * sizeof(WCHAR) ||
        wcsnicmp( nt_name->Buffer, system_dir, folder_len )) return FALSE;
    if (is_listed_name( wine_programs, name )) return TRUE;
    /* the desktop's window and a file that is no program: the drivers and the program itself have
     * to do with those here */
    if (is_listed_name( "explorer.exe\0", name )) return has_option( cmdline, "/desktop" );
    if (is_listed_name( "start.exe\0", name )) return has_option( cmdline, "/exec" );
    return FALSE;
}


/***********************************************************************
 *           paneport_check_program
 *
 * What the session says of a program that a process is about to start, or that the host launched,
 * given by its resolved names: whether it may run, and what it is to the session. The first rule
 * that names the program decides.
 */
NTSTATUS paneport_check_program( const UNICODE_STRING *nt_name, const char *unix_name,
                                 const UNICODE_STRING *cmdline, unsigned int *role )
{
    char *folder = get_program_folder(), *program = realpath( unix_name, NULL );
    const char *real_name = get_file_name( program ? program : unix_name );
    const char *name = get_file_name( unix_name ), *in_folder = NULL;
    enum refusal refusal = REFUSAL_COUNT;
    BOOL name_only = program_folder && (!folder || !program);
    size_t len;

    /* Without the folder, any program of a listed name counts as the listed one: a program that the
     * title's entry blocks must not run because the folder is wrong. */
    if (name_only) in_folder = real_name;
    else if (folder && (len = strlen( folder )) && !strncmp( program, folder, len ) &&
             program[len] == '/') in_folder = program + len + 1;

    /* a link counts under its own name and under that of the file */
    if (is_listed_name( steam_programs, name ) || is_listed_name( steam_programs, real_name ))
        refusal = REFUSED_STEAM;
    else if (in_folder && is_listed_program( blocked_programs, in_folder, name_only ))
        refusal = REFUSED_ENTRY;
    else if (is_listed_name( crash_reporters, real_name ))
        refusal = REFUSED_REPORTER;
    else if (is_refused_wine_program( nt_name, name, cmdline ))
        refusal = REFUSED_WINE;
    else if (role)
    {
        if ((in_folder && is_listed_program( helper_programs, in_folder, name_only )) ||
            is_listed_name( installers, real_name )) *role = WINE_PANEPORT_ROLE_HELPER;
        else *role = WINE_PANEPORT_ROLE_TITLE;
    }

    if (refusal != REFUSAL_COUNT)
    {
        InterlockedIncrement( &refusals[refusal] );
        /* the name of the file alone: a path would tell the host's log of the user's folders */
        paneport_log( PP_WINE_LOG_INFO, "process %04x may not start %s: %s",
                      (unsigned int)get_process()->pid, real_name, refusal_reasons[refusal] );
    }
    free( program );
    free( folder );
    return refusal != REFUSAL_COUNT ? STATUS_ACCESS_DENIED : STATUS_SUCCESS;
}


/***********************************************************************
 *           paneport_log_refusals
 *
 * Says in the host's log how many programs each rule has refused since the session's start.
 */
void paneport_log_refusals(void)
{
    LONG count[REFUSAL_COUNT], all = 0;
    unsigned int i;

    for (i = 0; i < REFUSAL_COUNT; i++) all += count[i] = ReadAcquire( &refusals[i] );
    if (all) paneport_log( PP_WINE_LOG_INFO, "refused programs: steam %d entry %d crash_reporter %d wine %d",
                           (int)count[REFUSED_STEAM], (int)count[REFUSED_ENTRY],
                           (int)count[REFUSED_REPORTER], (int)count[REFUSED_WINE] );
}


/***********************************************************************
 *           is_refused_launch
 *
 * Whether the host's launch names a program that no session runs, by the name in the launch or by
 * that of the file behind a link. It needs no process, so that none is made. The launched program's
 * first thread checks the resolved name again, by all rules.
 */
static BOOL is_refused_launch( const struct wine_paneport_launch *launch )
{
    char *path = NULL, *program = NULL, *p;
    BOOL ret;

    if (launch->program_folder && asprintf( &path, "%s/%s", launch->program_folder, launch->program ) == -1)
        path = NULL;
    if (path) program = realpath( path, NULL );
    free( path );
    ret = program && is_listed_name( steam_programs, get_file_name( program ));
    free( program );

    if (!ret && (path = strdup( launch->program )))
    {
        for (p = path; *p; p++) if (*p == '\\') *p = '/';
        ret = is_listed_name( steam_programs, get_file_name( path ));
        free( path );
    }
    return ret;
}


/***********************************************************************
 *           init_thread_data_key
 *
 * Makes the key under which each thread finds its data. The first caller is the start of the
 * session in single-process mode, before any thread but its own needs the key, and else the start
 * of the memory manager.
 */
void init_thread_data_key(void)
{
    if (thread_data_key_valid) return;
    if (pthread_key_create( &thread_data_key, NULL ))
    {
        fprintf( stderr, "wine: failed to create the key of the thread data\n" );
        if (paneport_mode) paneport_fatal( "the key of the thread data could not be created" );
        exit( 1 );
    }
    thread_data_key_valid = TRUE;
}


/***********************************************************************
 *           alloc_start_data
 *
 * The data of a process's first thread until it has its thread data, which lies in the process's
 * memory: it finds its process there from its first step on. It is the first entry in the
 * process's list of threads.
 */
static struct thread_data *alloc_start_data( struct ntdll_process *process )
{
    struct thread_data *data;

    if (!(data = calloc( 1, sizeof(*data) ))) return NULL;
    data->request_fd = data->reply_fd = data->wait_fd[0] = data->wait_fd[1] = data->alert_fd = -1;
    data->process = process;
    process->start_data = data;
    process->live_threads = 1;
    list_add_tail( &process->threads, &data->thread_entry );
    return data;
}


/***********************************************************************
 *           paneport_bind_first_thread
 *
 * Puts the thread data of a process's first thread, the calling one, in the place of the data
 * with which it started.
 */
void paneport_bind_first_thread( struct thread_data *data, struct thread_data *start )
{
    struct ntdll_process *process = data->process;

    data->pthread_id = start->pthread_id;
    mutex_lock( &process->threads_mutex );
    list_remove( &start->thread_entry );
    list_add_tail( &process->threads, &data->thread_entry );
    process->start_data = NULL;
    mutex_unlock( &process->threads_mutex );
    free( start );
}


/***********************************************************************
 *           paneport_add_thread
 *
 * Counts a thread for its process before it is created, so that the process's memory stays until
 * the thread has left it, however soon it does.
 */
void paneport_add_thread( struct thread_data *data )
{
    struct ntdll_process *process = data->process;

    InterlockedIncrement( &process->live_threads );
    mutex_lock( &process->threads_mutex );
    list_add_tail( &process->threads, &data->thread_entry );
    mutex_unlock( &process->threads_mutex );
}


/***********************************************************************
 *           paneport_remove_thread
 *
 * Undoes paneport_add_thread for a thread that could not be created.
 */
void paneport_remove_thread( struct thread_data *data )
{
    struct ntdll_process *process = data->process;

    mutex_lock( &process->threads_mutex );
    list_remove( &data->thread_entry );
    mutex_unlock( &process->threads_mutex );
    InterlockedDecrement( &process->live_threads );
}


/***********************************************************************
 *           claim_thread
 *
 * Takes a thread off its process's list for the caller, which then joins it. Returns FALSE when
 * another has taken it.
 */
static BOOL claim_thread( struct thread_data *data )
{
    struct ntdll_process *process = data->process;
    struct thread_data *other;
    BOOL ret = FALSE;

    mutex_lock( &process->threads_mutex );
    LIST_FOR_EACH_ENTRY( other, &process->threads, struct thread_data, thread_entry )
    {
        if (other != data) continue;
        list_remove( &data->thread_entry );
        ret = TRUE;
        break;
    }
    mutex_unlock( &process->threads_mutex );
    return ret;
}


/***********************************************************************
 *           put_thread_back
 *
 * Undoes claim_thread for a thread that the system has not ended yet.
 */
static void put_thread_back( struct thread_data *data )
{
    struct ntdll_process *process = data->process;

    mutex_lock( &process->threads_mutex );
    list_add_tail( &process->threads, &data->thread_entry );
    mutex_unlock( &process->threads_mutex );
}


/***********************************************************************
 *           paneport_free_thread
 *
 * Joins a thread of the calling thread's process that has left, and frees its data. The reaper
 * joins a thread that was killed. One that takes too long here keeps its data until the process ends.
 */
void paneport_free_thread( struct thread_data *data )
{
    if (!data->pthread_id || !claim_thread( data )) return;
    if (paneport_join_thread( data, JOIN_PATIENCE )) virtual_free_thread_data( data );
    else put_thread_back( data );
}


/***********************************************************************
 *           paneport_thread_left
 *
 * The first step of the end of the calling thread. From here on whoever joins the thread waits only
 * for its last steps.
 */
void paneport_thread_left( struct thread_data *data )
{
    struct ntdll_process *process = data->process;
    BOOL aborted = data->aborted;

    mutex_lock( &process->threads_mutex );
    data->left = TRUE;
    mutex_unlock( &process->threads_mutex );
    /* the reaper frees the record once the count is 0 and it has joined this thread */
    if (!InterlockedDecrement( &process->live_threads ) || aborted) paneport_wake_reaper();
}


/***********************************************************************
 *           paneport_wait_for_threads
 *
 * Waits until the other threads of a process that ends itself have left. The server has ended them,
 * but a thread that runs a call of a Unix library leaves only once the call is done. Returns FALSE
 * when one of them takes too long.
 */
BOOL paneport_wait_for_threads(void)
{
    struct thread_data *data = get_thread_data();
    struct ntdll_process *process = data->process;
    ULONG64 waited, start = get_milliseconds();

    while (ReadAcquire( &process->live_threads ) > 1)
    {
        if ((waited = get_milliseconds() - start) >= EXIT_PATIENCE)
        {
            log_remaining_threads( process, waited );
            return FALSE;
        }
        if (!begin_parked_wait( data )) return FALSE;
        usleep( waited < 20 ? 500 : 5000 );
        end_parked_wait( data );
    }
    return TRUE;
}


/***********************************************************************
 *           join_threads
 *
 * Joins the threads of a process that nobody has joined yet: all of them once the last one has
 * left, and else those that were killed, which no thread of the process joins. Their memory stays
 * until it goes with the rest of the process's: other threads still use what a killed thread left on
 * its stack, such as its entry in the lists of ntdll's waits on addresses. Returns FALSE when the
 * system has not ended one of them yet.
 */
static BOOL join_threads( struct ntdll_process *process, BOOL all )
{
    struct list joinable = LIST_INIT( joinable );
    struct thread_data *data, *next;
    BOOL ret = TRUE;

    mutex_lock( &process->threads_mutex );
    LIST_FOR_EACH_ENTRY_SAFE( data, next, &process->threads, struct thread_data, thread_entry )
    {
        if (!all && !(data->left && data->aborted)) continue;
        list_remove( &data->thread_entry );
        list_add_tail( &joinable, &data->thread_entry );
    }
    mutex_unlock( &process->threads_mutex );

    LIST_FOR_EACH_ENTRY_SAFE( data, next, &joinable, struct thread_data, thread_entry )
    {
        /* one that takes long is enough to come back later: the others get no more time then, and
         * it gets none on the next visit */
        if (paneport_join_thread( data, ret && !data->joined ? REAPER_JOIN_PATIENCE : 0 )) continue;
        list_remove( &data->thread_entry );
        put_thread_back( data );
        ret = FALSE;
    }
    return ret;
}


/***********************************************************************
 *           paneport_wake_reaper
 *
 * Any thread, a signal handler too.
 */
void paneport_wake_reaper(void)
{
    int saved_errno = errno;
    char byte = 0;

    /* a pipe that is full wakes it as well */
    while (write( reaper_pipe[1], &byte, 1 ) == -1 && errno == EINTR) /* again */;
    errno = saved_errno;
}


/***********************************************************************
 *           run_reap_step
 *
 * Runs a step of a process's end in every Unix library that has not done it yet. Returns FALSE when
 * the reaper has to come back: it waits for no lock that a thread of another process may hold.
 */
static BOOL run_reap_step( struct ntdll_process *process, enum unix_process_reap step )
{
    struct unix_library *library;
    ULONG64 bit = 1;
    BOOL ret = TRUE;

    if (!unix_mutex_trylock( &unix_library_mutex )) return FALSE;
    LIST_FOR_EACH_ENTRY( library, &unix_libraries, struct unix_library, entry )
    {
        if (!(process->reaped[step] & bit))
        {
            if (library->reap && !library->reap( &process->unix_process, step )) ret = FALSE;
            else
            {
                process->reaped[step] |= bit;
                if (step == UNIX_PROCESS_REAP_FREE)
                    library->processes &= ~((ULONG64)1 << process->unix_process.slot);
            }
        }
        bit <<= 1;
    }
    unix_mutex_unlock( &unix_library_mutex );
    return ret;
}


#ifdef ProcessPaneportHarnessCall
static LONG harness_late_ends;  /* how often the function below was called */
#endif

/***********************************************************************
 *           log_remaining_threads
 */
static void log_remaining_threads( struct ntdll_process *process, ULONG64 waited )
{
    struct thread_data *data;
    char text[256];
    size_t len = 0;
    int count = 0;

#ifdef ProcessPaneportHarnessCall
    InterlockedIncrement( &harness_late_ends );
#endif
    text[0] = 0;
    mutex_lock( &process->threads_mutex );
    LIST_FOR_EACH_ENTRY( data, &process->threads, struct thread_data, thread_entry )
    {
        if (data->left && !data->joined) continue;
        if (len < sizeof(text) - 12)
            len += snprintf( text + len, sizeof(text) - len, " %04x", (unsigned int)data->tid );
        count++;
    }
    mutex_unlock( &process->threads_mutex );
    paneport_log( PP_WINE_LOG_WARNING, "process %04x: %d threads have not left %llu ms after its end:%s",
                  (unsigned int)process->pid, count, (unsigned long long)waited, text );
}


/***********************************************************************
 *           log_process_memory
 *
 * Says in the host's log what memory a process that ended has, before it goes, and how often the
 * threads of all processes had to wait for one another at the lock of the memory. The last three
 * numbers are what the process has in the host's JIT code pool; paneport_log_counters says what all
 * of them have there.
 */
static void log_process_memory( const struct ntdll_process *process )
{
    struct wine_process_memory_stats memory;
    struct wine_address_space_stats stats;

    virtual_get_process_stats( process, &memory );
    virtual_get_address_space_stats( &stats );
    paneport_log( PP_WINE_LOG_INFO, "process memory: process %04x views %llu bytes %llu mutex_locks %llu "
                  "mutex_waits %llu code_bytes %llu code_budget %llu image_bytes %llu",
                  (unsigned int)process->pid, (unsigned long long)memory.views,
                  (unsigned long long)memory.bytes, (unsigned long long)stats.mutex_locks,
                  (unsigned long long)stats.mutex_waits, (unsigned long long)memory.code_bytes,
                  (unsigned long long)memory.code_budget, (unsigned long long)memory.image_bytes );
}


/***********************************************************************
 *           interrupt_threads
 *
 * Interrupts the threads of a process that the server has ended, or all of them once the process
 * itself has, again on each tick until they have left. A process that runs on has some after a
 * TerminateThread, and one that ends itself goes on in the thread that asked for it, which nobody
 * has ended. Returns FALSE when no such thread is left.
 */
static BOOL interrupt_threads( struct ntdll_process *process, BOOL ended )
{
    ULONG64 now = get_milliseconds();
    struct thread_data *data;
    BOOL due, found = FALSE;

    /* the server has interrupted them just now */
    if (!process->interrupt_time) process->interrupt_time = now;
    due = now - process->interrupt_time >= REAPER_TICK;
    if (due) process->interrupt_time = now;

    /* a thread needs the mutex for its first step out, so none leaves meanwhile */
    mutex_lock( &process->threads_mutex );
    LIST_FOR_EACH_ENTRY( data, &process->threads, struct thread_data, thread_entry )
    {
        if (data->left || (!ended && !paneport_is_killed( data ))) continue;
        if (due) paneport_interrupt_again( data );
        found = TRUE;
    }
    mutex_unlock( &process->threads_mutex );
    if (!found) process->interrupt_time = 0;
    return found;
}


/***********************************************************************
 *           reap_process
 *
 * Takes the end of a process as far as it goes now. Returns TRUE when there is more to do later,
 * and FALSE for a process that runs on, with no thread that was ended, or of which nothing is left.
 */
static BOOL reap_process( struct process_slot *slot, BOOL last )
{
    struct ntdll_process *process = slot->process;
    BOOL ended = last || ReadAcquire( &slot->state ) == WINE_PANEPORT_PROCESS_EXITED;
    BOOL left = !ReadAcquire( &process->live_threads );
    BOOL joined = join_threads( process, left );

    if (!ended && !ReadAcquire( &process->exiting )) return interrupt_threads( process, FALSE ) || !joined;
    if (!joined) left = FALSE;

    if (ended && !process->end_seen)
    {
        process->end_seen = TRUE;
        process->end_time = get_milliseconds();
        process->reaped[UNIX_PROCESS_REAP_STOP] = 0;  /* it may have started something since its exit */
        process->interrupt_time = process->end_time;  /* the server interrupted them just now */
        virtual_retire_process( process );
    }
    if (!left) interrupt_threads( process, ended );
    run_reap_step( process, UNIX_PROCESS_REAP_STOP );
    if (!ended) return TRUE;
    run_reap_step( process, UNIX_PROCESS_REAP_ENDED );

    if (!left)
    {
        ULONG64 waited = get_milliseconds() - process->end_time;

        if (!process->fds_dropped) process->fds_dropped = server_drop_process_fds( process );
        if (waited >= REAPER_PATIENCE && !process->end_logged)
        {
            log_remaining_threads( process, waited );
            process->end_logged = TRUE;
        }
        return TRUE;
    }

    if (!process->counters_logged)
    {
        if (process->late_ends)
            paneport_log( PP_WINE_LOG_INFO, "process %04x: %d threads were joined before the system had "
                          "ended them, which took %d us more in all", (unsigned int)process->pid,
                          (int)process->late_ends, (int)process->late_end_us );
        log_process_memory( process );
        paneport_log_counters();
        process->counters_logged = TRUE;
    }
    if (!run_reap_step( process, UNIX_PROCESS_REAP_STOP ) ||
        !run_reap_step( process, UNIX_PROCESS_REAP_ENDED ) ||
        !run_reap_step( process, UNIX_PROCESS_REAP_FREE )) return TRUE;
    /* the memory goes a part at a time, so that the threads of the others wait for one part at most */
    while (virtual_reap_process( process, 64 )) /* again */;
    file_reap_process( process );
    sync_reap_process( process );
    socket_reap_process( process );
    close_std_fds( process );  /* of a process whose server went before it could wrap them */
    server_reap_process( process );
    free_process( process );
    return FALSE;
}


/***********************************************************************
 *           reaper_main
 */
static void reaper_main( void *unused )
{
    ULONG64 last_wait = 0;
    BOOL last, waiting;
    unsigned int i;

    for (;;)
    {
        struct pollfd pollfd = { .fd = reaper_pipe[0], .events = POLLIN };
        char buffer[64];

        while (read( reaper_pipe[0], buffer, sizeof(buffer) ) > 0) /* more */;
        last = ReadAcquire( &server_gone );
        waiting = FALSE;
        for (i = 1; i < ARRAY_SIZE(process_slots); i++)
        {
            /* the state comes second: a slot that a new process gets loses its state first */
            if (!ReadPointerAcquire( (void *const volatile *)&process_slots[i].process )) continue;
            /* before the server has the process, its record is the launch's */
            if (!ReadAcquire( &process_slots[i].state )) continue;
            waiting |= reap_process( &process_slots[i], last );
        }
        if (last)
        {
            if (!last_wait) last_wait = get_milliseconds();
            if (!waiting || get_milliseconds() - last_wait >= REAPER_LAST_WAIT) break;
        }
        poll( &pollfd, 1, waiting ? REAPER_TICK : -1 );
    }

    if (!waiting) return;
    for (i = 1; i < ARRAY_SIZE(process_slots); i++)
    {
        struct ntdll_process *process = process_slots[i].process;
        ULONG64 handle = ReadAcquire64( &process_slots[i].handle );

        if (!ReadAcquire( &process_slots[i].state ) || !process) continue;
        if (!process->end_logged) log_remaining_threads( process, get_milliseconds() - process->end_time );
        if (handle) __wine_paneport_get_bridge()->process_left( handle );
    }
    paneport_log_counters();
}


/***********************************************************************
 *           paneport_start_reaper
 *
 * On the host's thread that starts the session. The host creates the thread and joins it at the
 * session's end, after the server's.
 */
int paneport_start_reaper(void)
{
    unsigned int i;

    if (pipe( reaper_pipe ) == -1) return PP_WINE_E_SYSTEM;
    for (i = 0; i < 2; i++)
    {
        fcntl( reaper_pipe[i], F_SETFD, FD_CLOEXEC );
        fcntl( reaper_pipe[i], F_SETFL, O_NONBLOCK );
    }
    return __wine_paneport_get_bridge()->start_thread( "wine.reaper", reaper_main, NULL );
}


/***********************************************************************
 *           paneport_server_ended
 *
 * On the server's thread, once it has left its main loop.
 */
void paneport_server_ended(void)
{
    InterlockedExchange( &server_gone, 1 );
    paneport_wake_reaper();
}


/***********************************************************************
 *           paneport_process_ended
 *
 * The server's report that a process ended, on the server's thread, once for each process that it
 * took. It takes no lock: a slot whose end is not reported yet keeps its process.
 */
void paneport_process_ended( unsigned int client, unsigned int id, unsigned int exit_code )
{
    struct process_slot *slot;

    for (slot = process_slots + 1; slot < process_slots + ARRAY_SIZE(process_slots); slot++)
    {
        ULONG64 handle = ReadAcquire64( &slot->handle );

        if (ReadAcquire( &slot->client ) != client) continue;
        if (ReadAcquire( &slot->state ) == WINE_PANEPORT_PROCESS_EXITED) continue;
        InterlockedExchange( &slot->exit_code, exit_code );
        InterlockedExchange( &slot->state, WINE_PANEPORT_PROCESS_EXITED );
        if (handle) __wine_paneport_get_bridge()->process_exited( handle, exit_code );
        paneport_wake_reaper();
        return;
    }
    paneport_log( PP_WINE_LOG_WARNING, "the server reported the end of process %04x, which nobody started", id );
}


/***********************************************************************
 *           paneport_process_started
 *
 * On the process's first thread, once the server knows the process and before its PE side
 * runs.
 */
void paneport_process_started(void)
{
    struct process_slot *slot = get_process_slot( get_process() );

    paneport_log_first_thread();
    InterlockedCompareExchange( &slot->state, WINE_PANEPORT_PROCESS_RUNNING, WINE_PANEPORT_PROCESS_STARTING );
    if (slot->handle) __wine_paneport_get_bridge()->process_started( slot->handle );
}


/***********************************************************************
 *           paneport_get_std_fds
 *
 * The descriptors of the process's standard handles, which get_initial_console wraps.
 */
void paneport_get_std_fds( int fds[3] )
{
    memcpy( fds, get_process()->std_fds, 3 * sizeof(*fds) );
}


/***********************************************************************
 *           close_std_fds
 */
static void close_std_fds( struct ntdll_process *process )
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(process->std_fds); i++)
    {
        if (process->std_fds[i] != -1) close( process->std_fds[i] );
        process->std_fds[i] = -1;
    }
}


/***********************************************************************
 *           paneport_close_std_fds
 *
 * Closes the launch's copies once the server holds its own.
 */
void paneport_close_std_fds(void)
{
    close_std_fds( get_process() );
}


/***********************************************************************
 *           paneport_start_failed
 *
 * Ends a process when there is no room for the data of its first thread, the calling one, which
 * returns to the caller of its main function after this. The server knows no thread of the process
 * yet, and reports its end once the socket is closed.
 */
void paneport_start_failed( struct thread_data *start )
{
    struct ntdll_process *process = start->process;
    int fd = process->fd_socket;

    paneport_log( PP_WINE_LOG_ERROR, "there is no room for the data of the first thread of a process" );
    close_std_fds( process );
    process->fd_socket = -1;
    paneport_thread_left( start );
    close( fd );
}


/***********************************************************************
 *           paneport_initial_directory
 *
 * The process's first current folder, as an NT path with a final backslash: the one that the
 * launch names, or its program's folder, as a launcher would choose it.
 */
WCHAR *paneport_initial_directory(void)
{
    const struct ntdll_process *process = get_process();
    const char *end, *path = process->working_path ? process->working_path : process->program_path;
    WCHAR *ret;
    size_t len;
    DWORD count;

    if (!path || !(end = strrchr( path, '\\' ))) return NULL;
    len = end - path + 1;
    if (!(ret = malloc( (len + 5) * sizeof(WCHAR) ))) return NULL;
    ascii_to_unicode( ret, "\\??\\", 4 );
    /* a character of more than one byte gives one WCHAR, or two, but never more than its bytes */
    count = ntdll_umbstowcs( path, len, ret + 4, len );
    ret[count + 4] = 0;
    return ret;
}


/***********************************************************************
 *           process_main
 *
 * The body of a process's first thread.
 */
static void *process_main( void *arg )
{
    struct thread_data *data = arg;

    data->pthread_id = pthread_self();
    if (pthread_setspecific( thread_data_key, data ))
        paneport_fatal( "the first thread of a process could not keep its data" );
    paneport_start_process();
    return NULL;
}


/***********************************************************************
 *           duplicate_std_fd
 */
static int duplicate_std_fd( int fd, int flags )
{
    if (fd < 0) return open( "/dev/null", flags | O_CLOEXEC );
    return fcntl( fd, F_DUPFD_CLOEXEC, 3 );
}


/***********************************************************************
 *           set_program_drive
 *
 * Maps the drive of the launches to a program's folder. The prefix has one such drive, so the
 * programs that run at the same time have to come from one folder. A launch that has not reached the
 * server yet counts too, because it will open its program there.
 */
static BOOL set_program_drive( const struct ntdll_process *process, const char *folder )
{
    char link[] = "dosdevices/?:", target[2048];
    struct process_slot *slot;
    unsigned int others = 0;
    BOOL ret = FALSE;
    int config_fd;
    ssize_t len;

    link[11] = PANEPORT_PROGRAM_DRIVE;
    if ((config_fd = open( config_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC )) == -1) return FALSE;
    mutex_lock( &process_slots_mutex );
    len = readlinkat( config_fd, link, target, sizeof(target) );
    if (len == strlen( folder ) && !memcmp( target, folder, len )) ret = TRUE;
    else
    {
        for (slot = process_slots + 1; slot < process_slots + ARRAY_SIZE(process_slots); slot++)
            if (slot->handle && slot->process != process &&
                ReadAcquire( &slot->state ) != WINE_PANEPORT_PROCESS_EXITED) others++;
        if (others) errno = EBUSY;
        else
        {
            unlinkat( config_fd, link, 0 );
            ret = !symlinkat( folder, config_fd, link );
        }
    }
    mutex_unlock( &process_slots_mutex );
    close( config_fd );
    return ret;
}


/***********************************************************************
 *           make_program_path
 *
 * The program as a Windows path: on the launches' drive when the launch names a folder.
 */
static char *make_program_path( const struct ntdll_process *process, const struct wine_paneport_launch *launch )
{
    char *ret, *p;

    if (!launch->program_folder) return strdup( launch->program );
    if (!set_program_drive( process, launch->program_folder )) return NULL;
    if (!(ret = malloc( strlen( launch->program ) + 4 ))) return NULL;
    sprintf( ret, "%c:\\%s", PANEPORT_PROGRAM_DRIVE - 'a' + 'A', launch->program );
    for (p = ret; *p; p++) if (*p == '/') *p = '\\';
    return ret;
}


/***********************************************************************
 *           get_working_folder
 *
 * The folder of a launch that the program starts in, or NULL when the launch names none or comes
 * from a host that does not know the member.
 */
static const char *get_working_folder( const struct wine_paneport_launch *launch )
{
    if (launch->struct_size < WINE_PANEPORT_LAUNCH_SIZE_V6) return NULL;
    return launch->working_folder;
}


/***********************************************************************
 *           count_wchars
 *
 * The WCHARs that the first bytes of a text of UTF-8 take: one for each character, two for one of
 * four bytes, and one for each byte that belongs to no character, which the conversion replaces.
 */
static size_t count_wchars( const char *text, size_t size )
{
    const unsigned char *p = (const unsigned char *)text, *end = p + size;
    size_t count = 0, len, i;

    while (p < end)
    {
        if (*p < 0xc2 || *p > 0xf4) len = 1;
        else len = *p < 0xe0 ? 2 : *p < 0xf0 ? 3 : 4;
        for (i = 1; i < len; i++) if (p + i >= end || (p[i] & 0xc0) != 0x80) len = 1;
        /* longer forms than needed, surrogates, and what lies past U+10FFFF */
        if (len > 1 && ((p[0] == 0xe0 && p[1] < 0xa0) || (p[0] == 0xed && p[1] > 0x9f) ||
                        (p[0] == 0xf0 && p[1] < 0x90) || (p[0] == 0xf4 && p[1] > 0x8f)))
            len = 1;
        count += len == 4 ? 2 : 1;
        p += len;
    }
    return count;
}


/***********************************************************************
 *           check_working_folder
 *
 * Whether a program can start in the folder: it lies below the drive of the launch, by names that
 * Windows takes as they are, and it fits into the current folder of Windows, MAX_PATH WCHARs with
 * the drive, the final backslash and the final null.
 */
static BOOL check_working_folder( const char *folder )
{
    const char *p, *name = folder;

    if (!strcmp( folder, "." )) return TRUE;
    for (p = folder; ; p++)
    {
        if (!*p || *p == '/' || *p == '\\')
        {
            /* Windows drops a dot and a space at the end of a name, so "." and ".." are none */
            if (p == name || p[-1] == '.' || p[-1] == ' ') return FALSE;
            if (!*p) break;
            name = p + 1;
        }
        else if ((unsigned char)*p < 0x20 || strchr( "<>:\"|?*", *p )) return FALSE;
    }
    return count_wchars( folder, p - folder ) <= MAX_PATH - 5;
}


/***********************************************************************
 *           check_own_folder
 *
 * Whether the folder that holds the program fits into the current folder of Windows too. Without
 * a folder of the launch the program names its drive itself.
 */
static BOOL check_own_folder( const struct wine_paneport_launch *launch )
{
    const char *p, *end = launch->program;

    for (p = launch->program; *p; p++) if (*p == '/' || *p == '\\') end = p;
    return count_wchars( launch->program, end - launch->program ) <=
           MAX_PATH - (launch->program_folder ? 5 : 2);
}


/***********************************************************************
 *           make_working_path
 *
 * The folder that the program starts in as a Windows path with a final backslash.
 */
static char *make_working_path( const char *folder )
{
    char *ret, *p;

    if (!(ret = malloc( strlen( folder ) + 5 ))) return NULL;
    sprintf( ret, "%c:\\", PANEPORT_PROGRAM_DRIVE - 'a' + 'A' );
    if (!strcmp( folder, "." )) return ret;
    strcat( ret, folder );
    strcat( ret, "\\" );
    for (p = ret; *p; p++) if (*p == '/') *p = '\\';
    return ret;
}


/***********************************************************************
 *           make_argv
 *
 * The arguments of the Wine loader for a program, in one block of memory.
 */
static char **make_argv( const char *program, const char *arguments, int *argc )
{
    size_t size = strlen( wineloader ) + 1 + strlen( program ) + 1;
    int count = 2, i = 0;
    const char *arg;
    char **argv, *p;

    if (arguments)
        for (arg = arguments; *arg; arg += strlen( arg ) + 1, count++) size += strlen( arg ) + 1;
    if (!(argv = malloc( (count + 1) * sizeof(*argv) + size ))) return NULL;
    p = (char *)(argv + count + 1);
    argv[i++] = p;
    p = stpcpy( p, wineloader ) + 1;
    argv[i++] = p;
    p = stpcpy( p, program ) + 1;
    if (arguments)
    {
        for (arg = arguments; *arg; arg += strlen( arg ) + 1)
        {
            argv[i++] = p;
            p = stpcpy( p, arg ) + 1;
        }
    }
    argv[i] = NULL;
    *argc = count;
    return argv;
}


/***********************************************************************
 *           set_process_starting
 *
 * The server has the first thread of a new process from here on, and ends the process if the host has
 * asked for that already.
 */
static void set_process_starting( struct process_slot *slot )
{
    BOOL ending;

    mutex_lock( &process_slots_mutex );
    /* a stop may already have ended the process */
    InterlockedCompareExchange( &slot->state, WINE_PANEPORT_PROCESS_STARTING, 0 );
    ending = slot->ending;
    mutex_unlock( &process_slots_mutex );
    if (ending) paneport_terminate_process( slot->client, slot->end_code );
}


/***********************************************************************
 *           connect_process
 *
 * Connects a new process to the server, which reports its end from now on, whether it starts or
 * not.
 */
static BOOL connect_process( struct ntdll_process *process )
{
    struct process_slot *slot = get_process_slot( process );
    int sockets[2];

    if (socketpair( AF_UNIX, SOCK_STREAM, 0, sockets ) == -1) return FALSE;
    fcntl( sockets[0], F_SETFD, FD_CLOEXEC );
    fcntl( sockets[1], F_SETFD, FD_CLOEXEC );
    process->fd_socket = sockets[0];
    if (!paneport_connect_server( sockets[1], slot->client, process->role ))
    {
        close( sockets[1] );
        errno = ECONNREFUSED;
        return FALSE;
    }
    set_process_starting( slot );
    return TRUE;
}


/***********************************************************************
 *           get_launch_error
 *
 * The bridge's code for the error that kept a launch from its start.
 */
static int32_t get_launch_error(void)
{
    if (errno == EBUSY) return PP_WINE_E_BUSY;
    if (errno == ENOMEM) return PP_WINE_E_OUT_OF_MEMORY;
    return PP_WINE_E_SYSTEM;
}


/***********************************************************************
 *           start_first_thread
 *
 * Starts the first thread of a process that the server knows. The reaper joins the thread, and
 * frees the record once the process has ended. Without a thread the server sees the client hang up,
 * which is the last thing here: it reports the process's end then, and the reaper frees the record.
 */
static BOOL start_first_thread( struct ntdll_process *process, struct thread_data *data )
{
    int fd = process->fd_socket;
    pthread_attr_t attr;
    pthread_t thread;
    BOOL created;

    pthread_attr_init( &attr );
    pthread_attr_setstacksize( &attr, PANEPORT_FIRST_STACK_SIZE );
    created = !pthread_create( &thread, &attr, process_main, data );
    pthread_attr_destroy( &attr );
    if (created) return TRUE;

    paneport_log( PP_WINE_LOG_ERROR, "the process's thread could not be created" );
    close_std_fds( process );
    process->fd_socket = -1;
    paneport_remove_thread( data );
    close( fd );
    return FALSE;
}


/* How long a new process waits for the memory of those that have ended, in milliseconds. */
#define NEW_PROCESS_WAIT 2000

/***********************************************************************
 *           paneport_wait_for_reaper
 *
 * Waits, before a process starts another one, for what is left of the processes that have ended. A
 * program that starts again then finds the memory of its last run free, its slots for images in the
 * host's pool above all, which are kept for good once there are more of them. A process with a
 * thread that stays holds nobody up.
 */
void paneport_wait_for_reaper(void)
{
    ULONG64 end = get_milliseconds() + NEW_PROCESS_WAIT;
    struct process_slot *slot;
    BOOL ending;

    for (;;)
    {
        ending = FALSE;
        mutex_lock( &process_slots_mutex );
        for (slot = process_slots + 1; slot < process_slots + ARRAY_SIZE(process_slots); slot++)
        {
            if (!slot->process || slot->process->end_logged) continue;
            if (ReadAcquire( &slot->state ) == WINE_PANEPORT_PROCESS_EXITED) ending = TRUE;
        }
        mutex_unlock( &process_slots_mutex );
        /* a thread that has been ended would wait for its own process, and the stop for it */
        if (!ending || get_milliseconds() >= end || is_thread_killed( get_thread_data() )) return;
        usleep( 2000 );
    }
}


/* The classes of generated code, as the session's configuration names them. The session's start sets
 * them, and nothing changes them after that. */
static enum code_class title_class   = CODE_CLASS_LARGE;
static enum code_class program_class = CODE_CLASS_MEDIUM;
static enum code_class helper_class  = CODE_CLASS_SMALL;


/***********************************************************************
 *           set_share
 */
static BOOL set_share( enum code_class *code_class, uint32_t share )
{
    switch (share)
    {
    case 0: return TRUE;
    case WINE_PANEPORT_SHARE_TINY:   *code_class = CODE_CLASS_TINY; return TRUE;
    case WINE_PANEPORT_SHARE_SMALL:  *code_class = CODE_CLASS_SMALL; return TRUE;
    case WINE_PANEPORT_SHARE_MEDIUM: *code_class = CODE_CLASS_MEDIUM; return TRUE;
    case WINE_PANEPORT_SHARE_LARGE:  *code_class = CODE_CLASS_LARGE; return TRUE;
    default: return FALSE;
    }
}


/***********************************************************************
 *           paneport_set_shares
 *
 * Takes the shares of the host's JIT code pool from the session's configuration, when the session
 * starts. FALSE for a value that is none.
 */
BOOL paneport_set_shares( const struct wine_paneport_session *session )
{
    if (session->struct_size < sizeof(*session)) return TRUE;
    return set_share( &title_class, session->title_share ) &&
           set_share( &program_class, session->program_share ) &&
           set_share( &helper_class, session->helper_share );
}


/***********************************************************************
 *           admit_process
 *
 * Has the memory manager keep room in the host's JIT code pool for the code that a new process will
 * generate, before the server gets to know the process. The title's program is the one that the host
 * launches for it, or the first one that the Dock host starts and that is no helper, since that is
 * the game or what starts the game.
 */
static BOOL admit_process( struct ntdll_process *process )
{
    const LONG client = get_process_slot( process )->client;
    enum code_class code_class = program_class;
    struct ntdll_process *parent;

    if (process->role == WINE_PANEPORT_ROLE_HELPER) code_class = helper_class;
    else if (process->launched)
    {
        if (process->role == WINE_PANEPORT_ROLE_TITLE) code_class = title_class;
    }
    else if ((parent = get_process())->role == WINE_PANEPORT_ROLE_DOCK_HOST &&
             !InterlockedCompareExchange( &parent->game_client, client, 0 )) code_class = title_class;

    if (!virtual_admit_process( process, code_class )) return TRUE;
    errno = ENOMEM;
    return FALSE;
}


/***********************************************************************
 *           paneport_new_process
 *
 * Takes the record of a process that the calling one is about to start. client receives the number
 * under which the server gets to know the process.
 */
NTSTATUS paneport_new_process( unsigned int role, struct ntdll_process **ret, unsigned int *client )
{
    struct ntdll_process *process;

    if (!(process = alloc_process( 0, role ))) return STATUS_INSUFFICIENT_RESOURCES;
    if (!alloc_start_data( process ))
    {
        free_process( process );
        return STATUS_NO_MEMORY;
    }
    if (!admit_process( process ))
    {
        paneport_drop_process( process );
        return STATUS_NO_MEMORY;
    }
    *client = get_process_slot( process )->client;
    *ret = process;
    return STATUS_SUCCESS;
}


C_ASSERT( WINE_PANEPORT_ROLE_TITLE == PP_WINE_ROLE_TITLE );
C_ASSERT( WINE_PANEPORT_ROLE_DOCK_HOST == PP_WINE_ROLE_DOCK_HOST );
C_ASSERT( WINE_PANEPORT_ROLE_HELPER == PP_WINE_ROLE_HELPER );

/***********************************************************************
 *           paneport_register_process
 *
 * Asks the host for a handle for a new process that the server knows and that has no thread yet, so
 * that the server cannot have reported its end.
 */
NTSTATUS paneport_register_process( struct ntdll_process *process )
{
    ULONG64 parent = ReadAcquire64( &get_process_slot( get_process() )->handle );
    uint64_t handle = 0;
    int32_t status;

    if ((status = __wine_paneport_get_bridge()->register_process( parent, process->role, &handle )) || !handle)
    {
        paneport_log( PP_WINE_LOG_WARNING, "the host takes no new process (%d)", status );
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    __atomic_store_n( &get_process_slot( process )->handle, handle, __ATOMIC_SEQ_CST );
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           paneport_drop_process
 *
 * Undoes paneport_new_process for a process that got no thread, of whose end the server says
 * nothing. The host hears of it if it knows the process.
 */
void paneport_drop_process( struct ntdll_process *process )
{
    ULONG64 handle = ReadAcquire64( &get_process_slot( process )->handle );

    /* if it is the Dock host's first program, the next one takes that place */
    InterlockedCompareExchange( &get_process()->game_client, 0, get_process_slot( process )->client );
    paneport_remove_thread( process->start_data );
    free_process( process );
    if (handle) __wine_paneport_get_bridge()->process_exited( handle, 1 );
}


/***********************************************************************
 *           paneport_spawn_process
 *
 * What spawn_process is upstream: starts a process whose first thread the server knows, on a thread
 * of the app. Its record takes socket, its connection to the server, and argv, its arguments as
 * main() would get them after the name of the loader. The server has the rest, such as its
 * standard handles and its environment, and reports its end whether the thread starts or not.
 */
NTSTATUS paneport_spawn_process( struct ntdll_process *process, int socket, char **argv )
{
    static char loader_name[] = "wine";

    process->fd_socket = socket;
    argv[0] = loader_name;
    while (argv[process->argc]) process->argc++;
    process->argv = argv;
    set_process_starting( get_process_slot( process ) );
    return start_first_thread( process, process->start_data ) ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}


/***********************************************************************
 *           __wine_paneport_process_launch
 */
DECLSPEC_EXPORT int32_t __wine_paneport_process_launch( const struct wine_paneport_launch *launch )
{
    unsigned int role = WINE_PANEPORT_ROLE_TITLE;
    struct ntdll_process *process;
    struct thread_data *data;
    const char *folder;

    if (!launch || launch->struct_size < WINE_PANEPORT_LAUNCH_SIZE_V5 || !launch->process ||
        !launch->program || !launch->program[0] ||
        (launch->program_folder && launch->program_folder[0] != '/'))
        return PP_WINE_E_INVALID_ARGUMENT;
    if (launch->struct_size >= sizeof(*launch))
    {
        if (launch->kind > WINE_PANEPORT_PROGRAM_DOCK_HOST) return PP_WINE_E_INVALID_ARGUMENT;
        if (launch->kind == WINE_PANEPORT_PROGRAM_DOCK_HOST) role = WINE_PANEPORT_ROLE_DOCK_HOST;
    }
    folder = get_working_folder( launch );
    if (folder ? !launch->program_folder || !check_working_folder( folder ) : !check_own_folder( launch ))
        return PP_WINE_E_INVALID_ARGUMENT;
    if (!paneport_has_server()) return PP_WINE_E_SYSTEM;
    if (is_refused_launch( launch ))
    {
        InterlockedIncrement( &refusals[REFUSED_STEAM] );
        paneport_log( PP_WINE_LOG_ERROR, "the launch names a program of Steam's client, which no session runs" );
        return PP_WINE_E_UNSUPPORTED;
    }

    if (!(process = alloc_process( launch->process, role ))) return get_launch_error();
    if ((process->std_fds[0] = duplicate_std_fd( launch->stdin_fd, O_RDONLY )) == -1 ||
        (process->std_fds[1] = duplicate_std_fd( launch->stdout_fd, O_WRONLY )) == -1 ||
        (process->std_fds[2] = duplicate_std_fd( launch->stderr_fd, O_WRONLY )) == -1 ||
        !(process->program_path = make_program_path( process, launch )) ||
        (folder && !(process->working_path = make_working_path( folder ))) ||
        !(process->argv = make_argv( process->program_path, launch->arguments, &process->argc )) ||
        !(data = alloc_start_data( process )) ||
        !admit_process( process ) ||
        !connect_process( process ))
    {
        int32_t ret = get_launch_error();

        paneport_log( PP_WINE_LOG_ERROR, "the launch could not be prepared (%s)", strerror( errno ));
        close_std_fds( process );
        if (process->fd_socket != -1) close( process->fd_socket );
        free_process( process );
        return ret;
    }

    return start_first_thread( process, data ) ? PP_WINE_OK : PP_WINE_E_SYSTEM;
}


/***********************************************************************
 *           find_process_slot
 *
 * The slot of the process that has this handle of the host's, whether the host launched it or
 * another process started it. The caller reads the slot and then checks the handle again.
 */
static struct process_slot *find_process_slot( ULONG64 handle )
{
    struct process_slot *slot;

    if (handle)
        for (slot = process_slots + 1; slot < process_slots + ARRAY_SIZE(process_slots); slot++)
            if (ReadAcquire64( &slot->handle ) == handle) return slot;
    return NULL;
}


/***********************************************************************
 *           paneport_get_process_memory
 *
 * The views of a running process, by the id that Windows programs know. Returns FALSE when there is
 * none.
 */
BOOL paneport_get_process_memory( DWORD pid, struct wine_process_memory_stats *stats )
{
    struct process_slot *slot;
    BOOL found = FALSE;

    /* a record goes only under the lock */
    mutex_lock( &process_slots_mutex );
    for (slot = process_slots + 1; !found && slot < process_slots + ARRAY_SIZE(process_slots); slot++)
    {
        if (!slot->process || slot->process->pid != pid) continue;
        if (ReadAcquire( &slot->state ) == WINE_PANEPORT_PROCESS_EXITED) continue;
        virtual_get_process_stats( slot->process, stats );
        found = TRUE;
    }
    mutex_unlock( &process_slots_mutex );
    return found;
}


/***********************************************************************
 *           end_unstarted_process
 *
 * The server can end no process without a thread, so the thread that starts this one sees to it.
 * Returns FALSE once the server has the process, or when nothing is left of it.
 */
static BOOL end_unstarted_process( struct process_slot *slot, ULONG64 handle, unsigned int exit_code )
{
    BOOL ret;

    mutex_lock( &process_slots_mutex );
    if ((ret = (ReadAcquire64( &slot->handle ) == handle && !ReadAcquire( &slot->state ))))
    {
        slot->end_code = exit_code;
        slot->ending = TRUE;
    }
    mutex_unlock( &process_slots_mutex );
    return ret;
}


/***********************************************************************
 *           __wine_paneport_process_terminate
 */
DECLSPEC_EXPORT int32_t __wine_paneport_process_terminate( uint64_t process, uint32_t exit_code )
{
    struct process_slot *slot = find_process_slot( process );
    unsigned int client;

    if (!slot) return PP_WINE_E_INVALID_ARGUMENT;
    client = ReadAcquire( &slot->client );
    if (!ReadAcquire( &slot->state ) && end_unstarted_process( slot, process, exit_code )) return PP_WINE_OK;
    if (ReadAcquire64( &slot->handle ) != process) return PP_WINE_E_INVALID_ARGUMENT;
    return paneport_terminate_process( client, exit_code ) ? PP_WINE_OK : PP_WINE_E_SYSTEM;
}


/***********************************************************************
 *           __wine_paneport_process_query
 *
 * Reads the state that the reports of the bridge set, without a lock, since the host may hold
 * one of its own: a slot that is given to another process loses its handle first, and the exit code
 * is set before _EXITED.
 */
DECLSPEC_EXPORT int32_t __wine_paneport_process_query( uint64_t process,
                                                       struct wine_paneport_process_state *state )
{
    struct process_slot *slot;
    LONG current, exit_code;

    if (!state || state->struct_size < sizeof(*state)) return PP_WINE_E_INVALID_ARGUMENT;
    if (!(slot = find_process_slot( process ))) return PP_WINE_E_INVALID_ARGUMENT;
    current = ReadAcquire( &slot->state );
    exit_code = ReadAcquire( &slot->exit_code );
    if (!current || ReadAcquire64( &slot->handle ) != process) return PP_WINE_E_INVALID_ARGUMENT;
    state->state = current;
    state->exit_code = current == WINE_PANEPORT_PROCESS_EXITED ? exit_code : 0;
    return PP_WINE_OK;
}


#ifdef ProcessPaneportHarnessCall

/* What a program of Paneport's test harness asks of ProcessPaneportHarnessCall, and what it learns.
 * The programs have a copy of this structure (tests/win32/checks/thread_places.h there). */
struct harness_call
{
    ULONG         flags;         /* HARNESS_ below, done in their order */
    ULONG         lock_ms;       /* how long to try for the lock */
    ULONG         work_ms;       /* how long to work at most */
    volatile LONG release;       /* ends the work, set by whoever sees the structure */
    volatile LONG state;         /* returned: 1 while the call works, 2 after that */
    ULONG         status;        /* returned: what the callback returned */
    /* returned: counts of the whole Unix process, but for that of the threads */
    ULONG         turned_back;   /* callbacks under the lock that ended with their thread, so far */
    ULONG         late_ends;     /* lines of the log about threads that had not left in time, so far */
    ULONG         processes;     /* processes that have ended and are not gone yet */
    ULONG         threads;       /* threads of the Windows process that nobody has joined */
    ULONG         descriptors;   /* open descriptors, with HARNESS_MEASURE */
    ULONG         memory;        /* memory of its own in KiB, with HARNESS_MEASURE */
    ULONG64       callback;      /* the program's function to call back, an ntuser_callback */
};

/* the parameters of the program's function */
struct harness_callback_params
{
    struct dispatch_callback_params dispatch;
    ULONG64                         call;  /* the address of its struct harness_call */
};

#define HARNESS_LOCK      1  /* hold the lock from here to the end */
#define HARNESS_CALLBACK  2  /* call back into guest code */
#define HARNESS_SLEEP     4  /* work in sleeps of the host, not in a loop on the clock */
#define HARNESS_MEASURE   8  /* return the descriptors and the memory too */
#define HARNESS_ABORT    16  /* call abort, under the lock if there is one */
#define HARNESS_ASSERT   32  /* fail an assertion there */
#define HARNESS_C_ABORT  64  /* call the abort of the C library there, which ends the app */

static pthread_mutex_t harness_mutex = PTHREAD_MUTEX_INITIALIZER;  /* held for no other purpose */
static LONG harness_turned_back;


/***********************************************************************
 *           paneport_harness_call
 *
 * For the tests of the end of a process and of an abort only: holds a lock, calls back into guest
 * code, works without a safe point and gives up, as functions of the Unix side do, but where and for
 * as long as a test wants it. It guards nothing, and a build for iOS does not have it.
 */
NTSTATUS paneport_harness_call( void *info, ULONG size )
{
    struct ntdll_process *process = get_process();
    struct harness_call *call = info;
    ULONG flags, ret_len, processes = 0, threads = 0;
    struct process_slot *slot;
    struct thread_data *data;
    void *ret_ptr;
    ULONG64 end;

    if (size != sizeof(*call)) return STATUS_INFO_LENGTH_MISMATCH;
    flags = call->flags;
    if (flags & HARNESS_LOCK)
    {
        end = get_milliseconds() + call->lock_ms;
        while (!unix_mutex_trylock( &harness_mutex ))
        {
            if (get_milliseconds() >= end) return STATUS_TIMEOUT;
            usleep( 1000 );
        }
    }
    if (flags & HARNESS_CALLBACK)
    {
        /* through user32, because a program has no entry of its own in the PEB's KernelCallbackTable:
         * ARM64EC's KiUserCallbackDispatcher calls the entries as native code */
        struct harness_callback_params params = { { call->callback }, (ULONG_PTR)call };

        call->status = KeUserDispatchCallback( &params.dispatch, sizeof(params), &ret_ptr, &ret_len );
        if ((flags & HARNESS_LOCK) && call->status == STATUS_THREAD_IS_TERMINATING)
            InterlockedIncrement( &harness_turned_back );
    }
    if (call->work_ms)
    {
        end = get_milliseconds() + call->work_ms;
        InterlockedExchange( &call->state, 1 );
        while (!ReadAcquire( &call->release ) && get_milliseconds() < end)
            if (flags & HARNESS_SLEEP) usleep( 10000 );  /* a signal ends one of them at most */
        InterlockedExchange( &call->state, 2 );
    }
    if (flags & HARNESS_ABORT) abort();
    assert( !(flags & HARNESS_ASSERT) );
#ifdef __APPLE__
    if (flags & HARNESS_C_ABORT)
    {
        void *library = dlopen( "/usr/lib/libSystem.B.dylib", RTLD_LAZY );
        void (*c_abort)(void) = library ? dlsym( library, "abort" ) : NULL;

        if (c_abort && c_abort != abort) c_abort();
    }
#endif
    /* a thread that was turned back leaves here */
    if (flags & HARNESS_LOCK) unix_mutex_unlock( &harness_mutex );

    mutex_lock( &process_slots_mutex );
    for (slot = process_slots + 1; slot < process_slots + ARRAY_SIZE(process_slots); slot++)
        if (slot->process && ReadAcquire( &slot->state ) == WINE_PANEPORT_PROCESS_EXITED) processes++;
    mutex_unlock( &process_slots_mutex );
    mutex_lock( &process->threads_mutex );
    LIST_FOR_EACH_ENTRY( data, &process->threads, struct thread_data, thread_entry ) threads++;
    mutex_unlock( &process->threads_mutex );
    if (flags & HARNESS_MEASURE)
    {
        VM_COUNTERS_EX counters = { 0 };
        DIR *dir = opendir( "/dev/fd" );

        call->descriptors = 0;
        while (dir && readdir( dir )) call->descriptors++;
        if (dir) closedir( dir );
        /* without the free memory that the allocator keeps, which grows with the number of threads */
#ifdef __APPLE__
        malloc_zone_pressure_relief( NULL, 0 );
#elif defined(__GLIBC__)
        /* fixed limits: glibc raises them after a large block, and each arena then keeps that much */
        mallopt( M_MMAP_THRESHOLD, 128 * 1024 );
        mallopt( M_TRIM_THRESHOLD, 128 * 1024 );
        malloc_trim( 0 );
#endif
        fill_vm_counters( &counters, -1 );
        call->memory = counters.PagefileUsage / 1024;
    }
    call->turned_back = ReadAcquire( &harness_turned_back );
    call->late_ends = ReadAcquire( &harness_late_ends );
    call->processes = processes;
    call->threads = threads;
    return STATUS_SUCCESS;
}

#endif  /* ProcessPaneportHarnessCall */
