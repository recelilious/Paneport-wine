/*
 * Wine's single-process mode for Paneport
 *
 * Copyright 2026 recelilious and the Paneport contributors
 * Copyright (C) 2002 Andreas Mohr
 * Copyright (C) 2002 Shachar Shemesh
 *
 * The SMBIOS structures and find_smbios_entry come from programs/wineboot/wineboot.c, and the
 * hardware keys of the boot step are adapted from it: the two copyright lines above are that
 * file's.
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

/*
 * In single-process mode, Wine runs inside the process of Paneport's native host, since an iOS
 * app may never create another process: the wineserver runs as a thread of the host, and each
 * Windows process as a group of threads. Nothing forks or execs, and no thread sends another a
 * signal. The host loads this library, finds the entry points of include/wine/paneport.h with
 * dlsym, and passes the table of its paneport/wine_bridge.h, through which Wine reaches the
 * host. This file holds the entry points of a session, the boot step that takes the place of
 * wineboot's process, and the thread control that takes the place of the wineserver's SIGUSR1 and
 * SIGQUIT. unix_process.c has those of a process: its record, its start and its end.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
# include <sys/syscall.h>
#endif
#ifdef __APPLE__
# include <mach/mach.h>
# include <mach/vm_map.h>
# include <pthread/qos.h>
# include <TargetConditionals.h>
#endif

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "ddk/wdm.h"
#include "unix_private.h"
#include "wine/asm.h"
#include "wine/debug.h"
#include "wine/paneport.h"
#include "wine/server_paneport.h"
#include "wine/unix_paneport.h"

WINE_DEFAULT_DEBUG_CHANNEL(process);

BOOL paneport_mode = FALSE;
BOOL paneport_check_locks = FALSE;  /* PANEPORT_CHECK_LOCKS, a test mode */
unsigned int paneport_umask = 022;  /* read once, before the server thread starts */

static const pp_wine_bridge_t *bridge;
static pthread_mutex_t paneport_mutex = PTHREAD_MUTEX_INITIALIZER;
static BOOL session_started;
static void *server_library;
static wine_paneport_server_run_t server_lib_run;
static wine_paneport_server_connect_t server_lib_connect;
static wine_paneport_server_stop_t server_lib_stop;
static wine_paneport_server_terminate_t server_lib_terminate;


/***********************************************************************
 *           paneport_log
 *
 * Hands a line to the host's log. Never in a signal handler.
 */
void paneport_log( int level, const char *format, ... )
{
    char buffer[1024];  /* longer than the 512 bytes at which the host cuts a line, which the pool's counter line can pass */
    va_list args;

    if (!bridge) return;
    va_start( args, format );
    vsnprintf( buffer, sizeof(buffer), format, args );
    va_end( args );
    bridge->log( level, buffer );
}


/***********************************************************************
 *           paneport_pool_log
 *
 * Hands a line about the JIT code pool to the host's log, for the memory manager: its ERR output
 * goes to descriptor 2, which the host never reads, and a call on the pool's memory that the
 * system refused has to reach the host's log, as an error when it fails a load or a request,
 * and as a warning otherwise. Never in a signal handler. Leaves errno as it was.
 */
void paneport_pool_log( BOOL error, const char *format, ... )
{
    char buffer[512];
    va_list args;
    int saved_errno = errno;

    if (!bridge) return;
    va_start( args, format );
    vsnprintf( buffer, sizeof(buffer), format, args );
    va_end( args );
    bridge->log( error ? PP_WINE_LOG_ERROR : PP_WINE_LOG_WARNING, buffer );
    errno = saved_errno;
}


/***********************************************************************
 *           paneport_window_log
 *
 * Hands a line about the addresses of a 32-bit program to the host's log, as an error when the
 * program cannot start, and as information otherwise. Never in a signal handler. Leaves errno as
 * it was.
 */
void paneport_window_log( BOOL error, const char *format, ... )
{
    char buffer[512];
    va_list args;
    int saved_errno = errno;

    if (!bridge) return;
    va_start( args, format );
    vsnprintf( buffer, sizeof(buffer), format, args );
    va_end( args );
    bridge->log( error ? PP_WINE_LOG_ERROR : PP_WINE_LOG_INFO, buffer );
    errno = saved_errno;
}


/***********************************************************************
 *           paneport_code_range_log
 *
 * Hands a line to the host's log about a range of the JIT code pool that now holds generated
 * code, for the memory manager. The time counts from the first range of the session, and the
 * line starts otherwise than the pool's counters, which Paneport's harness finds by their start.
 * The caller holds virtual_mutex, which also guards the time of the first range.
 */
void paneport_code_range_log( size_t size, unsigned int threads, const struct wine_jit_pool_stats *stats )
{
    static LONGLONG first;
    LARGE_INTEGER now;

    NtQueryPerformanceCounter( &now, NULL );
    if (!first) first = now.QuadPart;
    paneport_log( PP_WINE_LOG_INFO, "jit code: range %llu process %04x bytes %llu live_ranges %llu "
                  "live_bytes %llu threads %u ms %llu",
                  (unsigned long long)stats->allocations, (unsigned int)GetCurrentProcessId(),
                  (unsigned long long)size, (unsigned long long)(stats->allocations - stats->frees),
                  (unsigned long long)stats->code_bytes, threads,
                  (unsigned long long)((now.QuadPart - first) / 10000) );
}


/***********************************************************************
 *           paneport_fatal
 *
 * Ends the app after a failure that the session cannot survive, since single-process mode
 * never calls exit: the host's dispatcher writes the crash record. The text also goes to
 * standard error, as upstream's fatal errors do, because the abort may come before the host
 * delivers its log line. The thread stops being a guest thread first, so that the dispatcher
 * does not hand the abort to Wine's own handler, which would make it an exception of the guest.
 *
 * The text ends with a short note that names the thread's process by its number, and when the JIT
 * code pool had a call refused, with one that names the newest of these, since the crash record
 * keeps only the end of the last line that was logged as an error, and the pool's own line comes
 * before this one. The notes go before the line's end: the host's log splits at the end of a
 * line, and a note after it would be a line of its own, and the record's text. The loader's text
 * ends with one.
 */
void paneport_fatal( const char *text )
{
    struct thread_data *data = thread_data_key_valid ? get_thread_data() : NULL;
    char process[24] = "", failure[48], line[1100];
    size_t length = strlen( text ), tail;

    if (data && data->process->pid)
        snprintf( process, sizeof(process), "; process %04x", (int)data->process->pid );
    virtual_get_jit_pool_failure( failure, sizeof(failure) );
    if (process[0] || failure[0])
    {
        for (tail = length; tail && text[tail - 1] == '\n'; tail--) /* nothing */;
        snprintf( line, sizeof(line), "%.*s%s%s%s", (int)tail, text, process, failure, text + tail );
        text = line;
    }
    fprintf( stderr, "wine: %s\n", text );
    if (bridge)
    {
        bridge->log( PP_WINE_LOG_ERROR, text );
        bridge->unmark_thread();
    }
    abort();
}


/***********************************************************************
 *           apply_environment
 *
 * Puts the session's variables into the process's environment, where Wine's Unix side reads
 * its settings with getenv, and from which a process takes its Windows environment.
 */
static BOOL apply_environment( const char *block )
{
    const char *entry, *value;
    char name[256];

    if (!block) return TRUE;
    for (entry = block; *entry; entry += strlen( entry ) + 1)
    {
        if (!(value = strchr( entry, '=' )) || value == entry || value - entry >= sizeof(name))
            return FALSE;
        memcpy( name, entry, value - entry );
        name[value - entry] = 0;
        if (setenv( name, value + 1, 1 )) return FALSE;
    }
    return TRUE;
}


/***********************************************************************
 *           prepare_prefix
 *
 * Makes what the prefix needs before the server starts, as setup_config_dir does for a new
 * one, without a drive for the host's root: drive_c, dosdevices and the c: link. It removes
 * every drive that maps the host's root, and the program's drive of an earlier launch.
 */
static BOOL prepare_prefix( int config_fd )
{
    char link[2048], name[3] = "a:";
    struct stat st;
    int devices_fd;
    ssize_t len;

    if (mkdirat( config_fd, "drive_c", 0777 ) == -1 && errno != EEXIST) return FALSE;
    if (mkdirat( config_fd, "dosdevices", 0777 ) == -1 && errno != EEXIST) return FALSE;
    if ((devices_fd = openat( config_fd, "dosdevices", O_RDONLY | O_DIRECTORY | O_CLOEXEC )) == -1)
        return FALSE;
    if (fstatat( devices_fd, "c:", &st, AT_SYMLINK_NOFOLLOW ) == -1 &&
        symlinkat( "../drive_c", devices_fd, "c:" ) == -1)
    {
        close( devices_fd );
        return FALSE;
    }
    for (name[0] = 'a'; name[0] <= 'z'; name[0]++)
    {
        if ((len = readlinkat( devices_fd, name, link, sizeof(link) - 1 )) == -1) continue;
        link[len] = 0;
        if (!strcmp( link, "/" ) || name[0] == PANEPORT_PROGRAM_DRIVE) unlinkat( devices_fd, name, 0 );
    }
    close( devices_fd );
    return TRUE;
}


/***********************************************************************
 *           server_log
 */
static void server_log( int level, const char *text )
{
    if (bridge) bridge->log( level, text );
}


/***********************************************************************
 *           read_jit_pool
 *
 * Reads the regions of the host's JIT code pool through the bridge, once, and hands them to
 * the memory manager, which serves ARM64EC code from them from then on. A host without a pool
 * lists no region, and ARM64EC code is then mapped as it is without Paneport; an iOS device
 * has no such way, so a session without a pool does not start there.
 */
static BOOL read_jit_pool(void)
{
    pp_wine_jit_region_t regions[16];
    struct wine_jit_pool_region pool[ARRAY_SIZE(regions)];
    struct wine_jit_pool_stats stats;
    uint32_t i, count = 0;

    if (bridge->get_jit_pool( regions, ARRAY_SIZE(regions), &count ) || count > ARRAY_SIZE(regions))
    {
        paneport_log( PP_WINE_LOG_ERROR, "the host's JIT code pool could not be read (%u regions)", count );
        return FALSE;
    }
    if (!count)
    {
#if defined(__APPLE__) && TARGET_OS_IPHONE && !TARGET_OS_SIMULATOR
        paneport_log( PP_WINE_LOG_ERROR, "the host has no JIT code pool, and nothing else can run code here" );
        return FALSE;
#else
        return TRUE;
#endif
    }
    for (i = 0; i < count; i++)
    {
        pool[i].exec  = (void *)(UINT_PTR)regions[i].exec_address;
        pool[i].write = (void *)(UINT_PTR)regions[i].write_address;
        pool[i].size  = regions[i].size;
    }
    if (!virtual_set_jit_pool( pool, count ))
    {
        paneport_log( PP_WINE_LOG_ERROR, "the host's JIT code pool of %u regions cannot be used", count );
        return FALSE;
    }
    virtual_get_jit_pool_stats( &stats );
    paneport_log( PP_WINE_LOG_INFO, "jit pool: %u regions, %u for images", count, (unsigned int)stats.image_regions );
    return TRUE;
}


/* The memory that Windows reports as physical memory in single-process mode: what the host
 * derived from the app's memory limit when the session started, or 0 when the host knows no
 * limit. Read once, so that the memory manager never calls the host for it. */
ULONG64 paneport_physical_memory;

/* The part of it that the host last reported as available, which a failed read gives again.
 * Any thread reads and writes it, atomically. */
static ULONG64 last_available_memory;

C_ASSERT( PANEPORT_TIER_MIN_BYTES == PP_WINE_TIER_MIN_COMMIT_BYTES );

/* The counters of the memory tier, which one line of the host's log gives when the process
 * ends. */
static LONGLONG tier_commits;  /* commits that went to the tier */
static LONGLONG tier_bytes;    /* their bytes */
static LONGLONG tier_refused;  /* commits that the tier refused, which stayed ordinary memory */
static LONGLONG tier_off;      /* commits that found the tier off */


/***********************************************************************
 *           read_memory
 *
 * Reads, once, the physical memory that the host derived from the app's memory limit, which
 * every Windows call that reports physical memory gives from then on. A host that knows no
 * limit reports 0, and Windows then sees the machine's own memory, as it does without
 * Paneport: only Paneport's harness and the simulator run without a limit.
 */
static BOOL read_memory(void)
{
    pp_wine_memory_t memory = { sizeof(memory) };
    int32_t ret = bridge->get_memory( &memory );

    if (ret)
    {
        paneport_log( PP_WINE_LOG_ERROR, "the host's memory could not be read (%d)", ret );
        return FALSE;
    }
    paneport_physical_memory = memory.physical_memory_bytes;
    last_available_memory = memory.available_physical_bytes;
    if (!paneport_physical_memory)
        paneport_log( PP_WINE_LOG_WARNING, "memory report: the host knows no memory limit, so Windows sees the machine's memory" );
    else
        paneport_log( PP_WINE_LOG_INFO, "memory report: physical_bytes %llu available_bytes %llu limit_bytes %llu",
                      (unsigned long long)memory.physical_memory_bytes,
                      (unsigned long long)memory.available_physical_bytes,
                      (unsigned long long)memory.limit_bytes );
    return TRUE;
}


