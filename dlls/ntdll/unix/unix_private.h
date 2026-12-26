/*
 * Ntdll Unix private interface
 *
 * Copyright (C) 2020 Alexandre Julliard
 * Changed for Paneport on 2026-11-15: carries Wine merge request 11638 by trcrsired, rebased onto Wine 11.20, and adds __wine_jit_write_protect.
 * Changed for Paneport on 2026-11-23: declares single-process mode, and gives a thread's data a record for its thread control.
 * Changed for Paneport on 2026-11-27: declares signal_check_tsd.
 * Changed for Paneport on 2026-11-28: declares the JIT code pool's hand-over and counters, and the Unix calls of __wine_jit_get_write_address and __wine_jit_get_code_limit.
 * Changed for Paneport on 2026-11-30 and 2026-12-04: paneport_init_paths takes the session, for the framework layout, counts the images in the JIT code pool, declares the reservation of a session's addresses and its counters, and declares paneport_enter_slowpath, paneport_take_slowpath, paneport_fault_at_entry and paneport_check_fault_stack.
 * Changed for Paneport on 2026-12-04: declares the physical memory that single-process mode reports, and the calls of the host's memory tier.
 * Changed for Paneport on 2026-12-09: declares paneport_pool_log and the pool's failure text, and counts the pages that the JIT code pool changed in place, the calls on its memory that the system refused, its image regions and the images that they had no room for.
 * Changed for Paneport on 2026-12-18: counts the flushes of the instruction cache that NtFlushInstructionCache made and the bytes that they covered.
 * Changed for Paneport on 2026-12-21: declares the lookup cache of lookup_cache.c, and moves MAX_DIR_ENTRY_LEN here from file.c.
 * Changed for Paneport on 2026-12-22 and 2026-12-23: declares the record of a Windows process, which holds what upstream keeps in globals for the one process, points each thread's data and TEB at it, counts the locks that a thread holds, declares the start and the end of the processes of single-process mode, and declares the room that the JIT code pool keeps for the generated code of each.
 * Changed for Paneport on 2026-12-22: declares the window of a 32-bit process of wow64_window.c, and includes wine/wow64window.h.
 * Changed for Paneport on 2026-12-22: declares the Unix call of __wine_watch_code, __wine_unwatch_code and __wine_get_lost_code_watch, and paneport_set_thread_class.
 * Changed for Paneport on 2026-12-22: declares the Unix call of __wine_paneport_take_steam_token.
 * Changed for Paneport on 2026-12-23: declares paneport_code_range_log.
 * Changed for Paneport on 2026-12-23: gives the mark in the TEB of a thread that has been ended a second byte, for one that stops at the end of its system call.
 * Changed for Paneport on 2026-12-23: declares the call of the test harness's programs, which no build for iOS has.
 * Changed for Paneport on 2026-12-24: keeps in a thread's data that its SIGABRT comes from the abort of unix_process.c.
 * Changed for Paneport on 2026-12-26: declares the waitable timers that a process keeps itself in single-process mode.
 * Changed for Paneport on 2026-12-26: keeps in a thread's data that its start is over.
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
 */

#ifndef __NTDLL_UNIX_PRIVATE_H
#define __NTDLL_UNIX_PRIVATE_H

#include <pthread.h>
#include <signal.h>
#ifdef __APPLE__
# include <TargetConditionals.h>
#endif
#include "unixlib.h"
#include "wine/unixlib.h"
#include "wine/wow64window.h"
#include "wine/server.h"
#include "wine/list.h"
#include "wine/debug.h"
#include "wine/unix_process.h"

struct msghdr;

typedef struct
{
    union
    {
        NTSTATUS Status;
        ULONG Pointer;
    };
    ULONG Information;
} IO_STATUS_BLOCK32;

#ifdef __i386__
static const WORD current_machine = IMAGE_FILE_MACHINE_I386;
#elif defined(__x86_64__)
static const WORD current_machine = IMAGE_FILE_MACHINE_AMD64;
#elif defined(__arm__)
static const WORD current_machine = IMAGE_FILE_MACHINE_ARMNT;
#elif defined(__aarch64__)
static const WORD current_machine = IMAGE_FILE_MACHINE_ARM64;
#endif
extern WORD native_machine;
extern ULONG cpu_count;

static const BOOL is_win64 = (sizeof(void *) > sizeof(int));

static const ULONG_PTR limit_2g = (ULONG_PTR)1 << 31;
static const ULONG_PTR limit_4g = (ULONG_PTR)((ULONGLONG)1 << 32);

static inline BOOL is_machine_64bit( WORD machine )
{
    return (machine == IMAGE_FILE_MACHINE_AMD64 || machine == IMAGE_FILE_MACHINE_ARM64);
}

#ifdef _WIN64
typedef TEB32 WOW_TEB;
typedef PEB32 WOW_PEB;
static inline TEB64 *get_teb64( TEB *teb ) { return NULL; }
#else
typedef TEB64 WOW_TEB;
typedef PEB64 WOW_PEB;
static inline TEB64 *get_teb64( TEB *teb ) { return teb ? (TEB64 *)(ULONG_PTR)teb->GdiBatchCount : NULL; }
#endif

static inline WOW_TEB *get_wow_teb( TEB *teb )
{
    return teb->WowTebOffset ? (WOW_TEB *)((char *)teb + teb->WowTebOffset) : NULL;
}

/* check for old-style Wow64 (using a 32-bit ntdll.so) */
static inline BOOL is_old_wow64(void)
{
    return !is_win64 && is_machine_64bit( native_machine );
}

static inline ULONG_PTR get_system_affinity_mask(void)
{
    if (cpu_count >= sizeof(ULONG_PTR) * 8) return ~(ULONG_PTR)0;
    return ((ULONG_PTR)1 << cpu_count) - 1;
}


/* What ntdll's Unix side keeps for one Windows process. The other Unix libraries see the first
 * part and their own slot in it (wine/unix_process.h). A thread belongs to one process for its
 * life. A member that upstream has as a global, and that a macro below gives upstream's name, has
 * another name here, so that it can also be read from the record of a process that is not the
 * calling thread's. */

#define FD_CACHE_ENTRIES          128
#define INPROC_SYNC_CACHE_ENTRIES 128

/* how many records there can be at once; the slot of a record is below it, and 0 is first_process's */
#define PROCESS_SLOTS 64

#define MAX_LOST_CODE_WATCHES 32

/* a range of the host's JIT code pool that is kept for the generated code of one process */
struct code_range
{
    char        *base;                  /* its execute address, or NULL */
    size_t       size;
};

#define CODE_RANGES 4

/* A waitable timer whose state this process keeps to itself, in single-process mode (sync.c) */
struct local_timer
{
    HANDLE       handle;                /* the server's timer behind it, which is not set, or 0 */
    BOOL         closed;                /* the program has closed it, and the next one can have it */
    BOOL         manual;                /* a manual-reset timer */
    BOOL         armed;                 /* it is set and has not expired */
    BOOL         signaled;
    BOOL         waiting;               /* its owner waits for it */
    DWORD        owner;                 /* the thread that made it, and the only one to use it here */
    ULONGLONG    due;                   /* when it expires, on the monotonic clock */
    LONG         moves;                 /* how often the entry gave a timer to the server */
    LONG         lost;                  /* the count of moves when NtClose last ended a wait here */
};

#define LOCAL_TIMERS 64

struct ntdll_process
{
    struct unix_process unix_process;   /* the part that every Unix library sees */

    /* env.c: the process's identity, and how it was started */
    DWORD        pid;
    PEB         *peb_ptr;
    WOW_PEB     *wow_peb_ptr;
    ULONG        session_id;
    SIZE_T       startup_info_size;
    BOOL         prefix_bootstrap;
    int          argc;
    char       **argv;
    WCHAR      **wargv;
    LCID         user_lcid;
    LANGID       user_ui_language;

    /* loader.c: its image, and the entry points of its own copy of PE ntdll */
    void        *module;
    SECTION_IMAGE_INFORMATION image_info;
    void        *pDbgUiRemoteBreakin;
    void        *pKiRaiseUserExceptionDispatcher;
    void        *pKiUserExceptionDispatcher;
    void        *pKiUserApcDispatcher;
    void        *pKiUserCallbackDispatcher;
    void        *pKiUserEmulationDispatcher;
    void        *pLdrInitializeThunk;
    void        *pRtlUserThreadStart;
    void        *p__wine_ctrl_routine;
    SYSTEM_DLL_INIT_BLOCK *pLdrSystemDllInitBlock;
    struct _TEB * volatile *teb_ptr;