/***********************************************************************
 *           paneport_available_memory
 *
 * The physical memory that Windows reports as available: what the host's budget leaves the app
 * now, bounded by the reported physical memory less the app's footprint. Read through the
 * bridge at each call, which only the performance information of NtQuerySystemInformation
 * makes. The host's governor takes a lock there that its main thread takes too, so the call runs
 * with the signals of thread control blocked: no suspension or termination may leave the lock
 * held. A read that fails gives the last value that one gave, the session's start included,
 * rather than none.
 */
ULONG64 paneport_available_memory(void)
{
    static LONG logged;
    pp_wine_memory_t memory = { sizeof(memory) };
    ULONG64 available;
    sigset_t old_set;

    pthread_sigmask( SIG_BLOCK, &server_block_set, &old_set );
    if (!bridge->get_memory( &memory ))
    {
        available = memory.available_physical_bytes;
        __atomic_store_n( &last_available_memory, available, __ATOMIC_RELAXED );
    }
    else
    {
        available = __atomic_load_n( &last_available_memory, __ATOMIC_RELAXED );
        if (!InterlockedExchange( &logged, 1 ))
            paneport_log( PP_WINE_LOG_WARNING, "memory report: the host's available memory could not be read; the last value stays" );
    }
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );
    return available;
}


/***********************************************************************
 *           paneport_tier_map
 *
 * Asks the host to move a range of fresh committed memory, whole host pages that are readable
 * and writable and never executable, to its memory tier. Returns FALSE when the range stays
 * ordinary memory: it is too small, the tier is off, or the host refused it. A refusal leaves
 * the range as it was, except a failure of the system's, after which the range is mapped again
 * with unix_prot. virtual_mutex must be held by caller, whose uninterrupted section blocks the
 * signals of thread control while the host holds its locks.
 */
BOOL paneport_tier_map( void *base, size_t size, int unix_prot )
{
    int32_t ret;

    if (size < PANEPORT_TIER_MIN_BYTES) return FALSE;
    ret = bridge->tier_map( (UINT_PTR)base, size );
    if (!ret)
    {
        InterlockedIncrement64( &tier_commits );
        InterlockedExchangeAdd64( &tier_bytes, size );
        return TRUE;
    }
    if (ret == PP_WINE_E_UNSUPPORTED)
    {
        InterlockedIncrement64( &tier_off );
        return FALSE;
    }
    InterlockedIncrement64( &tier_refused );
    if (ret == PP_WINE_E_SYSTEM && anon_mmap_fixed( base, size, unix_prot, 0 ) == MAP_FAILED)
        paneport_fatal( "memory that the memory tier could not take could not be mapped again" );
    return FALSE;
}


/***********************************************************************
 *           paneport_tier_unmap
 *
 * Gives a range of whole host pages back to the host's memory tier, before the memory manager
 * decommits or frees it: the tier's pages in the range become reserved memory that nothing can
 * access, and the others stay as they are. virtual_mutex must be held by caller.
 */
void paneport_tier_unmap( void *base, size_t size )
{
    int32_t ret = bridge->tier_unmap( (UINT_PTR)base, size );

    if (!ret) return;
    paneport_log( PP_WINE_LOG_ERROR, "memory tier: %p-%p could not be given back (%d)",
                  base, (char *)base + size, ret );
    paneport_fatal( "memory could not be given back to the memory tier" );
}


/***********************************************************************
 *           log_memory_tier
 *
 * Hands the counters of the memory tier to the host's log in one line, when the process ends
 * after any commit asked for the tier. Paneport's harness reads the line.
 */
static void log_memory_tier(void)
{
    LONGLONG commits = ReadNoFence64( &tier_commits ), refused = ReadNoFence64( &tier_refused );
    LONGLONG off = ReadNoFence64( &tier_off );

    if (!commits && !refused && !off) return;
    paneport_log( PP_WINE_LOG_INFO, "memory tier: commits %lld bytes %lld refused %lld off %lld",
                  (long long)commits, (long long)ReadNoFence64( &tier_bytes ), (long long)refused, (long long)off );
}


/***********************************************************************
 *           reserve_addresses
 *
 * Reserves the session's window of addresses, bounded by the session's budget, and takes over
 * the ranges that the host reserved for it. One line of the host's log says what was taken,
 * which Paneport's harness reads. A window that would leave the host too little of its own
 * address space fails the session's start.
 */
static BOOL reserve_addresses( const struct wine_paneport_session *session )
{
    const struct wine_paneport_reservation *reservations = NULL;
    ULONG64 ranges[2 * 8], limit = 0, budget = 0;
    struct wine_address_space_stats stats;
    unsigned int count = 0;
    BOOL ret;

    /* A host of version 2 names no addresses, and gets the defaults. */
    if (session->struct_size >= WINE_PANEPORT_SESSION_SIZE_V3)
    {
        limit = session->address_limit;
        budget = session->address_budget;
        reservations = session->reservations;
    }
    if (reservations)
    {
        for ( ; reservations[count].size; count++)
        {
            if (count == ARRAY_SIZE(ranges) / 2) return FALSE;
            ranges[2 * count]     = reservations[count].address;
            ranges[2 * count + 1] = reservations[count].size;
        }
    }
    ret = virtual_reserve_session_addresses( limit, budget, ranges, count );
    virtual_get_address_space_stats( &stats );
    paneport_log( ret ? PP_WINE_LOG_INFO : PP_WINE_LOG_ERROR,
                  "address space: limit %llu budget %llu host_bytes %llu window_bytes %llu pieces %llu "
                  "free_bytes %llu%s",
                  (unsigned long long)stats.limit, (unsigned long long)stats.budget,
                  (unsigned long long)stats.host_bytes, (unsigned long long)stats.window_bytes,
                  (unsigned long long)stats.pieces, (unsigned long long)stats.free_bytes,
                  ret ? "" : " (the window cannot be reserved: it would leave the host too few addresses, "
                             "or the host's ranges are not usable)" );
    return ret;
}


/* How often thread control left an interruption pending because the thread had not reached its
 * user boundary in any round of paneport_interrupt_thread. */
static LONG paneport_boundary_timeouts;


/***********************************************************************
 *           log_jit_pool
 *
 * Hands the counters of the JIT code pool to the host's log in two lines, when the process
 * ends: the counters of the memory, and the flushes of the instruction cache. Paneport's
 * harness reads both.
 */
static void log_jit_pool(void)
{
    struct wine_jit_pool_stats stats;

    virtual_get_jit_pool_stats( &stats );
    if (!stats.regions) return;
    paneport_log( PP_WINE_LOG_INFO, "jit pool: regions %llu pool_bytes %llu code_limit %llu "
                  "pool_fex_bytes %llu pool_fex_peak_bytes %llu pool_pe_bytes %llu allocations %llu "
                  "frees %llu refusals %llu exec_pages_outside_pool %llu exec_pages_denied %llu "
                  "image_exec_pages_outside_pool %llu pool_pe_code_bytes %llu pool_pe_images %llu "
                  "pool_pe_slot_bytes %llu pool_pe_reuses %llu pool_pe_regions %llu "
                  "pool_pe_refusals %llu pool_pe_data_pages %llu pool_pe_maxima_lowered %llu "
                  "pool_vm_calls %llu pool_vm_failures %llu",
                  (unsigned long long)stats.regions, (unsigned long long)stats.pool_bytes,
                  (unsigned long long)stats.code_limit, (unsigned long long)stats.code_bytes,
                  (unsigned long long)stats.code_peak_bytes, (unsigned long long)stats.image_peak_bytes,
                  (unsigned long long)stats.allocations,
                  (unsigned long long)stats.frees, (unsigned long long)stats.refusals,
                  (unsigned long long)stats.exec_pages_outside, (unsigned long long)stats.exec_pages_denied,
                  (unsigned long long)stats.image_exec_pages_outside,
                  (unsigned long long)stats.image_code_peak_bytes, (unsigned long long)stats.image_slots,
                  (unsigned long long)stats.image_slot_bytes, (unsigned long long)stats.image_reuses,
                  (unsigned long long)stats.image_regions, (unsigned long long)stats.image_refusals,
                  (unsigned long long)stats.image_data_pages,
                  (unsigned long long)stats.image_maxima_lowered,
                  (unsigned long long)stats.vm_calls, (unsigned long long)stats.vm_failures );
    /* a line of its own: the host cuts a line at 511 bytes, and the one above has no room left
     * for these, whose names the harness's child reads */
    paneport_log( PP_WINE_LOG_INFO, "jit pool: icache_flushes %llu icache_flush_bytes %llu",
                  (unsigned long long)stats.icache_flushes, (unsigned long long)stats.icache_flush_bytes );
}


/***********************************************************************
 *           paneport_check_lock_depth
 *
 * In the test mode that PANEPORT_CHECK_LOCKS turns on: tells of a system call that starts or ends
 * while the thread holds more locks of the Unix libraries than the callback in which its guest code
 * runs, if any. A lock at the start is left over from a Unix call or a signal handler.
 */
void paneport_check_lock_depth( const char *when, const char *name, unsigned int id )
{
    struct thread_data *data = get_thread_data();
    int held = data->lock_depth - data->guest_lock_depth;

    if (!held) return;
    data->lock_depth = data->guest_lock_depth;  /* each is told once */
    paneport_log( PP_WINE_LOG_ERROR, "lock check: thread %04x holds %d locks too many at the %s of %s (%04x)",
                  (unsigned int)data->tid, held, when, name ? name : "a system call", id );
}


/***********************************************************************
 *           paneport_log_counters
 *
 * Hands the session's counters to the host's log, once no thread of a process that ended is left
 * and before its memory goes. The counters are the session's, so the last lines count for every
 * process.
 */
void paneport_log_counters(void)
{
    LONG timeouts = ReadAcquire( &paneport_boundary_timeouts );

    log_jit_pool();
    log_memory_tier();
    paneport_log_refusals();
    if (timeouts)
        paneport_log( PP_WINE_LOG_WARNING, "thread control: %d interruptions stayed pending, since the "
                      "thread never reached its user boundary", (int)timeouts );
}


/* The thread control of single-process mode. The wineserver asks for a thread to be
 * interrupted where it would send SIGUSR1 (suspension, context, system APCs) or SIGQUIT
 * (termination). The server's thread suspends the thread with a Mach call, notes what it asks
 * for, and moves the thread's pc to paneport_interrupt_trampoline, with its sp below the old
 * one and its red zone. The trampoline saves every register there and raises SIGUSR2 on its
 * own thread; usr2_handler puts the saved registers into the signal's context, so that Wine's
 * own SIGUSR1 or SIGQUIT handler runs on the state at which the thread stopped, as if that
 * signal had come there, and the handler's return goes back to it. While the thread had
 * SIGUSR2 blocked, in a section of Wine's that must not be interrupted, the SIGUSR2 waits in the
 * kernel until the thread unblocks it, as a real SIGUSR1 would.
 *
 * A thread suspended in a system call returns from it once resumed, and the kernel then
 * writes the call's results into x0, x1 and the flags, keeping the new pc, or moves the new pc
 * back one instruction to restart the call. The trampoline therefore starts one instruction
 * after a slot that tells the restart apart, and the registers it saves already hold the
 * call's results.
 *
 * A SIGUSR1 that finds the thread in one of Wine's system calls goes another way. There the thread may
 * hold a lock that the server itself needs, such as the allocator's, so it must not stop, nor wait for
 * a reply of the server. The server's thread marks it to stop when the call is done, and reads the
 * registers of the program where the call saved them (paneport_interrupt_call). */

#define PANEPORT_MAX_THREADS 4096

/* the rounds in which the server's interruption waits for a thread to reach its user boundary */
#define PANEPORT_BOUNDARY_ROUNDS 20

struct paneport_thread
{
    LONG               used;     /* the slot belongs to a thread */
    LONG               tid;      /* the thread's Unix tid as the server knows it, 0 when free */
    LONG               serial;   /* counts the slot's owners, so that a name given out again is
                                  * not taken for the thread that had it before */
#ifdef __APPLE__
    mach_port_t        port;     /* our own send right on the thread's port */
    struct thread_data *data;    /* the thread's data, which stays while the thread has the slot */
#endif
    LONG               pending;  /* PANEPORT_IRQ_ bits */
    LONG               injected; /* the trampoline is on its way */
    LONG               deferred; /* a SIGUSR2 waits in the kernel for the thread to unblock it */
    LONG               killed;   /* the server ended the thread; the pending bit goes, this stays */
    LONG               slowpath; /* syscall_dispatcher_return_slowpath waits for its frame */
    ULONG64            pc;      /* the state at which the thread was stopped */
    ULONG64            sp;
    struct paneport_save_area *area; /* where the trampoline saved the registers */
    LONG               entry_fault; /* a pending fault signal came at the trampoline's entry */
    sigset_t           mask;     /* the thread's signal mask at that point */
#ifndef __APPLE__
    LONG               answer;   /* what the thread does about its interruption, a PANEPORT_ANSWER_ */
    struct context_data contexts[2]; /* with PANEPORT_ANSWER_LATER, the registers of its program */
#endif
};

#ifndef __APPLE__
#define PANEPORT_ANSWER_NONE  0
#define PANEPORT_ANSWER_ASKED 1  /* the server's thread has sent a signal */
#define PANEPORT_ANSWER_NOW   2  /* paneport_stop_now */
#define PANEPORT_ANSWER_LATER 3  /* paneport_stop_later */
#define PANEPORT_ANSWER_AGAIN 4  /* paneport_stop_again */
#endif

static struct paneport_thread paneport_threads[PANEPORT_MAX_THREADS];

/* Held to interrupt a thread, which the server's thread and the reaper do. No thread of a program
 * takes it, so whoever holds it is never suspended. */
static pthread_mutex_t interrupt_mutex = PTHREAD_MUTEX_INITIALIZER;


/***********************************************************************
 *           paneport_init_thread
 *
 * Makes the calling thread, which has just set its signal stack, a guest thread for the host's
 * signal dispatcher, and a thread that the server can interrupt. It runs before the thread
 * tells the server its Unix tid.
 */
void paneport_init_thread( struct thread_data *data, int unix_tid )
{
    struct paneport_thread *thread = NULL;
    unsigned int i;
#ifdef __APPLE__
    /* a send right of our own keeps the name from standing for another port while the thread holds
     * its slot, and until the thread's end; paneport_join_thread gives it back */
    mach_port_t port = mach_thread_self();
#endif

    for (i = 0; i < PANEPORT_MAX_THREADS; i++)
    {
        if (InterlockedCompareExchange( &paneport_threads[i].used, 1, 0 )) continue;
        thread = &paneport_threads[i];
        thread->pending = 0;
        thread->injected = 0;
        thread->deferred = 0;
        thread->killed = 0;
        thread->slowpath = 0;
        thread->area = NULL;
        thread->entry_fault = 0;
#ifdef __APPLE__
        thread->port = port;
        thread->data = data;
#else
        thread->answer = PANEPORT_ANSWER_NONE;
#endif
        InterlockedIncrement( &thread->serial );
        WriteRelease( &thread->tid, unix_tid );
        break;
    }
    data->paneport = thread;
    if (!thread)
    {
        paneport_log( PP_WINE_LOG_ERROR, "too many threads for thread control" );
#ifdef __APPLE__
        /* the server's interruptions find no slot for the thread. The server still sets the thread's
         * priority by the name, and whoever joins the thread gives the right back */
        data->exit_port = port;
#endif
    }
    if (bridge && bridge->mark_thread( PP_THREAD_MARK_GUEST ))
        paneport_log( PP_WINE_LOG_ERROR, "the host could not mark a thread as a guest thread" );
}


/***********************************************************************
 *           paneport_exit_thread
 *
 * Undoes paneport_init_thread when the thread ends, before it closes its server pipes.
 *
 * The send right stays for paneport_join_thread. An interruption that comes later finds no slot for
 * the name. One that found the slot before suspends the thread by its name, sees the slot gone or
 * owned again, and resumes whatever it suspended: the right keeps the name on this thread until the
 * thread has been joined, and a name given out again after that comes with another serial.
 *
 * One gap stays open, between the join of the thread and the server's read of its closed pipes.
 * Until then the server may still use the name, for an interruption that found the slot before or
 * for the thread's priority, and the name may already stand for something else: for another
 * thread, whose priority then changes or which stops for a moment, or for a port that is no
 * thread's. Upstream's get_unix_tid keeps no right either, but there a call that meets such a port
 * fails, while iOS ends an app that sends it a thread's call. The system gives a name out again
 * only after many other uses of its place in the table of names, all of which would have to come
 * within that time. The gap closes when the server gives the right back, once it has handled the
 * thread's end.
 */
void paneport_exit_thread( struct thread_data *data )
{
    struct paneport_thread *thread = data->paneport;

    if (thread)
    {
#ifdef __APPLE__
        data->exit_port = thread->port;
#endif
        WriteRelease( &thread->tid, 0 );
        data->paneport = NULL;
        WriteRelease( &thread->used, 0 );
    }
    if (bridge) bridge->unmark_thread();
}


/***********************************************************************
 *           paneport_join_thread
 *
 * Joins a thread that has left. Returns FALSE when the system has not ended it after so many
 * microseconds more: the thread's memory must stay then, and the caller tries again later.
 *
 * A thread ends on the kernel stack in its thread data, where its signal stack lies too. On Apple's
 * systems the join alone does not tell that the thread has run its last step there. If the memory goes
 * before that, the thread faults, the system finds no signal stack for the handler either, and it ends
 * the whole Unix process with SIGILL. The right to the thread turns into a dead name once the system
 * has ended the thread, which may be a moment after the last step. Without the right nothing more can
 * be learnt, and the join has to do.
 */
BOOL paneport_join_thread( struct thread_data *data, unsigned int patience )
{
    BOOL first = !data->joined;

    if (first) pthread_join( data->pthread_id, NULL );
    data->joined = TRUE;
#ifdef __APPLE__
    if (data->exit_port)
    {
        struct ntdll_process *process = data->process;
        struct timespec start, now;
        mach_port_type_t type = 0;
        unsigned int waited = 0;
        kern_return_t ret;

        clock_gettime( CLOCK_MONOTONIC, &start );
        while (!(ret = mach_port_type( mach_task_self(), data->exit_port, &type )) &&
               !(type & MACH_PORT_TYPE_DEAD_NAME) && waited < patience)
        {
            usleep( 50 );
            clock_gettime( CLOCK_MONOTONIC, &now );
            waited = (now.tv_sec - start.tv_sec) * 1000000 + (now.tv_nsec - start.tv_nsec) / 1000;
        }
        if (first && (waited || !(type & MACH_PORT_TYPE_DEAD_NAME))) InterlockedIncrement( &process->late_ends );
        InterlockedExchangeAdd( &process->late_end_us, waited );
        if (ret) paneport_log( PP_WINE_LOG_ERROR, "the right to thread %04x went before its join: error %d",
                               (unsigned int)data->tid, ret );
        else if (!(type & MACH_PORT_TYPE_DEAD_NAME)) return FALSE;
        else mach_port_deallocate( mach_task_self(), data->exit_port );
        data->exit_port = 0;
    }
#endif
    return TRUE;
}


/***********************************************************************
 *           find_thread
 *
 * The slot of the thread with this name, and the count of the slot's owners. The count is read
 * before the name, so that it is never the count of a later owner with the same name.
 */
static struct paneport_thread *find_thread( unsigned int tid, LONG *serial )
{
    unsigned int i;

    if (!tid) return NULL;
    for (i = 0; i < PANEPORT_MAX_THREADS; i++)
    {
        *serial = ReadAcquire( &paneport_threads[i].serial );
        if ((unsigned int)ReadAcquire( &paneport_threads[i].tid ) == tid) return &paneport_threads[i];
    }
    return NULL;
}


#if defined(__APPLE__) && defined(__aarch64__)

extern void paneport_interrupt_restart(void);
void paneport_interrupt_entry( struct paneport_save_area *area );


/***********************************************************************
 *           same_thread
 *
 * Whether the slot that find_thread gave for a name still belongs to the thread that had it
 * then, after a suspension by that name.
 */
static BOOL same_thread( struct paneport_thread *thread, unsigned int tid, LONG serial )
{
    LONG current;

    return find_thread( tid, &current ) == thread && current == serial;
}

/* The trampoline's entry is paneport_interrupt_restart + 4; a restarted system call comes back
 * to the slot before it. Each path saves x0 and x1 first, then the flag of the restart. */
__ASM_GLOBAL_FUNC( paneport_interrupt_restart,
                   "b 2f\n\t"
                   "stp x0, x1, [sp]\n\t"
                   "mov x0, #0\n\t"
                   "b 3f\n"
                   "2:\tstp x0, x1, [sp]\n\t"
                   "mov x0, #1\n"
                   "3:\tstr x0, [sp, #0x100]\n\t"
                   "stp x2, x3, [sp, #0x10]\n\t"
                   "stp x4, x5, [sp, #0x20]\n\t"
                   "stp x6, x7, [sp, #0x30]\n\t"
                   "stp x8, x9, [sp, #0x40]\n\t"
                   "stp x10, x11, [sp, #0x50]\n\t"
                   "stp x12, x13, [sp, #0x60]\n\t"
                   "stp x14, x15, [sp, #0x70]\n\t"
                   "stp x16, x17, [sp, #0x80]\n\t"
                   "stp x18, x19, [sp, #0x90]\n\t"
                   "stp x20, x21, [sp, #0xa0]\n\t"
                   "stp x22, x23, [sp, #0xb0]\n\t"
                   "stp x24, x25, [sp, #0xc0]\n\t"
                   "stp x26, x27, [sp, #0xd0]\n\t"
                   "stp x28, x29, [sp, #0xe0]\n\t"
                   "str x30, [sp, #0xf0]\n\t"
                   "mrs x0, nzcv\n\t"
                   "str x0, [sp, #0xf8]\n\t"
                   "mrs x0, fpcr\n\t"
                   "str x0, [sp, #0x108]\n\t"
                   "mrs x0, fpsr\n\t"
                   "str x0, [sp, #0x110]\n\t"
                   "stp q0, q1, [sp, #0x120]\n\t"
                   "stp q2, q3, [sp, #0x140]\n\t"
                   "stp q4, q5, [sp, #0x160]\n\t"
                   "stp q6, q7, [sp, #0x180]\n\t"
                   "stp q8, q9, [sp, #0x1a0]\n\t"
                   "stp q10, q11, [sp, #0x1c0]\n\t"
                   "stp q12, q13, [sp, #0x1e0]\n\t"
                   "stp q14, q15, [sp, #0x200]\n\t"
                   "stp q16, q17, [sp, #0x220]\n\t"
                   "stp q18, q19, [sp, #0x240]\n\t"
                   "stp q20, q21, [sp, #0x260]\n\t"
                   "stp q22, q23, [sp, #0x280]\n\t"
                   "stp q24, q25, [sp, #0x2a0]\n\t"
                   "stp q26, q27, [sp, #0x2c0]\n\t"
                   "stp q28, q29, [sp, #0x2e0]\n\t"
                   "stp q30, q31, [sp, #0x300]\n\t"
                   "mov x0, sp\n\t"
                   "bl " __ASM_NAME("paneport_interrupt_entry") "\n\t"
                   "brk #0xf00f" )


/***********************************************************************
 *           paneport_interrupt_entry
 *
 * Called by the trampoline on the interrupted thread, with every register saved. It raises
 * SIGUSR2, whose handler never comes back here.
 */
void paneport_interrupt_entry( struct paneport_save_area *area )
{
    struct thread_data *data = get_thread_data();
    struct paneport_thread *thread = data ? data->paneport : NULL;
    sigset_t set;
    stack_t ss;

    if (!thread) abort();

    /* Darwin keeps whether a thread runs on its signal stack as a flag, which a signal's
     * delivery sets and only its sigreturn clears. The flag set while the thread was stopped
     * outside its signal stack, and outside the kernel stack where a handler may end the thread,
     * means that the server's write of the trampoline's state undid a delivery whose handler then
     * never ran: the thread's next signal would come on its own stack. The check runs only where
     * the thread's signal stack is the one Wine set, and is enabled. */
    if (!sigaltstack( NULL, &ss ) && !(ss.ss_flags & SS_DISABLE) && (ss.ss_flags & SS_ONSTACK) &&
        ss.ss_sp == data->signal_stack && !is_inside_signal_stack( data, (void *)thread->sp ) &&
        !is_inside_syscall( data, thread->sp ))
    {
        char text[256];

        snprintf( text, sizeof(text), "an interruption overwrote a signal delivery: the kernel says the thread "
                  "runs on its signal stack %p-%p, but it was stopped with sp %p and pc %p",
                  data->signal_stack, (char *)data->signal_stack + signal_stack_size,
                  (void *)thread->sp, (void *)thread->pc );
        /* thread control waits until the log call has returned */
        pthread_sigmask( SIG_BLOCK, &server_block_set, NULL );
        paneport_fatal( text );
    }
    thread->area = area;
    sigemptyset( &set );
    sigaddset( &set, SIGUSR2 );
    pthread_sigmask( SIG_UNBLOCK, &set, &thread->mask );
    raise( SIGUSR2 );
    abort();
}


/***********************************************************************
 *           paneport_read_memory
 *
 * Reads memory of a program through the kernel, which reports an error where an access of our own would
 * fault, for a thread that must not fault.
 */