    /* loadorder.c */
    HANDLE       dll_overrides_key;     /* the DllOverrides key of every program */
    HANDLE       app_dll_overrides_key; /* and this program's */
    BOOL         load_order_init_done;
    BOOL         main_exe_loaded;

    /* process.c */
    ULONG        execute_flags;
    UINT         process_error_mode;
    ULONG        cookie;

    /* server.c: the process's connection to the server */
    BOOL         exiting;               /* it ends itself */
    int          fd_socket;             /* socket to exchange file descriptors with the server */
    pthread_mutex_t fd_mutex;           /* of the cache; NtClose holds it across a server call */
    union fd_cache_entry *fd_cache[FD_CACHE_ENTRIES];

    /* socket.c, protected by fd_mutex */
    struct list  background_sends;      /* the sends that have a descriptor of their own */

    /* thread.c */
    LONG         nb_threads;
    void        *prev_thread_data;      /* of the last thread that ended, which the next one frees */

    /* file.c: the directory listings, by handle, and the lock that guards them */
    pthread_mutex_t dir_mutex;
    struct dir_data **dir_data_cache;
    unsigned int dir_data_cache_size;

    /* sync.c */
    HANDLE       keyed_event;
    int          inproc_fd;
    struct inproc_sync *inproc_sync_cache[INPROC_SYNC_CACHE_ENTRIES];
    BOOL         timer_resolution_requested;
    struct local_timer local_timers[LOCAL_TIMERS]; /* protected by fd_mutex */

    /* system.c */
    EXECUTION_STATE execution_state;

    /* virtual.c, protected by virtual_mutex */
    void        *space_start;           /* the lowest address that it allocates memory at */
    ULONG_PTR    wow_limit;             /* the end of a 32-bit program's addresses, 0 for others */
    ULONG_PTR    wow_base;              /* the host address of its window, 0 without one (wow64_window.c) */
    ULONG64      wow_reservation;       /* the window's handle in the host's table, in single-process mode */
    BOOL         force_exec;            /* whether to force PROT_EXEC on all PROT_READ mmaps */
    BOOL         write_exceptions;      /* raise exception on writes to executable memory */
    void        *teb_memory;            /* the block that the next TEB comes from */
    int          tebs_left;             /* and how many it still has */
    size_t       teb_size;              /* the size of a TEB with what lies beside it */
    void       **free_tebs;             /* the TEBs of ended threads; each starts with the next one */
    struct list  teb_threads;           /* the threads that have a TEB */
    /* the host pages of the process whose code watch a write of the Unix side ended, for
     * __wine_get_lost_code_watch. The count is one more than the table's size once the table had no
     * room for a page. The process's translator reads it itself, at the address that
     * __wine_watch_code gives, for as long as the process has a thread. */
    void        *lost_code_watches[MAX_LOST_CODE_WATCHES];
    LONG         lost_code_watch_count;
    /* the room that the host's JIT code pool keeps for its generated code */
    size_t       code_budget;           /* how much that is, or 0 without such room */
    struct code_range code_ranges[CODE_RANGES]; /* and where, from its start to its end */
    BOOL         code_ended;            /* it has ended, and gets no more generated code */

    /* unix_process.c, in single-process mode: its start and its end */
    unsigned int role;                  /* what it is to the session, a WINE_PANEPORT_ROLE_ value */
    BOOL         launched;              /* the host launched it; another process started any other */
    LONG         game_client;           /* of the Dock host: the client number of the first program that
                                         * it started and that is no helper, or 0 */
    int          std_fds[3];            /* the launch's standard handles until they are wrapped */
    char        *program_path;          /* the launch's program, as a Windows path */
    char        *working_path;          /* the folder that it starts in, as a Windows path with a final
                                         * backslash, or NULL for the program's folder */
    struct thread_data *start_data;     /* of its first thread, until that has its thread data */
    LONG         live_threads;          /* its threads that have not entered pthread_exit_wrapper */
    pthread_mutex_t threads_mutex;
    struct list  threads;               /* its threads that nobody has joined yet, or that still ran then */
    LONG         late_ends;             /* how many threads the system had not ended yet at their join */
    LONG         late_end_us;           /* how long their joins then waited, in microseconds */
    ULONG64      reaped[UNIX_PROCESS_REAP_FREE + 1]; /* the libraries that have done each step */
    BOOL         end_seen;              /* the reaper has seen the server's report of its end */
    ULONG64      end_time;              /* and when, in milliseconds */
    BOOL         end_logged;            /* the reaper has said which of its threads remain */
    BOOL         fds_dropped;           /* its descriptors are open on nothing any more */
    ULONG64      interrupt_time;        /* when its threads were last interrupted to end, or 0 */
    BOOL         counters_logged;       /* the reaper has logged the counters of the session */
};

/* what a record holds before its process starts, beside zeroes */
#define NTDLL_PROCESS_INIT \
    .execute_flags = MEM_EXECUTE_OPTION_DISABLE, \
    .cookie = 0xdeadbeef, \
    .fd_socket = -1, \
    .fd_mutex = PTHREAD_MUTEX_INITIALIZER, \
    .nb_threads = 1, \
    .dir_mutex = PTHREAD_MUTEX_INITIALIZER, \
    .inproc_fd = -1, \
    .execution_state = ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED | ES_USER_PRESENT, \
    .std_fds = { -1, -1, -1 }, \
    .threads_mutex = PTHREAD_MUTEX_INITIALIZER

extern struct ntdll_process first_process;
extern struct ntdll_process *get_process_of_slot( unsigned int slot );
extern NTSTATUS init_unix_library( void *handle, NTSTATUS (*entry)(void) );

/* per-thread data for the Unix side, stored at the bottom of the signal stack */

struct held_lock
{
    void               *lock;
    enum unix_lock_type type;
};

struct thread_data
{
    TEB         *teb;               /* TEB */
    int          request_fd;        /* fd for sending server requests */
    int          reply_fd;          /* fd for receiving server replies */
    int          wait_fd[2];        /* fd for sleeping server requests */
    int          alert_fd;          /* inproc sync fd for user apc alerts */
    DWORD        tid;               /* thread id */
    BOOL         allow_writes;      /* ThreadAllowWrites flags */
    BOOL         suspend;           /* suspend on startup */
    BOOL         filesys_redir;     /* WOW64_TLS_FILESYSREDIR before the TEB is created */
    pthread_t    pthread_id;        /* pthread thread id */
    void        *jmp_buf;           /* setjmp buffer for exception handling */
    void        *start;             /* thread entry point */
    void        *param;             /* thread entry point parameter */
    struct list  entry;             /* entry in TEB list */
    struct paneport_thread *paneport; /* Paneport: the thread's record for thread control */
    struct ntdll_process *process;  /* Paneport: the record of the thread's process */
    int          lock_depth;        /* Paneport: how many locks of the Unix libraries the thread holds */
    struct held_lock locks[8];      /* Paneport: the first of them */
    int          guest_lock_depth;  /* Paneport: those below the guest code that runs, more than 0 in a callback only */
    unsigned int exit_port;         /* Paneport: Apple's right to the thread, for paneport_join_thread */
    BOOL         joined;            /* Paneport: pthread_join has returned, but maybe before the thread's end */
    struct list  thread_entry;      /* Paneport: entry in the record's list of threads to join */
    BOOL         left;              /* Paneport: the thread entered pthread_exit_wrapper */
    BOOL         aborted;           /* Paneport: through abort_thread, so no thread of its own joins it */
    LONG         killed;            /* Paneport: the thread has been ended, and leaves at its next safe point */
    LONG         parked;            /* Paneport: it waits where it may be ended, if it holds no lock */
    BOOL         leaving;           /* Paneport: it leaves when it gives its last lock back */
    int          signal_depth;      /* Paneport: its signal handlers that count as a lock */
    BOOL         callback_refused;  /* Paneport: the thread had to stop instead of starting a callback */
    volatile int frame_changes;     /* Paneport: its syscall frame does not hold its program's registers now */
    BOOL         own_abort;         /* Paneport: its next SIGABRT comes from the abort of unix_process.c */
    BOOL         started;           /* Paneport: its start is over, up to the last steps on its kernel stack */
    char         debug_info[0x800]; /* debug_info structure */
    char         signal_stack[];    /* signal stack */
    /* char kernel_stack[] */
};

extern pthread_key_t thread_data_key;
extern BOOL thread_data_key_valid;
extern void DECLSPEC_NORETURN abort_thread( int status );
extern void forget_unix_lock( struct thread_data *data, void *lock );

static inline struct thread_data *get_thread_data(void)
{
    return pthread_getspecific( thread_data_key );
}

/* Counts the locks of the Unix libraries that the calling thread holds, for code of ntdll; the other
 * libraries have __wine_unix_lock_enter_type and __wine_unix_lock_leave_type (wine/unix_process.h). */
static inline void enter_unix_lock_type( enum unix_lock_type type, void *lock )
{
    struct thread_data *data = thread_data_key_valid ? get_thread_data() : NULL;
    int index;

    if (!data) return;
    index = data->lock_depth++;  /* first, since a signal handler counts its own locks */
    if (index >= ARRAY_SIZE(data->locks)) return;
    data->locks[index].lock = lock;
    data->locks[index].type = type;
}

static inline void leave_unix_lock_type( void *lock )
{
    struct thread_data *data = thread_data_key_valid ? get_thread_data() : NULL;
    int index;

    if (!data) return;
    index = data->lock_depth - 1;
    if (index < 0 || index >= ARRAY_SIZE(data->locks) || data->locks[index].lock != lock)
        forget_unix_lock( data, lock );  /* not the last that it took */
    data->lock_depth = index;
    if (!index && data->leaving)
    {
        data->leaving = FALSE;  /* its last steps take locks too */
        abort_thread( 0 );
    }
}

/* steps that the thread must not leave half done */
static inline void enter_unix_lock(void)
{
    enter_unix_lock_type( UNIX_LOCK_SECTION, NULL );
}

static inline void leave_unix_lock(void)
{
    leave_unix_lock_type( NULL );
}

/* the record of the calling thread's process */
static inline struct ntdll_process *get_process(void)
{
    return (struct ntdll_process *)get_unix_process();
}

/* Members of the current process's record that upstream has as globals, under upstream's names. A
 * function that needs one on a hot path, or several of them, takes the record once instead. The
 * other members are written out where they are used, because upstream's names are taken there. */
#define peb                             (get_process()->peb_ptr)
#define wow_peb                         (get_process()->wow_peb_ptr)
#define is_prefix_bootstrap             (get_process()->prefix_bootstrap)
#define main_argc                       (get_process()->argc)
#define main_argv                       (get_process()->argv)
#define main_wargv                      (get_process()->wargv)
#define main_module                     (get_process()->module)
#define main_image_info                 (get_process()->image_info)
#define current_teb_ptr                 (get_process()->teb_ptr)
#define process_cookie                  (get_process()->cookie)
#define process_exiting                 (get_process()->exiting)
#define fd_cache_mutex                  (get_process()->fd_mutex)
#define inproc_device_fd                (get_process()->inproc_fd)
#define user_space_wow_limit            (get_process()->wow_limit)
#define user_space_wow_base             (get_process()->wow_base)

static inline BOOL is_wow64(void)
{
    if (is_win64) return !is_machine_64bit( main_image_info.Machine ); /* 64-bit ntdll, 32-bit image */
    else return is_machine_64bit( native_machine );  /* 32-bit ntdll, 64-bit wineserver */
}

static inline BOOL is_arm64ec(void)
{
    return (current_machine == IMAGE_FILE_MACHINE_ARM64 &&
            main_image_info.Machine == IMAGE_FILE_MACHINE_AMD64);
}

/* whether an address lies in the window of the current process (wow64_window.c) */
static inline BOOL is_wow64_window_ptr( const void *ptr )
{
#ifdef _WIN64
    const ULONG_PTR window = user_space_wow_base;

    return window && (ULONG_PTR)ptr - window < limit_4g;
#else
    return FALSE;
#endif
}

/* thread private data, stored in NtCurrentTeb()->GdiTebBatch */
struct teb_data
{
    void                     *cpu_data[16];  /* 1d4/02f0 reserved for CPU-specific data */
    SYSTEM_SERVICE_TABLE     *syscall_table; /* 214/0370 syscall table */
    struct syscall_frame     *syscall_frame; /* 218/0378 current syscall frame */
    int                       syscall_trace; /* 21c/0380 syscall trace flag */
    BYTE                      killed;        /* 220/0384 Paneport: the thread has been ended */
    BYTE                      stop;          /* 221/0385 Paneport: the thread stops before it goes back to its program */
    WORD                      unused;        /* 222/0386 Paneport: 0, since the dispatchers test the four bytes at once */
    struct unix_process      *process;       /* 224/0388 Paneport: the record of the thread's process */
};

C_ASSERT( sizeof(struct teb_data) <= sizeof(((TEB *)0)->GdiTebBatch) );
#ifdef _WIN64
C_ASSERT( offsetof( TEB, GdiTebBatch ) + offsetof( struct teb_data, syscall_table ) == 0x370 );
C_ASSERT( offsetof( TEB, GdiTebBatch ) + offsetof( struct teb_data, syscall_frame ) == 0x378 );
C_ASSERT( offsetof( TEB, GdiTebBatch ) + offsetof( struct teb_data, syscall_trace ) == 0x380 );
C_ASSERT( offsetof( TEB, GdiTebBatch ) + offsetof( struct teb_data, killed ) == 0x384 );
C_ASSERT( offsetof( TEB, GdiTebBatch ) + offsetof( struct teb_data, stop ) == 0x385 );
C_ASSERT( offsetof( TEB, GdiTebBatch ) + offsetof( struct teb_data, process ) == 0x388 );
#else
C_ASSERT( offsetof( TEB, GdiTebBatch ) + offsetof( struct teb_data, syscall_table ) == 0x214 );
C_ASSERT( offsetof( TEB, GdiTebBatch ) + offsetof( struct teb_data, syscall_frame ) == 0x218 );
C_ASSERT( offsetof( TEB, GdiTebBatch ) + offsetof( struct teb_data, syscall_trace ) == 0x21c );
C_ASSERT( offsetof( TEB, GdiTebBatch ) + offsetof( struct teb_data, process ) == 0x224 );
#endif

/* returns TRUE if the async is complete; FALSE if it should be restarted */
typedef BOOL async_callback_t( void *user, ULONG_PTR *info, unsigned int *status );

struct async_fileio
{
    async_callback_t    *callback;
    struct async_fileio *next;
};

struct pe_mapping_info
{
    HANDLE               shared_file;
    UNICODE_STRING       nt_name;
    ANSI_STRING          exp_name;
    void                *version_res;
    ULONG                version_len;
    struct pe_image_info image;
    char                 data[];
};

static const SIZE_T page_size = 0x1000;
static const SIZE_T signal_stack_mask = 0xffff;
static const SIZE_T signal_stack_size = 0x10000 - offsetof( struct thread_data, signal_stack );
static const SIZE_T kernel_stack_size = 0x100000;
static const SIZE_T min_kernel_stack  = 0x2000;
static const LONG teb_offset = 0x2000;

#define FILE_WRITE_TO_END_OF_FILE      ((LONGLONG)-1)
#define FILE_USE_FILE_POINTER_POSITION ((LONGLONG)-2)

struct _FILE_FS_DEVICE_INFORMATION;

extern const char wine_build[];

extern const char *home_dir;
extern const char *data_dir;
extern const char *build_dir;
extern const char *config_dir;
extern const char *wineloader;
extern const char *user_name;
extern const char **dll_paths;
extern const char **system_dll_paths;
extern USHORT *uctable;
extern USHORT *lctable;
extern const WCHAR system_dir[];
extern unsigned int supported_machines_count;
extern USHORT supported_machines[8];
extern timeout_t server_start_time;
extern sigset_t server_block_set;
extern struct _KUSER_SHARED_DATA *user_shared_data;

extern void init_environment(void);
extern void init_process_environment(void);
extern void init_startup_info(void);
extern void *create_startup_info( const UNICODE_STRING *nt_image, ULONG process_flags,
                                  const RTL_USER_PROCESS_PARAMETERS *params,
                                  const struct pe_image_info *pe_info, DWORD *info_size );
extern char *get_alternate_wineloader( WORD machine );
extern NTSTATUS exec_wineloader( char **argv, int socketfd, const struct pe_image_info *pe_info );
extern NTSTATUS load_builtin( struct pe_mapping_info *pe_mapping, USHORT machine,
                              SECTION_IMAGE_INFORMATION *info, void **module, SIZE_T *size,
                              ULONG_PTR limit_low, ULONG_PTR limit_high, off_t offset );