BOOL paneport_read_memory( void *dst, const void *src, SIZE_T size )
{
    vm_size_t done = 0;

    return !vm_read_overwrite( mach_task_self(), (vm_address_t)src, size, (vm_address_t)dst, &done ) &&
           done == size;
}


/***********************************************************************
 *           paneport_write_memory
 */
BOOL paneport_write_memory( void *dst, const void *src, SIZE_T size )
{
    return !vm_write( mach_task_self(), (vm_address_t)dst, (vm_offset_t)src, size );
}


/***********************************************************************
 *           wait_for_user_boundary
 *
 * Waits until a suspended thread no longer runs, or waits uninterruptibly, inside the kernel.
 * thread_suspend returns once the thread is off its CPU, but a thread that was preempted inside
 * the kernel, or waits there for a page, still runs on to its user boundary when it gets a CPU:
 * it may finish a sigreturn, deliver a signal or write a system call's results, all of which
 * change its user state. A state read before that, and written back with the trampoline's pc
 * after it, would undo that change. A thread at its user boundary waits for its suspension to
 * end, and its user state stays until it runs again. A thread in an interruptible wait reports
 * TH_STATE_WAITING too, though it is still inside its system call: paneport_interrupt_thread
 * therefore aborts the call first, so that a thread whose wait the abort ends leaves its call and
 * parks at its boundary before its state is read. A wait that goes on through the abort cannot be
 * told from that here, and the thread is still in its call when this returns TRUE. Returns FALSE when
 * the thread did not get there in about 100 ms. It waits for the kernel alone, never for a lock that
 * the thread may hold.
 */
static BOOL wait_for_user_boundary( unsigned int tid )
{
    unsigned int i;

    for (i = 0; i < 2100; i++)
    {
        thread_basic_info_data_t info;
        mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;

        if (thread_info( tid, THREAD_BASIC_INFO, (thread_info_t)&info, &count )) return FALSE;
        if (info.run_state != TH_STATE_RUNNING && info.run_state != TH_STATE_UNINTERRUPTIBLE)
            return TRUE;
        if (i < 100) sched_yield();
        else usleep( 50 );
    }
    return FALSE;
}


/***********************************************************************
 *           paneport_interrupt_thread
 *
 * The server's interruption of a thread, on the server's thread, or the reaper's of a thread that
 * has not left its ended process. The caller holds interrupt_mutex. It never waits for the
 * thread's code, allocates nothing and takes no lock while the thread is suspended; it waits
 * only for the kernel to bring the thread to its user boundary.
 *
 * A SIGUSR1 looks first whether the thread runs one of Wine's system calls, and then leaves everything
 * but its mark alone (paneport_interrupt_call): it aborts nothing, and the thread needs no trampoline.
 * That look needs no user boundary either. Only the sp and the pc count for it, and a thread that still
 * runs inside the kernel has those with which it came there. The kernel may change them before the
 * thread goes on: the end of a call leaves both in the system call, a signal's handler goes back to
 * them or to where a dispatcher looks for the mark, and before a handler's end the sp lies in the signal
 * stack. All that follows is about the other way, with the trampoline.
 *
 * The thread's system call is aborted safely right after each suspension, and the read waits
 * until the thread has reached its user boundary: a wait that the abort ends has the call's
 * result or restart written into the user state that is read, and an abort-woken thread runs
 * its kernel path to the boundary before the read, never between the read and the write. Once
 * the trampoline's state is written, the call is aborted once more, for a thread that waits in
 * the kernel: the kernel writes that call's result or restart into the trampoline's state, as
 * the trampoline expects.
 *
 * Some waits go on through a safe abort, which reports success all the same: on macOS 27 those of
 * select, pause, flock and accept, and of a read from a pipe or a socket. The thread then waits on
 * with the trampoline's state in place, so each later interruption aborts the call again until the
 * trampoline has saved the registers. It writes no state a second time: the thread's own registers
 * stand in the trampoline's state now, and where the thread was stopped is noted already. For the
 * same reason a wait of ours that may last is one that the safe abort ends, such as the poll in
 * wait_select_reply and the futex_wait in NtDelayExecution.
 *
 * thread_abort ends those waits too, and the call fails with EINTR. The caller asks for it, with
 * hard, for a thread that has been ended and has not left: the SIGQUIT that upstream sends to such a
 * thread cuts any call as well. A thread that lives on never gets it, because the code that made the
 * call, such as a system library, may not expect it to fail.
 *
 * Two cases stay open. A wait that goes on through the safe abort still reports TH_STATE_WAITING,
 * and its own event, such as data to read or the end of a select's time, can end the call between
 * the read and the write: the write then puts the registers from before the call back, and the
 * call's result is lost without a message. A fault whose delivery waits for a task exception port's
 * reply, as under a debugger, can have that reply come in the same span: the kernel then delivers
 * the fault signal, the write undoes that, and paneport_interrupt_entry ends the app with its
 * message. Neither case comes up on CI.
 */
static int paneport_interrupt_thread( unsigned int tid, int sig, unsigned int rounds, BOOL hard,
                                      struct context_data *contexts )
{
    kern_return_t (*abort_call)( thread_act_t ) = hard ? thread_abort : thread_abort_safely;
    struct paneport_thread *thread;
    arm_thread_state64_t state;
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    unsigned int round;
    LONG bit, serial;
    int ret;

    if (sig == SIGQUIT) bit = PANEPORT_IRQ_QUIT;
    else if (sig == SIGUSR1) bit = PANEPORT_IRQ_USR1;
    /* such as SIGINT for a console's Ctrl+C, which has no console here */
    else return WINE_PANEPORT_THREAD_INTERRUPTED;

    if (!(thread = find_thread( tid, &serial ))) return WINE_PANEPORT_THREAD_GONE;
    if (thread_suspend( tid ) != KERN_SUCCESS) return WINE_PANEPORT_THREAD_GONE;
    if (!same_thread( thread, tid, serial ))
    {
        thread_resume( tid );
        return WINE_PANEPORT_THREAD_GONE;
    }
    if (sig == SIGUSR1 && !thread->injected &&
        !thread_get_state( tid, ARM_THREAD_STATE64, (thread_state_t)&state, &count ) &&
        (ret = paneport_interrupt_call( thread->data, arm_thread_state64_get_sp( state ),
                                        arm_thread_state64_get_pc( state ), contexts )))
    {
        thread_resume( tid );
        return ret;
    }
    InterlockedOr( &thread->pending, bit );
    if (sig == SIGQUIT) WriteRelease( &thread->killed, 1 );
    if (!thread->injected)
    {
        /* A thread that does not reach its boundary gets its CPU back for a moment and is
         * stopped again, since a state read before the boundary may be stale. Each round takes
         * at least 100 ms of the server's only thread. Past the last round the interruption
         * stays pending, without a trampoline: the thread's next SIGUSR2, from its next
         * interruption or from syscall_dispatcher_return_slowpath, takes it. */
        for (round = 0; ; round++)
        {
            /* a wait that the abort ends does so now, before the read */
            abort_call( tid );
            if (wait_for_user_boundary( tid )) break;
            thread_resume( tid );
            if (round + 1 == rounds)
            {
                /* the caller comes back later */
                if (rounds < PANEPORT_BOUNDARY_ROUNDS) return WINE_PANEPORT_THREAD_INTERRUPTED;
                InterlockedIncrement( &paneport_boundary_timeouts );
                paneport_log( PP_WINE_LOG_WARNING, "thread control: thread %04x never reached its user "
                              "boundary, and its interruption stays pending", tid );
                return WINE_PANEPORT_THREAD_INTERRUPTED;
            }
            sched_yield();
            if (thread_suspend( tid ) != KERN_SUCCESS) return WINE_PANEPORT_THREAD_GONE;
            if (!same_thread( thread, tid, serial ))
            {
                thread_resume( tid );
                return WINE_PANEPORT_THREAD_GONE;
            }
        }
        count = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state( tid, ARM_THREAD_STATE64, (thread_state_t)&state, &count ))
            goto failed;
        thread->pc = arm_thread_state64_get_pc( state );
        thread->sp = arm_thread_state64_get_sp( state );
        arm_thread_state64_set_sp( state, (thread->sp - 128 - sizeof(struct paneport_save_area)) & ~(ULONG64)15 );
        arm_thread_state64_set_pc_fptr( state, (char *)paneport_interrupt_restart + 4 );
        if (thread_set_state( tid, ARM_THREAD_STATE64, (thread_state_t)&state, ARM_THREAD_STATE64_COUNT ))
            goto failed;
        thread->entry_fault = 0;
        thread->injected = 1;
        /* a thread that still waits in the kernel leaves its wait now, for the trampoline */
        abort_call( tid );
    }
    /* the trampoline has not saved the registers yet: the thread may still wait in the kernel */
    else if (!thread->area) abort_call( tid );
    thread_resume( tid );
    return WINE_PANEPORT_THREAD_INTERRUPTED;

failed:
    /* a thread whose state cannot be read or written is ending */
    __atomic_fetch_and( &thread->pending, ~bit, __ATOMIC_SEQ_CST );
    thread_resume( tid );
    return WINE_PANEPORT_THREAD_GONE;
}


/***********************************************************************
 *           paneport_fault_at_entry
 *
 * Whether a fault signal reached the calling thread at the trampoline's entry, before the
 * trampoline ran. At its user boundary the kernel delivers a pending signal before it parks the
 * thread for its suspension, so a signal pending there comes before the state is read. A fault
 * signal meets the trampoline's entry only when it was posted after the write, because the
 * thread waited inside the kernel in the middle of its fault, for a page or for an exception
 * port's reply. Its handler then returns without raising anything: the trampoline runs, and
 * the thread goes back to the faulting instruction, which faults again. Only once for each
 * trampoline, so that a fault of the trampoline itself still gets raised. In the thread's fault
 * handler.
 */
BOOL paneport_fault_at_entry( struct thread_data *data, ULONG64 pc )
{
    struct paneport_thread *thread = data->paneport;

    if (!thread || pc != (ULONG64)((char *)paneport_interrupt_restart + 4)) return FALSE;
    if (!ReadAcquire( &thread->injected ) || thread->area || thread->entry_fault) return FALSE;
    thread->entry_fault = 1;
    return TRUE;
}


/***********************************************************************
 *           paneport_check_fault_stack
 *
 * Ends the app when a fault signal came to the calling thread on the thread's own stack rather
 * than on its signal stack: Darwin then believed the thread was already on its signal stack, a
 * belief that only an undone delivery leaves behind (see paneport_interrupt_entry). Wine would
 * write the exception's frame over the kernel's signal context. The kernel stack, where a
 * handler may end the thread, does not count. The check runs only for a
 * thread of thread control whose signal stack is the one Wine set, and is enabled. In the
 * thread's fault handler, before the handler writes anything.
 */
void paneport_check_fault_stack( struct thread_data *data, void *sigcontext, ULONG64 sp, ULONG64 pc )
{
    stack_t ss;
    char text[256];

    if (!data->paneport || is_inside_signal_stack( data, sigcontext ) ||
        is_inside_syscall( data, (ULONG_PTR)sigcontext )) return;
    if (sigaltstack( NULL, &ss ) || (ss.ss_flags & SS_DISABLE) || ss.ss_sp != data->signal_stack) return;
    snprintf( text, sizeof(text), "a fault signal came off the signal stack %p-%p: its context is at %p, "
              "with sp %p and pc %p, so the kernel's flag of the signal stack was stale",
              data->signal_stack, (char *)data->signal_stack + signal_stack_size, sigcontext,
              (void *)sp, (void *)pc );
    /* thread control waits until the log call has returned */
    pthread_sigmask( SIG_BLOCK, &server_block_set, NULL );
    paneport_fatal( text );
}

#else

/***********************************************************************
 *           paneport_interrupt_thread
 *
 * The server's interruption of a thread on Linux, where the tests run and nothing forbids a signal. A
 * thread that has not blocked its signals tells at once what it does. The server's thread waits for that
 * right after it has sent the signal, for about 2 ms at most, and finds a later answer when it asks again.
 */
static int paneport_interrupt_thread( unsigned int tid, int sig, unsigned int rounds, BOOL hard,
                                      struct context_data *contexts )
{
#ifdef __linux__
    struct paneport_thread *thread;
    LONG serial, answer;
    unsigned int i;