extern NTSTATUS load_unixlib_by_name( const UNICODE_STRING *nt_name, void **handle_ret );
extern BOOL is_system_dir_path( const UNICODE_STRING *path, WORD *machine );
extern NTSTATUS load_main_exe( UNICODE_STRING *nt_name, USHORT load_machine );
extern NTSTATUS load_start_exe( UNICODE_STRING *nt_name );
extern ULONG_PTR redirect_arm64ec_rva( void *module, ULONG_PTR rva, const IMAGE_ARM64EC_METADATA *metadata );
extern void start_server( BOOL debug );

extern unsigned int server_call_unlocked( void *req_ptr );
extern void server_enter_uninterrupted_section( pthread_mutex_t *mutex, sigset_t *sigset );
extern void server_leave_uninterrupted_section( pthread_mutex_t *mutex, sigset_t *sigset );
extern unsigned int server_select( const union select_op *select_op, data_size_t size, UINT flags,
                                   timeout_t abs_timeout, struct context_data *context, struct user_apc *user_apc );
extern unsigned int server_wait( const union select_op *select_op, data_size_t size, UINT flags,
                                 const LARGE_INTEGER *timeout );
extern unsigned int server_wait_for_object( HANDLE handle, BOOL alertable, const LARGE_INTEGER *timeout );
extern unsigned int server_queue_process_apc( HANDLE process, const union apc_call *call,
                                              union apc_result *result );
extern int server_get_unix_fd( HANDLE handle, unsigned int wanted_access, int *unix_fd,
                               int *needs_close, enum server_fd_type *type, unsigned int *options );
extern int wine_server_receive_fd( obj_handle_t *handle );
extern void process_exit_wrapper( int status ) DECLSPEC_NORETURN;
extern void server_init_process( struct thread_data *data );
extern void server_init_process_done(void);
extern void server_init_thread( struct thread_data *data );
extern int server_pipe( int fd[2] );

extern void fpux_to_fpu( I386_FLOATING_SAVE_AREA *fpu, const XSAVE_FORMAT *fpux );
extern void fpu_to_fpux( XSAVE_FORMAT *fpux, const I386_FLOATING_SAVE_AREA *fpu );

static inline void set_context_exception_reporting_flags( DWORD *context_flags, DWORD reporting_flag )
{
    if (!(*context_flags & CONTEXT_EXCEPTION_REQUEST))
    {
        *context_flags &= ~(CONTEXT_EXCEPTION_REPORTING | CONTEXT_SERVICE_ACTIVE | CONTEXT_EXCEPTION_ACTIVE);
        return;
    }
    *context_flags = (*context_flags & ~(CONTEXT_SERVICE_ACTIVE | CONTEXT_EXCEPTION_ACTIVE))
                     | CONTEXT_EXCEPTION_REPORTING | reporting_flag;
}

extern unsigned int xstate_get_size( UINT64 compaction_mask, UINT64 mask );
extern void copy_xstate( XSAVE_AREA_HEADER *dst, XSAVE_AREA_HEADER *src, UINT64 mask );

extern void set_process_instrumentation_callback( void *callback );

extern void thread_contexts_to_server( struct context_data server_contexts[2], USHORT machine,
                                       const void *native_context, const void *wow_context );
extern void contexts_to_server( struct context_data server_contexts[2], CONTEXT *context );
extern void *get_cpu_area( struct thread_data *data, USHORT machine );
extern NTSTATUS init_thread_stack( TEB *teb, ULONG_PTR limit, SIZE_T reserve_size, SIZE_T commit_size );
extern void DECLSPEC_NORETURN leave_killed_thread(void);
extern void DECLSPEC_NORETURN leave_marked_callback(void);
extern void stop_at_return(void);
#if defined(__aarch64__) || defined(__x86_64__)
extern void begin_frame_change( struct thread_data *data );
extern void end_frame_change( struct thread_data *data );
#else  /* no single-process mode */
static inline void begin_frame_change( struct thread_data *data ) {}
static inline void end_frame_change( struct thread_data *data ) {}
#endif
extern BOOL begin_parked_wait( struct thread_data *data );
extern void DECLSPEC_NORETURN abort_process( int status );
extern void DECLSPEC_NORETURN exit_process( int status );

/* paneport.c: Wine's single-process mode for Paneport */

#define PANEPORT_IRQ_USR1 1  /* the server's SIGUSR1 */
#define PANEPORT_IRQ_QUIT 2  /* the server's SIGQUIT */

/* the registers that the trampoline of thread control saves, on arm64 */
struct paneport_save_area
{
    ULONG64 x[31];    /* 0x000 x0 to x30 */
    ULONG64 nzcv;     /* 0x0f8 */
    ULONG64 restart;  /* 0x100 1 when a system call restarts */
    ULONG64 fpcr;     /* 0x108 */
    ULONG64 fpsr;     /* 0x110 */
    ULONG64 pad;      /* 0x118 */
    ULONG64 q[64];    /* 0x120 q0 to q31, low half first */
};

extern BOOL paneport_mode;
/* the smallest commit that goes to the host's memory tier, PP_WINE_TIER_MIN_COMMIT_BYTES */
#define PANEPORT_TIER_MIN_BYTES 0x100000
extern ULONG64 paneport_physical_memory;
extern ULONG64 paneport_available_memory(void);
extern BOOL paneport_tier_map( void *base, size_t size, int unix_prot );
extern void paneport_tier_unmap( void *base, size_t size );
extern unsigned int paneport_umask;
extern void DECLSPEC_NORETURN paneport_fatal( const char *text );
#ifdef __APPLE__
extern void DECLSPEC_NORETURN paneport_abort(void);
#else
#define paneport_abort abort
#endif
extern void paneport_log( int level, const char *format, ... ) __attribute__((format(printf,2,3)));
extern void paneport_pool_log( BOOL error, const char *format, ... ) __attribute__((format(printf,2,3)));
extern void paneport_log_counters(void);
extern BOOL paneport_has_server(void);
extern BOOL paneport_connect_server( int fd, unsigned int client, unsigned int role );
extern BOOL paneport_terminate_process( unsigned int client, unsigned int exit_code );
extern void paneport_window_log( BOOL error, const char *format, ... ) __attribute__((format(printf,2,3)));
extern BOOL paneport_add_guest_reservation( ULONG_PTR base, ULONG_PTR size, ULONG64 *handle );
extern void paneport_remove_guest_reservation( ULONG64 handle );
extern void paneport_init_thread( struct thread_data *data, int unix_tid );
extern void paneport_exit_thread( struct thread_data *data );
extern BOOL paneport_join_thread( struct thread_data *data, unsigned int patience );
extern void paneport_set_thread_class( int base_priority );
extern void paneport_log_first_thread(void);
extern struct paneport_save_area *paneport_take_area( struct thread_data *data, ULONG64 *pc, ULONG64 *sp,
                                                      sigset_t *mask );
extern void paneport_defer( struct thread_data *data );
extern LONG paneport_take_pending( struct thread_data *data, BOOL *deferred );
extern BOOL paneport_take_kill( struct thread_data *data );
extern BOOL paneport_is_killed( const struct thread_data *data );
extern void paneport_interrupt_again( struct thread_data *data );
extern void paneport_stop_now( struct thread_data *data );
extern void paneport_stop_later( struct thread_data *data, CONTEXT *context );
extern void paneport_stop_again( struct thread_data *data );
extern int paneport_interrupt_call( struct thread_data *data, ULONG64 sp, ULONG64 pc,
                                    struct context_data *contexts );
extern BOOL paneport_read_memory( void *dst, const void *src, SIZE_T size );
extern BOOL paneport_write_memory( void *dst, const void *src, SIZE_T size );
extern BOOL paneport_enter_slowpath( struct thread_data *data );
extern BOOL paneport_take_slowpath( struct thread_data *data );
extern BOOL paneport_fault_at_entry( struct thread_data *data, ULONG64 pc );
extern void paneport_check_fault_stack( struct thread_data *data, void *sigcontext, ULONG64 sp, ULONG64 pc );
extern void paneport_boot(void);
struct wine_paneport_session;
extern BOOL paneport_init_paths( const struct wine_paneport_session *session );
extern void paneport_start_process(void);
extern char *paneport_server_library_path(void);
extern char *paneport_nls_dir(void);

/* a test mode: whether guest code runs with a lock of the Unix libraries held, outside a callback */
extern BOOL paneport_check_locks;
extern void paneport_check_lock_depth( const char *when, const char *name, unsigned int id );

/* unix_process.c: the processes of single-process mode, their start and their end */

/* the drive letter that a launch maps to its program's folder */
#define PANEPORT_PROGRAM_DRIVE 'd'

extern BOOL paneport_set_program_lists( const struct wine_paneport_session *session );
extern BOOL paneport_set_shares( const struct wine_paneport_session *session );
extern NTSTATUS paneport_check_program( const UNICODE_STRING *nt_name, const char *unix_name,
                                        const UNICODE_STRING *cmdline, unsigned int *role );
extern void paneport_log_refusals(void);
extern void paneport_wait_for_reaper(void);
extern NTSTATUS paneport_new_process( unsigned int role, struct ntdll_process **process, unsigned int *client );
extern NTSTATUS paneport_register_process( struct ntdll_process *process );
extern void paneport_drop_process( struct ntdll_process *process );
extern NTSTATUS paneport_spawn_process( struct ntdll_process *process, int socket, char **argv );
extern void init_thread_data_key(void);
extern void paneport_bind_first_thread( struct thread_data *data, struct thread_data *start );
extern void paneport_start_failed( struct thread_data *start );
extern void paneport_get_std_fds( int fds[3] );
extern void paneport_close_std_fds(void);
extern WCHAR *paneport_initial_directory(void);
extern void paneport_process_started(void);
extern void paneport_add_thread( struct thread_data *data );
extern void paneport_remove_thread( struct thread_data *data );
extern void paneport_free_thread( struct thread_data *data );
extern void paneport_thread_left( struct thread_data *data );
extern BOOL paneport_wait_for_threads(void);
extern void paneport_fault_in_call( struct thread_data *data, const EXCEPTION_RECORD *rec, sigset_t *mask );
extern void paneport_process_ended( unsigned int client, unsigned int id, unsigned int exit_code );
extern void paneport_server_ended(void);
extern void paneport_wake_reaper(void);
extern int paneport_start_reaper(void);

/* a class of NtSetInformationProcess for the programs of Paneport's test harness, which no app has */
#if !defined(__APPLE__) || !TARGET_OS_IPHONE
# define ProcessPaneportHarnessCall ((PROCESSINFOCLASS)1003)
extern NTSTATUS paneport_harness_call( void *info, ULONG size );
#endif

/* the parts of a process's record that go with it, once its last thread has left */
extern void file_reap_process( struct ntdll_process *process );
extern void sync_reap_process( struct ntdll_process *process );
extern void socket_reap_process( struct ntdll_process *process );
extern BOOL server_drop_process_fds( struct ntdll_process *process );
extern void server_reap_process( struct ntdll_process *process );

/* virtual.c: the JIT code pool of Paneport's host */

/* one region of the pool, as the host's bridge lists it */
struct wine_jit_pool_region
{
    void   *exec;   /* the executable view: readable and executable when the host hands it over, and
                     * never writable at the same time; the maximum protection of the views of the
                     * last regions, the image regions, still allows writing */
    void   *write;  /* the writable alias: readable and writable, never executable */
    SIZE_T  size;   /* in bytes */
};

/* the pool's counters */
struct wine_jit_pool_stats
{
    ULONG64 regions;                /* number of regions */
    ULONG64 pool_bytes;             /* the pool's usable size */
    ULONG64 code_limit;             /* the part that generated code may hold at once */
    ULONG64 code_bytes;             /* generated code's views now */
    ULONG64 code_peak_bytes;        /* and at their largest */
    ULONG64 allocations;            /* ranges handed out */
    ULONG64 frees;                  /* ranges given back */
    ULONG64 refusals;               /* requests that the pool could not serve */
    ULONG64 exec_pages_outside;     /* host pages made executable outside the pool, images not
                                     * counted */
    ULONG64 exec_pages_denied;      /* host pages for which Windows code asked for execute
                                     * permission and the host gave none, counted per request */
    ULONG64 image_exec_pages_outside; /* host pages of images made executable outside the pool */
    ULONG64 image_bytes;            /* the spans of the images that are mapped in the pool now */
    ULONG64 image_peak_bytes;       /* and at their largest */
    ULONG64 image_code_bytes;       /* the host pages of their native code, which stay the pool's */
    ULONG64 image_code_peak_bytes;  /* and at their largest */
    ULONG64 image_slots;            /* spans that the pool keeps for image files, mapped or not */
    ULONG64 image_slot_bytes;       /* and their size */
    ULONG64 image_reuses;           /* images that took the span that their file had left */
    ULONG64 image_regions;          /* the regions kept for images: the last ones, whose views
                                     * keep the debugger's maximum protection; 0 for one region */
    ULONG64 image_refusals;         /* images that no image region had room for, or that a pool
                                     * without one was asked for */
    ULONG64 image_data_pages;       /* host pages of image data that were reprotected in place, in
                                     * all */
    ULONG64 image_maxima_lowered;   /* host pages of an image whose maximum protection was lowered:
                                     * to read and execute for native code, to read and write for
                                     * data; in all */
    ULONG64 vm_calls;               /* calls that change the protection of the pool's memory */
    ULONG64 vm_failures;            /* and those that the system refused */
    ULONG64 last_failure_call;      /* the newest refused call, as JIT_POOL_CALL_ in virtual.c */
    ULONG64 last_failure_code;      /* and the error that the system gave */
    ULONG64 icache_flushes;         /* calls of NtFlushInstructionCache that invalidated the
                                     * instruction cache for some memory */
    ULONG64 icache_flush_bytes;     /* and the bytes that they invalidated it for */
};

/* what a session of single-process mode reserved of the address space */
struct wine_address_space_stats
{
    ULONG64 limit;         /* where the session's addresses end */
    ULONG64 budget;        /* the size that the window may have */
    ULONG64 host_bytes;    /* the ranges that the host reserved for the session */
    ULONG64 window_bytes;  /* the free ranges that the session reserved itself */
    ULONG64 pieces;        /* and how many they are */
    ULONG64 free_bytes;    /* the free addresses below the limit that the walk saw afterwards;
                            * it stops counting once the host has its room */
    ULONG64 mutex_locks;   /* how often the threads of all processes took the lock of the memory */
    ULONG64 mutex_waits;   /* and how often another thread held it then */
};

/* the views of memory of one process, and what it has in the host's JIT code pool */
struct wine_process_memory_stats
{
    ULONG64 views;         /* number of its allocations and of the files and images that it maps */
    ULONG64 bytes;         /* and their size, with the pages that are only reserved */
    ULONG64 code_bytes;    /* its generated code in the pool */
    ULONG64 code_budget;   /* the room that the pool keeps for that */
    ULONG64 image_bytes;   /* the spans of its images in the pool */
};

/* how much generated code the pool keeps room for, for one process of single-process mode */
enum code_class
{
    CODE_CLASS_LARGE,      /* 100 MiB */
    CODE_CLASS_MEDIUM,     /*  52 MiB */
    CODE_CLASS_SMALL,      /*  16 MiB */
    CODE_CLASS_TINY,       /*   4 MiB, the least that a process starts with */
};

extern BOOL virtual_set_jit_pool( const struct wine_jit_pool_region *regions, unsigned int count );
extern void virtual_get_jit_pool_stats( struct wine_jit_pool_stats *stats );
extern void paneport_code_range_log( size_t size, unsigned int threads, const struct wine_jit_pool_stats *stats );
extern void virtual_get_jit_pool_failure( char *buffer, size_t size );
extern BOOL virtual_reserve_session_addresses( ULONG64 limit, ULONG64 budget, const ULONG64 *ranges,
                                               unsigned int count );
extern void virtual_get_address_space_stats( struct wine_address_space_stats *stats );
extern void virtual_get_process_stats( const struct ntdll_process *process,
                                       struct wine_process_memory_stats *stats );
extern BOOL paneport_get_process_memory( DWORD pid, struct wine_process_memory_stats *stats );
extern NTSTATUS virtual_admit_process( struct ntdll_process *process, enum code_class code_class );
extern void virtual_retire_process( struct ntdll_process *process );
extern void wait_suspend( CONTEXT *context );
extern NTSTATUS send_debug_event( struct thread_data *data, EXCEPTION_RECORD *rec,
                                  CONTEXT *context, BOOL first_chance );
extern NTSTATUS set_thread_context( HANDLE handle, const void *context, BOOL *self, USHORT machine );
extern NTSTATUS get_thread_context( HANDLE handle, void *context, BOOL *self, USHORT machine );
extern unsigned int alloc_object_attributes( const OBJECT_ATTRIBUTES *attr, struct object_attributes **ret,
                                             data_size_t *ret_len );