    if (!(thread = find_thread( tid, &serial ))) return WINE_PANEPORT_THREAD_GONE;
    answer = ReadAcquire( &thread->answer );
    /* a thread that goes on with its call may wait now, and run its system APCs there */
    if (answer != PANEPORT_ANSWER_ASKED && (answer != PANEPORT_ANSWER_LATER || !contexts))
    {
        WriteRelease( &thread->answer, PANEPORT_ANSWER_ASKED );
        if (syscall( SYS_tgkill, getpid(), tid, sig ) == -1) return WINE_PANEPORT_THREAD_GONE;
        for (i = 0; (answer = ReadAcquire( &thread->answer )) == PANEPORT_ANSWER_ASKED && i < 100; i++)
        {
            if (i < 80) sched_yield();
            else usleep( 50 );
        }
    }
    if (answer == PANEPORT_ANSWER_ASKED || answer == PANEPORT_ANSWER_AGAIN) return WINE_PANEPORT_THREAD_BUSY;
    if (answer != PANEPORT_ANSWER_LATER) return WINE_PANEPORT_THREAD_INTERRUPTED;
    if (!contexts) return WINE_PANEPORT_THREAD_IN_CALL;
    memcpy( contexts, thread->contexts, sizeof(thread->contexts) );
    __atomic_thread_fence( __ATOMIC_SEQ_CST );
    /* the thread may have come to its stop meanwhile, or have left, and then it answers by itself */
    if (!contexts[0].machine || ReadAcquire( &thread->answer ) != PANEPORT_ANSWER_LATER ||
        ReadAcquire( &thread->serial ) != serial) return WINE_PANEPORT_THREAD_INTERRUPTED;
    return WINE_PANEPORT_THREAD_IN_CALL;
#else
    return WINE_PANEPORT_THREAD_GONE;
#endif
}

BOOL paneport_fault_at_entry( struct thread_data *data, ULONG64 pc )
{
    return FALSE;
}

void paneport_check_fault_stack( struct thread_data *data, void *sigcontext, ULONG64 sp, ULONG64 pc )
{
}

#endif


/***********************************************************************
 *           server_interrupt_thread
 *
 * The server's interrupt_thread (wine/server_paneport.h).
 */
static int server_interrupt_thread( unsigned int tid, int sig, struct context_data *contexts )
{
    /* the server repeats a SIGUSR1 until the thread has answered it, and does other things meanwhile */
    const unsigned int rounds = sig == SIGUSR1 ? 1 : PANEPORT_BOUNDARY_ROUNDS;
    int ret;

    pthread_mutex_lock( &interrupt_mutex );
    ret = paneport_interrupt_thread( tid, sig, rounds, FALSE, contexts );
    pthread_mutex_unlock( &interrupt_mutex );
    /* the reaper repeats a SIGQUIT until the thread has left */
    if (ret && sig == SIGQUIT) paneport_wake_reaper();
    return ret;
}


/***********************************************************************
 *           paneport_is_killed
 *
 * Whether the server has ended a thread, for the reaper, which is another thread and leaves the
 * thread's own marks alone. The caller keeps the thread from leaving meanwhile.
 */
BOOL paneport_is_killed( const struct thread_data *data )
{
#ifdef __APPLE__
    const struct paneport_thread *thread = data->paneport;

    return thread && ReadAcquire( &thread->killed );
#else
    return data->killed;
#endif
}


/***********************************************************************
 *           paneport_interrupt_again
 *
 * Interrupts once more a thread that the server has ended, by itself or with its process, and that
 * has not left: its first interruption may have stayed pending, or have come where the thread could
 * not be told from one that runs a call, or in a wait that goes on through a safe abort. This one cuts
 * whatever the thread waits for. On the reaper's thread; the caller keeps the thread from leaving
 * meanwhile.
 */
void paneport_interrupt_again( struct thread_data *data )
{
#ifdef __APPLE__
    struct paneport_thread *thread = data->paneport;
    LONG tid;

    if (!thread || !(tid = ReadAcquire( &thread->tid ))) return;
    pthread_mutex_lock( &interrupt_mutex );
    paneport_interrupt_thread( tid, SIGQUIT, 1, TRUE, NULL );
    pthread_mutex_unlock( &interrupt_mutex );
#else
    if (data->pthread_id) pthread_kill( data->pthread_id, SIGQUIT );
#endif
}


/***********************************************************************
 *           paneport_take_kill
 *
 * Whether the server has ended the calling thread, which then gets its own marks for it.
 */
BOOL paneport_take_kill( struct thread_data *data )
{
    struct paneport_thread *thread = data->paneport;

    if (!thread || !ReadNoFence( &thread->killed )) return FALSE;
    mark_thread_killed( data );
    return TRUE;
}


/***********************************************************************
 *           paneport_stop_now
 *
 * The calling thread is about to do what an interruption of the server asks for: it hands its registers
 * over with a select, runs its system APCs and waits while it is suspended. That takes the mark of
 * an interruption that came before.
 */
void paneport_stop_now( struct thread_data *data )
{
    if (data->teb) get_teb_data( data )->stop = FALSE;
#ifndef __APPLE__
    if (data->paneport) WriteRelease( &data->paneport->answer, PANEPORT_ANSWER_NOW );
#endif
}


/***********************************************************************
 *           paneport_stop_later
 *
 * An interruption found the calling thread in the middle of a system call. The thread goes on, with
 * the mark that has it stop before it goes back to its program. It must not wait for the server here, not
 * even for a reply, since the server may already wait for a lock that the thread holds. The context has
 * the registers of the thread's program. It is NULL when there are none to read.
 */
void paneport_stop_later( struct thread_data *data, CONTEXT *context )
{
    if (data->teb) get_teb_data( data )->stop = TRUE;
#ifndef __APPLE__
    if (!data->paneport || data->paneport->answer == PANEPORT_ANSWER_LATER) return;
    if (context) contexts_to_server( data->paneport->contexts, context );
    else memset( data->paneport->contexts, 0, sizeof(data->paneport->contexts) );
    WriteRelease( &data->paneport->answer, PANEPORT_ANSWER_LATER );
#endif
}


#ifndef __APPLE__
/***********************************************************************
 *           paneport_stop_again
 *
 * An interruption found the calling thread where it can neither stop nor say what its program's registers
 * are. The thread goes on, and the server interrupts it again soon.
 */
void paneport_stop_again( struct thread_data *data )
{
    if (data->paneport) WriteRelease( &data->paneport->answer, PANEPORT_ANSWER_AGAIN );
}
#endif


/***********************************************************************
 *           paneport_take_area
 *
 * Takes the registers that the trampoline saved, with the stopped pc and sp and the signal
 * mask, or returns NULL. On the interrupted thread, in its SIGUSR2 handler.
 */
struct paneport_save_area *paneport_take_area( struct thread_data *data, ULONG64 *pc, ULONG64 *sp,
                                               sigset_t *mask )
{
    struct paneport_thread *thread = data->paneport;
    struct paneport_save_area *area;

    if (!thread || !(area = thread->area)) return NULL;
    thread->area = NULL;
    *pc = thread->pc;
    *sp = thread->sp;
    *mask = thread->mask;
    WriteRelease( &thread->injected, 0 );
    return area;
}


/***********************************************************************
 *           paneport_defer
 *
 * Notes that the calling thread's SIGUSR2 handler raised a SIGUSR2 that waits in the kernel
 * until the thread unblocks it.
 */
void paneport_defer( struct thread_data *data )
{
    struct paneport_thread *thread = data->paneport;

    if (thread) WriteRelease( &thread->deferred, 1 );
}


/***********************************************************************
 *           paneport_take_pending
 *
 * Takes the PANEPORT_IRQ_ bits that wait for the calling thread, and whether the SIGUSR2 that
 * brings them is one that paneport_defer noted, which carries nothing else.
 */
LONG paneport_take_pending( struct thread_data *data, BOOL *deferred )
{
    struct paneport_thread *thread = data->paneport;

    *deferred = FALSE;
    if (!thread) return 0;
    *deferred = InterlockedExchange( &thread->deferred, 0 );
    return InterlockedExchange( &thread->pending, 0 );
}


/***********************************************************************
 *           paneport_enter_slowpath
 *
 * Notes that the calling thread's syscall_dispatcher_return_slowpath raises SIGUSR2 to have
 * usr2_handler set its context to the syscall frame. Returns FALSE for a thread without thread
 * control, whose SIGUSR2 always comes from the slowpath.
 */
BOOL paneport_enter_slowpath( struct thread_data *data )
{
    struct paneport_thread *thread = data->paneport;

    if (!thread) return FALSE;
    WriteRelease( &thread->slowpath, 1 );
    return TRUE;
}


/***********************************************************************
 *           paneport_take_slowpath
 *
 * Whether the calling thread's SIGUSR2 handler may set the context to the syscall frame: the
 * thread waits in syscall_dispatcher_return_slowpath, and no trampoline of thread control is on
 * its way, since the context then holds the trampoline's pc and the interruption would be lost.
 * Ends the wait when it returns TRUE. In the thread's SIGUSR2 handler.
 */
BOOL paneport_take_slowpath( struct thread_data *data )
{
    struct paneport_thread *thread = data->paneport;

    if (!thread) return TRUE;
    if (!ReadAcquire( &thread->slowpath ) || ReadAcquire( &thread->injected )) return FALSE;
    WriteRelease( &thread->slowpath, 0 );
    return TRUE;
}


/***********************************************************************
 *           paneport_add_guest_reservation
 *
 * Registers the window of a 32-bit process with the host, so that a fault inside it takes the
 * guest path on any thread, also on one that carries no mark. Returns whether the host has it.
 */
BOOL paneport_add_guest_reservation( ULONG_PTR base, ULONG_PTR size, ULONG64 *handle )
{
    uint64_t value;
    int32_t ret = bridge->add_reservation( base, size, &value );

    if (ret)
    {
        paneport_log( PP_WINE_LOG_ERROR, "wow64 window: the host refused the guest reservation (%d)", ret );
        return FALSE;
    }
    *handle = value;
    return TRUE;
}


/***********************************************************************
 *           paneport_remove_guest_reservation
 */
void paneport_remove_guest_reservation( ULONG64 handle )
{
    bridge->remove_reservation( handle );
}


/***********************************************************************
 *           paneport_set_guest_fault_handler
 */
int paneport_set_guest_fault_handler( pp_guest_fault_handler_t handler )
{
    return bridge->set_guest_fault_handler( handler, NULL );
}


/***********************************************************************
 *           get_host_priority
 *
 * The base priority that the system gives the calling thread, or -1. The class that a thread reads
 * back is the one that it asked for, even after a policy took it away; this number is not.
 */
static int get_host_priority(void)
{
#ifdef __APPLE__
    thread_extended_info_data_t info;
    mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;

    if (!thread_info( pthread_mach_thread_np( pthread_self() ), THREAD_EXTENDED_INFO,
                      (thread_info_t)&info, &count ))
        return info.pth_priority;
#endif
    return -1;
}


/***********************************************************************
 *           paneport_set_thread_class
 *
 * Gives the calling thread the class of service for a base priority of Windows that it has just
 * set for itself. The system refuses a class to a thread that has lost its own, which happens when
 * another thread sets its priority; the server then sets the importances of such a thread
 * (apply_paneport_priority there), so nothing is left to do. The first thread that gets a class
 * says so in the host's log, with the signals of thread control blocked, since the host's log takes
 * a lock and a place in its queue that no suspension or termination may leave held.
 */
void paneport_set_thread_class( int base_priority )
{
#ifdef __APPLE__
    static const struct
    {
        int          importance;
        qos_class_t  class;
        const char  *name;
    } classes[] =
    {
        { WINE_PANEPORT_IMPORTANCE_INTERACTIVE, QOS_CLASS_USER_INTERACTIVE, "user-interactive" },
        { WINE_PANEPORT_IMPORTANCE_INITIATED,   QOS_CLASS_USER_INITIATED,   "user-initiated" },
        { WINE_PANEPORT_IMPORTANCE_DEFAULT,     QOS_CLASS_DEFAULT,          "default" },
        { WINE_PANEPORT_IMPORTANCE_UTILITY,     QOS_CLASS_UTILITY,          "utility" },
    };
    static LONG logged[ARRAY_SIZE(classes)];
    const int importance = wine_paneport_importance( base_priority );
    unsigned int i = 0;
    sigset_t old_set;

    while (classes[i].importance != importance) i++;
    if (pthread_set_qos_class_self_np( classes[i].class, 0 )) return;
    if (ReadNoFence( &logged[i] ) || InterlockedExchange( &logged[i], 1 )) return;
    pthread_sigmask( SIG_BLOCK, &server_block_set, &old_set );
    paneport_log( PP_WINE_LOG_INFO, "thread priority: a guest thread set %d and got the class %s, host priority %d",
                  base_priority, classes[i].name, get_host_priority() );
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );
#endif
}


/***********************************************************************
 *           paneport_log_first_thread
 *
 * Says in the host's log which priority the system gives the first thread of a process.
 */
void paneport_log_first_thread(void)
{
    paneport_log( PP_WINE_LOG_INFO, "thread priority: the first guest thread starts at host priority %d",
                  get_host_priority() );
}


static void set_value( HANDLE key, const char *nameA, ULONG type, const void *data, ULONG size );

/***********************************************************************
 *           create_volatile_environment
 *
 * The values of HKCU\Volatile Environment that wineboot writes at every boot, which the
 * process's environment takes: the user's profile folders and name, and the computer's name, which
 * stands for the domain and its server where there is none.
 */