extern NTSTATUS system_time_precise( void *args );

extern void *anon_mmap_fixed( void *start, size_t size, int prot, int flags );
extern void *anon_mmap_alloc( size_t size, int prot );
extern void virtual_init(void);
extern ULONG_PTR get_system_affinity_mask(void);
extern UINT_PTR get_host_page_size(void);
extern void virtual_get_system_info( SYSTEM_BASIC_INFORMATION *info, BOOL wow64 );
extern NTSTATUS virtual_map_builtin_module( HANDLE mapping, void **module, SIZE_T *size,
                                            SECTION_IMAGE_INFORMATION *info, ULONG_PTR limit_low,
                                            ULONG_PTR limit_high, WORD machine, BOOL prefer_native, off_t offset );
extern NTSTATUS virtual_map_main_module( HANDLE mapping, USHORT machine );
extern NTSTATUS virtual_create_builtin_view( void *module, const UNICODE_STRING *nt_name,
                                             struct pe_image_info *info, void *so_handle );
extern NTSTATUS virtual_relocate_module( void *module );
extern struct thread_data *virtual_alloc_first_thread_data(void);
extern void virtual_alloc_first_teb(void);
extern NTSTATUS virtual_alloc_teb( struct thread_data *data );
struct thread_data *virtual_alloc_thread_data(void);
extern void virtual_free_thread_data( struct thread_data *data );
extern BOOL virtual_reap_process( struct ntdll_process *process, unsigned int max_views );
extern NTSTATUS virtual_clear_tls_index( ULONG index );
extern NTSTATUS virtual_alloc_thread_stack( INITIAL_TEB *stack, ULONG_PTR limit_low, ULONG_PTR limit_high,
                                            SIZE_T reserve_size, SIZE_T commit_size, BOOL guard_page );
extern ULONG_PTR virtual_take_window( ULONG_PTR size, ULONG_PTR guard );
extern NTSTATUS wow64_window_reserve(void);
extern void wow64_window_drop( struct ntdll_process *process );
extern BOOL wow64_window_translate( void **base, ULONG_PTR *limit_low, ULONG_PTR *limit_high );
extern void wow64_window_map_shared_data(void);
extern void virtual_map_user_shared_data(void);
extern void virtual_init_user_shared_data(void);
extern NTSTATUS virtual_handle_fault( struct thread_data *data, EXCEPTION_RECORD *rec, void *stack );
extern unsigned int virtual_locked_server_call( void *req_ptr );
extern ssize_t virtual_locked_read( int fd, void *addr, size_t size );
extern ssize_t virtual_locked_pread( int fd, void *addr, size_t size, off_t offset );
extern ssize_t virtual_locked_recvmsg( int fd, struct msghdr *hdr, int flags );
extern BOOL virtual_is_valid_code_address( const void *addr, SIZE_T size );
extern void *virtual_setup_exception( struct thread_data *data, void *stack_ptr, size_t size, EXCEPTION_RECORD *rec );
extern BOOL virtual_check_buffer_for_read( const void *ptr, SIZE_T size );
extern BOOL virtual_check_buffer_for_write( void *ptr, SIZE_T size );
extern SIZE_T virtual_uninterrupted_read_memory( const void *addr, void *buffer, SIZE_T size );
extern NTSTATUS virtual_uninterrupted_write_memory( void *addr, const void *buffer, SIZE_T size );
extern void virtual_set_force_exec( BOOL enable );
extern void virtual_enable_write_exceptions( BOOL enable );
extern void virtual_fill_image_information( const struct pe_image_info *pe_info,
                                            SECTION_IMAGE_INFORMATION *info );
extern void *get_builtin_so_handle( void *module );
extern NTSTATUS set_builtin_unixlib_name( void *module, const char *name );
extern BOOL is_emulated_code( ULONG_PTR ptr );

extern NTSTATUS get_thread_ldt_entry( HANDLE handle, THREAD_DESCRIPTOR_INFORMATION *info, ULONG len );
extern void *get_native_context( CONTEXT *context );
extern void *get_wow_context( CONTEXT *context );
extern BOOL get_thread_times( int unix_pid, int unix_tid, LARGE_INTEGER *kernel_time,
                              LARGE_INTEGER *user_time );
extern NTSTATUS signal_alloc_thread( TEB *teb );
extern void signal_free_thread( TEB *teb );
extern void signal_disable_syscall_dispatch(void);
extern void signal_init_process( TEB *teb );
extern void DECLSPEC_NORETURN signal_start_thread( PRTL_THREAD_START_ROUTINE entry, void *arg, TEB *teb );
extern SYSTEM_SERVICE_TABLE KeServiceDescriptorTable[4];
extern void __wine_syscall_dispatcher(void);
extern void __wine_syscall_dispatcher_return(void);
#ifdef __aarch64__
extern BOOL signal_check_tsd( void *expected );
#endif
extern void __wine_unix_call_dispatcher(void);
extern NTSTATUS signal_set_full_context( CONTEXT *context );
extern NTSTATUS get_thread_wow64_context( HANDLE handle, void *ctx, ULONG size );
extern NTSTATUS set_thread_wow64_context( HANDLE handle, const void *ctx, ULONG size );
extern void fill_vm_counters( VM_COUNTERS_EX *pvmi, int unix_pid );
extern void fill_paneport_vm_counters( VM_COUNTERS_EX *pvmi, DWORD pid );
extern NTSTATUS open_hkcu_key( const char *path, HANDLE *key );

extern NTSTATUS sync_ioctl( HANDLE file, ULONG code, void *in_buffer, ULONG in_size,
                            void *out_buffer, ULONG out_size );
extern NTSTATUS serial_DeviceIoControl( HANDLE device, HANDLE event, PIO_APC_ROUTINE apc, void *apc_user,
                                        IO_STATUS_BLOCK *io, UINT code, void *in_buffer,
                                        UINT in_size, void *out_buffer, UINT out_size );
extern NTSTATUS serial_FlushBuffersFile( int fd );
extern NTSTATUS sock_ioctl( HANDLE handle, HANDLE event, PIO_APC_ROUTINE apc, void *apc_user, IO_STATUS_BLOCK *io,
                            UINT code, void *in_buffer, UINT in_size, void *out_buffer, UINT out_size );
extern NTSTATUS sock_read( HANDLE handle, int fd, HANDLE event, PIO_APC_ROUTINE apc, void *apc_user,
                           IO_STATUS_BLOCK *io, void *buffer, ULONG length );
extern NTSTATUS sock_write( HANDLE handle, int fd, HANDLE event, PIO_APC_ROUTINE apc, void *apc_user,
                            IO_STATUS_BLOCK *io, const void *buffer, ULONG length );
extern NTSTATUS tape_DeviceIoControl( HANDLE device, HANDLE event, PIO_APC_ROUTINE apc, void *apc_user,
                                      IO_STATUS_BLOCK *io, UINT code, void *in_buffer,
                                      UINT in_size, void *out_buffer, UINT out_size );

extern struct async_fileio *alloc_fileio( DWORD size, async_callback_t callback );
extern void release_fileio( struct async_fileio *io );
extern NTSTATUS errno_to_status( int err );
extern NTSTATUS get_nt_and_unix_names( OBJECT_ATTRIBUTES *attr, UNICODE_STRING *nt_name,
                                       char **unix_name, UINT disposition, BOOL open_reparse );
extern NTSTATUS unix_to_nt_file_name( const char *unix_name, WCHAR **nt, UINT disposition );
extern NTSTATUS get_full_path( char *name, const WCHAR *curdir, UNICODE_STRING *nt_name );
extern NTSTATUS get_nt_path( const WCHAR *name, UNICODE_STRING *nt_name );
extern NTSTATUS open_unix_file( HANDLE *handle, const char *unix_name, ACCESS_MASK access,
                                OBJECT_ATTRIBUTES *attr, ULONG attributes, ULONG sharing, ULONG disposition,
                                ULONG options, void *ea_buffer, ULONG ea_length );
extern NTSTATUS get_device_info( int fd, struct _FILE_FS_DEVICE_INFORMATION *info );
extern void init_files(void);
extern void init_cpu_info(void);
extern void init_process_cookie(void);
extern void init_shared_data_cpuinfo( struct _KUSER_SHARED_DATA *data );
extern void file_complete_async( HANDLE handle, unsigned int options, HANDLE event, PIO_APC_ROUTINE apc, void *apc_user,
                                 IO_STATUS_BLOCK *io, NTSTATUS status, ULONG_PTR information );
extern void set_async_direct_result( HANDLE *async_handle, unsigned int options, IO_STATUS_BLOCK *io,
                                     NTSTATUS status, ULONG_PTR information, BOOL mark_pending );

#define MAX_DIR_ENTRY_LEN 255  /* max length of a directory entry in chars */

/* lookup_cache.c: the listings of folders that find_file_in_dir uses to find a name by another case */
struct stat;

struct lookup_cache_stamp  /* a folder, and the version of it that was read */
{
    ULONGLONG    dev, ino;
    LONGLONG     mtime_sec, ctime_sec;
    unsigned int mtime_nsec, ctime_nsec;
};

enum lookup_cache_answer { LOOKUP_CACHE_UNKNOWN, LOOKUP_CACHE_FOUND, LOOKUP_CACHE_ABSENT };

extern BOOL lookup_cache_enabled(void);
extern void lookup_cache_get_stamp( const struct stat *st, struct lookup_cache_stamp *stamp );
extern enum lookup_cache_answer lookup_cache_find( const struct lookup_cache_stamp *stamp, const WCHAR *name,
                                                   int length, char *real_name, size_t size );
extern void lookup_cache_drop( const struct lookup_cache_stamp *stamp );
extern BOOL lookup_cache_list( int root_fd, const char *dir, const struct lookup_cache_stamp *stamp );

extern NTSTATUS unixcall_wine_dbg_write( void *args );
extern NTSTATUS unixcall_wine_server_call( void *args );
extern NTSTATUS unixcall_wine_server_fd_to_handle( void *args );
extern NTSTATUS unixcall_wine_server_handle_to_fd( void *args );
extern NTSTATUS unixcall_wine_spawnvp( void *args );
extern NTSTATUS unixcall_get_shared_user_data( void *args );
extern NTSTATUS unixcall_register_teb_ptr( void *args );
extern NTSTATUS unixcall_get_current_teb( void *args );
extern NTSTATUS unixcall_jit_write_protect( void *args );
extern NTSTATUS unixcall_jit_get_write_address( void *args );
extern NTSTATUS unixcall_jit_get_code_limit( void *args );
extern NTSTATUS unixcall_code_watch( void *args );
extern NTSTATUS unixcall_paneport_take_steam_token( void *args );
#ifdef _WIN64
extern NTSTATUS wow64_wine_dbg_write( void *args );
extern NTSTATUS wow64_wine_server_call( void *args );
extern NTSTATUS wow64_wine_server_fd_to_handle( void *args );
extern NTSTATUS wow64_wine_server_handle_to_fd( void *args );
extern NTSTATUS wow64_wine_spawnvp( void *args );
#endif

extern void dbg_init(void);
extern void dbg_init_options(void);

extern void close_inproc_sync( HANDLE handle );
extern BOOL close_local_timer( HANDLE handle );
extern void release_local_timer( HANDLE handle );

extern NTSTATUS call_user_apc_dispatcher( CONTEXT *context_ptr, unsigned int flags, ULONG_PTR arg1, ULONG_PTR arg2,
                                          ULONG_PTR arg3, PNTAPCFUNC func, NTSTATUS status );
extern NTSTATUS call_user_exception_dispatcher( struct thread_data *data, EXCEPTION_RECORD *rec,
                                                CONTEXT *context );
extern void call_raise_user_exception_dispatcher( struct thread_data *data );

#define IMAGE_DLLCHARACTERISTICS_PREFER_NATIVE 0x0010 /* Wine extension */

#define TICKSPERSEC 10000000
#define NSECPERSEC 1000000000
#define SECS_1601_TO_1970  ((369 * 365 + 89) * (ULONGLONG)86400)

static inline ULONGLONG ticks_from_time_t( time_t time )
{
    if (sizeof(time_t) == sizeof(int))  /* time_t may be signed */
        return ((ULONGLONG)(ULONG)time + SECS_1601_TO_1970) * TICKSPERSEC;
    else
        return ((ULONGLONG)time + SECS_1601_TO_1970) * TICKSPERSEC;
}

static inline const char *debugstr_us( const UNICODE_STRING *us )
{
    if (!us) return "<null>";
    return debugstr_wn( us->Buffer, us->Length / sizeof(WCHAR) );
}

/* convert from straight ASCII to Unicode without depending on the current codepage */
static inline void ascii_to_unicode( WCHAR *dst, const char *src, size_t len )
{
    while (len--) *dst++ = (unsigned char)*src++;
}

static inline void *get_kernel_stack( struct thread_data *data )
{
    return data->signal_stack + signal_stack_size;
}

static inline struct teb_data *get_teb_data( struct thread_data *data )
{
    return data->teb ? (struct teb_data *)&data->teb->GdiTebBatch : NULL;
}

static inline struct syscall_frame *get_syscall_frame( struct thread_data *data )
{
    return data->teb ? get_teb_data(data)->syscall_frame : NULL;
}

static inline void alloc_syscall_frame( SIZE_T frame_size )
{
    struct thread_data *data = get_thread_data();
    void *frame = (char *)get_kernel_stack(data) + kernel_stack_size - frame_size;
    get_teb_data(data)->syscall_frame = frame;
}

static inline BOOL is_inside_signal_stack( struct thread_data *data, void *ptr )
{
    return ((char *)ptr >= data->signal_stack && (char *)ptr < data->signal_stack + signal_stack_size);
}

static inline BOOL is_inside_syscall( struct thread_data *data, ULONG_PTR sp )
{
    if (!data->teb) return TRUE;
    return ((char *)sp >= (char *)get_kernel_stack( data ) &&
            (char *)sp <= (char *)get_syscall_frame( data ));
}

/* In single-process mode a thread that has been ended goes on while it holds a lock of the Unix
 * libraries, or runs a call that nothing may cut off, but it never goes back to its program. The
 * dispatchers find its mark in the TEB, and other code in the thread data, since a thread may have
 * no TEB. */
static inline void mark_thread_killed( struct thread_data *data )
{
    data->killed = TRUE;
    if (data->teb) get_teb_data( data )->killed = TRUE;
}

/* whether the calling thread has been ended and goes on, in single-process mode */
static inline BOOL is_thread_killed( struct thread_data *data )
{
    return data->killed || paneport_take_kill( data );
}

/* A signal handler of single-process mode counts as a lock of its thread: the code that the signal
 * interrupted may be in the middle of anything, such as malloc, so no thread ends in a handler. */
static inline void enter_signal_handler( struct thread_data *data )
{
    data->lock_depth++;
    data->signal_depth++;
}

static inline void leave_signal_handler( struct thread_data *data )
{
    data->signal_depth--;
    data->lock_depth--;
}

/* In single-process mode an interruption that finds a thread in the middle of a system call must not hold
 * it up: the thread may have a lock that the server or another process needs, such as the allocator's,
 * and the server is another thread of the same Unix process. The thread goes on, and stops before it
 * goes back to its program (stop_at_return). It may wait at once only in a wait of its own that
 * begin_parked_wait has marked, with no lock but those below the guest code of a callback. This tells
 * which of the two holds, in the handler of the interruption. */
static inline BOOL is_in_parked_wait( struct thread_data *data )
{
    return data->parked && data->lock_depth - data->signal_depth == data->guest_lock_depth;
}

/* after a wait that begin_parked_wait allowed */
static inline void end_parked_wait( struct thread_data *data )
{
    __atomic_signal_fence( __ATOMIC_SEQ_CST );
    WriteNoFence( &data->parked, FALSE );
}

static inline CLIENT_ID make_client_id( ULONG pid, ULONG tid )
{
    CLIENT_ID id = { .UniqueProcess = ULongToHandle(pid), .UniqueThread = ULongToHandle(tid) };
    return id;
}

static inline void mutex_lock( pthread_mutex_t *mutex )
{
    /* Upstream's exiting process takes no lock any more, because a thread that it ended may have held
     * it. In single-process mode the lock is another process's too, and no thread ends with one. */
    if (!paneport_mode && process_exiting) return;
    enter_unix_lock_type( UNIX_LOCK_MUTEX, mutex );
    pthread_mutex_lock( mutex );
}

static inline void mutex_unlock( pthread_mutex_t *mutex )
{
    if (!paneport_mode && process_exiting) return;
    pthread_mutex_unlock( mutex );
    leave_unix_lock_type( mutex );
}