static void create_volatile_environment( const WCHAR *computer )
{
    static const char *names[] = { "APPDATA", "LOCALAPPDATA", "USERPROFILE", "HOMEDRIVE",
                                   "HOMEPATH", "USERNAME", "CLIENTNAME", "SESSIONNAME", "HOMESHARE" };
    DWORD_PTR sid_data[(sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE) / sizeof(DWORD_PTR)];
    char path[512], value[512];
    WCHAR pathW[512], nameW[32], valueW[512], server[MAX_COMPUTERNAME_LENGTH + 3] = {'\\','\\'};
    DWORD i, len = sizeof(sid_data);
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attr;
    HANDLE key;
    SID *sid;

    if (!user_name) return;
    if (NtQueryInformationToken( GetCurrentThreadEffectiveToken(), TokenUser, sid_data, len, &len ))
        return;
    sid = ((TOKEN_USER *)sid_data)->User.Sid;
    len = snprintf( path, sizeof(path), "\\Registry\\User\\S-%u-%u", sid->Revision,
                    MAKELONG( MAKEWORD( sid->IdentifierAuthority.Value[5], sid->IdentifierAuthority.Value[4] ),
                              MAKEWORD( sid->IdentifierAuthority.Value[3], sid->IdentifierAuthority.Value[2] )));
    for (i = 0; i < sid->SubAuthorityCount; i++)
        len += snprintf( path + len, sizeof(path) - len, "-%u", sid->SubAuthority[i] );
    len += snprintf( path + len, sizeof(path) - len, "\\Volatile Environment" );
    ascii_to_unicode( pathW, path, len + 1 );
    init_unicode_string( &name, pathW );
    InitializeObjectAttributes( &attr, &name, OBJ_CASE_INSENSITIVE, 0, NULL );
    if (NtCreateKey( &key, KEY_ALL_ACCESS, &attr, 0, NULL, REG_OPTION_VOLATILE, NULL ))
    {
        WARN( "cannot create the volatile environment key\n" );
        return;
    }

    for (i = 0; i < ARRAY_SIZE(names); i++)
    {
        switch (i)
        {
        case 0: snprintf( value, sizeof(value), "C:\\users\\%s\\AppData\\Roaming", user_name ); break;
        case 1: snprintf( value, sizeof(value), "C:\\users\\%s\\AppData\\Local", user_name ); break;
        case 2: snprintf( value, sizeof(value), "C:\\users\\%s", user_name ); break;
        case 3: snprintf( value, sizeof(value), "C:" ); break;
        case 4: snprintf( value, sizeof(value), "\\users\\%s", user_name ); break;
        case 5: snprintf( value, sizeof(value), "%s", user_name ); break;
        case 6:
        case 7: snprintf( value, sizeof(value), "Console" ); break;
        default: value[0] = 0; break;
        }
        ascii_to_unicode( nameW, names[i], strlen( names[i] ) + 1 );
        init_unicode_string( &name, nameW );
        len = ntdll_umbstowcs( value, strlen( value ) + 1, valueW, ARRAY_SIZE(valueW) );
        NtSetValueKey( key, &name, 0, REG_SZ, valueW, len * sizeof(WCHAR) );
    }
    if (computer[0])
    {
        wcscpy( server + 2, computer );
        set_value( key, "USERDOMAIN", REG_SZ, computer, (wcslen( computer ) + 1) * sizeof(WCHAR) );
        set_value( key, "LOGONSERVER", REG_SZ, server, (wcslen( server ) + 1) * sizeof(WCHAR) );
    }
    NtClose( key );
}


/***********************************************************************
 *           create_drive_links
 *
 * Publishes the prefix's drive letters as \??\X: symbolic links, which GetLogicalDrives lists,
 * as mountmgr would. File access goes through dosdevices and needs no link.
 */
static void create_drive_links(void)
{
    char devices[2048], name[3] = "a:", link[16], target[64];
    WCHAR linkW[16], targetW[64];
    UNICODE_STRING link_str, target_str;
    OBJECT_ATTRIBUTES attr;
    unsigned int volume = 0;
    struct stat st;
    HANDLE handle;
    NTSTATUS status;

    snprintf( devices, sizeof(devices) - 3, "%s/dosdevices/", config_dir );
    for (name[0] = 'a'; name[0] <= 'z'; name[0]++)
    {
        size_t len = strlen( devices );

        strcpy( devices + len, name );
        if (lstat( devices, &st ) == -1)
        {
            devices[len] = 0;
            continue;
        }
        devices[len] = 0;
        snprintf( link, sizeof(link), "\\??\\%c:", name[0] - 'a' + 'A' );
        snprintf( target, sizeof(target), "\\Device\\HarddiskVolume%u", ++volume );
        ascii_to_unicode( linkW, link, strlen( link ) + 1 );
        ascii_to_unicode( targetW, target, strlen( target ) + 1 );
        init_unicode_string( &link_str, linkW );
        init_unicode_string( &target_str, targetW );
        InitializeObjectAttributes( &attr, &link_str, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT | OBJ_OPENIF, 0, NULL );
        status = NtCreateSymbolicLinkObject( &handle, SYMBOLIC_LINK_ALL_ACCESS, &attr, &target_str );
        if (!NT_SUCCESS(status)) WARN( "cannot create %s: %08x\n", link, (int)status );
        else NtClose( handle );
    }
}


/***********************************************************************
 *           set_shared_data_version
 *
 * The version fields of the shared user data, which wineboot sets.
 */