static inline struct async_data server_async( HANDLE handle, struct async_fileio *user, HANDLE event,
                                              PIO_APC_ROUTINE apc, void *apc_context, client_ptr_t iosb )
{
    struct async_data async;
    async.handle      = wine_server_obj_handle( handle );
    async.user        = wine_server_client_ptr( user );
    async.iosb        = iosb;
    async.event       = wine_server_obj_handle( event );
    async.apc         = wine_server_client_ptr( apc );
    async.apc_context = wine_server_client_ptr( apc_context );
    return async;
}

static inline NTSTATUS wait_async( HANDLE handle, BOOL alertable )
{
    return server_wait_for_object( handle, alertable, NULL );
}

static inline BOOL in_wow64_call(void)
{
    return is_win64 && is_wow64();
}

static inline void set_async_iosb( client_ptr_t iosb, NTSTATUS status, ULONG_PTR info )
{
    if (!iosb) return;

    /* GetOverlappedResult() and WSAGetOverlappedResult() expect that if the
     * status is written, that the information (and buffer, which was written
     * earlier from the async callback) will be available. Hence we need to
     * store the status last, with release semantics to ensure that those
     * writes are visible. This release is paired with a read-acquire in
     * GetOverlappedResult() and WSAGetOverlappedResult():
     *
     * CPU 0 (set_async_iosb)            CPU 1 (GetOverlappedResultEx)
     * ===========================       ===========================
     * write buffer
     * write Information
     * WriteRelease(Status) <--------.
     *                               |
     *                               |
     *                (paired with)  `-> ReadAcquire(Status)
     *                                   read Information
     */

    if (in_wow64_call())
    {
        IO_STATUS_BLOCK32 *io = wine_server_get_ptr( iosb );
        io->Information = info;
        WriteRelease( &io->Status, status );
    }
    else
    {
        IO_STATUS_BLOCK *io = wine_server_get_ptr( iosb );
        io->Information = info;
        WriteRelease( &io->Status, status );
    }
}

static inline client_ptr_t iosb_client_ptr( IO_STATUS_BLOCK *io )
{
    if (io && in_wow64_call()) return wine_server_client_ptr( io->Pointer );
    return wine_server_client_ptr( io );
}

static inline ULONG_PTR get_zero_bits_limit( ULONG_PTR zero_bits )
{
    unsigned int shift;

    if (zero_bits == 0) return 0;

    if (zero_bits < 32) shift = 32 + zero_bits;
    else
    {
        shift = 63;
#ifdef _WIN64
        if (zero_bits >> 32) { shift -= 32; zero_bits >>= 32; }
#endif
        if (zero_bits >> 16) { shift -= 16; zero_bits >>= 16; }
        if (zero_bits >> 8) { shift -= 8; zero_bits >>= 8; }
        if (zero_bits >> 4) { shift -= 4; zero_bits >>= 4; }
        if (zero_bits >> 2) { shift -= 2; zero_bits >>= 2; }
        if (zero_bits >> 1) { shift -= 1; }
    }
    return (~(UINT64)0) >> shift;
}


enum loadorder
{
    LO_INVALID,
    LO_DISABLED,
    LO_NATIVE,
    LO_BUILTIN,
    LO_NATIVE_BUILTIN,  /* native then builtin */
    LO_BUILTIN_NATIVE,  /* builtin then native */
    LO_DEFAULT          /* nothing specified, use default strategy */
};

extern void set_load_order_app_name( const WCHAR *app_name );
extern enum loadorder get_load_order( const UNICODE_STRING *nt_name, BOOL is_system_dir,
                                      const struct pe_mapping_info *pe_mapping );

static inline WCHAR ntdll_towupper( WCHAR ch )
{
    return ch + uctable[uctable[uctable[ch >> 8] + ((ch >> 4) & 0x0f)] + (ch & 0x0f)];
}

static inline WCHAR ntdll_towlower( WCHAR ch )
{
    return ch + lctable[lctable[lctable[ch >> 8] + ((ch >> 4) & 0x0f)] + (ch & 0x0f)];
}

static inline WCHAR *ntdll_wcsupr( WCHAR *str )
{
    WCHAR *ret;
    for (ret = str; *str; str++) *str = ntdll_towupper(*str);
    return ret;
}

#define wcsupr(str)        ntdll_wcsupr(str)
#define towupper(c)        ntdll_towupper(c)
#define towlower(c)        ntdll_towlower(c)

static inline void init_unicode_string( UNICODE_STRING *str, const WCHAR *data )
{
    str->Length = wcslen(data) * sizeof(WCHAR);
    str->MaximumLength = str->Length + sizeof(WCHAR);
    str->Buffer = (WCHAR *)data;
}

static inline NTSTATUS map_section( HANDLE mapping, void **ptr, SIZE_T *size, ULONG protect )
{
    *ptr = NULL;
    *size = 0;
    return NtMapViewOfSection( mapping, NtCurrentProcess(), ptr, user_space_wow_limit,
                               0, NULL, size, ViewShare, 0, protect );
}

static const ULONG cpsr_user_mask = 0xf620fc30;

/* LDT definitions */

#if defined(__i386__) || defined(__x86_64__)

struct ldt_bits
{
    unsigned int limit : 24;
    unsigned int type : 5;
    unsigned int granularity : 1;
    unsigned int default_big : 1;
};

#define LDT_SIZE 8192

extern UINT ldt_bitmap[LDT_SIZE / 32];

extern void ldt_set_entry( WORD sel, LDT_ENTRY entry );
extern WORD ldt_update_entry( WORD sel, LDT_ENTRY entry );
extern NTSTATUS ldt_get_entry( WORD sel, CLIENT_ID client_id, LDT_ENTRY *entry );

static const LDT_ENTRY null_entry;
static const struct ldt_bits data_segment = { .type = 0x13, .default_big = 1 };
static const struct ldt_bits code_segment = { .type = 0x1b, .default_big = 1 };

static inline unsigned int ldt_get_base( LDT_ENTRY ent )
{
    return (ent.BaseLow |
            (unsigned int)ent.HighWord.Bits.BaseMid << 16 |
            (unsigned int)ent.HighWord.Bits.BaseHi << 24);
}

static inline struct ldt_bits ldt_set_limit( struct ldt_bits bits, unsigned int limit )
{
    if ((bits.granularity = (limit >= 0x100000))) limit >>= 12;
    bits.limit = limit;
    return bits;
}

static inline LDT_ENTRY ldt_make_entry( unsigned int base, struct ldt_bits bits )
{
    LDT_ENTRY entry;

    entry.BaseLow                   = (WORD)base;
    entry.HighWord.Bits.BaseMid     = (BYTE)(base >> 16);
    entry.HighWord.Bits.BaseHi      = (BYTE)(base >> 24);
    entry.LimitLow                  = (WORD)bits.limit;
    entry.HighWord.Bits.LimitHi     = bits.limit >> 16;
    entry.HighWord.Bits.Dpl         = 3;
    entry.HighWord.Bits.Pres        = 1;
    entry.HighWord.Bits.Type        = bits.type;
    entry.HighWord.Bits.Granularity = bits.granularity;
    entry.HighWord.Bits.Sys         = 0;
    entry.HighWord.Bits.Reserved_0  = 0;
    entry.HighWord.Bits.Default_Big = bits.default_big;
    return entry;
}

static inline WORD ldt_alloc_entry( LDT_ENTRY entry )
{
    int idx;
    for (idx = 0; idx < ARRAY_SIZE(ldt_bitmap); idx++)
    {
        if (ldt_bitmap[idx] == ~0u) continue;
        idx = idx * 32 + __builtin_ffs( ~ldt_bitmap[idx] ) - 1;
        return ldt_update_entry( (idx << 3) | 7, entry );
    }
    return 0;
}

static inline void ldt_free_entry( WORD sel )
{
    unsigned int index = sel >> 3;
    ldt_bitmap[index / 32] &= ~(1u << (index & 31));
}

static inline LDT_ENTRY ldt_make_cs32_entry(void)
{
    return ldt_make_entry( 0, ldt_set_limit( code_segment, ~0u ));
}

static inline LDT_ENTRY ldt_make_ds32_entry(void)
{
    return ldt_make_entry( 0, ldt_set_limit( data_segment, ~0u ));
}

static inline LDT_ENTRY ldt_make_fs32_entry( void *teb )
{
    return ldt_make_entry( PtrToUlong(teb), ldt_set_limit( data_segment, page_size - 1 ));
}

static inline int is_gdt_sel( WORD sel )
{
    return !(sel & 4);
}

#endif  /* defined(__i386__) || defined(__x86_64__) */

#endif /* __NTDLL_UNIX_PRIVATE_H */