static void set_shared_data_version(void)
{
    static const char nameA[] = "\\KernelObjects\\__wine_user_shared_data";
    static const char rootA[] = "C:\\windows";
    WCHAR nameW[ARRAY_SIZE(nameA)];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attr;
    KUSER_SHARED_DATA *data;
    HANDLE section;
    int fd, needs_close;

    ascii_to_unicode( nameW, nameA, ARRAY_SIZE(nameA) );
    init_unicode_string( &name, nameW );
    InitializeObjectAttributes( &attr, &name, 0, 0, NULL );
    if (NtOpenSection( &section, SECTION_ALL_ACCESS, &attr )) return;
    if (server_get_unix_fd( section, 0, &fd, &needs_close, NULL, NULL ))
    {
        NtClose( section );
        return;
    }
    data = mmap( NULL, sizeof(*data), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
    if (needs_close) close( fd );
    NtClose( section );
    if (data == MAP_FAILED) return;

    /* Wine's default version, Windows 10 */
    data->NtBuildNumber      = 19045;
    data->NtProductType      = VER_NT_WORKSTATION;
    data->ProductTypeIsValid = TRUE;
    data->NtMajorVersion     = 10;
    data->NtMinorVersion     = 0;
    data->SuiteMask          = VER_SUITE_SINGLEUSERTS;
    ascii_to_unicode( data->NtSystemRoot, rootA, ARRAY_SIZE(rootA) );
    munmap( data, sizeof(*data) );
}


/* The hardware keys that wineboot writes at every boot, from the SMBIOS table that ntdll makes
 * (create_hardware_registry_keys in programs/wineboot/wineboot.c). The keys under
 * HKLM\Hardware are volatile, so a template prefix never holds them, and programs read them:
 * FEX takes the host's processor from CentralProcessor\0 and ends the process without it. */

#define RSMB (('R' << 24) | ('S' << 16) | ('M' << 8) | 'B')

#pragma pack(push,1)

struct smbios_prologue
{
    BYTE  calling_method;
    BYTE  major_version;
    BYTE  minor_version;
    BYTE  revision;
    DWORD length;
};

enum smbios_type
{
    SMBIOS_TYPE_BIOS = 0,
    SMBIOS_TYPE_SYSTEM = 1,
    SMBIOS_TYPE_BASEBOARD = 2,
    SMBIOS_TYPE_PROCESSOR = 4,
    SMBIOS_TYPE_PROCESSOR_ADDITIONAL_INFO = 44,
};

struct smbios_header
{
    BYTE type;
    BYTE length;
    WORD handle;
};

struct smbios_baseboard
{
    struct smbios_header hdr;
    BYTE                 vendor;
    BYTE                 product;
    BYTE                 version;
    BYTE                 serial;
};

struct smbios_bios
{
    struct smbios_header hdr;
    BYTE                 vendor;
    BYTE                 version;
    WORD                 start;
    BYTE                 date;
    BYTE                 size;
    UINT64               characteristics;
    BYTE                 characteristics_ext[2];
    BYTE                 system_bios_major_release;
    BYTE                 system_bios_minor_release;
    BYTE                 ec_firmware_major_release;
    BYTE                 ec_firmware_minor_release;
};

struct smbios_system
{
    struct smbios_header hdr;
    BYTE                 vendor;
    BYTE                 product;
    BYTE                 version;
    BYTE                 serial;
    BYTE                 uuid[16];
    BYTE                 wake_up_type;
    BYTE                 sku;
    BYTE                 family;
};

struct smbios_processor
{
    struct smbios_header hdr;
    BYTE                 socket;
    BYTE                 type;
    BYTE                 family;
    BYTE                 vendor;
    ULONGLONG            id;
    BYTE                 version;
    BYTE                 voltage;
    WORD                 clock;
    WORD                 max_speed;
    WORD                 cur_speed;
    BYTE                 status;
    BYTE                 upgrade;
    WORD                 l1cache;
    WORD                 l2cache;
    WORD                 l3cache;
    BYTE                 serial;
    BYTE                 asset_tag;
    BYTE                 part_number;
    BYTE                 core_count;
    BYTE                 core_enabled;
    BYTE                 thread_count;
    WORD                 characteristics;
    WORD                 family2;
    WORD                 core_count2;
    WORD                 core_enabled2;
    WORD                 thread_count2;
};

struct smbios_processor_specific_block
{
    BYTE length;
    BYTE processor_type;
    BYTE data[];
};

struct smbios_processor_additional_info
{
    struct smbios_header hdr;
    WORD ref_handle;
    struct smbios_processor_specific_block info_block;
};

struct smbios_wine_core_id_regs_arm64
{
    WORD num_regs;
    struct smbios_wine_id_reg_value_arm64
    {
        WORD reg;
        UINT64 value;
    } regs[];
};

#pragma pack(pop)


/***********************************************************************
 *           get_smbios_table
 *
 * The SMBIOS table with its prologue, as GetSystemFirmwareTable returns it, or NULL.
 */
static char *get_smbios_table( UINT *len )
{
    SYSTEM_FIRMWARE_TABLE_INFORMATION *info;
    ULONG size = sizeof(*info), needed = 0;
    NTSTATUS status;
    char *ret;

    for (;;)
    {
        if (!(info = calloc( 1, size ))) return NULL;
        info->ProviderSignature = RSMB;
        info->Action = SystemFirmwareTable_Get;
        info->TableID = 0;
        info->TableBufferLength = size - FIELD_OFFSET( SYSTEM_FIRMWARE_TABLE_INFORMATION, TableBuffer );
        status = NtQuerySystemInformation( SystemFirmwareTableInformation, info, size, &needed );
        if (status != STATUS_BUFFER_TOO_SMALL || needed <= size) break;
        free( info );
        size = needed;
    }
    if (status || !(ret = malloc( info->TableBufferLength )))
    {
        free( info );
        return NULL;
    }
    memcpy( ret, info->TableBuffer, info->TableBufferLength );
    *len = info->TableBufferLength;
    free( info );
    return ret;
}


/***********************************************************************
 *           find_smbios_entry
 */
static const struct smbios_header *find_smbios_entry( enum smbios_type type, unsigned int index,
                                                      const char *buf, UINT len )
{
    const char *ptr, *start;
    const struct smbios_prologue *prologue;
    const struct smbios_header *hdr;

    if (len < sizeof(struct smbios_prologue)) return NULL;
    prologue = (const struct smbios_prologue *)buf;
    if (prologue->length > len - sizeof(*prologue) || prologue->length < sizeof(*hdr)) return NULL;

    start = (const char *)(prologue + 1);
    hdr = (const struct smbios_header *)start;

    for (;;)
    {
        if ((const char *)hdr - start >= prologue->length - sizeof(*hdr)) return NULL;
        if (!hdr->length) return NULL;

        if (hdr->type == type)
        {
            if ((const char *)hdr - start + hdr->length > prologue->length) return NULL;
            if (!index--) return hdr;
        }
        /* skip other entries and their strings */
        for (ptr = (const char *)hdr + hdr->length; ptr - buf < len && *ptr; ptr++)
        {
            for (; ptr - buf < len; ptr++) if (!*ptr) break;
        }
        if (ptr == (const char *)hdr + hdr->length) ptr++;
        hdr = (const struct smbios_header *)(ptr + 1);
    }
}


/***********************************************************************
 *           get_smbios_string
 *
 * The string with this number of the entry whose strings start at offset, or NULL.
 */
static const char *get_smbios_string( BYTE id, const char *buf, UINT offset, UINT buflen )
{
    const char *ptr;
    UINT i = 0;

    if (!id || offset >= buflen) return NULL;
    for (ptr = buf + offset; ptr - buf < buflen && *ptr; ptr++)
    {
        if (++i == id) return ptr;
        for (; ptr - buf < buflen; ptr++) if (!*ptr) break;
    }
    return NULL;
}


/***********************************************************************
 *           create_one_key
 */
static HANDLE create_one_key( HANDLE root, const char *nameA, ULONG options )
{
    WCHAR nameW[256];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attr;
    HANDLE key;

    if (strlen( nameA ) >= ARRAY_SIZE(nameW)) return 0;
    ascii_to_unicode( nameW, nameA, strlen( nameA ) + 1 );
    init_unicode_string( &name, nameW );
    InitializeObjectAttributes( &attr, &name, OBJ_CASE_INSENSITIVE, root, NULL );
    if (NtCreateKey( &key, KEY_ALL_ACCESS, &attr, 0, NULL, options, NULL )) return 0;
    return key;
}


/***********************************************************************
 *           create_key
 *
 * Creates or opens a key below root, or below HKLM for a root of 0. The server makes only the
 * last level of a path, so a path whose parents are missing is made one level at a time, as
 * RegCreateKeyExW does; each level that this makes is volatile unless told otherwise.
 */
static HANDLE create_key( HANDLE root, const char *path, BOOL is_volatile )
{
    ULONG options = is_volatile ? REG_OPTION_VOLATILE : 0;
    HANDLE machine = 0, key, parent;
    const char *start = path, *end;
    char part[64];
    size_t len;

    if (!root && !(root = machine = create_one_key( 0, "\\Registry\\Machine", 0 ))) return 0;

    if (!(key = create_one_key( root, path, options )))
    {
        parent = root;
        for (;;)
        {
            end = strchr( start, '\\' );
            len = end ? (size_t)(end - start) : strlen( start );
            key = 0;
            if (len < sizeof(part))
            {
                memcpy( part, start, len );
                part[len] = 0;
                key = create_one_key( parent, part, options );
            }
            if (parent != root) NtClose( parent );
            if (!key || !end) break;
            parent = key;
            start = end + 1;
        }
    }
    if (machine) NtClose( machine );
    return key;
}


static void set_value( HANDLE key, const char *nameA, ULONG type, const void *data, ULONG size )
{
    WCHAR nameW[64];
    UNICODE_STRING name;

    ascii_to_unicode( nameW, nameA, strlen( nameA ) + 1 );
    init_unicode_string( &name, nameW );
    NtSetValueKey( key, &name, 0, type, data, size );
}


static void set_string_value( HANDLE key, const char *name, const char *value )
{
    WCHAR valueW[256];
    DWORD len = min( strlen( value ), ARRAY_SIZE(valueW) - 1 );

    len = ntdll_umbstowcs( value, len, valueW, ARRAY_SIZE(valueW) - 1 );
    valueW[len] = 0;
    set_value( key, name, REG_SZ, valueW, (len + 1) * sizeof(WCHAR) );
}


static void set_dword_value( HANDLE key, const char *name, DWORD value )
{
    set_value( key, name, REG_DWORD, &value, sizeof(value) );
}


static void set_smbios_string( HANDLE key, const char *name, BYTE id, const char *buf, UINT offset,
                               UINT len )
{
    const char *str = get_smbios_string( id, buf, offset, len );

    set_string_value( key, name, str ? str : "" );
}


/***********************************************************************
 *           create_bios_values
 */
static void create_bios_values( HANDLE bios_key, const char *buf, UINT len )
{
    const struct smbios_header *hdr;
    UINT offset;

    if ((hdr = find_smbios_entry( SMBIOS_TYPE_BASEBOARD, 0, buf, len )))
    {
        const struct smbios_baseboard *baseboard = (const struct smbios_baseboard *)hdr;

        offset = (const char *)baseboard - buf + baseboard->hdr.length;
        set_smbios_string( bios_key, "BaseBoardManufacturer", baseboard->vendor, buf, offset, len );
        set_smbios_string( bios_key, "BaseBoardProduct", baseboard->product, buf, offset, len );
        set_smbios_string( bios_key, "BaseBoardVersion", baseboard->version, buf, offset, len );
    }
    if ((hdr = find_smbios_entry( SMBIOS_TYPE_BIOS, 0, buf, len )))
    {
        const struct smbios_bios *bios = (const struct smbios_bios *)hdr;
        BOOL releases = bios->hdr.length >= 0x18;

        offset = (const char *)bios - buf + bios->hdr.length;
        set_smbios_string( bios_key, "BIOSVendor", bios->vendor, buf, offset, len );
        set_smbios_string( bios_key, "BIOSVersion", bios->version, buf, offset, len );
        set_smbios_string( bios_key, "BIOSReleaseDate", bios->date, buf, offset, len );
        set_dword_value( bios_key, "BiosMajorRelease", releases ? bios->system_bios_major_release : 0xff );
        set_dword_value( bios_key, "BiosMinorRelease", releases ? bios->system_bios_minor_release : 0xff );
        set_dword_value( bios_key, "ECFirmwareMajorVersion", releases ? bios->ec_firmware_major_release : 0xff );
        set_dword_value( bios_key, "ECFirmwareMinorVersion", releases ? bios->ec_firmware_minor_release : 0xff );
    }
    if ((hdr = find_smbios_entry( SMBIOS_TYPE_SYSTEM, 0, buf, len )))
    {
        const struct smbios_system *system = (const struct smbios_system *)hdr;
        BOOL sku = system->hdr.length >= 0x1b;

        offset = (const char *)system - buf + system->hdr.length;
        set_smbios_string( bios_key, "SystemManufacturer", system->vendor, buf, offset, len );
        set_smbios_string( bios_key, "SystemProductName", system->product, buf, offset, len );
        set_smbios_string( bios_key, "SystemVersion", system->version, buf, offset, len );
        set_smbios_string( bios_key, "SystemSKU", sku ? system->sku : 0, buf, offset, len );
        set_smbios_string( bios_key, "SystemFamily", sku ? system->family : 0, buf, offset, len );
    }
}


#ifdef __aarch64__

/***********************************************************************
 *           create_id_reg_values_arm64
 *
 * The ARM64 ID registers of a core as "CP xxxx" values, where the host's table holds them.
 */
static void create_id_reg_values_arm64( HANDLE core_key, UINT core, const char *buf, UINT len )
{
    const struct smbios_header *hdr;
    const struct smbios_processor_additional_info *additional_info;
    const struct smbios_wine_core_id_regs_arm64 *core_id_regs;
    char name[9];
    UINT i;

    if (!(hdr = find_smbios_entry( SMBIOS_TYPE_PROCESSOR_ADDITIONAL_INFO, core, buf, len ))) return;

    additional_info = (const struct smbios_processor_additional_info *)hdr;
    core_id_regs = (const struct smbios_wine_core_id_regs_arm64 *)additional_info->info_block.data;
    for (i = 0; i < core_id_regs->num_regs; i++)
    {
        snprintf( name, sizeof(name), "CP %04X", core_id_regs->regs[i].reg );
        set_value( core_key, name, REG_QWORD, &core_id_regs->regs[i].value, sizeof(UINT64) );
    }
}

#endif


/***********************************************************************
 *           create_processor_values
 */
static void create_processor_values( HANDLE system_key, const char *buf, UINT len )
{
    const struct smbios_header *hdr;
    const struct smbios_processor *proc;
    unsigned int pkg, core, offset, i, thread_count;
    HANDLE key, cpu_key, fpu_key = 0, env_key;
    SYSTEM_BASIC_INFORMATION sbi;
    SYSTEM_CPU_INFORMATION sci;
    PROCESSOR_POWER_INFORMATION *power_info = NULL;
    const char *arch, *version, *vendorid;
    char id[60], buffer[128];
    ULONG count = 1;

    if (NtQuerySystemInformation( SystemCpuInformation, &sci, sizeof(sci), NULL )) return;
    if (!NtQuerySystemInformation( SystemBasicInformation, &sbi, sizeof(sbi), NULL ) &&
        sbi.NumberOfProcessors > 0)
        count = sbi.NumberOfProcessors;
    if (!(power_info = calloc( count, sizeof(*power_info) ))) return;
    if (NtPowerInformation( ProcessorInformation, NULL, 0, power_info, count * sizeof(*power_info) ))
        memset( power_info, 0, count * sizeof(*power_info) );

    switch (sci.ProcessorArchitecture)
    {
    case PROCESSOR_ARCHITECTURE_ARM:
    case PROCESSOR_ARCHITECTURE_ARM64:
        set_string_value( system_key, "Identifier", "ARM processor family" );
        break;
    default:
        set_string_value( system_key, "Identifier", "AT compatible" );
        fpu_key = create_key( system_key, "FloatingPointProcessor", TRUE );
        break;
    }
    set_string_value( system_key, "SystemBiosDate", "01/01/70" );

    cpu_key = create_key( system_key, "CentralProcessor", TRUE );

    for (pkg = core = 0; ; pkg++)
    {
        if (!(hdr = find_smbios_entry( SMBIOS_TYPE_PROCESSOR, pkg, buf, len ))) break;
        if (hdr->length < 0x28) break; /* version 2.5 is required */
        proc = (const struct smbios_processor *)hdr;
        offset = (const char *)proc - buf + proc->hdr.length;
        version = get_smbios_string( proc->version, buf, offset, len );
        vendorid = get_smbios_string( proc->vendor, buf, offset, len );

        switch (sci.ProcessorArchitecture)
        {
        case PROCESSOR_ARCHITECTURE_ARM:
            arch = "ARM";
            snprintf( id, sizeof(id), "ARM Family 7 Model %X Revision %X",
                      sci.ProcessorLevel, sci.ProcessorRevision );
            break;
        case PROCESSOR_ARCHITECTURE_ARM64:
            arch = "ARM64";
            snprintf( id, sizeof(id), "ARMv8 (64-bit) Family 8 Model %X Revision %X",
                      sci.ProcessorLevel, sci.ProcessorRevision );
            break;
        case PROCESSOR_ARCHITECTURE_AMD64:
            arch = "AMD64";
            snprintf( id, sizeof(id), "%s Family %u Model %u Stepping %u",
                      vendorid && !strcmp( vendorid, "AuthenticAMD" ) ? "AMD64" : "Intel64",
                      sci.ProcessorLevel, HIBYTE(sci.ProcessorRevision), LOBYTE(sci.ProcessorRevision) );
            break;
        default:
            arch = "x86";
            snprintf( id, sizeof(id), "x86 Family %u Model %u Stepping %u",
                      sci.ProcessorLevel, HIBYTE(sci.ProcessorRevision), LOBYTE(sci.ProcessorRevision) );
            break;
        }

        thread_count = (proc->hdr.length >= 0x30) ? proc->thread_count2 : proc->thread_count;
        for (i = 0; i < thread_count; i++, core++)
        {
            snprintf( buffer, sizeof(buffer), "%u", core );
            if (cpu_key && (key = create_key( cpu_key, buffer, TRUE )))
            {
                /* wineboot reads the TSC's frequency on x86 only */
                DWORD mhz = core < count ? power_info[core].MaxMhz : 0;

                set_dword_value( key, "FeatureSet", sci.ProcessorFeatureBits );
                set_string_value( key, "Identifier", id );
                if (vendorid) set_string_value( key, "VendorIdentifier", vendorid );
                if (version) set_string_value( key, "ProcessorNameString", version );
                set_dword_value( key, "~MHz", mhz );
#ifdef __aarch64__
                create_id_reg_values_arm64( key, core, buf, len );
#endif
                NtClose( key );
            }
            if (fpu_key && (key = create_key( fpu_key, buffer, TRUE )))
            {
                set_string_value( key, "Identifier", id );
                NtClose( key );
            }
        }

        /* the environment's values are saved, but they follow the host as wineboot keeps them */
        if (!pkg && (env_key = create_key( 0, "System\\CurrentControlSet\\Control\\"
                                              "Session Manager\\Environment", FALSE )))
        {
            set_string_value( env_key, "PROCESSOR_ARCHITECTURE", arch );
            snprintf( buffer, sizeof(buffer), "%s, %s", id, vendorid ? vendorid : "Unknown" );
            set_string_value( env_key, "PROCESSOR_IDENTIFIER", buffer );
            snprintf( buffer, sizeof(buffer), "%u", sci.ProcessorLevel );
            set_string_value( env_key, "PROCESSOR_LEVEL", buffer );
            snprintf( buffer, sizeof(buffer), "%04x", sci.ProcessorRevision );
            set_string_value( env_key, "PROCESSOR_REVISION", buffer );
            snprintf( buffer, sizeof(buffer), "%u", (unsigned int)count );
            set_string_value( env_key, "NUMBER_OF_PROCESSORS", buffer );
            NtClose( env_key );
        }
    }

    if (fpu_key) NtClose( fpu_key );
    if (cpu_key) NtClose( cpu_key );
    free( power_info );
}


/***********************************************************************
 *           create_hardware_keys
 */
static void create_hardware_keys(void)
{
    HANDLE system_key, bios_key;
    UINT len = 0;
    char *buf;

    if (!(buf = get_smbios_table( &len ))) return;
    if ((system_key = create_key( 0, "Hardware\\Description\\System", TRUE )))
    {
        if ((bios_key = create_key( system_key, "BIOS", TRUE )))
        {
            create_bios_values( bios_key, buf, len );
            NtClose( bios_key );
        }
        create_processor_values( system_key, buf, len );
        NtClose( system_key );
    }
    free( buf );
}


/***********************************************************************
 *           create_computer_name
 *
 * Copies the computer's name of the prefix into the volatile key that GetComputerName and the
 * process's environment read, as wineboot does at every boot (create_computer_name_keys in
 * programs/wineboot/wineboot.c). Gives the name back too, or an empty one if the prefix has none.
 */
static void create_computer_name( WCHAR name[MAX_COMPUTERNAME_LENGTH + 1] )
{
    static const char nameA[] = "\\Registry\\Machine\\System\\CurrentControlSet\\Control\\ComputerName\\ComputerName";
    ULONG buffer[(FIELD_OFFSET( KEY_VALUE_PARTIAL_INFORMATION, Data ) +
                  (MAX_COMPUTERNAME_LENGTH + 1) * sizeof(WCHAR) + sizeof(ULONG) - 1) / sizeof(ULONG)];
    KEY_VALUE_PARTIAL_INFORMATION *info = (KEY_VALUE_PARTIAL_INFORMATION *)buffer;
    WCHAR pathW[ARRAY_SIZE(nameA)], valueW[32];
    OBJECT_ATTRIBUTES attr;
    UNICODE_STRING str;
    NTSTATUS status;
    HANDLE key;
    ULONG len;

    name[0] = 0;
    ascii_to_unicode( pathW, nameA, ARRAY_SIZE(nameA) );
    init_unicode_string( &str, pathW );
    InitializeObjectAttributes( &attr, &str, OBJ_CASE_INSENSITIVE, 0, NULL );
    if (NtOpenKey( &key, KEY_READ, &attr )) return;
    ascii_to_unicode( valueW, "ComputerName", sizeof("ComputerName") );
    init_unicode_string( &str, valueW );
    status = NtQueryValueKey( key, &str, KeyValuePartialInformation, info, sizeof(buffer), &len );
    NtClose( key );
    /* a longer name comes cut, with an error */
    if ((status && status != STATUS_BUFFER_OVERFLOW) || info->Type != REG_SZ) return;

    len = min( info->DataLength / sizeof(WCHAR), MAX_COMPUTERNAME_LENGTH );
    memcpy( name, info->Data, len * sizeof(WCHAR) );
    name[len] = 0;
    if (!name[0]) return;
    if ((key = create_key( 0, "System\\CurrentControlSet\\Control\\ComputerName\\ActiveComputerName", TRUE )))
    {
        set_value( key, "ComputerName", REG_SZ, name, (wcslen( name ) + 1) * sizeof(WCHAR) );
        NtClose( key );
    }
}


/***********************************************************************
 *           boot
 *
 * Takes the place of run_wineboot for the first process of a session: the prefix comes from a
 * template that wineboot made, and the steps of a boot that are not saved in it run here, in
 * the process, without wineboot's process or the services it starts.
 */
static int boot(void)
{
    static const char eventA[] = "\\KernelObjects\\__wineboot_event";
    WCHAR eventW[ARRAY_SIZE(eventA)], computer[MAX_COMPUTERNAME_LENGTH + 1];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attr;
    HANDLE event;

    virtual_init_user_shared_data();
    set_shared_data_version();
    create_drive_links();
    create_computer_name( computer );
    create_volatile_environment( computer );
    create_hardware_keys();

    /* a later process that runs run_wineboot finds the boot done */
    ascii_to_unicode( eventW, eventA, ARRAY_SIZE(eventA) );
    init_unicode_string( &name, eventW );
    InitializeObjectAttributes( &attr, &name, OBJ_OPENIF, 0, NULL );
    if (!NtCreateEvent( &event, EVENT_ALL_ACCESS, &attr, NotificationEvent, TRUE ))
        NtSetEvent( event, NULL );  /* the handle stays open for the process */
    /* the server did not answer a thread that has been ended: the next process boots */
    return !is_thread_killed( get_thread_data() );
}


/***********************************************************************
 *           paneport_boot
 *
 * Runs the boot step on the first process that needs it, while the others wait for it.
 */
void paneport_boot(void)
{
    static struct unix_once boot_once = UNIX_ONCE_INIT;

    unix_once( &boot_once, boot );
}


#ifdef __aarch64__

/***********************************************************************
 *           check_tsd_thread
 */
static void *check_tsd_thread( void *arg )
{
    return signal_check_tsd( NULL ) ? arg : NULL;
}


/***********************************************************************
 *           check_tsd
 *
 * Whether a new thread's TSD can hold the TEB pointer: PE code takes the TEB from TSD slot 6
 * through TPIDRRO_EL0, since the kernel zeroes x18 (NtCurrentTeb in winnt.h). Neither is a
 * documented interface of the system, so a session checks both on a thread of its own before
 * any PE code runs: the slot must be empty there, and slot 0 must hold the thread.
 */
static BOOL check_tsd(void)
{
    pthread_t thread;
    void *ret = NULL;

    if (pthread_create( &thread, NULL, check_tsd_thread, &thread )) return FALSE;
    if (pthread_join( thread, &ret )) return FALSE;
    return ret != NULL;
}

#endif  /* __aarch64__ */


/***********************************************************************
 *           __wine_paneport_get_bridge
 *
 * For the Unix libraries of other modules, such as the display driver: the bridge, or NULL
 * outside of single-process mode. The session start sets it before any of them loads.
 */
DECLSPEC_EXPORT const pp_wine_bridge_t *__wine_paneport_get_bridge(void)
{
    return paneport_mode ? bridge : NULL;
}


/***********************************************************************
 *           paneport_connect_server
 *
 * Hands the server its end of a launched process's socket pair, with the number under which it
 * reports the process's end and with what the process is to the session. Every process that it
 * takes, it reports once.
 */
BOOL paneport_connect_server( int fd, unsigned int client, unsigned int role )
{
    return !server_lib_connect( fd, client, role );
}


/***********************************************************************
 *           paneport_terminate_process
 */
BOOL paneport_terminate_process( unsigned int client, unsigned int exit_code )
{
    return !server_lib_terminate( client, exit_code );
}


/***********************************************************************
 *           paneport_has_server
 */
BOOL paneport_has_server(void)
{
    return !!server_lib_terminate;
}


/***********************************************************************
 *           server_main
 *
 * The body of the server's thread.
 */
static void server_main( void *unused )
{
    server_lib_run( NULL );
    paneport_server_ended();
}


/***********************************************************************
 *           __wine_paneport_session_start
 */
DECLSPEC_EXPORT int32_t __wine_paneport_session_start( const pp_wine_bridge_t *host_bridge,
                                                       const struct wine_paneport_session *session )
{
    struct wine_paneport_server_args args;
    wine_paneport_server_init_t server_init;
    char *library, *nls_dir, *check_locks;
    int config_fd, server_fd;
    int32_t ret;

    if (!host_bridge || host_bridge->struct_size < sizeof(*host_bridge) ||
        host_bridge->version < PP_WINE_BRIDGE_VERSION)
        return PP_WINE_E_INVALID_ARGUMENT;
    if (!session || session->struct_size < WINE_PANEPORT_SESSION_SIZE_V2 ||
        (session->architecture != WINE_PANEPORT_ARCH_X86_64 &&
         session->architecture != WINE_PANEPORT_ARCH_I386) ||
        !session->prefix_folder || session->prefix_folder[0] != '/')
        return PP_WINE_E_INVALID_ARGUMENT;

    unix_mutex_lock( &paneport_mutex );
    if (session_started)
    {
        unix_mutex_unlock( &paneport_mutex );
        return PP_WINE_E_BUSY;
    }
    session_started = TRUE;
    bridge = host_bridge;
    paneport_mode = TRUE;
    unix_mutex_unlock( &paneport_mutex );
    init_thread_data_key();
    paneport_check_locks = (check_locks = getenv( "PANEPORT_CHECK_LOCKS" )) && !strcmp( check_locks, "1" );
    if (paneport_check_locks) paneport_log( PP_WINE_LOG_INFO, "the locks are checked at each system call" );

#ifdef __aarch64__
    if (!check_tsd())
    {
        paneport_log( PP_WINE_LOG_ERROR, "a new thread's TSD cannot hold the TEB pointer "
                      "(TPIDRRO_EL0, or TSD slot 0 or 6, is not as expected)" );
        return PP_WINE_E_SYSTEM;
    }
#endif

    if (!read_jit_pool()) return PP_WINE_E_SYSTEM;
    if (!read_memory()) return PP_WINE_E_SYSTEM;
    if (!reserve_addresses( session )) return PP_WINE_E_OUT_OF_MEMORY;

    if (!apply_environment( session->environment ) || setenv( "WINEPREFIX", session->prefix_folder, 1 ))
    {
        paneport_log( PP_WINE_LOG_ERROR, "the session's environment could not be set" );
        return PP_WINE_E_OUT_OF_MEMORY;
    }
    if (!paneport_set_program_lists( session )) return PP_WINE_E_OUT_OF_MEMORY;
    if (!paneport_set_shares( session ))
    {
        paneport_log( PP_WINE_LOG_ERROR, "the session names an unknown share of the JIT pool" );
        return PP_WINE_E_INVALID_ARGUMENT;
    }
    if (!paneport_init_paths( session ))
    {
        paneport_log( PP_WINE_LOG_ERROR, "the session's folders are not absolute paths, or its "
                      "NLS folder is not named nls" );
        return PP_WINE_E_INVALID_ARGUMENT;
    }

    /* umask can only be read by setting it, which must not race with the server thread */
    paneport_umask = umask( 0777 );
    umask( paneport_umask );

    if ((config_fd = open( config_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC )) == -1 ||
        !prepare_prefix( config_fd ))
    {
        paneport_log( PP_WINE_LOG_ERROR, "the prefix could not be prepared (%s)", strerror( errno ));
        return PP_WINE_E_IO;
    }
    if ((mkdirat( config_fd, ".paneport-server", 0700 ) == -1 && errno != EEXIST) ||
        (server_fd = openat( config_fd, ".paneport-server", O_RDONLY | O_DIRECTORY | O_CLOEXEC )) == -1)
    {
        paneport_log( PP_WINE_LOG_ERROR, "the server's folder could not be made (%s)", strerror( errno ));
        return PP_WINE_E_IO;
    }

    library = paneport_server_library_path();
    server_library = library ? dlopen( library, RTLD_NOW | RTLD_LOCAL ) : NULL;
    free( library );
    if (!server_library)
    {
        paneport_log( PP_WINE_LOG_ERROR, "the wineserver library could not be loaded: %s", dlerror() );
        return PP_WINE_E_IO;
    }
    server_init = dlsym( server_library, WINE_PANEPORT_SERVER_INIT );
    if (!server_init ||
        !(server_lib_run = dlsym( server_library, WINE_PANEPORT_SERVER_RUN )) ||
        !(server_lib_stop = dlsym( server_library, WINE_PANEPORT_SERVER_STOP )) ||
        !(server_lib_connect = dlsym( server_library, WINE_PANEPORT_SERVER_CONNECT )) ||
        !(server_lib_terminate = dlsym( server_library, WINE_PANEPORT_SERVER_TERMINATE )))
    {
        paneport_log( PP_WINE_LOG_ERROR, "the wineserver library lacks an entry point" );
        return PP_WINE_E_IO;
    }

    nls_dir = paneport_nls_dir();
    memset( &args, 0, sizeof(args) );
    args.size             = sizeof(args);
    args.config_dir_fd    = config_fd;
    args.server_dir_fd    = server_fd;
    args.nls_dir          = nls_dir;
    args.debug_level      = 0;
    args.sign_off_ms      = WINE_PANEPORT_SIGN_OFF_MS;
    args.interrupt_thread = server_interrupt_thread;
    args.log              = server_log;
    args.process_ended    = paneport_process_ended;
    ret = server_init( &args ) ? PP_WINE_E_SYSTEM : PP_WINE_OK;
    free( nls_dir );
    if (ret)
    {
        paneport_log( PP_WINE_LOG_ERROR, "the wineserver could not be set up" );
        return ret;
    }
    if ((ret = bridge->start_thread( "wine.server", server_main, NULL ))) return ret;
    if ((ret = paneport_start_reaper()))
    {
        paneport_log( PP_WINE_LOG_ERROR, "the thread that ends processes could not be made" );
        server_lib_stop();
    }
    return ret;
}


/***********************************************************************
 *           __wine_paneport_session_stop
 */
DECLSPEC_EXPORT int32_t __wine_paneport_session_stop(void)
{
    if (!server_lib_stop) return PP_WINE_E_INVALID_ARGUMENT;
    server_lib_stop();
    return PP_WINE_OK;
}
