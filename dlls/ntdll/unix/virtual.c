/*
 * Win32 virtual memory functions
 *
 * Copyright 1997, 2002, 2020 Alexandre Julliard
 * Changed for Paneport on 2026-11-15: carries Wine merge request 11638 by trcrsired, rebased onto Wine 11.20, and maps ARM64EC code with MAP_JIT on Apple silicon.
 * Changed for Paneport on 2026-11-25: in single-process mode, ends the app through the host instead of exiting when the shared user data or the ARM64EC code map cannot be mapped.
 * Changed for Paneport on 2026-11-28: serves ARM64EC code from the host's JIT code pool, gives no other memory execute permission but the images of the native machine, and adds the Unix calls of __wine_jit_get_write_address and __wine_jit_get_code_limit.
 * Changed for Paneport on 2026-11-30: builds for iOS, whose SDK has no mach_vm.h and no pthread_jit_write_protect_np, places the images of the native machine in the JIT code pool, so that nothing outside it is executable, reads the host's address limit from the system, and in single-process mode reserves a bounded window of addresses instead of every free range.
 * Changed for Paneport on 2026-12-04: in single-process mode, reports the physical memory that the host derives from the app's memory limit, and moves large commits of read-write memory to the host's memory tier.
 * Changed for Paneport on 2026-12-09: keeps the data pages of an image in the JIT code pool in the pool and reprotects them in place, so that nothing in the pool is ever replaced or unmapped, lowers the maximum protection of an image's pages there to read and write for data and to read and execute for code, keeps the images in the last regions of the pool, as many as the host left with the debugger's maximum protection, and counts and logs every call on the pool's memory that the system refuses.
 * Changed for Paneport on 2026-12-18: on Apple silicon, NtFlushInstructionCache invalidates the instruction cache with sys_icache_invalidate on the execute addresses of the JIT code pool and of committed executable views, instead of flushing nothing on iOS, a build for aarch64 with no way to flush fails to compile, and the flushes and their bytes are counted.
 * Changed for Paneport on 2026-12-22 and 2026-12-23: keeps the state of a process in its record, points each thread's data and TEB at it, gives each view of memory the process that owns it, so that a program reaches its own memory and what all processes share, frees the memory of a process of single-process mode that has ended, keeps the range that the host reserved around 0x140000000 for the main images that can run nowhere else, counts the waits for the lock of the memory, and keeps room in the JIT code pool for the generated code of each process.
 * Changed for Paneport on 2026-12-22 and 2026-12-23: reserves a window of 4 GiB of addresses for a 32-bit process and maps the memory of the process there, translates the limits and image bases that are addresses of the process, gives no page of the window execute permission, compares the zero bits of a view with its address in the process, keeps the other memory of such a process above 4 GiB on a host that has memory below, serves the ARM64EC code allocations of a 32-bit process on ARM64, and ends the code watches of the page in a window that another process writes to.
 * Changed for Paneport on 2026-12-22: adds the watch of translated code (__wine_watch_code), which protects whole host pages and leaves the protections of Windows as they are, and on Apple silicon without the JIT code pool gives memory that macOS refuses to make writable and executable its other permissions.
 * Changed for Paneport on 2026-12-23: says in the host's log when the JIT code pool hands out a range for generated code, finds no room for an aligned view in a reserved area that holds no aligned address, and gives a process a copy of its own of an image's shared section that does not lie on host pages.
 * Changed for Paneport on 2026-12-23: carries Wine's commits dedead43f26e by Brendan Shanks and 45d4eab6918b by Alexandre Julliard, which correct the ends of a thread's stack and keep the workaround for Rosetta to x86-64.
 * Changed for Paneport on 2026-12-23: raises no guard page exception for an access beside a guard page on the same host page.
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#ifdef HAVE_SYS_SYSINFO_H
# include <sys/sysinfo.h>
#endif
#ifdef HAVE_SYS_SYSCALL_H
# include <sys/syscall.h>
#endif
#ifdef HAVE_SYS_SYSCTL_H
# include <sys/sysctl.h>
#endif
#ifdef HAVE_SYS_PARAM_H
# include <sys/param.h>
#endif
#ifdef HAVE_SYS_QUEUE_H
# include <sys/queue.h>
#endif
#ifdef HAVE_SYS_USER_H
# include <sys/user.h>
#endif
#ifdef HAVE_LIBPROCSTAT_H
# include <libprocstat.h>
#endif
#include <unistd.h>
#include <dlfcn.h>
#ifdef HAVE_VALGRIND_VALGRIND_H
# include <valgrind/valgrind.h>
#endif
#if defined(__APPLE__)
#define host_page_size mac_host_page_size
# include <TargetConditionals.h>
# include <mach/mach_init.h>
# if !TARGET_OS_IPHONE
#  include <mach/mach_vm.h>
# endif
# include <mach/task.h>
# include <mach/task_info.h>
# include <mach/thread_state.h>
# include <mach/vm_map.h>
# include <libkern/OSCacheControl.h>
#undef host_page_size
# if TARGET_OS_IPHONE
/* <mach/mach_vm.h> is an error in the iPhoneOS SDK. Its calls have the 64-bit forms of the
 * vm_* calls below, which that SDK declares: in LP64 the two sets of types have the same width. */
#  define mach_vm_address_t vm_address_t
#  define mach_vm_size_t vm_size_t
#  define mach_vm_map vm_map
#  define mach_vm_deallocate vm_deallocate
#  define mach_vm_region vm_region_64
# endif
#endif

#if defined(HAVE_LINUX_USERFAULTFD_H) && defined(HAVE_LINUX_FS_H) && !defined(__ANDROID__)
# include <linux/userfaultfd.h>
# include <linux/fs.h>
#if defined(UFFD_FEATURE_WP_ASYNC) && defined(PM_SCAN_WP_MATCHING)
#define USE_UFFD_WRITEWATCH
#endif
#endif

#include "ntstatus.h"
#include "windef.h"
#include "winnt.h"
#include "winternl.h"
#include "ddk/wdm.h"
#include "wine/list.h"
#include "wine/rbtree.h"
#include "unix_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(virtual);
WINE_DECLARE_DEBUG_CHANNEL(module);
WINE_DECLARE_DEBUG_CHANNEL(mem_areas);

struct preload_info
{
    void  *addr;
    size_t size;
};

struct builtin_module
{
    struct list  entry;
    unsigned int refcount;
    void        *handle;
    void        *module;
    char        *unix_path;
    void        *unix_handle;
};

static struct list builtin_modules = LIST_INIT( builtin_modules );

struct file_view
{
    struct wine_rb_entry entry;  /* entry in global view tree */
    void         *base;          /* base address */
    size_t        size;          /* size in bytes */
    unsigned int  protect;       /* protection for all pages at allocation time and SEC_* flags */
    unsigned int  owner;         /* slot of the process that made it, 0 for one that all processes share */
};

/* per-page protection flags */
#define VPROT_READ       0x01
#define VPROT_WRITE      0x02
#define VPROT_EXEC       0x04
#define VPROT_WRITECOPY  0x08
#define VPROT_GUARD      0x10
#define VPROT_COMMITTED  0x20
#define VPROT_WRITEWATCH 0x40
#define VPROT_CODEWATCH  0x80  /* a translator holds a translation of the code in the page (Paneport) */
/* per-mapping protection flags */
#define VPROT_ARM64EC          0x0100  /* view may contain ARM64EC code */
#define VPROT_SYSTEM           0x0200  /* system view (underlying mmap not under our control) */
#define VPROT_PLACEHOLDER      0x0400
#define VPROT_FREE_PLACEHOLDER 0x0800
#define VPROT_JIT              0x1000  /* view mapped with MAP_JIT (Apple silicon), or taken from the JIT code pool */
#define VPROT_POOL_IMAGE       0x2000  /* image whose code the host runs itself (ARM64, ARM64EC, ARM64X), placed in the JIT code pool */
#define VPROT_TIER             0x4000  /* view with pages in the host's memory tier (Paneport) */
#define VPROT_CODEWATCHED      0x8000  /* view with pages that have or had VPROT_CODEWATCH (Paneport) */

/* Conversion from VPROT_* to Win32 flags */
static const BYTE VIRTUAL_Win32Flags[16] =
{
    PAGE_NOACCESS,              /* 0 */
    PAGE_READONLY,              /* READ */
    PAGE_READWRITE,             /* WRITE */
    PAGE_READWRITE,             /* READ | WRITE */
    PAGE_EXECUTE,               /* EXEC */
    PAGE_EXECUTE_READ,          /* READ | EXEC */
    PAGE_EXECUTE_READWRITE,     /* WRITE | EXEC */
    PAGE_EXECUTE_READWRITE,     /* READ | WRITE | EXEC */
    PAGE_WRITECOPY,             /* WRITECOPY */
    PAGE_WRITECOPY,             /* READ | WRITECOPY */
    PAGE_WRITECOPY,             /* WRITE | WRITECOPY */
    PAGE_WRITECOPY,             /* READ | WRITE | WRITECOPY */
    PAGE_EXECUTE_WRITECOPY,     /* EXEC | WRITECOPY */
    PAGE_EXECUTE_WRITECOPY,     /* READ | EXEC | WRITECOPY */
    PAGE_EXECUTE_WRITECOPY,     /* WRITE | EXEC | WRITECOPY */
    PAGE_EXECUTE_WRITECOPY      /* READ | WRITE | EXEC | WRITECOPY */
};

static struct wine_rb_tree views_tree;
static pthread_mutex_t virtual_mutex;
static ULONG64 virtual_mutex_locks;  /* how often single-process mode took it */
static ULONG64 virtual_mutex_waits;  /* and how often another thread held it then; under itself */
pthread_key_t thread_data_key = 0;

static const UINT page_shift = 12;
static const UINT_PTR page_mask = 0xfff;
static const UINT_PTR granularity_mask = 0xffff;

#ifdef __aarch64__
static UINT_PTR host_page_size;
static UINT_PTR host_page_mask;
#else
static const UINT_PTR host_page_size = 0x1000;
static const UINT_PTR host_page_mask = 0xfff;
#endif

/* Note: these are Windows limits, you cannot change them. */
static void *dos_space_start     = (void *)0x10000;         /* start of available DOS space (between 0 and 64K) */
#define address_space_start (get_process()->space_start)
#ifdef _WIN64
static void *address_space_limit = (void *)0x7fffffff0000;  /* top of the total available address space */
static void *user_space_limit    = (void *)0x7fffffff0000;  /* top of the user address space */
static void *working_set_limit   = (void *)0x7fffffff0000;  /* top of the current working set */
#else
static void *address_space_limit = (void *)0xc0000000;
static void *user_space_limit    = (void *)0x7fff0000;
static void *working_set_limit   = (void *)0x7fff0000;
#endif

static void *host_addr_space_limit;  /* top of the host virtual address space */

static struct file_view *arm64ec_view;  /* one map for all processes, since they share the addresses */

#if defined(__APPLE__) && defined(__aarch64__)
/* On Apple Silicon the kernel reserves the low 4GB (including the Windows
 * KUSER_SHARED_DATA address 0x7ffe0000) for the executable page zero, and
 * refuses to map anything there. So we allocate the shared user data at an
 * address chosen by the OS (following its ASLR policy) and patch the few
 * places that reference the fixed Windows address. */
struct _KUSER_SHARED_DATA *user_shared_data __attribute__((visibility("default")));
#else
struct _KUSER_SHARED_DATA *user_shared_data = (void *)0x7ffe0000;
#endif

/* TEB allocation blocks, of the current process */
#define teb_block      (get_process()->teb_memory)
#define next_free_teb  (get_process()->free_tebs)
#define teb_block_pos  (get_process()->tebs_left)
#define teb_block_size (get_process()->teb_size)
#define teb_list       (get_process()->teb_threads)

#define ROUND_ADDR(addr,mask) ((void *)((UINT_PTR)(addr) & ~(UINT_PTR)(mask)))
#define ROUND_SIZE(addr,size,mask) (((SIZE_T)(size) + ((UINT_PTR)(addr) & (mask)) + (mask)) & ~(UINT_PTR)(mask))

#define VIRTUAL_DEBUG_DUMP_VIEW(view) do { if (TRACE_ON(virtual)) dump_view(view); } while (0)

#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif

#ifdef _WIN64  /* on 64-bit the page protection bytes use a 2-level table */
static const size_t pages_vprot_shift = 20;
static const size_t pages_vprot_mask = (1 << 20) - 1;
static size_t pages_vprot_size;
static BYTE **pages_vprot;
#else  /* on 32-bit we use a simple array with one byte per page */
static BYTE *pages_vprot;
#endif

static int use_kernel_writewatch;
#ifdef USE_UFFD_WRITEWATCH
static int uffd_fd, pagemap_fd;
#endif

static struct file_view *view_block_start, *view_block_end, *next_free_view;
static const size_t view_block_size = 0x100000;
static struct wine_process_memory_stats owner_stats[PROCESS_SLOTS];  /* of each owner of views */
#define force_exec_prot         (get_process()->force_exec)
#define enable_write_exceptions (get_process()->write_exceptions)

static UINT_PTR *mem_areas;
static const UINT_PTR initial_mem_areas[] = { 0, ~(UINT_PTR)0 };
static unsigned int mem_areas_size = 0x1000 << sizeof(void*);
static unsigned int mem_areas_count = ARRAY_SIZE(initial_mem_areas);

enum area_state
{
    AREA_FREE,      /* free (but may have been allocated by host) */
    AREA_RESERVED,  /* reserved, available for allocations */
    AREA_BLOCKED,   /* reserved, but blocked for allocations */
    AREA_ALLOCATED, /* reserved and allocated to a view */
};


/***********************************************************************
 *           init_virtual_mutex
 *
 * Makes virtual_mutex, once: with the rest of the memory manager, or before that when the host has
 * a JIT code pool, whose memory is shared out before the first process starts.
 */
static void init_virtual_mutex(void)
{
    static BOOL done;
    pthread_mutexattr_t attr;

    if (done) return;
    pthread_mutexattr_init( &attr );
    pthread_mutexattr_settype( &attr, PTHREAD_MUTEX_RECURSIVE );
    pthread_mutex_init( &virtual_mutex, &attr );
    pthread_mutexattr_destroy( &attr );
    done = TRUE;
}


/***********************************************************************
 *           lock_virtual_mutex
 *
 * Takes virtual_mutex as mutex_lock does. In single-process mode it orders the allocations and
 * the faults of every process, so there it counts how often a thread had to wait for it.
 */
static void lock_virtual_mutex(void)
{
    if (!paneport_mode)
    {
        mutex_lock( &virtual_mutex );
        return;
    }
    enter_unix_lock_type( UNIX_LOCK_MUTEX, &virtual_mutex );
    if (pthread_mutex_trylock( &virtual_mutex ))
    {
        pthread_mutex_lock( &virtual_mutex );
        virtual_mutex_waits++;
    }
    virtual_mutex_locks++;
}


/***********************************************************************
 *           enter_virtual_section
 *
 * What server_enter_uninterrupted_section is in this file, where virtual_mutex is the only mutex.
 */
static void enter_virtual_section( pthread_mutex_t *mutex, sigset_t *sigset )
{
    assert( mutex == &virtual_mutex );
    pthread_sigmask( SIG_BLOCK, &server_block_set, sigset );
    lock_virtual_mutex();
}
#define server_enter_uninterrupted_section enter_virtual_section


static inline BOOL is_beyond_limit( const void *addr, size_t size, const void *limit )
{
    return (addr >= limit || (const char *)addr + size > (const char *)limit);
}

static inline BOOL is_vprot_exec_write( BYTE vprot )
{
    return (vprot & VPROT_EXEC) && (vprot & (VPROT_WRITE | VPROT_WRITECOPY));
}

/* address-space layout randomization */
static inline BOOL use_aslr(void)
{
    return (main_image_info.DllCharacteristics & IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA) &&
           (main_image_info.DllCharacteristics & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE);
}

/* mmap() anonymous memory at a fixed address */
void *anon_mmap_fixed( void *start, size_t size, int prot, int flags )
{
    assert( !((UINT_PTR)start & host_page_mask) );
    assert( !(size & host_page_mask) );

    return mmap( start, size, prot, MAP_PRIVATE | MAP_ANON | MAP_FIXED | flags, -1, 0 );
}

/* allocate anonymous mmap() memory at any address */
void *anon_mmap_alloc( size_t size, int prot )
{
    assert( !(size & host_page_mask) );

    return mmap( NULL, size, prot, MAP_PRIVATE | MAP_ANON, -1, 0 );
}

static inline UINT_PTR make_mem_area( void *base, enum area_state state )
{
    return (UINT_PTR)base | state;
}

static inline void *mem_area_base( unsigned int pos )
{
    return (void *)(mem_areas[pos] & ~(UINT_PTR)0xff);
}

static inline void *mem_area_end( unsigned int pos )
{
    return mem_area_base( pos + 1 );
}

static inline enum area_state mem_area_state( unsigned int pos )
{
    return mem_areas[pos] & 0xff;
}

/* find the mem area containing the address */
static unsigned int find_mem_area( void *addr )
{
    int min = 0, max = mem_areas_count - 1;
    while (min <= max)
    {
        int pos = (min + max) / 2;
        if (mem_area_base( pos ) > addr) max = pos - 1;
        else if (mem_area_base( pos ) < addr) min = pos + 1;
        else return pos;
    }
    return max;
}

/* helper for set_mem_area_state */
static void move_mem_areas( unsigned int dst, unsigned int src )
{
    int diff = dst - src;

    assert( mem_areas_count + diff <= mem_areas_size );
    if (!diff) return;
    memmove( &mem_areas[dst], &mem_areas[src], (mem_areas_count - src) * sizeof(mem_areas[0]) );
    mem_areas_count += diff;
}

/* set the mem area state for the specified address range */
static void set_mem_area_state( void *addr, SIZE_T size, enum area_state state )
{
    void *end = (char *)addr + size;
    unsigned int start_pos, end_pos;

    assert( !((UINT_PTR)addr & granularity_mask) );
    assert( !(size & granularity_mask) );
    if (!end) end = (void *)~granularity_mask;  /* avoid wrap-around */

    start_pos = end_pos = find_mem_area( addr );
    while (end >= mem_area_base( end_pos + 1 )) end_pos++;

    if (mem_area_state( start_pos ) == state)
    {
        if (start_pos == end_pos) return;  /* nothing to do */
        addr = mem_area_base( start_pos );
    }
    else if (start_pos && mem_area_state( start_pos - 1 ) == state)
    {
        if (addr == mem_area_base( start_pos )) addr = mem_area_base( --start_pos );  /* merge with prev */
    }
    if (mem_area_state( end_pos ) == state) end = mem_area_base( ++end_pos );  /* merge with next */
    if (addr == mem_area_base( start_pos )) start_pos--;  /* reuse prev */

    move_mem_areas( start_pos + 2, end_pos );
    mem_areas[start_pos + 1] = make_mem_area( addr, state );
    mem_areas[start_pos + 2] = make_mem_area( end, mem_area_state( start_pos + 2 ) );
}

static void dump_mem_areas(void)
{
    static const char *states[] = { "free", "reserved", "blocked", "allocated" };

    TRACE_(mem_areas)( "%u memory areas:\n", mem_areas_count );
    for (UINT i = 0; i < mem_areas_count - 1; i++)
        TRACE_(mem_areas)( "    %p-%p: %s\n",
                           mem_area_base( i ), mem_area_base( i + 1 ), states[mem_area_state(i)] );
}

#ifdef USE_UFFD_WRITEWATCH
static void kernel_writewatch_init(void)
{
    struct uffdio_api uffdio_api;

    uffd_fd = syscall( __NR_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY );
    if (uffd_fd == -1) return;

    uffdio_api.api = UFFD_API;
    uffdio_api.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
    if (ioctl( uffd_fd, UFFDIO_API, &uffdio_api ) || uffdio_api.api != UFFD_API)
    {
        close( uffd_fd );
        return;
    }
    pagemap_fd = open( "/proc/self/pagemap", O_CLOEXEC | O_RDONLY );
    if (pagemap_fd == -1)
    {
        ERR( "Error opening /proc/self/pagemap.\n" );
        close( uffd_fd );
        return;
    }
    use_kernel_writewatch = 1;
    TRACE( "Using kernel write watches.\n" );
}

static void kernel_writewatch_reset( void *start, SIZE_T len )
{
    struct pm_scan_arg arg = { 0 };

    len = ROUND_SIZE( start, len, host_page_mask );
    start = (char *)ROUND_ADDR( start, host_page_mask );

    arg.size = sizeof(arg);
    arg.start = (UINT_PTR)start;
    arg.end = arg.start + len;
    arg.flags = PM_SCAN_WP_MATCHING;
    arg.category_mask = PAGE_IS_WRITTEN;
    arg.return_mask = PAGE_IS_WRITTEN;
    if (ioctl( pagemap_fd, PAGEMAP_SCAN, &arg ) < 0)
        ERR( "ioctl(PAGEMAP_SCAN) failed, err %s.\n", strerror(errno) );
}

static void kernel_writewatch_register_range( struct file_view *view, void *base, size_t size )
{
    struct uffdio_register uffdio_register;
    struct uffdio_writeprotect wp;

    if (!(view->protect & VPROT_WRITEWATCH) || !use_kernel_writewatch) return;

    size = ROUND_SIZE( base, size, host_page_mask );
    base = (char *)ROUND_ADDR( base, host_page_mask );

    /* Transparent huge pages will result in larger areas reported as dirty. */
    madvise( base, size, MADV_NOHUGEPAGE );

    uffdio_register.range.start = (UINT_PTR)base;
    uffdio_register.range.len = size;
    uffdio_register.mode = UFFDIO_REGISTER_MODE_WP;
    if (ioctl( uffd_fd, UFFDIO_REGISTER, &uffdio_register ) == -1)
    {
        ERR( "ioctl( UFFDIO_REGISTER ) failed, %s.\n", strerror(errno) );
        return;
    }

    if (!(uffdio_register.ioctls & UFFDIO_WRITEPROTECT))
    {
        ERR( "uffdio_register.ioctls %s.\n", wine_dbgstr_longlong(uffdio_register.ioctls) );
        return;
    }
    wp.range.start = (UINT_PTR)base;
    wp.range.len = size;
    wp.mode = UFFDIO_WRITEPROTECT_MODE_WP;

    if (ioctl( uffd_fd, UFFDIO_WRITEPROTECT, &wp ) == -1)
        ERR( "ioctl( UFFDIO_WRITEPROTECT ) failed, %s.\n", strerror(errno) );
}

static void kernel_get_write_watches( void *base, SIZE_T size, void **buffer, ULONG_PTR *count, BOOL reset )
{
    struct pm_scan_arg arg = { 0 };
    struct page_region rgns[256];
    SIZE_T buffer_len = *count;
    char *addr, *next_addr;
    int rgn_count, i;
    size_t end, granularity = host_page_size / page_size;

    assert( !(size & page_mask) );

    end = (size_t)((char *)base + size);
    size = ROUND_SIZE( base, size, host_page_mask );
    addr = (char *)ROUND_ADDR( base, host_page_mask );

    arg.size = sizeof(arg);
    arg.vec = (ULONG_PTR)rgns;
    arg.vec_len = ARRAY_SIZE(rgns);
    if (reset) arg.flags |= PM_SCAN_WP_MATCHING;
    arg.category_mask = PAGE_IS_WRITTEN;
    arg.return_mask = PAGE_IS_WRITTEN;

    *count = 0;
    while (1)
    {
        arg.start = (UINT_PTR)addr;
        arg.end = arg.start + size;
        arg.max_pages = (buffer_len + granularity - 1) / granularity;

        if ((rgn_count = ioctl( pagemap_fd, PAGEMAP_SCAN, &arg )) < 0)
        {
            ERR( "ioctl( PAGEMAP_SCAN ) failed, error %s.\n", strerror(errno) );
            return;
        }
        if (!rgn_count) break;

        assert( rgn_count <= ARRAY_SIZE(rgns) );
        for (i = 0; i < rgn_count; ++i)
        {
            size_t c_addr = max( rgns[i].start, (size_t)base );

            rgns[i].end = min( rgns[i].end, end );
            assert( rgns[i].categories == PAGE_IS_WRITTEN );
            while (buffer_len && c_addr < rgns[i].end)
            {
                buffer[(*count)++] = (void *)c_addr;
                --buffer_len;
                c_addr += page_size;
            }
            if (!buffer_len) break;
        }
        if (!buffer_len || rgn_count < arg.vec_len) break;
        next_addr = (char *)(ULONG_PTR)arg.walk_end;
        assert( size >= next_addr - addr );
        if (!(size -= next_addr - addr)) break;
        addr = next_addr;
    }
}
#else
static void kernel_writewatch_init(void)
{
}

static void kernel_writewatch_reset( void *start, SIZE_T len )
{
}

static void kernel_writewatch_register_range( struct file_view *view, void *base, size_t size )
{
}

static void kernel_get_write_watches( void *base, SIZE_T size, void **buffer, ULONG_PTR *count, BOOL reset )
{
    assert( 0 );
}
#endif

static void mem_area_add_view( struct file_view *view )
{
    size_t size = ROUND_SIZE( view->base, view->size, granularity_mask );
    void *base = ROUND_ADDR( view->base, granularity_mask );
    void *end = (char *)base + size;
    unsigned int area = find_mem_area( base );

    if (mem_area_end( area ) >= end && mem_area_state( area ) == AREA_FREE) return;
    set_mem_area_state( base, size, AREA_ALLOCATED );
}

static void mem_area_remove_view( struct file_view *view )
{
    struct file_view *prev, *next;
    void *base = ROUND_ADDR( view->base, granularity_mask );
    void *end = (char *)base + ROUND_SIZE( view->base, view->size, granularity_mask );
    unsigned int area = find_mem_area( base );

    if (mem_area_state( area ) == AREA_FREE) return;

    if ((prev = RB_ENTRY_VALUE( rb_prev( &view->entry ), struct file_view, entry )))
    {
        void *prev_base = ROUND_ADDR( prev->base, granularity_mask );
        void *prev_end = (char *)prev_base + ROUND_SIZE( prev->base, prev->size, granularity_mask );
        if (prev_end > base) base = prev_end;
    }
    if ((next = RB_ENTRY_VALUE( rb_next( &view->entry ), struct file_view, entry )))
    {
        void *next_base = ROUND_ADDR( next->base, granularity_mask );
        if (next_base < end) end = next_base;
    }
    if (base < end) set_mem_area_state( base, (char *)end - (char *)base, AREA_RESERVED );
}

static void *anon_mmap_tryfixed( void *start, size_t size, int prot, int flags )
{
    void *ptr;

#ifdef MAP_FIXED_NOREPLACE
    ptr = mmap( start, size, prot, MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANON | flags, -1, 0 );
#elif defined(MAP_TRYFIXED)
    ptr = mmap( start, size, prot, MAP_TRYFIXED | MAP_PRIVATE | MAP_ANON | flags, -1, 0 );
#elif defined(__FreeBSD__) || defined(__FreeBSD_kernel__)
    ptr = mmap( start, size, prot, MAP_FIXED | MAP_EXCL | MAP_PRIVATE | MAP_ANON | flags, -1, 0 );
    if (ptr == MAP_FAILED && errno == EINVAL) errno = EEXIST;
#elif defined(__APPLE__)
    mach_vm_address_t result = (mach_vm_address_t)start;
    kern_return_t ret = mach_vm_map( mach_task_self(), &result, size, 0, VM_FLAGS_FIXED,
                                     MEMORY_OBJECT_NULL, 0, 0, prot, VM_PROT_ALL, VM_INHERIT_COPY );

    if (!ret)
    {
        if ((ptr = anon_mmap_fixed( start, size, prot, flags )) == MAP_FAILED)
            mach_vm_deallocate( mach_task_self(), result, size );
    }
    else
    {
        errno = (ret == KERN_NO_SPACE ? EEXIST : ENOMEM);
        ptr = MAP_FAILED;
    }
#else
    ptr = mmap( start, size, prot, MAP_PRIVATE | MAP_ANON | flags, -1, 0 );
#endif
    if (ptr != MAP_FAILED && ptr != start)
    {
        munmap( ptr, size );
        ptr = MAP_FAILED;
        errno = EEXIST;
    }
    return ptr;
}

static void reserve_area( void *addr, void *end )
{
    /* use a larger alignment for 64-bit space, we don't need to reserve every single block */
    size_t align_mask = ((ULONGLONG)(UINT_PTR)addr >> 32) ? 0xffffff : granularity_mask;
#ifdef __APPLE__
    mach_vm_address_t address = (mach_vm_address_t)addr;
    mach_vm_address_t end_address = (mach_vm_address_t)end;

    while (address < end_address)
    {
        mach_vm_address_t hole_address = address;
        size_t hole_size;
        kern_return_t ret;
        mach_vm_size_t size;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t dummy_object_name = MACH_PORT_NULL;

        /* find the mapped region at or above the current address. */
        ret = mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                             (vm_region_info_t)&info, &count, &dummy_object_name);
        if (ret != KERN_SUCCESS)
        {
            address = end_address;
            size = 0;
        }

        if (end_address < address)
            address = end_address;

        if (hole_address < address && (hole_size = (address - hole_address) & ~align_mask))
        {
            /* found a hole, attempt to reserve it. */
            mach_vm_address_t alloc_address = hole_address;

            ret = mach_vm_map( mach_task_self(), &alloc_address, hole_size, 0, VM_FLAGS_FIXED,
                               MEMORY_OBJECT_NULL, 0, 0, PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY );
            if (!ret) set_mem_area_state( (void*)hole_address, hole_size, AREA_RESERVED );
            else if (ret == KERN_NO_SPACE)
            {
                /* something filled (part of) the hole before we could.
                   go back and look again. */
                address = hole_address;
                continue;
            }
        }
        address = (address + size + align_mask) & ~align_mask;
    }
#else
    size_t size = (char *)end - (char *)addr;

    if (!size) return;
    if (addr >= host_addr_space_limit) return;

    if (anon_mmap_tryfixed( addr, size, PROT_NONE, MAP_NORESERVE ) != MAP_FAILED)
    {
        set_mem_area_state( addr, size, AREA_RESERVED );
        return;
    }
    size = (size / 2) & ~align_mask;
    if (size)
    {
        reserve_area( addr, (char *)addr + size );
        reserve_area( (char *)addr + size, end );
    }
#endif /* __APPLE__ */
}

/***********************************************************************
 *           get_wow_user_space_limit
 */
static ULONG_PTR get_wow_user_space_limit(void)
{
#ifdef _WIN64
    return user_space_wow_limit & ~granularity_mask;
#endif
    return (ULONG_PTR)user_space_limit;
}


/***********************************************************************
 *           add_builtin_module
 */
static void add_builtin_module( void *module, void *handle )
{
    struct builtin_module *builtin;

    if (!(builtin = malloc( sizeof(*builtin) ))) return;
    builtin->handle      = handle;
    builtin->module      = module;
    builtin->refcount    = 1;
    builtin->unix_path   = NULL;
    builtin->unix_handle = NULL;
    list_add_tail( &builtin_modules, &builtin->entry );
}


/***********************************************************************
 *           get_builtin_module
 */
static struct builtin_module *get_builtin_module( void *module )
{
    struct builtin_module *builtin;

    LIST_FOR_EACH_ENTRY( builtin, &builtin_modules, struct builtin_module, entry )
        if (builtin->module == module) return builtin;

    return NULL;
}


/***********************************************************************
 *           release_builtin_module
 */
static void release_builtin_module( void *module )
{
    struct builtin_module *builtin = get_builtin_module( module );

    if (!builtin) return;
    if (--builtin->refcount) return;
    list_remove( &builtin->entry );
    if (builtin->handle) dlclose( builtin->handle );
    if (builtin->unix_handle) dlclose( builtin->unix_handle );
    free( builtin->unix_path );
    free( builtin );
}


/***********************************************************************
 *           get_builtin_so_handle
 */
void *get_builtin_so_handle( void *module )
{
    sigset_t sigset;
    void *ret = NULL;
    struct builtin_module *builtin;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if ((builtin = get_builtin_module( module )))
    {
        ret = builtin->handle;
        if (ret) builtin->refcount++;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}


/***********************************************************************
 *           get_unixlib_funcs
 */
static NTSTATUS get_unixlib_funcs( void *so_handle, BOOL wow, const void **funcs, NTSTATUS (**entry)(void) )
{
    *funcs = dlsym( so_handle, wow ? "__wine_unix_call_wow64_funcs" : "__wine_unix_call_funcs" );
    if (!*funcs) *entry = dlsym( so_handle, "__wine_unix_lib_init" );
    return *funcs || *entry ? STATUS_SUCCESS : STATUS_ENTRYPOINT_NOT_FOUND;
}


/***********************************************************************
 *           load_builtin_unixlib
 */
static NTSTATUS load_builtin_unixlib( void *module, BOOL wow, const void **funcs )
{
    NTSTATUS (*entry)(void) = NULL;
    void *handle = NULL;
    sigset_t sigset;
    NTSTATUS status = STATUS_DLL_NOT_FOUND;
    struct builtin_module *builtin;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if ((builtin = get_builtin_module( module )))
    {
        if (builtin->unix_path && !builtin->unix_handle)
        {
            builtin->unix_handle = dlopen( builtin->unix_path, RTLD_NOW );
            if (!builtin->unix_handle)
                WARN_(module)( "failed to load %s: %s\n", debugstr_a(builtin->unix_path), dlerror() );
        }
        if ((handle = builtin->unix_handle)) status = get_unixlib_funcs( handle, wow, funcs, &entry );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    if (!status) status = init_unix_library( handle, entry );
    return status;
}


/***********************************************************************
 *           set_builtin_unixlib_name
 */
NTSTATUS set_builtin_unixlib_name( void *module, const char *name )
{
    sigset_t sigset;
    NTSTATUS status = STATUS_SUCCESS;
    struct builtin_module *builtin;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if ((builtin = get_builtin_module( module )))
    {
        if (!builtin->unix_path) builtin->unix_path = strdup( name );
        else status = STATUS_IMAGE_ALREADY_LOADED;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


static inline int is_view_valloc( const struct file_view *view )
{
    return !(view->protect & (SEC_FILE | SEC_RESERVE | SEC_COMMIT));
}

/***********************************************************************
 *           get_page_vprot
 *
 * Return the page protection byte.
 */
static BYTE get_page_vprot( const void *addr )
{
    size_t idx = (size_t)addr >> page_shift;

#ifdef _WIN64
    if ((idx >> pages_vprot_shift) >= pages_vprot_size) return 0;
    if (!pages_vprot[idx >> pages_vprot_shift]) return 0;
    return pages_vprot[idx >> pages_vprot_shift][idx & pages_vprot_mask];
#else
    return pages_vprot[idx];
#endif
}


/***********************************************************************
 *           get_host_page_vprot
 *
 * Return the union of the page protection bytes of all the pages making up the host page.
 */
static BYTE get_host_page_vprot( const void *addr )
{
    size_t i, idx = (size_t)ROUND_ADDR( addr, host_page_mask ) >> page_shift;
    const BYTE *vprot_ptr;
    BYTE vprot = 0;

#ifdef _WIN64
    if ((idx >> pages_vprot_shift) >= pages_vprot_size) return 0;
    if (!pages_vprot[idx >> pages_vprot_shift]) return 0;
    assert( host_page_mask >> page_shift <= pages_vprot_mask );
    vprot_ptr = pages_vprot[idx >> pages_vprot_shift] + (idx & pages_vprot_mask);
#else
    vprot_ptr = pages_vprot + idx;
#endif
    for (i = 0; i < host_page_size / page_size; i++) vprot |= vprot_ptr[i];
    return vprot;
}


/***********************************************************************
 *           get_vprot_range_size
 *
 * Return the size of the region with equal masked vprot byte.
 * Also return the protections for the first page.
 * The function assumes that base and size are page aligned,
 * base + size does not wrap around and the range is within view so
 * vprot bytes are allocated for the range. */
static SIZE_T get_vprot_range_size( char *base, SIZE_T size, BYTE mask, BYTE *vprot )
{
    static const UINT_PTR word_from_byte = (UINT_PTR)0x101010101010101;
    static const UINT_PTR index_align_mask = sizeof(UINT_PTR) - 1;
    SIZE_T curr_idx, start_idx, end_idx, aligned_start_idx;
    UINT_PTR vprot_word, mask_word;
    const BYTE *vprot_ptr;

    TRACE("base %p, size %p, mask %#x.\n", base, (void *)size, mask);

    curr_idx = start_idx = (size_t)base >> page_shift;
    end_idx = start_idx + (size >> page_shift);

    aligned_start_idx = ROUND_SIZE( 0, start_idx, index_align_mask );
    if (aligned_start_idx > end_idx) aligned_start_idx = end_idx;

#ifdef _WIN64
    vprot_ptr = pages_vprot[curr_idx >> pages_vprot_shift] + (curr_idx & pages_vprot_mask);
#else
    vprot_ptr = pages_vprot + curr_idx;
#endif
    *vprot = *vprot_ptr;

    /* Page count page table is at least the multiples of sizeof(UINT_PTR)
     * so we don't have to worry about crossing the boundary on unaligned idx values. */

    for (; curr_idx < aligned_start_idx; ++curr_idx, ++vprot_ptr)
        if ((*vprot ^ *vprot_ptr) & mask) return (curr_idx - start_idx) << page_shift;

    vprot_word = word_from_byte * *vprot;
    mask_word = word_from_byte * mask;
    for (; curr_idx < end_idx; curr_idx += sizeof(UINT_PTR), vprot_ptr += sizeof(UINT_PTR))
    {
#ifdef _WIN64
        if (!(curr_idx & pages_vprot_mask)) vprot_ptr = pages_vprot[curr_idx >> pages_vprot_shift];
#endif
        if ((vprot_word ^ *(UINT_PTR *)vprot_ptr) & mask_word)
        {
            for (; curr_idx < end_idx; ++curr_idx, ++vprot_ptr)
                if ((*vprot ^ *vprot_ptr) & mask) break;
            return (curr_idx - start_idx) << page_shift;
        }
    }
    return size;
}

/***********************************************************************
 *           set_page_vprot
 *
 * Set a range of page protection bytes.
 */
static void set_page_vprot( const void *addr, size_t size, BYTE vprot )
{
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;

#ifdef _WIN64
    while (idx >> pages_vprot_shift != end >> pages_vprot_shift)
    {
        size_t dir_size = pages_vprot_mask + 1 - (idx & pages_vprot_mask);
        memset( pages_vprot[idx >> pages_vprot_shift] + (idx & pages_vprot_mask), vprot, dir_size );
        idx += dir_size;
    }
    memset( pages_vprot[idx >> pages_vprot_shift] + (idx & pages_vprot_mask), vprot, end - idx );
#else
    memset( pages_vprot + idx, vprot, end - idx );
#endif
}


/***********************************************************************
 *           set_page_vprot_bits
 *
 * Set or clear bits in a range of page protection bytes.
 */
static void set_page_vprot_bits( const void *addr, size_t size, BYTE set, BYTE clear )
{
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;

#ifdef _WIN64
    for ( ; idx < end; idx++)
    {
        BYTE *ptr = pages_vprot[idx >> pages_vprot_shift] + (idx & pages_vprot_mask);
        *ptr = (*ptr & ~clear) | set;
    }
#else
    for ( ; idx < end; idx++) pages_vprot[idx] = (pages_vprot[idx] & ~clear) | set;
#endif
}


/***********************************************************************
 *           set_page_vprot_exec_write_protect
 *
 * Write protect pages that are executable.
 */
static BOOL set_page_vprot_exec_write_protect( const void *addr, size_t size )
{
    BOOL ret = FALSE;
#ifdef _WIN64 /* only supported on 64-bit so assume 2-level table */
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;

    for ( ; idx < end; idx++)
    {
        BYTE *ptr = pages_vprot[idx >> pages_vprot_shift] + (idx & pages_vprot_mask);
        if (!is_vprot_exec_write( *ptr )) continue;
        *ptr |= VPROT_WRITEWATCH;
        ret = TRUE;
    }
#endif
    return ret;
}


/***********************************************************************
 *           alloc_pages_vprot
 *
 * Allocate the page protection bytes for a given range.
 */
static BOOL alloc_pages_vprot( const void *addr, size_t size )
{
#ifdef _WIN64
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;
    size_t i;
    void *ptr;

    assert( end <= pages_vprot_size << pages_vprot_shift );
    for (i = idx >> pages_vprot_shift; i < (end + pages_vprot_mask) >> pages_vprot_shift; i++)
    {
        if (pages_vprot[i]) continue;
        if ((ptr = anon_mmap_alloc( pages_vprot_mask + 1, PROT_READ | PROT_WRITE )) == MAP_FAILED)
        {
            ERR( "anon mmap error %s for vprot table, size %08lx\n", strerror(errno), pages_vprot_mask + 1 );
            return FALSE;
        }
        pages_vprot[i] = ptr;
    }
#endif
    return TRUE;
}


static inline UINT64 maskbits( size_t idx )
{
    return ~(UINT64)0 << (idx & 63);
}

/***********************************************************************
 *           set_arm64ec_range
 */
static void set_arm64ec_range( const void *addr, size_t size )
{
    UINT64 *map = arm64ec_view->base;
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;
    size_t pos = idx / 64;
    size_t end_pos = end / 64;

    if (end_pos > pos)
    {
        map[pos++] |= maskbits( idx );
        while (pos < end_pos) map[pos++] = ~(UINT64)0;
        if (end & 63) map[pos] |= ~maskbits( end );
    }
    else map[pos] |= maskbits( idx ) & ~maskbits( end );
}


/***********************************************************************
 *           clear_arm64ec_range
 */
static void clear_arm64ec_range( const void *addr, size_t size )
{
    UINT64 *map = arm64ec_view->base;
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;
    size_t pos = idx / 64;
    size_t end_pos = end / 64;

    if (end_pos > pos)
    {
        map[pos++] &= ~maskbits( idx );
        while (pos < end_pos) map[pos++] = 0;
        if (end & 63) map[pos] &= maskbits( end );
    }
    else map[pos] &= ~maskbits( idx ) | maskbits( end );
}


/***********************************************************************
 *           compare_view
 *
 * View comparison function used for the rb tree.
 */
static int compare_view( const void *addr, const struct wine_rb_entry *entry )
{
    struct file_view *view = WINE_RB_ENTRY_VALUE( entry, struct file_view, entry );

    if (addr < view->base) return -1;
    if (addr > view->base) return 1;
    return 0;
}


/***********************************************************************
 *           get_prot_str
 */
static const char *get_prot_str( BYTE prot )
{
    static char buffer[6];
    buffer[0] = (prot & VPROT_COMMITTED) ? 'c' : '-';
    buffer[1] = (prot & VPROT_GUARD) ? 'g' : ((prot & VPROT_WRITEWATCH) ? 'H' : '-');
    buffer[2] = (prot & VPROT_READ) ? 'r' : '-';
    buffer[3] = (prot & VPROT_WRITECOPY) ? 'W' : ((prot & VPROT_WRITE) ? 'w' : '-');
    buffer[4] = (prot & VPROT_EXEC) ? 'x' : '-';
    buffer[5] = 0;
    return buffer;
}


/***********************************************************************
 *           get_unix_prot
 *
 * Convert page protections to protection for mmap/mprotect.
 */
static int get_unix_prot( BYTE vprot )
{
    int prot = 0;
    if ((vprot & VPROT_COMMITTED) && !(vprot & VPROT_GUARD))
    {
        if (vprot & VPROT_READ) prot |= PROT_READ;
        if (vprot & VPROT_WRITE) prot |= PROT_WRITE | PROT_READ;
        if (vprot & VPROT_WRITECOPY) prot |= PROT_WRITE | PROT_READ;
        if (vprot & VPROT_EXEC) prot |= PROT_EXEC | PROT_READ;
        if (vprot & (VPROT_WRITEWATCH | VPROT_CODEWATCH)) prot &= ~PROT_WRITE;
    }
    if (!prot) prot = PROT_NONE;
    return prot;
}


/***********************************************************************
 *           dump_view
 */
static void dump_view( struct file_view *view )
{
    UINT i, count;
    char *addr = view->base;
    BYTE prot = get_page_vprot( addr );

    TRACE( "View: %p - %p %s", addr, addr + view->size - 1, get_prot_str(view->protect) );
    if (view->protect & VPROT_SYSTEM)
        TRACE( " (builtin image)\n" );
    else if (view->protect & VPROT_FREE_PLACEHOLDER)
        TRACE( " (placeholder)\n" );
    else if (view->protect & SEC_IMAGE)
        TRACE( " (image)\n" );
    else if (view->protect & SEC_FILE)
        TRACE( " (file)\n" );
    else if (view->protect & (SEC_RESERVE | SEC_COMMIT))
        TRACE( " (anonymous)\n" );
    else
        TRACE( " (valloc)\n");

    for (count = i = 1; i < view->size >> page_shift; i++, count++)
    {
        BYTE next = get_page_vprot( addr + (count << page_shift) );
        if (next == prot) continue;
        TRACE( "      %p - %p %s\n",
                 addr, addr + (count << page_shift) - 1, get_prot_str(prot) );
        addr += (count << page_shift);
        prot = next;
        count = 0;
    }
    if (count)
        TRACE( "      %p - %p %s\n",
                 addr, addr + (count << page_shift) - 1, get_prot_str(prot) );

    if (TRACE_ON(mem_areas)) dump_mem_areas();
}


/***********************************************************************
 *           VIRTUAL_Dump
 */
#ifdef WINE_VM_DEBUG
static void VIRTUAL_Dump(void)
{
    sigset_t sigset;
    struct file_view *view;

    TRACE( "Dump of all virtual memory views:\n" );
    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    WINE_RB_FOR_EACH_ENTRY( view, &views_tree, struct file_view, entry )
    {
        dump_view( view );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
}
#endif


/***********************************************************************
 *           find_view
 *
 * Find the view containing a given address. virtual_mutex must be held by caller.
 *
 * PARAMS
 *      addr  [I] Address
 *
 * RETURNS
 *	View: Success
 *	NULL: Failure
 */
static struct file_view *find_view( const void *addr, size_t size )
{
    struct wine_rb_entry *ptr = views_tree.root;

    if ((const char *)addr + size < (const char *)addr) return NULL; /* overflow */

    while (ptr)
    {
        struct file_view *view = WINE_RB_ENTRY_VALUE( ptr, struct file_view, entry );

        if (view->base > addr) ptr = ptr->left;
        else if ((const char *)view->base + view->size <= (const char *)addr) ptr = ptr->right;
        else if ((const char *)view->base + view->size < (const char *)addr + size) break;  /* size too large */
        else return view;
    }
    return NULL;
}


/* The processes of single-process mode share the addresses, so that the search for free ones, the
 * faults and all that works by address goes by every view. What a program asks for reaches only the
 * views of its process and, unless it would take their contents away, those that all share; where
 * another process has a view, there is nothing for it, but an allocation there conflicts. */

/***********************************************************************
 *           is_own_view
 *
 * Whether the current process made a view.
 */
static inline BOOL is_own_view( const struct file_view *view )
{
    return view->owner == get_process()->unix_process.slot;
}


/***********************************************************************
 *           is_visible_view
 */
static inline BOOL is_visible_view( const struct file_view *view )
{
    return !view->owner || is_own_view( view );
}


/***********************************************************************
 *           find_own_view
 *
 * Find a view as find_view does, for a request of the current process that takes the view or its
 * contents away.
 */
static struct file_view *find_own_view( const void *addr, size_t size )
{
    struct file_view *view = find_view( addr, size );

    return view && is_own_view( view ) ? view : NULL;
}


/***********************************************************************
 *           find_visible_view
 *
 * Find a view as find_view does, for any other request of the current process.
 */
static struct file_view *find_visible_view( const void *addr, size_t size )
{
    struct file_view *view = find_view( addr, size );

    return view && is_visible_view( view ) ? view : NULL;
}


/***********************************************************************
 *           is_visible_range
 *
 * Whether every address of a range lies in a view that the current process sees.
 * virtual_mutex must be held by caller.
 */
static BOOL is_visible_range( const char *addr, size_t size )
{
    const char *end = addr + size;
    struct file_view *view;

    for ( ; addr < end; addr = (const char *)view->base + view->size)
        if (!(view = find_visible_view( addr, 0 ))) return FALSE;
    return TRUE;
}


/***********************************************************************
 *           is_write_watch_range
 */
static inline BOOL is_write_watch_range( const void *addr, size_t size )
{
    struct file_view *view = find_view( addr, size );
    return view && (view->protect & VPROT_WRITEWATCH);
}


/***********************************************************************
 *           is_code_watch_range
 */
static inline BOOL is_code_watch_range( const void *addr, size_t size )
{
    struct file_view *view = find_view( addr, size );
    /* a write past the end of a mapped file faults again however often it runs */
    if (!view || (view->protect & (SEC_FILE | SEC_IMAGE)) == SEC_FILE) return FALSE;
    return (view->protect & VPROT_CODEWATCHED) != 0;
}


/***********************************************************************
 *           find_view_range
 *
 * Find the first view overlapping at least part of the specified range.
 * virtual_mutex must be held by caller.
 */
static struct file_view *find_view_range( const void *addr, size_t size )
{
    struct wine_rb_entry *ptr = views_tree.root;

    while (ptr)
    {
        struct file_view *view = WINE_RB_ENTRY_VALUE( ptr, struct file_view, entry );

        if ((const char *)view->base >= (const char *)addr + size) ptr = ptr->left;
        else if ((const char *)view->base + view->size <= (const char *)addr) ptr = ptr->right;
        else return view;
    }
    return NULL;
}


/***********************************************************************
 *           find_view_inside_range
 *
 * Find first (resp. last, if top_down) view inside a range.
 * virtual_mutex must be held by caller.
 */
static struct wine_rb_entry *find_view_inside_range( void **base_ptr, void **end_ptr, int top_down )
{
    struct wine_rb_entry *first = NULL, *ptr = views_tree.root;
    void *base = *base_ptr, *end = *end_ptr;

    /* find the first (resp. last) view inside the range */
    while (ptr)
    {
        struct file_view *view = WINE_RB_ENTRY_VALUE( ptr, struct file_view, entry );
        if ((char *)view->base + view->size >= (char *)end)
        {
            end = min( end, view->base );
            ptr = ptr->left;
        }
        else if (view->base <= base)
        {
            base = max( (char *)base, (char *)view->base + view->size );
            ptr = ptr->right;
        }
        else
        {
            first = ptr;
            ptr = top_down ? ptr->right : ptr->left;
        }
    }

    *base_ptr = base;
    *end_ptr = end;
    return first;
}


/***********************************************************************
 *           try_map_free_area
 *
 * Try mmaping some expected free memory region, eventually stepping and
 * retrying inside it, and return where it actually succeeded, or NULL.
 */
static void* try_map_free_area( void *base, void *end, ptrdiff_t step,
                                void *start, size_t size, int unix_prot )
{
    while (start && base <= start && (char*)start + size <= (char*)end)
    {
        if (anon_mmap_tryfixed( start, size, unix_prot, 0 ) != MAP_FAILED) return start;
        TRACE( "Found free area is already mapped, start %p.\n", start );
        if (errno != EEXIST)
        {
            ERR( "mmap() error %s, range %p-%p, unix_prot %#x.\n",
                 strerror(errno), start, (char *)start + size, unix_prot );
            return NULL;
        }
        if ((step > 0 && (char *)end - (char *)start < step) ||
            (step < 0 && (char *)start - (char *)base < -step) ||
            step == 0)
            break;
        start = (char *)start + step;
    }

    return NULL;
}


/***********************************************************************
 *           map_free_area
 *
 * Find a free area between views inside the specified range and map it.
 * virtual_mutex must be held by caller.
 */
static void *map_free_area( void *base, void *end, size_t size, int top_down, int unix_prot, size_t align_mask )
{
    struct wine_rb_entry *first = find_view_inside_range( &base, &end, top_down );
    ptrdiff_t step = top_down ? -(align_mask + 1) : (align_mask + 1);
    void *start;

    if (top_down)
    {
        start = ROUND_ADDR( (char *)end - size, align_mask );
        if (start >= end || start < base) return NULL;

        while (first)
        {
            struct file_view *view = WINE_RB_ENTRY_VALUE( first, struct file_view, entry );
            if ((start = try_map_free_area( max( (char *)base, (char *)view->base + view->size ),
                                            (char *)start + size, step, start, size, unix_prot ))) break;
            start = ROUND_ADDR( (char *)view->base - size, align_mask );
            /* stop if remaining space is not large enough */
            if (!start || start >= end || start < base) return NULL;
            first = rb_prev( first );
        }
    }
    else
    {
        start = ROUND_ADDR( (char *)base + align_mask, align_mask );
        if (!start || start >= end || (char *)end - (char *)start < size) return NULL;

        while (first)
        {
            struct file_view *view = WINE_RB_ENTRY_VALUE( first, struct file_view, entry );
            if ((start = try_map_free_area( start, min( end, view->base ), step,
                                            start, size, unix_prot ))) break;
            start = ROUND_ADDR( (char *)view->base + view->size + align_mask, align_mask );
            /* stop if remaining space is not large enough */
            if (!start || start >= end || (char *)end - (char *)start < size) return NULL;
            first = rb_next( first );
        }
    }

    if (!first)
        start = try_map_free_area( base, end, step, start, size, unix_prot );

    if (!start)
        ERR( "couldn't map free area in range %p-%p, size %p\n", base, end, (void *)size );

    return start;
}

#ifndef _WIN64

/***********************************************************************
 *           free_reserved_memory
 *
 * Free reserved areas within a given range.
 */
static void free_reserved_memory( void *start, void *end )
{
    unsigned int area;

    assert( !((UINT_PTR)start & granularity_mask) );
    assert( !((UINT_PTR)end & granularity_mask) );

    for (area = find_mem_area( start ); start < end; start = mem_area_base( ++area ))
    {
        if (mem_area_state( area ) == AREA_RESERVED)
        {
            size_t size = (char *)min( end, mem_area_end( area )) - (char *)start;
            munmap( start, size );
            set_mem_area_state( start, size, AREA_FREE );
            area = find_mem_area( start );  /* area offsets have changed */
        }
    }
}


/***********************************************************************
 *           virtual_release_address_space
 *
 * Release some address space once we have loaded and initialized the app.
 */
static void virtual_release_address_space(void)
{
    free_reserved_memory( (char *)0x20000000, (char *)0x7f000000 );
}

#endif  /* _WIN64 */


/***********************************************************************
 * The JIT code pool of Paneport's host.
 *
 * On iOS an app cannot make memory executable. A debugger prepares a fixed set of regions
 * before the session starts, and the host maps each of them twice: readable and executable at
 * one address, the executable view, and readable and writable at another, the alias. The
 * current protection of a mapping never allows both writing and execution, and neither view
 * can be given the other's permission. The system refuses to replace, unmap or remap any page
 * of a prepared region, so nothing here ever does: a page of the pool changes only its
 * protection, in place, and only within the maximum protection that its view has. The host
 * lists the regions through the bridge's get_jit_pool, and the allocator below hands their
 * memory out: to the translator, whose requests for ARM64EC code map_jit_view serves from it,
 * and to the images of the native machine (ARM64, ARM64EC, ARM64X), for which the last
 * regions, the image regions, are kept: the ones whose view still has the maximum protection
 * that the debugger gave it, which is how the host marks them and which the memory manager
 * reads once, when it takes the pool over. Code is written here only, and only through the
 * alias.
 *
 * A view of generated code lies at the execute address and carries VPROT_JIT. Its protections
 * are bookkeeping only: nothing here changes the protection of its pages. Whoever writes code
 * asks __wine_jit_get_write_address for the alias of a range and writes there.
 *
 * An image of the native machine gets its whole span from one image region, at the execute
 * address, because its code reaches its data at fixed distances, and carries VPROT_POOL_IMAGE.
 * Spans are taken from the end of the last image region downwards, and from the end of the one
 * before it once that is full. The host leaves the maximum protection of these regions' views as
 * the debugger gave it, so that pages of data can be made writable where they lie. The host
 * pages of the image's native code stay as they are, readable and executable, and the loader
 * writes them through the alias; their maximum protection is lowered to read and execute.
 * Every other host page of the span, the header included, is data: it is made readable and
 * writable at most, in place, with its maximum protection lowered to match, so that it is
 * never executable again, and it is protected as the memory of any image from then on. The
 * alias of such a page stays as the host mapped it: the page is cleared through it each time
 * it is typed, and nothing else writes through it. The span stays with its file when the image
 * is unmapped, as a slot that the same file takes again when it is mapped again, its pages of
 * data inaccessible until then.
 *
 * With a pool, nothing outside it is given PROT_EXEC: the code of the guest's own images and
 * the memory that it allocates as executable is read by the translator, never run.
 *
 * Every call that changes the protection of pool memory is counted, and one that the system
 * refuses is counted again and goes to the host's log, since the memory manager's own messages
 * go to a descriptor that the host never reads. A refusal to make a page of data readable and
 * writable fails the load of the image. A refusal to lower a maximum protection is logged and
 * the load goes on, because the current protection is what keeps a page from being writable and
 * executable at once. A fault handler counts such a call and never logs it.
 *
 * Code that was written through the alias is invalidated in the instruction cache by
 * NtFlushInstructionCache, on its execute addresses, which is where FEX flushes it and where the
 * loader flushes the native code of an image (jit_pool_flush_icache).
 *
 * The pool is cut into granules of the allocation granularity, each with a state byte. A freed
 * range keeps its contents until it is handed out again, and is cleared through the alias
 * then, so memory that was never used stays untouched. virtual_mutex guards the state bytes.
 *
 * Each process of single-process mode has a translator of its own. It sizes its buffers once, at
 * its start, by what unixcall_jit_get_code_limit reports, and it ends its process when the pool
 * refuses a buffer. So the pool keeps room for the generated code of each process, from before its
 * first thread runs until the server has reported its end: the process's budget, which is also
 * what is reported to it. A budget is no limit. A process gets more as long as there is memory that
 * is kept for nobody, and a process that is alone can use the whole part for generated code. The
 * pool refuses a request only when nothing is left but the room of the others.
 *
 * That room is four ranges and not a number of bytes, because a buffer lies in one piece. If the
 * processes took their buffers in turn from what is free, there would be holes between them that
 * are too small for the next one, whatever they add up to. FEX, the translator, has a largest
 * buffer: the largest power of two up to 32 MiB of which three fit in the limit beside 4 MiB, but
 * at least 1 MiB. It counts on three of them at once: the newest, the full one before it, and an
 * older one that a thread keeps until it compiles something again. Its first buffer has 16 MiB, or
 * the size of the largest if that is less. So three ranges hold a largest buffer each, and the
 * small one takes the dispatcher and whatever else is not a buffer.
 */

#define JIT_POOL_MAX_REGIONS   16
#define JIT_POOL_GRANULE_SHIFT 16
#define JIT_POOL_GRANULE_SIZE  ((size_t)1 << JIT_POOL_GRANULE_SHIFT)

#define JIT_GRANULE_USED   0x01  /* part of a view, or of an image's slot */
#define JIT_GRANULE_DIRTY  0x02  /* was part of a view before: cleared when handed out again */
#define JIT_GRANULE_IMAGE  0x04  /* part of an image's slot, which keeps it */
#define JIT_GRANULE_KEPT   0x08  /* part of a range that is kept for one process's generated code */

/* what an image made of a page of the pool, for good */
#define POOL_PAGE_NONE  0  /* nothing yet: read and execute, with the debugger's maximum */
#define POOL_PAGE_DATA  1  /* data: read and write at most, never executable again */
#define POOL_PAGE_CODE  2  /* native code: read and execute at most, written through the alias */

/* the calls that change the protection of pool memory, for the counters and the log */
#define JIT_POOL_CALL_CURRENT  1  /* a page of data: the current protection, to read and write */
#define JIT_POOL_CALL_MAX_DATA 2  /* a page of data: the maximum protection, to read and write */
#define JIT_POOL_CALL_MAX_CODE 3  /* a page of code: the maximum protection, to read and execute */
#define JIT_POOL_CALL_RELEASE  4  /* a page of data of an image that went away: inaccessible */
#define JIT_POOL_CALL_PROTECT  5  /* a page of data: what Windows code asked for */

struct jit_pool_region
{
    char   *exec;        /* first granule of the executable view */
    char   *write;       /* the same memory in the writable alias */
    size_t  granules;    /* number of granules */
    BYTE   *state;       /* JIT_GRANULE_ flags of each granule */
    BYTE   *image_kind;  /* for each Windows page, what an image made of it: POOL_PAGE_ */
};

/* the span of an image in the pool, which stays with the image's file */
struct jit_image_slot
{
    dev_t   dev;        /* the file, as fstat names it */
    ino_t   ino;
    off_t   file_size;
    time_t  mtime;
    char   *base;       /* execute address of the span */
    size_t  size;       /* size of the image's view */
    size_t  code_size;  /* size of the host pages that hold its native code */
    BOOL    used;       /* whether a view has it now */
    unsigned int owner; /* and the process of the view then */
};

/* The sizes of the ranges that are kept for a process: the small one, and each of the three for
 * buffers. The sum of the four is the budget, and the second size is FEX's largest buffer for it. */
static const struct { size_t small, buffer; } code_class_sizes[] =
{
    [CODE_CLASS_LARGE]  = { 4 << 20, 32 << 20 },
    [CODE_CLASS_MEDIUM] = { 4 << 20, 16 << 20 },
    [CODE_CLASS_SMALL]  = { 4 << 20,  4 << 20 },
    [CODE_CLASS_TINY]   = { 1 << 20,  1 << 20 },
};

static struct jit_pool_region jit_pool[JIT_POOL_MAX_REGIONS];
static unsigned int jit_pool_count;          /* number of regions; 0 without a pool */
static unsigned int jit_pool_code_regions;   /* the first regions, which serve generated code;
                                              * the rest, the image regions, is kept for the images */
static unsigned int jit_pool_image_regions;  /* the number of the image regions: 0 for a pool of one
                                              * region, which serves generated code only */
static struct jit_image_slot *jit_image_slots;
static unsigned int jit_image_slot_count;
static unsigned int jit_image_slot_capacity;
static struct wine_jit_pool_stats jit_pool_stats;

/* The flushes of the instruction cache that NtFlushInstructionCache made, and the bytes that
 * they covered. Any thread may flush at any time without a lock, so they are atomic. */
static LONGLONG jit_pool_icache_flushes;
static LONGLONG jit_pool_icache_flush_bytes;


/***********************************************************************
 *           jit_pool_view_keeps_maximum
 *
 * Whether the maximum protection of the executable view of a region still allows writing, as
 * the debugger gave it. The host leaves it so on the views of the image regions and lowers it
 * on every other view, so this is how the memory manager learns which regions are for images.
 * Mach says what the maximum protection of a mapping is. Elsewhere a mapping has none, and the
 * last region is the only image region.
 */
static BOOL jit_pool_view_keeps_maximum( const void *exec, BOOL last )
{
#ifdef __APPLE__
    vm_address_t address = (vm_address_t)exec;
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t info_count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;

    (void)last;
    if (vm_region_64( mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                      (vm_region_info_t)&info, &info_count, &object ) || address > (vm_address_t)exec)
        return FALSE;
    return (info.max_protection & VM_PROT_WRITE) != 0;
#else
    (void)exec;
    return last;
#endif
}


/***********************************************************************
 *           virtual_set_jit_pool
 *
 * Take over the regions of the host's JIT code pool, once, before the session's first process
 * starts. Returns FALSE when a region cannot be used; the session must not start then.
 *
 * The image regions are the last ones whose view keeps its maximum protection, counted from the
 * last region and up to the first that does not, so that a region of generated code whose
 * maximum the host failed to lower changes nothing, unless it lies right before the image
 * regions: it is counted as one more image region then, and the pool is refused when no region
 * of generated code is left. A pool of more than one region needs at least one region of each
 * kind, and a pool of one serves generated code only.
 */
BOOL virtual_set_jit_pool( const struct wine_jit_pool_region *regions, unsigned int count )
{
    unsigned int i, images = 0;

    if (jit_pool_count || count > JIT_POOL_MAX_REGIONS) return FALSE;
    if (count > 1)
    {
        while (images < count && jit_pool_view_keeps_maximum( regions[count - 1 - images].exec, !images ))
            images++;
        if (!images || images == count)
        {
            paneport_pool_log( TRUE, "jit pool: %u regions, %u for images, and a pool of more than one region "
                               "needs regions of both kinds", count, images );
            return FALSE;
        }
    }
    for (i = 0; i < count; i++)
    {
        /* granules start on multiples of the allocation granularity of the execute address */
        UINT_PTR start = ((UINT_PTR)regions[i].exec + JIT_POOL_GRANULE_SIZE - 1) & ~(JIT_POOL_GRANULE_SIZE - 1);
        UINT_PTR end = ((UINT_PTR)regions[i].exec + regions[i].size) & ~(JIT_POOL_GRANULE_SIZE - 1);
        void *state, *image_kind;

        if (!regions[i].exec || !regions[i].write || end <= start) return FALSE;
        if (end > (UINT_PTR)user_space_limit) return FALSE;
        jit_pool[i].granules = (end - start) >> JIT_POOL_GRANULE_SHIFT;
        state = mmap( NULL, jit_pool[i].granules, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0 );
        if (state == MAP_FAILED) return FALSE;
        image_kind = mmap( NULL, (end - start) >> page_shift, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0 );
        if (image_kind == MAP_FAILED) return FALSE;
        jit_pool[i].state = state;
        jit_pool[i].image_kind = image_kind;
        jit_pool[i].exec  = (char *)start;
        jit_pool[i].write = (char *)regions[i].write + (start - (UINT_PTR)regions[i].exec);
        jit_pool_stats.pool_bytes += end - start;
    }
    /* the first regions serve generated code, and the image regions that follow serve images */
    jit_pool_image_regions = images;
    jit_pool_code_regions = count - images;
    for (i = 0; i < jit_pool_code_regions; i++)
        jit_pool_stats.code_limit += jit_pool[i].granules << JIT_POOL_GRANULE_SHIFT;
    jit_pool_stats.regions = count;
    jit_pool_stats.image_regions = images;
    init_virtual_mutex();
    jit_pool_count = count;
    return TRUE;
}


/***********************************************************************
 *           virtual_get_jit_pool_stats
 *
 * Copy the pool's counters, without a lock: the caller may run where virtual_mutex must not be
 * taken, and the numbers are diagnostics.
 */
void virtual_get_jit_pool_stats( struct wine_jit_pool_stats *stats )
{
    *stats = jit_pool_stats;
    stats->icache_flushes = ReadNoFence64( &jit_pool_icache_flushes );
    stats->icache_flush_bytes = ReadNoFence64( &jit_pool_icache_flush_bytes );
}


/* the calls that change the protection of pool memory, as the host's log names them */
static const char *const jit_pool_call_texts[] =
{
    "a call on the pool",
    "vm_protect to read and write",
    "vm_protect of the maximum to read and write",
    "vm_protect of the maximum to read and execute",
    "vm_protect to inaccessible",
    "vm_protect for Windows code",
};

/* and as the end of a fatal error's text names them, which must stay short */
static const char *const jit_pool_call_names[] = { "?", "cur-rw", "max-rw", "max-rx", "none", "prot" };

/* what the error of such a call is: the system's code of Mach, or errno */
#ifdef __APPLE__
#define JIT_POOL_ERROR_NAME "kern"
#else
#define JIT_POOL_ERROR_NAME "errno"
#endif


/***********************************************************************
 *           virtual_get_jit_pool_failure
 *
 * Write a short text that names the newest call on pool memory that the system refused, or an
 * empty one when it refused none. It goes to the end of the text of a fatal error: the host's
 * crash record keeps the end of the last line that was logged at error level, and the pool's
 * own lines come before the loader's. Without a lock, as the counters are copied.
 */
void virtual_get_jit_pool_failure( char *buffer, size_t size )
{
    ULONG64 call = jit_pool_stats.last_failure_call;

    buffer[0] = 0;
    if (!jit_pool_stats.vm_failures) return;
    if (call >= ARRAY_SIZE(jit_pool_call_names)) call = 0;
    snprintf( buffer, size, "; pool %s " JIT_POOL_ERROR_NAME " %u", jit_pool_call_names[call],
              (unsigned int)jit_pool_stats.last_failure_code );
}


/***********************************************************************
 *           jit_pool_protect
 *
 * Change the protection of a range of pool memory in place, which is all that the system lets
 * anyone do to it: the current protection has to stay within the maximum, and the maximum can
 * only be lowered. Mach's vm_protect sets either. Elsewhere the memory is ordinary: mprotect
 * sets the current protection, and no maximum is lower than what mprotect can set.
 *
 * Counts the call and, when the system refuses it, the failure, with the call and its error.
 * Returns 0, or that error: a kern_return_t, or an errno. It never logs, since a fault handler
 * gets here through mprotect_exec; the callers that cannot be in one pass a failure to
 * jit_pool_report.
 */
static int jit_pool_protect( int call, void *addr, size_t size, int prot, BOOL maximum )
{
    int ret = 0;

#ifdef __APPLE__
    vm_prot_t vm_prot = VM_PROT_NONE;

    if (prot & PROT_READ) vm_prot |= VM_PROT_READ;
    if (prot & PROT_WRITE) vm_prot |= VM_PROT_WRITE;
    if (prot & PROT_EXEC) vm_prot |= VM_PROT_EXECUTE;
    ret = vm_protect( mach_task_self(), (vm_address_t)addr, size, maximum, vm_prot );
#else
    if (maximum) return 0;
    if (mprotect( addr, size, prot )) ret = errno;
#endif
    jit_pool_stats.vm_calls++;
    if (ret)
    {
        jit_pool_stats.vm_failures++;
        jit_pool_stats.last_failure_call = call;
        jit_pool_stats.last_failure_code = ret;
    }
    return ret;
}


/***********************************************************************
 *           jit_pool_report
 *
 * Hand a call on pool memory that the system refused to the host's log, since the memory
 * manager's own messages go to a descriptor that the host never reads: as an error when the
 * call fails the load or the request, and as a warning when the session goes on. Never in a
 * signal handler. Leaves errno as it was.
 */
static void jit_pool_report( BOOL error, int call, const void *addr, size_t size, int code )
{
    if ((unsigned int)call >= ARRAY_SIZE(jit_pool_call_texts)) call = 0;
    paneport_pool_log( error, "jit pool: %s failed at %p+%#lx (" JIT_POOL_ERROR_NAME " %d)",
                       jit_pool_call_texts[call], addr, (unsigned long)size, code );
}


/***********************************************************************
 *           jit_pool_errno
 *
 * The errno that mprotect would have given for an error of jit_pool_protect: the memory
 * manager's callers know nothing else.
 */
static int jit_pool_errno( int code )
{
#ifdef __APPLE__
    return code == KERN_PROTECTION_FAILURE ? EACCES : ENOMEM;
#else
    return code;
#endif
}


/***********************************************************************
 *           jit_pool_page_kind
 *
 * What an image made of the Windows page at an address of a region, for good: POOL_PAGE_.
 */
static inline BYTE jit_pool_page_kind( const struct jit_pool_region *region, const void *addr )
{
    return region->image_kind[((const char *)addr - region->exec) >> page_shift];
}


/***********************************************************************
 *           find_jit_pool_region
 *
 * Find the region whose executable view holds a range, or NULL.
 */
static struct jit_pool_region *find_jit_pool_region( const void *addr, size_t size )
{
    unsigned int i;

    for (i = 0; i < jit_pool_count; i++)
    {
        size_t region_size = jit_pool[i].granules << JIT_POOL_GRANULE_SHIFT;

        if ((const char *)addr < jit_pool[i].exec) continue;
        if ((size_t)((const char *)addr - jit_pool[i].exec) >= region_size) continue;
        if (size > region_size - ((const char *)addr - jit_pool[i].exec)) return NULL;
        return &jit_pool[i];
    }
    return NULL;
}


/***********************************************************************
 *           is_jit_pool_address
 */
static inline BOOL is_jit_pool_address( const void *addr )
{
    return jit_pool_count && find_jit_pool_region( addr, 0 );
}


/***********************************************************************
 *           jit_pool_write_address
 *
 * The address of a range of the pool in the writable alias, or NULL when the range is not
 * inside one region.
 */
static void *jit_pool_write_address( const void *addr, size_t size )
{
    struct jit_pool_region *region = find_jit_pool_region( addr, size );

    if (!region) return NULL;
    return region->write + ((const char *)addr - region->exec);
}


#if defined(__APPLE__) && defined(__aarch64__)

/***********************************************************************
 *           jit_pool_exec_address
 *
 * The execute address of an address that lies in either view of a pool region, the executable
 * view or the writable alias, and the region, or NULL when it lies in neither. *room is how
 * many bytes of the region's views follow the address, so that the caller keeps inside them.
 * It is the inverse of jit_pool_write_address, and takes no lock: the regions never change
 * once the pool is taken over, and the caller may be any thread.
 */
static char *jit_pool_exec_address( const char *addr, struct jit_pool_region **region, size_t *room )
{
    unsigned int i;

    for (i = 0; i < jit_pool_count; i++)
    {
        struct jit_pool_region *r = &jit_pool[i];
        size_t region_size = r->granules << JIT_POOL_GRANULE_SHIFT;

        if (addr >= r->exec && (size_t)(addr - r->exec) < region_size)
        {
            *region = r;
            *room = region_size - (addr - r->exec);
            return (char *)addr;
        }
        if (addr >= r->write && (size_t)(addr - r->write) < region_size)
        {
            *region = r;
            *room = region_size - (addr - r->write);
            return r->exec + (addr - r->write);
        }
    }
    return NULL;
}


/***********************************************************************
 *           jit_pool_flush_icache
 *
 * Invalidate the instruction cache for the code that a range holds in the JIT code pool, on
 * the execute addresses: a range given in the writable alias is moved to the executable view
 * first, since the cache is invalidated by the address that runs the code. Returns how many
 * bytes it invalidated it for, which is less than the range when the range leaves the pool.
 *
 * It must never fault, since Windows code chooses the range. So it touches only memory that the
 * pool maps, and that is readable at every moment: the views of a region are mapped whole when
 * the host hands them over, the executable view stays readable and the alias is only translated, never read,
 * and the one thing that makes pool memory unreadable is the release of an image's data pages,
 * which are POOL_PAGE_DATA and are skipped, as they never hold code. The kind of a page changes
 * only from none to data or code, and a page of data is made readable and writable before it
 * is typed, so a lock-free read of the kind is safe. The regions that serve generated code have
 * no pages of data.
 */
static size_t jit_pool_flush_icache( const char *addr, size_t size )
{
    size_t flushed = 0;

    while (size)
    {
        struct jit_pool_region *region = NULL;
        size_t room = 0, len;
        char *exec = jit_pool_exec_address( addr, &region, &room );

        if (!exec) break;
        len = min( size, room );
        if ((unsigned int)(region - jit_pool) < jit_pool_code_regions)
        {
            sys_icache_invalidate( exec, len );
            flushed += len;
        }
        else
        {
            /* an image region: the host pages of data are left out, the rest is flushed in runs */
            char *end = exec + len, *run = NULL, *page;

            for (page = ROUND_ADDR( exec, host_page_mask ); page < end; page += host_page_size)
            {
                BOOL data = __atomic_load_n( &region->image_kind[(page - region->exec) >> page_shift],
                                             __ATOMIC_RELAXED ) == POOL_PAGE_DATA;

                if (data && run)
                {
                    sys_icache_invalidate( run, page - run );
                    flushed += page - run;
                    run = NULL;
                }
                else if (!data && !run) run = page < exec ? exec : page;
            }
            if (run)
            {
                sys_icache_invalidate( run, end - run );
                flushed += end - run;
            }
        }
        addr += len;
        size -= len;
    }
    return flushed;
}


/***********************************************************************
 *           flush_icache_views
 *
 * Invalidate the instruction cache for a range of a process that has no JIT code pool, where
 * the code that runs lies in ordinary views: the pages of the range that belong to a view and
 * are committed, readable and executable, which is the only memory that is both mapped and
 * known to be readable, so that the call cannot fault. Returns how many bytes it invalidated
 * it for. The views are read under virtual_mutex, which stays held across the invalidation, so
 * that no other thread frees a page of the range meanwhile.
 */
static size_t flush_icache_views( const char *addr, size_t size )
{
    const int run_prot = PROT_READ | PROT_EXEC;
    const char *limit = addr + size;
    char *page = ROUND_ADDR( addr, host_page_mask ), *end, *run = NULL;
    size_t flushed = 0;
    sigset_t sigset;

    if (size > (size_t)user_space_limit || addr > (const char *)user_space_limit - size) return 0;
    end = ROUND_ADDR( limit + host_page_mask, host_page_mask );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    for ( ; page < end; page += host_page_size)
    {
        BOOL code = find_view( page, 0 ) && (get_unix_prot( get_host_page_vprot( page )) & run_prot) == run_prot;

        if (!code && run)
        {
            sys_icache_invalidate( run, page - run );
            flushed += page - run;
            run = NULL;
        }
        else if (code && !run) run = page < addr ? (char *)addr : page;
    }
    if (run)
    {
        sys_icache_invalidate( run, limit - run );
        flushed += limit - run;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return flushed;
}


/***********************************************************************
 *           virtual_flush_icache
 *
 * Invalidate the instruction cache for the code in a range of the current process, on the
 * addresses that run it, and return how many bytes it did that for. With a JIT code pool, no
 * code runs outside the pool (the fork gives no other memory execute permission), so only the
 * pool is looked at, and without a lock: FEX calls this for every block it compiles. Without a
 * pool, the committed executable views are, under the lock.
 */
static size_t virtual_flush_icache( const void *addr, size_t size )
{
    if (jit_pool_count) return jit_pool_flush_icache( addr, size );
    return flush_icache_views( addr, size );
}

#endif /* __APPLE__ && __aarch64__ */


/***********************************************************************
 *           find_free_granules
 *
 * Find count granules in a row between first and end of a region, none of them with a flag of
 * busy. Returns the first one, or end when there are none. virtual_mutex must be held by caller.
 */
static size_t find_free_granules( const struct jit_pool_region *region, size_t first, size_t end,
                                  size_t count, size_t align_mask, BYTE busy )
{
    size_t i, j;

    for (i = first; i + count <= end; i++)
    {
        if ((UINT_PTR)(region->exec + (i << JIT_POOL_GRANULE_SHIFT)) & align_mask) continue;
        for (j = 0; j < count; j++) if (region->state[i + j] & busy) break;
        if (j == count) return i;
        i += j;
    }
    return end;
}


/***********************************************************************
 *           mark_code_ranges
 *
 * Set or clear the mark of the ranges that are kept for a process.
 * virtual_mutex must be held by caller.
 */
static void mark_code_ranges( const struct ntdll_process *process, BOOL kept )
{
    const struct code_range *range;
    struct jit_pool_region *region;
    size_t i, first;

    for (range = process->code_ranges; range < process->code_ranges + CODE_RANGES; range++)
    {
        if (!range->base) continue;
        region = find_jit_pool_region( range->base, range->size );
        first = (range->base - region->exec) >> JIT_POOL_GRANULE_SHIFT;
        for (i = first; i < first + (range->size >> JIT_POOL_GRANULE_SHIFT); i++)
        {
            if (kept) region->state[i] |= JIT_GRANULE_KEPT;
            else region->state[i] &= ~JIT_GRANULE_KEPT;
        }
    }
}


/***********************************************************************
 *           drop_code_ranges
 *
 * Give back the room that is kept for a process. What it uses of it stays in use.
 * virtual_mutex must be held by caller.
 */
static void drop_code_ranges( struct ntdll_process *process )
{
    mark_code_ranges( process, FALSE );
    memset( process->code_ranges, 0, sizeof(process->code_ranges) );
}


/***********************************************************************
 *           keep_code_ranges
 *
 * Find the ranges for a process that has none, in memory that is neither used nor kept, and keep
 * them. Returns FALSE when one of them has no place. virtual_mutex must be held by caller.
 */
static BOOL keep_code_ranges( struct ntdll_process *process, size_t small, size_t buffer )
{
    struct jit_pool_region *region, *end = jit_pool + jit_pool_code_regions;
    unsigned int i, last;
    size_t size, pos;

    /* The small range goes first, so that the last buffer's is followed by memory that is kept for
     * nobody. If that leaves the buffers no place, it goes last: its size divides theirs, so this
     * order finds a place for all four whenever there is one. */
    for (last = 0; last < 2; last++)
    {
        for (i = 0; i < CODE_RANGES; i++)
        {
            struct code_range *range = &process->code_ranges[(i + last) % CODE_RANGES];

            size = range == process->code_ranges ? small : buffer;
            for (region = jit_pool; region < end; region++)
            {
                pos = find_free_granules( region, 0, region->granules, size >> JIT_POOL_GRANULE_SHIFT, 0,
                                          JIT_GRANULE_USED | JIT_GRANULE_KEPT );
                if (pos != region->granules) break;
            }
            if (region == end) break;
            range->base = region->exec + (pos << JIT_POOL_GRANULE_SHIFT);
            range->size = size;
            mark_code_ranges( process, TRUE );
        }
        if (i == CODE_RANGES) return TRUE;
        drop_code_ranges( process );
    }
    return FALSE;
}


/***********************************************************************
 *           take_code_granules
 *
 * Hand out free granules for the generated code of a process, and return their execute address.
 * They read as zeroes. virtual_mutex must be held by caller.
 */
static void *take_code_granules( const struct ntdll_process *process, struct jit_pool_region *region,
                                 size_t first, size_t count )
{
    char *ptr = region->exec + (first << JIT_POOL_GRANULE_SHIFT);
    size_t i;

    if (mem_area_state( find_mem_area( ptr )) != AREA_FREE)
    {
        ERR( "the JIT code pool at %p lies in an area that Wine reserved\n", ptr );
        return NULL;
    }
    for (i = first; i < first + count; i++)
    {
        if (region->state[i] & JIT_GRANULE_DIRTY)
            memset( region->write + (i << JIT_POOL_GRANULE_SHIFT), 0, JIT_POOL_GRANULE_SIZE );
        region->state[i] |= JIT_GRANULE_USED | JIT_GRANULE_DIRTY;
    }
    jit_pool_stats.allocations++;
    jit_pool_stats.code_bytes += count << JIT_POOL_GRANULE_SHIFT;
    if (jit_pool_stats.code_bytes > jit_pool_stats.code_peak_bytes)
        jit_pool_stats.code_peak_bytes = jit_pool_stats.code_bytes;
    owner_stats[process->unix_process.slot].code_bytes += count << JIT_POOL_GRANULE_SHIFT;
    return ptr;
}


/***********************************************************************
 *           jit_pool_alloc
 *
 * Take a range out of the regions that serve generated code, and return its execute address,
 * or NULL when no region has room but what is kept for other processes. The range reads as zeroes.
 * virtual_mutex must be held by caller.
 */
static void *jit_pool_alloc( const struct ntdll_process *process, size_t size, size_t align_mask )
{
    size_t first, end, pos, count = (size + JIT_POOL_GRANULE_SIZE - 1) >> JIT_POOL_GRANULE_SHIFT;
    const BOOL largest = size >= process->code_ranges[1].size;
    struct jit_pool_region *region;
    unsigned int i, pass, r;
    void *ptr;

    if (!count) return NULL;
    if (process->code_ended) goto refused;

    /* The process's own room first, so that the rest stays free for others. A largest buffer takes
     * the first range that is free. Anything smaller goes to the small range if it fits there, and
     * else to the last of the others, whose rest may form a larger range with the memory behind it. */
    for (i = 0; i < CODE_RANGES; i++)
    {
        const struct code_range *range = &process->code_ranges[(largest ? i + 1 : CODE_RANGES - i) % CODE_RANGES];

        if (!range->base || size > range->size) continue;
        region = find_jit_pool_region( range->base, range->size );
        first = (range->base - region->exec) >> JIT_POOL_GRANULE_SHIFT;
        end = first + (range->size >> JIT_POOL_GRANULE_SHIFT);
        pos = find_free_granules( region, first, end, count, align_mask, JIT_GRANULE_USED );
        if (pos != end && (ptr = take_code_granules( process, region, pos, count ))) return ptr;
    }

    /* then what is kept for nobody: memory that was never handed out first, so that reuse does not
     * touch more pages, and any other after it. At last a range that also has some of its own. */
    for (pass = 0; pass < 3; pass++)
    {
        BYTE busy = JIT_GRANULE_USED | JIT_GRANULE_KEPT | (pass ? 0 : JIT_GRANULE_DIRTY);

        if (pass == 2) mark_code_ranges( process, FALSE );
        for (r = 0, ptr = NULL; r < jit_pool_code_regions && !ptr; r++)
        {
            region = &jit_pool[r];
            pos = find_free_granules( region, 0, region->granules, count, align_mask, busy );
            if (pos != region->granules) ptr = take_code_granules( process, region, pos, count );
        }
        if (pass == 2) mark_code_ranges( process, TRUE );
        if (ptr) return ptr;
    }

refused:
    jit_pool_stats.refusals++;
    return NULL;
}


/***********************************************************************
 *           jit_pool_free
 *
 * Give a range that jit_pool_alloc returned back to the pool, from the process with the slot owner.
 * virtual_mutex must be held by caller.
 */
static void jit_pool_free( void *addr, size_t size, unsigned int owner )
{
    struct jit_pool_region *region = find_jit_pool_region( addr, size );
    size_t count = (size + JIT_POOL_GRANULE_SIZE - 1) >> JIT_POOL_GRANULE_SHIFT;
    size_t i, first;

    if (!region) return;
    first = ((char *)addr - region->exec) >> JIT_POOL_GRANULE_SHIFT;
    for (i = first; i < first + count && i < region->granules; i++) region->state[i] &= ~JIT_GRANULE_USED;
    jit_pool_stats.frees++;
    jit_pool_stats.code_bytes -= count << JIT_POOL_GRANULE_SHIFT;
    owner_stats[owner].code_bytes -= count << JIT_POOL_GRANULE_SHIFT;
}


/***********************************************************************
 *           is_jit_pool_page
 *
 * Whether an address lies in pool memory whose protection never changes: in a region, and not
 * in a page of data of an image, which is protected as other memory is, within the maximum
 * that it has. The pages of generated code and of an image's native code keep theirs.
 */
static BOOL is_jit_pool_page( const void *addr )
{
    struct jit_pool_region *region;

    if (!jit_pool_count || !(region = find_jit_pool_region( addr, 0 ))) return FALSE;
    return jit_pool_page_kind( region, addr ) != POOL_PAGE_DATA;
}


/***********************************************************************
 *           image_write_ptr
 *
 * The address at which the loader writes to an address of an image: the alias for the native
 * code of an image in the JIT code pool, which is only ever written there, and the address
 * itself for everything else, among it the pages of data in the pool, which are writable where
 * they lie.
 */
static void *image_write_ptr( void *addr )
{
    struct jit_pool_region *region;

    if (!jit_pool_count || !(region = find_jit_pool_region( addr, 0 ))) return addr;
    if (jit_pool_page_kind( region, addr ) == POOL_PAGE_DATA) return addr;
    return region->write + ((char *)addr - region->exec);
}


/***********************************************************************
 *           find_jit_image_slot
 *
 * Find the slot that a view of an image in the pool has, or NULL.
 */
static struct jit_image_slot *find_jit_image_slot( const void *base )
{
    unsigned int i;

    for (i = 0; i < jit_image_slot_count; i++)
        if (jit_image_slots[i].used && jit_image_slots[i].base == base) return &jit_image_slots[i];
    return NULL;
}


/***********************************************************************
 *           jit_pool_alloc_image
 *
 * Take the span of an image out of the pool: the slot that the same file left when it was
 * unmapped, or a new range, from the end of the last image region, and from the end of the
 * one before it once that is full. Only the views of the image regions keep the maximum
 * protection that lets pages of data be made writable, so an image never spills into the
 * regions of generated code, and the call returns NULL when no image region has room. A span
 * lies in one region. A pool of one region has no image region, since its only region serves
 * generated code, and the host lowers the maximum of its view.
 * virtual_mutex must be held by caller.
 */
static struct jit_image_slot *jit_pool_alloc_image( size_t size, const struct stat *st )
{
    ssize_t count = (size + JIT_POOL_GRANULE_SIZE - 1) >> JIT_POOL_GRANULE_SHIFT;
    struct jit_image_slot *slot;
    unsigned int n;
    ssize_t i, j;
    int r;

    if (count <= 0 || !jit_pool_count) return NULL;
    if (!jit_pool_image_regions)
    {
        jit_pool_stats.refusals++;
        jit_pool_stats.image_refusals++;
        return NULL;
    }
    for (n = 0; n < jit_image_slot_count; n++)
    {
        slot = &jit_image_slots[n];
        if (slot->used || slot->size != size) continue;
        if (slot->dev != st->st_dev || slot->ino != st->st_ino) continue;
        if (slot->file_size != st->st_size || slot->mtime != st->st_mtime) continue;
        jit_pool_stats.image_reuses++;
        goto found;
    }
    if (jit_image_slot_count == jit_image_slot_capacity)
    {
        unsigned int capacity = jit_image_slot_capacity + 64;
        struct jit_image_slot *slots = realloc( jit_image_slots, capacity * sizeof(*slots) );

        if (!slots) return NULL;
        jit_image_slots = slots;
        jit_image_slot_capacity = capacity;
    }
    for (r = jit_pool_count - 1; r >= (int)jit_pool_code_regions; r--)
    {
        struct jit_pool_region *region = &jit_pool[r];

        for (i = (ssize_t)region->granules - count; i >= 0; i--)
        {
            char *ptr = region->exec + ((size_t)i << JIT_POOL_GRANULE_SHIFT);

            for (j = count - 1; j >= 0; j--) if (region->state[i + j] & JIT_GRANULE_USED) break;
            if (j >= 0)
            {
                i -= count - 1 - j;  /* the next range that ends below the granule in use */
                continue;
            }
            if (mem_area_state( find_mem_area( ptr )) != AREA_FREE)
            {
                ERR( "the JIT code pool at %p lies in an area that Wine reserved\n", ptr );
                paneport_pool_log( TRUE, "jit pool: the image region at %p lies in an area that Wine reserved", ptr );
                return NULL;
            }
            for (j = 0; j < count; j++)
                region->state[i + j] = JIT_GRANULE_USED | JIT_GRANULE_DIRTY | JIT_GRANULE_IMAGE;
            slot = &jit_image_slots[jit_image_slot_count++];
            slot->dev       = st->st_dev;
            slot->ino       = st->st_ino;
            slot->file_size = st->st_size;
            slot->mtime     = st->st_mtime;
            slot->base      = ptr;
            slot->size      = size;
            jit_pool_stats.image_slots++;
            jit_pool_stats.image_slot_bytes += (size_t)count << JIT_POOL_GRANULE_SHIFT;
            goto found;
        }
    }
    jit_pool_stats.refusals++;
    jit_pool_stats.image_refusals++;
    return NULL;

found:
    slot->used = TRUE;
    slot->owner = get_process()->unix_process.slot;
    slot->code_size = 0;
    owner_stats[slot->owner].image_bytes += (size_t)count << JIT_POOL_GRANULE_SHIFT;
    jit_pool_stats.image_bytes += (size_t)count << JIT_POOL_GRANULE_SHIFT;
    if (jit_pool_stats.image_bytes > jit_pool_stats.image_peak_bytes)
        jit_pool_stats.image_peak_bytes = jit_pool_stats.image_bytes;
    return slot;
}


/***********************************************************************
 *           jit_pool_release_image
 *
 * Leave the span of an image in the pool to its slot, when its view goes away. The pages of
 * data become inaccessible in place, and their contents stay until the slot is taken again,
 * which clears them; the pages of the native code stay as they are, for the same file to take
 * them again. Nothing is unmapped or replaced. A page that stays accessible is only a loss of
 * the privacy of its contents, so a refusal is counted and logged as a warning.
 * virtual_mutex must be held by caller.
 */
static void jit_pool_release_image( void *base, size_t size )
{
    struct jit_pool_region *region = find_jit_pool_region( base, size );
    struct jit_image_slot *slot = find_jit_image_slot( base );
    size_t count = (size + JIT_POOL_GRANULE_SIZE - 1) >> JIT_POOL_GRANULE_SHIFT;
    char *addr = base, *end = (char *)base + ROUND_SIZE( 0, size, host_page_mask );
    int code;

    if (!region || !slot) return;
    while (addr < end)
    {
        char *start = addr;

        if (jit_pool_page_kind( region, addr ) != POOL_PAGE_DATA)
        {
            addr += host_page_size;
            continue;
        }
        while (addr < end && jit_pool_page_kind( region, addr ) == POOL_PAGE_DATA) addr += host_page_size;
        if ((code = jit_pool_protect( JIT_POOL_CALL_RELEASE, start, addr - start, PROT_NONE, FALSE )))
            jit_pool_report( FALSE, JIT_POOL_CALL_RELEASE, start, addr - start, code );
    }
    owner_stats[slot->owner].image_bytes -= count << JIT_POOL_GRANULE_SHIFT;
    jit_pool_stats.image_bytes -= min( jit_pool_stats.image_bytes, count << JIT_POOL_GRANULE_SHIFT );
    jit_pool_stats.image_code_bytes -= min( jit_pool_stats.image_code_bytes, slot->code_size );
    slot->used = FALSE;
}


/***********************************************************************
 *           jit_pool_check_images
 *
 * Check that no slot is in use for a process that has no view left. Such a slot would be lost to
 * its file for good, so it is given back, and the host's log says so.
 * virtual_mutex must be held by caller.
 */
static void jit_pool_check_images( const struct ntdll_process *process )
{
    unsigned int i;

    for (i = 0; i < jit_image_slot_count; i++)
    {
        const struct jit_image_slot *slot = &jit_image_slots[i];

        if (!slot->used || slot->owner != process->unix_process.slot) continue;
        paneport_pool_log( TRUE, "jit pool: the slot of an image at %p was still in use when process %04x ended",
                           slot->base, (unsigned int)process->pid );
        jit_pool_release_image( slot->base, slot->size );
    }
}


/***********************************************************************
 *           virtual_admit_process
 *
 * Keep room in the host's pool for the generated code of a new process, before its first thread
 * runs: that of its class, or of the next smaller one that has a place beside what the others use
 * and what is kept for them. Without a pool there is nothing to share.
 */
NTSTATUS virtual_admit_process( struct ntdll_process *process, enum code_class code_class )
{
    unsigned int i;
    sigset_t sigset;

    if (!paneport_mode || !jit_pool_count) return STATUS_SUCCESS;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    for (i = code_class; i < ARRAY_SIZE(code_class_sizes); i++)
    {
        if (!keep_code_ranges( process, code_class_sizes[i].small, code_class_sizes[i].buffer )) continue;
        process->code_budget = code_class_sizes[i].small + 3 * code_class_sizes[i].buffer;
        break;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    if (!process->code_budget)
    {
        paneport_pool_log( FALSE, "jit pool: there is no room for the generated code of another process" );
        return STATUS_NO_MEMORY;
    }
    if (i > code_class)
        paneport_pool_log( FALSE, "jit pool: a new process gets room for %u MiB of generated code instead of %u",
                           (unsigned int)(process->code_budget >> 20),
                           (unsigned int)((code_class_sizes[code_class].small +
                                           3 * code_class_sizes[code_class].buffer) >> 20) );
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           virtual_retire_process
 *
 * Give the room that is kept for the generated code of a process back once the server has reported
 * its end, and refuse it more from then on. What it uses goes with its views. The caller may belong
 * to no process.
 */
void virtual_retire_process( struct ntdll_process *process )
{
    sigset_t sigset;

    if (!paneport_mode || !jit_pool_count) return;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    process->code_ended = TRUE;
    drop_code_ranges( process );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
}


/***********************************************************************
 *           unmap_area
 *
 * Unmap an area, or simply replace it by an empty mapping if it is
 * in a reserved area. virtual_mutex must be held by caller.
 */
static void unmap_area( void *start, size_t size )
{
    unsigned int area;
    void *end;

    assert( !((UINT_PTR)start & host_page_mask) );
    size = ROUND_SIZE( 0, size, host_page_mask );
    end = (char *)start + size;

    for (area = find_mem_area( start ); start < end; start = mem_area_base( ++area ))
    {
        size_t size = (char *)min( end, mem_area_end( area )) - (char *)start;

        if (mem_area_state( area ) == AREA_FREE) munmap( start, size );
        else anon_mmap_fixed( start, size, PROT_NONE, MAP_NORESERVE );
    }
}


/***********************************************************************
 *           alloc_view
 *
 * Allocate a new view. virtual_mutex must be held by caller.
 */
static struct file_view *alloc_view(void)
{
    if (next_free_view)
    {
        struct file_view *ret = next_free_view;
        next_free_view = *(struct file_view **)ret;
        return ret;
    }
    if (view_block_start == view_block_end)
    {
        void *ptr = anon_mmap_alloc( view_block_size, PROT_READ | PROT_WRITE );
        if (ptr == MAP_FAILED) return NULL;
        view_block_start = ptr;
        view_block_end = view_block_start + view_block_size / sizeof(*view_block_start);
    }
    return view_block_start++;
}


/***********************************************************************
 *           free_view
 *
 * Free memory for view structure. virtual_mutex must be held by caller.
 */
static void free_view( struct file_view *view )
{
    *(struct file_view **)view = next_free_view;
    next_free_view = view;
}


/***********************************************************************
 *           unregister_view
 *
 * Remove view from the tree and update mem areas. virtual_mutex must be held by caller.
 */
static void unregister_view( struct file_view *view )
{
    mem_area_remove_view( view );
    wine_rb_remove( &views_tree, &view->entry );
    owner_stats[view->owner].views--;
    owner_stats[view->owner].bytes -= view->size;
}


/* Paneport's memory tier. In single-process mode with the host's JIT code pool, a commit of
 * private memory that stays readable and writable and never runs, of at least
 * PANEPORT_TIER_MIN_BYTES in whole host pages, goes to the host's memory tier, which keeps its
 * pages in a file outside the app's footprint. Nothing outside the pool is executable there, so
 * a later change of the pages' protection works on the file's mapping as on any other. A commit
 * that the tier does not take stays ordinary memory. A view with pages in the tier is marked
 * VPROT_TIER, and gives the tier its whole host pages back before they are decommitted or
 * freed. */

/***********************************************************************
 *           tier_range_fresh
 *
 * Whether a commit of [base, base + size) in a view may go to the tier: the view is private
 * memory, and no page of the range's whole host pages is committed yet.
 * virtual_mutex must be held by caller.
 */
static BOOL tier_range_fresh( struct file_view *view, char *base, size_t size )
{
    char *start = (char *)ROUND_SIZE( 0, base, host_page_mask ), *end = ROUND_ADDR( base + size, host_page_mask );
    BYTE vprot;

    if (!paneport_mode || !jit_pool_count || !is_view_valloc( view )) return FALSE;
    if (start >= end || end - start < PANEPORT_TIER_MIN_BYTES) return FALSE;
    return get_vprot_range_size( start, end - start, VPROT_COMMITTED, &vprot ) == end - start &&
           !(vprot & VPROT_COMMITTED);
}


/***********************************************************************
 *           tier_commit
 *
 * Moves the whole host pages of a fresh commit of [base, base + size), with the protection
 * vprot, to the tier when the commit may go there. virtual_mutex must be held by caller.
 */
static void tier_commit( struct file_view *view, char *base, size_t size, BYTE vprot )
{
    char *start = (char *)ROUND_SIZE( 0, base, host_page_mask ), *end = ROUND_ADDR( base + size, host_page_mask );

    if (!paneport_mode || !jit_pool_count || !is_view_valloc( view ) || start >= end) return;
    if (view->protect & (VPROT_SYSTEM | VPROT_JIT | VPROT_POOL_IMAGE | VPROT_ARM64EC |
                         VPROT_PLACEHOLDER | VPROT_WRITEWATCH))
        return;
    if ((vprot & (VPROT_READ | VPROT_WRITE | VPROT_EXEC | VPROT_WRITECOPY | VPROT_GUARD | VPROT_COMMITTED)) !=
        (VPROT_READ | VPROT_WRITE | VPROT_COMMITTED))
        return;
    if (paneport_tier_map( start, end - start, get_unix_prot( vprot ) )) view->protect |= VPROT_TIER;
}


/***********************************************************************
 *           tier_release
 *
 * Gives the tier back the whole host pages of [base, end) of a view, before they are
 * decommitted or freed. virtual_mutex must be held by caller.
 */
static void tier_release( struct file_view *view, char *base, char *end )
{
    char *start = (char *)ROUND_SIZE( 0, base, host_page_mask );

    end = ROUND_ADDR( end, host_page_mask );
    if ((view->protect & VPROT_TIER) && start < end) paneport_tier_unmap( start, end - start );
}


/***********************************************************************
 *           delete_view
 *
 * Deletes a view. virtual_mutex must be held by caller.
 */
static void delete_view( struct file_view *view ) /* [in] View */
{
    /* pool memory is never unmapped: its range goes back to the pool, or stays with its image */
    if (jit_pool_count && (view->protect & VPROT_POOL_IMAGE)) jit_pool_release_image( view->base, view->size );
    else if (jit_pool_count && (view->protect & VPROT_JIT)) jit_pool_free( view->base, view->size, view->owner );
    else if (!(view->protect & VPROT_SYSTEM))
    {
        tier_release( view, view->base, (char *)view->base + view->size );
        unmap_area( view->base, view->size );
    }
    set_page_vprot( view->base, view->size, 0 );
    if (view->protect & VPROT_ARM64EC) clear_arm64ec_range( view->base, view->size );
    unregister_view( view );
    free_view( view );
}


/***********************************************************************
 *           register_view
 *
 * Add view to the tree and update mem areas. virtual_mutex must be held by caller.
 */
static void register_view( struct file_view *view )
{
    wine_rb_put( &views_tree, view->base, &view->entry );
    mem_area_add_view( view );
    owner_stats[view->owner].views++;
    owner_stats[view->owner].bytes += view->size;
}


/***********************************************************************
 *           share_view
 *
 * Make a view one of those that every process of single-process mode uses, and that stay when the
 * process that made it ends. virtual_mutex must be held by caller.
 */
static void share_view( struct file_view *view )
{
    owner_stats[view->owner].views--;
    owner_stats[view->owner].bytes -= view->size;
    view->owner = 0;
    owner_stats[view->owner].views++;
    owner_stats[view->owner].bytes += view->size;
}


/***********************************************************************
 *           create_view
 *
 * Create a view. virtual_mutex must be held by caller.
 */
static NTSTATUS create_view( struct file_view **view_ret, void *base, size_t size, unsigned int vprot )
{
    struct file_view *view;

    assert( !((UINT_PTR)base & host_page_mask) );
    assert( !(size & page_mask) );

    /* Check for overlapping views. This can happen if the previous view
     * was a system view that got unmapped behind our back. In that case
     * we recover by simply deleting it. */

    while ((view = find_view_range( base, size )))
    {
        TRACE( "overlapping view %p-%p for %p-%p\n",
               view->base, (char *)view->base + view->size, base, (char *)base + size );
        assert( view->protect & VPROT_SYSTEM );
        delete_view( view );
    }

    if (!alloc_pages_vprot( base, size )) return STATUS_NO_MEMORY;

    /* Create the view structure */

    if (!(view = alloc_view()))
    {
        FIXME( "out of memory for %p-%p\n", base, (char *)base + size );
        return STATUS_NO_MEMORY;
    }

    view->base    = base;
    view->size    = size;
    view->protect = vprot;
    view->owner   = get_process()->unix_process.slot;
    if (use_kernel_writewatch) vprot &= ~VPROT_WRITEWATCH;
    set_page_vprot( base, size, vprot );

    register_view( view );
    kernel_writewatch_register_range( view, view->base, view->size );

    *view_ret = view;
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           get_win32_prot
 *
 * Convert page protections to Win32 flags.
 */
static DWORD get_win32_prot( BYTE vprot, unsigned int map_prot )
{
    DWORD ret = VIRTUAL_Win32Flags[vprot & 0x0f];
    if (vprot & VPROT_GUARD) ret |= PAGE_GUARD;
    if (map_prot & SEC_NOCACHE) ret |= PAGE_NOCACHE;
    return ret;
}


/***********************************************************************
 *           get_vprot_flags
 *
 * Build page protections from Win32 flags.
 */
static NTSTATUS get_vprot_flags( DWORD protect, unsigned int *vprot, BOOL image )
{
    switch(protect & 0xff)
    {
    case PAGE_READONLY:
        *vprot = VPROT_READ;
        break;
    case PAGE_READWRITE:
        if (image)
            *vprot = VPROT_READ | VPROT_WRITECOPY;
        else
            *vprot = VPROT_READ | VPROT_WRITE;
        break;
    case PAGE_WRITECOPY:
        *vprot = VPROT_READ | VPROT_WRITECOPY;
        break;
    case PAGE_EXECUTE:
        *vprot = VPROT_EXEC;
        break;
    case PAGE_EXECUTE_READ:
        *vprot = VPROT_EXEC | VPROT_READ;
        break;
    case PAGE_EXECUTE_READWRITE:
        if (image)
            *vprot = VPROT_EXEC | VPROT_READ | VPROT_WRITECOPY;
        else
            *vprot = VPROT_EXEC | VPROT_READ | VPROT_WRITE;
        break;
    case PAGE_EXECUTE_WRITECOPY:
        *vprot = VPROT_EXEC | VPROT_READ | VPROT_WRITECOPY;
        break;
    case PAGE_NOACCESS:
        *vprot = 0;
        break;
    default:
        return STATUS_INVALID_PAGE_PROTECTION;
    }
    if (protect & PAGE_GUARD) *vprot |= VPROT_GUARD;
    return STATUS_SUCCESS;
}


static BOOL is_other_window( const void *addr );
static BOOL is_closed_range( const char *start, const char *end );

/***********************************************************************
 *           mprotect_exec
 *
 * Wrapper for mprotect, adds PROT_EXEC if forced by force_exec_prot. With the host's JIT code
 * pool it protects the pool's pages of data in place, with vm_protect, and never adds PROT_EXEC.
 */
static inline int mprotect_exec( void *base, size_t size, int unix_prot )
{
    /* the code of a 32-bit process is translated, and the host never runs it where it lies. A page
     * of another process gets here when this one writes to it */
    const BOOL window = is_wow64_window_ptr( base ) || is_other_window( base );

    if (window) unix_prot &= ~PROT_EXEC;
    if (jit_pool_count)
    {
        /* with the host's JIT code pool, the host executes no memory outside it: the images of
         * the native machine have their code in the pool, and everything else that Windows
         * code marks executable is code of the guest, which the translator reads and never
         * runs. Only a view whose mapping is not ours keeps what it has, and is counted. */
        if (unix_prot & PROT_EXEC)
        {
            struct file_view *view = find_view( base, 0 );

            if (view && (view->protect & VPROT_SYSTEM))
            {
                if (view->protect & SEC_IMAGE) jit_pool_stats.image_exec_pages_outside += size / host_page_size;
                else jit_pool_stats.exec_pages_outside += size / host_page_size;
            }
            else
            {
                /* the pages of an image's data in the pool hold no native code */
                if (!view || !(view->protect & VPROT_POOL_IMAGE))
                    jit_pool_stats.exec_pages_denied += size / host_page_size;
                unix_prot &= ~PROT_EXEC;
            }
        }
        /* the pages of an image's data in the pool are the only pool memory that gets here: they
         * are protected in place, within the maximum that they have, and never executable. A
         * fault handler can get here, so a refusal is counted and not logged. */
        if (is_jit_pool_address( base ))
        {
            int code = jit_pool_protect( JIT_POOL_CALL_PROTECT, base, size, unix_prot & ~PROT_EXEC, FALSE );

            if (!code) return 0;
            errno = jit_pool_errno( code );
            return -1;
        }
        return mprotect( base, size, unix_prot );
    }
    if (force_exec_prot && !window && (unix_prot & PROT_READ) && !(unix_prot & PROT_EXEC))
    {
        TRACE( "forcing exec permission on %p-%p\n", base, (char *)base + size - 1 );
        if (!mprotect( base, size, unix_prot | PROT_EXEC )) return 0;
        /* exec + write may legitimately fail, in that case fall back to write only */
        if (!(unix_prot & PROT_WRITE)) return -1;
    }

#if defined(__APPLE__) && defined(__aarch64__)
    /* macOS refuses memory that is writable and executable at once, unless it was mapped with
     * MAP_JIT as ARM64EC code is, and may refuse to make written memory executable. What Windows
     * code makes executable outside an image is code of the guest, which the translator reads and
     * never runs, so it gets its other permissions. An image keeps the refusal of a page that isn't
     * writable, and one with ARM64EC code of every page, because the host runs its code itself. */
    if (unix_prot & PROT_EXEC)
    {
        struct file_view *view;

        if (!mprotect( base, size, unix_prot )) return 0;
        if (errno != EACCES) return -1;
        if (!(view = find_view( base, 0 )) ||
            ((view->protect & SEC_IMAGE) && (!(unix_prot & PROT_WRITE) || (view->protect & VPROT_ARM64EC))))
        {
            errno = EACCES;
            return -1;
        }
        unix_prot &= ~PROT_EXEC;
    }
#endif

    return mprotect( base, size, unix_prot );
}


/***********************************************************************
 *           mprotect_host_range
 *
 * Call mprotect on a page range, applying the protections from the per-page byte.
 */
static int mprotect_host_range( void *base, size_t size, BYTE set, BYTE clear )
{
    size_t i, count;
    char *addr = ROUND_ADDR( base, host_page_mask );
    int prot, next;
    BYTE vprot;

    size = ROUND_SIZE( base, size, host_page_mask );

    vprot = get_host_page_vprot( addr );
    prot = get_unix_prot( (vprot & ~clear) | set );
    for (count = i = 1; i < size / host_page_size; i++, count++)
    {
        vprot = get_host_page_vprot( addr + count * host_page_size );
        next = get_unix_prot( (vprot & ~clear) | set );
        if (next == prot) continue;
        if (mprotect_exec( addr, count * host_page_size, prot )) return -1;
        addr += count * host_page_size;
        prot = next;
        count = 0;
    }
    return mprotect_exec( addr, count * host_page_size, prot );
}


/***********************************************************************
 *           mprotect_range
 *
 * Apply the protections from the per-page byte to a page range. The protections of pool
 * memory that holds code are fixed, and a view of it keeps them as bookkeeping only; inside
 * the pool, only the pages of data of an image are protected as other memory is.
 */
static int mprotect_range( void *base, size_t size, BYTE set, BYTE clear )
{
    char *addr, *end;

    if (!is_jit_pool_address( base )) return mprotect_host_range( base, size, set, clear );

    addr = ROUND_ADDR( base, host_page_mask );
    end = addr + ROUND_SIZE( base, size, host_page_mask );
    while (addr < end)
    {
        char *start = addr;

        if (!is_jit_pool_address( addr )) break;
        if (is_jit_pool_page( addr ))
        {
            addr += host_page_size;
            continue;
        }
        while (addr < end && is_jit_pool_address( addr ) && !is_jit_pool_page( addr )) addr += host_page_size;
        if (mprotect_host_range( start, addr - start, set, clear )) return -1;
    }
    return 0;
}


/***********************************************************************
 *           set_vprot_track
 *
 * Update the per-page protection tracking for a range of pages, without
 * changing the actual mappings. Used to set all the image section
 * protections before applying them, so that on hosts with a page size
 * larger than the Windows one the union of the protections within a host
 * page is computed from the final values (avoiding W^X conflicts).
 */
static void set_vprot_track( struct file_view *view, void *base, size_t size, BYTE vprot )
{
    if (!use_kernel_writewatch && view->protect & VPROT_WRITEWATCH)
    {
        /* each page may need different protections depending on write watch flag */
        set_page_vprot_bits( base, size, vprot & ~VPROT_WRITEWATCH, ~vprot & ~VPROT_WRITEWATCH );
    }
    else
    {
        if (enable_write_exceptions && is_vprot_exec_write( vprot )) vprot |= VPROT_WRITEWATCH;
        else if (use_kernel_writewatch && view->protect & VPROT_WRITEWATCH) vprot &= ~VPROT_WRITEWATCH;
        set_page_vprot( base, size, vprot );
    }
}


/***********************************************************************
 *           set_vprot
 *
 * Change the protection of a range of pages.
 */
static BOOL set_vprot( struct file_view *view, void *base, size_t size, BYTE vprot )
{
    set_vprot_track( view, base, size, vprot );
    return !mprotect_range( base, size, 0, 0 );
}


/***********************************************************************
 *           set_protection
 *
 * Set page protections on a range of pages
 */
static NTSTATUS set_protection( struct file_view *view, void *base, SIZE_T size, ULONG protect )
{
    unsigned int vprot;
    NTSTATUS status;

    if ((status = get_vprot_flags( protect, &vprot, view->protect & SEC_IMAGE ))) return status;
    if (is_view_valloc( view ))
    {
        if (vprot & VPROT_WRITECOPY) return STATUS_INVALID_PAGE_PROTECTION;
    }
    else
    {
        BYTE access = vprot & (VPROT_READ | VPROT_WRITE | VPROT_EXEC);
        if ((view->protect & access) != access) return STATUS_INVALID_PAGE_PROTECTION;
    }

    if (!set_vprot( view, base, size, vprot | VPROT_COMMITTED )) return STATUS_ACCESS_DENIED;
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           commit_arm64ec_map
 *
 * Make sure that the pages corresponding to the address range of the view
 * are committed in the ARM64EC code map.
 */
static void commit_arm64ec_map( struct file_view *view )
{
    size_t start = ((size_t)view->base >> page_shift) / 8;
    size_t end = (((size_t)view->base + view->size) >> page_shift) / 8;
    size_t size = ROUND_SIZE( start, end + 1 - start, page_mask );
    void *base = ROUND_ADDR( (char *)arm64ec_view->base + start, page_mask );

    view->protect |= VPROT_ARM64EC;
    set_vprot( arm64ec_view, base, size, VPROT_READ | VPROT_WRITE | VPROT_COMMITTED );
}


/***********************************************************************
 *           update_write_watches
 */
static void update_write_watches( void *base, size_t size, size_t accessed_size )
{
    TRACE( "updating watch %p-%p-%p\n", base, (char *)base + accessed_size, (char *)base + size );
    /* clear write watch flag on accessed pages */
    set_page_vprot_bits( base, accessed_size, 0, VPROT_WRITEWATCH );
    /* restore page protections on the entire range */
    mprotect_range( base, size, 0, 0 );
}


/***********************************************************************
 *           reset_write_watches
 *
 * Reset write watches in a memory range.
 */
static void reset_write_watches( void *base, SIZE_T size )
{
    if (use_kernel_writewatch)
    {
        kernel_writewatch_reset( base, size );
        if (!enable_write_exceptions) return;
        if (!set_page_vprot_exec_write_protect( base, size )) return;
    }
    else set_page_vprot_bits( base, size, VPROT_WRITEWATCH, 0 );

    mprotect_range( base, size, 0, 0 );
}


/***********************************************************************
 *           lose_code_watch
 *
 * End the code watch of a host page for a write of the Unix side, which cannot raise the
 * exception that the translator waits for, and remember the page for the translator, which is
 * that of the process whose page it is: the write may be another process's.
 * virtual_mutex must be held by caller.
 */
static int lose_code_watch( void *page )
{
    struct file_view *view = find_view( page, 0 );
    struct ntdll_process *process = view ? get_process_of_slot( view->owner ) : get_process();
    LONG i, count = process->lost_code_watch_count;

    for (i = 0; i < count && i < MAX_LOST_CODE_WATCHES; i++)
        if (process->lost_code_watches[i] == page) break;
    if (i == count)
    {
        if (count < MAX_LOST_CODE_WATCHES) process->lost_code_watches[count] = page;
        InterlockedExchange( &process->lost_code_watch_count, count + 1 );
    }
    set_page_vprot_bits( page, host_page_size, 0, VPROT_CODEWATCH );
    return mprotect_range( page, host_page_size, 0, 0 );
}


/***********************************************************************
 *           end_code_watches
 *
 * End the code watch of the pages of a range that Windows code may write to, for a write of the
 * server, which fails on a watched page. The caller holds virtual_mutex until the server has
 * written, so that the translator does not watch the old code again before that.
 */
static void end_code_watches( char *addr, size_t size )
{
    char *page = ROUND_ADDR( addr, host_page_mask );

    for ( ; page < addr + size; page += host_page_size)
    {
        BYTE vprot = get_host_page_vprot( page );

        if (!(vprot & VPROT_CODEWATCH)) continue;
        if (get_unix_prot( vprot & ~(VPROT_WRITEWATCH | VPROT_CODEWATCH) ) & PROT_WRITE) lose_code_watch( page );
    }
}


/***********************************************************************
 *           unixcall_code_watch
 *
 * Unix call of __wine_watch_code, __wine_unwatch_code and __wine_get_lost_code_watch. A process
 * watches its own pages only: the watch of another one's is for that one's translator.
 */
NTSTATUS unixcall_code_watch( void *args )
{
    struct ntdll_process *process = get_process();
    const struct code_watch_params *params = args;
    char *addr = *params->addr, *start = ROUND_ADDR( addr, host_page_mask ), *ptr;
    SIZE_T size = *params->size;
    NTSTATUS status = STATUS_SUCCESS;
    sigset_t sigset;
    LONG count;

    switch (params->op)
    {
    case CODE_WATCH_SET:
        if (!size)
        {
            *params->addr = &process->lost_code_watch_count;
            *params->size = host_page_size;
            return STATUS_SUCCESS;
        }
        server_enter_uninterrupted_section( &virtual_mutex, &sigset );
        for (ptr = ROUND_ADDR( addr, page_mask ); ptr < addr + size; ptr += page_size)
        {
            struct file_view *view = find_own_view( ptr, 0 );

            /* the protections of the pool's pages of code never change, and they hold no code of the guest */
            if (!view || !(get_page_vprot( ptr ) & VPROT_COMMITTED) || is_jit_pool_page( ptr )) continue;
            if (get_page_vprot( ptr ) & VPROT_CODEWATCH) continue;
            view->protect |= VPROT_CODEWATCHED;
            set_page_vprot_bits( ptr, page_size, VPROT_CODEWATCH, 0 );
            if (mprotect_range( ptr, page_size, 0, 0 )) status = STATUS_ACCESS_DENIED;
        }
        server_leave_uninterrupted_section( &virtual_mutex, &sigset );
        *params->addr = start;
        *params->size = ROUND_SIZE( addr, size, host_page_mask );
        return status;

    case CODE_WATCH_CLEAR:
        server_enter_uninterrupted_section( &virtual_mutex, &sigset );
        for (ptr = start; ptr < addr + size; ptr += host_page_size)
        {
            if (!(get_host_page_vprot( ptr ) & VPROT_CODEWATCH) || !find_own_view( ptr, 0 )) continue;
            set_page_vprot_bits( ptr, host_page_size, 0, VPROT_CODEWATCH );
            if (mprotect_range( ptr, host_page_size, 0, 0 )) status = STATUS_ACCESS_DENIED;
        }
        server_leave_uninterrupted_section( &virtual_mutex, &sigset );
        return status;

    case CODE_WATCH_GET_LOST:
        server_enter_uninterrupted_section( &virtual_mutex, &sigset );
        count = process->lost_code_watch_count;
        if (count > MAX_LOST_CODE_WATCHES)
        {
            *params->addr = NULL;
            *params->size = ~(SIZE_T)0;
            count = 0;
        }
        else if (count)
        {
            *params->addr = process->lost_code_watches[--count];
            *params->size = host_page_size;
        }
        else status = STATUS_NO_MORE_ENTRIES;
        InterlockedExchange( &process->lost_code_watch_count, count );
        server_leave_uninterrupted_section( &virtual_mutex, &sigset );
        return status;
    }
    return STATUS_INVALID_PARAMETER;
}


/***********************************************************************
 *           unmap_extra_space
 *
 * Release the extra memory while keeping the range starting on the alignment boundary.
 */
static inline void *unmap_extra_space( void *ptr, size_t total_size, size_t wanted_size, size_t align_mask )
{
    if ((ULONG_PTR)ptr & align_mask)
    {
        size_t extra = align_mask + 1 - ((ULONG_PTR)ptr & align_mask);
        munmap( ptr, extra );
        ptr = (char *)ptr + extra;
        total_size -= extra;
    }
    if (total_size > wanted_size)
        munmap( (char *)ptr + wanted_size, total_size - wanted_size );
    return ptr;
}


/***********************************************************************
 *           map_reserved_area
 *
 * Try to map some space inside a reserved area.
 * virtual_mutex must be held by caller.
 */
static void *map_reserved_area( void *limit_low, void *limit_high, size_t size, int top_down,
                                int unix_prot, size_t align_mask )
{
    void *start, *end, *ptr = NULL;
    unsigned int area;

    /* the window of a 32-bit process serves the requests for it, and no others */
    const BOOL window = is_wow64_window_ptr( limit_low );

    limit_low = (void *)ROUND_SIZE( 0, limit_low, align_mask );
    limit_high = ROUND_ADDR( limit_high, host_page_mask );

    if (top_down)
    {
        end = limit_high;
        for (area = find_mem_area( end ); end > limit_low; end = mem_area_end( --area ))
        {
            if (mem_area_state( area ) != AREA_RESERVED) continue;
            if (is_wow64_window_ptr( mem_area_base( area )) != window) continue;
            start = max( limit_low, mem_area_base( area ));
            start = ROUND_ADDR( (char *)start + align_mask, align_mask );
            /* an area without an aligned address ends before start */
            if (start >= end || (char *)end - (char *)start < size) continue;
            ptr = ROUND_ADDR( (char *)end - size, align_mask );
            break;
        }
    }
    else
    {
        start = limit_low;
        for (area = find_mem_area( start ); start < limit_high; start = mem_area_base( ++area ))
        {
            if (mem_area_state( area ) != AREA_RESERVED) continue;
            if (is_wow64_window_ptr( mem_area_base( area )) != window) continue;
            start = ROUND_ADDR( (char *)start + align_mask, align_mask );
            end = min( limit_high, mem_area_end( area ));
            if (start >= end || (char *)end - (char *)start < size) continue;
            ptr = start;
            break;
        }
    }
    if (ptr && anon_mmap_fixed( ptr, size, unix_prot, 0 ) != ptr) ptr = NULL;
    return ptr;
}

/***********************************************************************
 *           map_fixed_area
 *
 * Map a memory area at a fixed address.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS map_fixed_area( void *base, size_t size, int unix_prot )
{
    unsigned int area, start_area;
    NTSTATUS status;
    char *start, *end = (char *)base + ROUND_SIZE( 0, size, host_page_mask );

    if ((UINT_PTR)base & host_page_mask) return STATUS_CONFLICTING_ADDRESSES;
    if (is_other_window( base ) || is_closed_range( base, end )) return STATUS_CONFLICTING_ADDRESSES;

    start_area = find_mem_area( base );
    for (start = base, area = start_area; start < end; start = mem_area_base( ++area ))
        if (mem_area_state( area ) == AREA_BLOCKED) return STATUS_CONFLICTING_ADDRESSES;

    for (area = start_area; (char *)mem_area_base(area) < end; area++)
    {
        if (mem_area_state( area ) != AREA_ALLOCATED) continue;
        /* if any part of the range is allocated, we need a (slower) explicit check for views */
        if (find_view_range( base, size )) return STATUS_CONFLICTING_ADDRESSES;
        break;
    }

    for (start = base, area = start_area; start < end; start = mem_area_base( ++area ))
    {
        size_t size = min( end, (char *)mem_area_end( area )) - start;

        if ((mem_area_state( area ) != AREA_FREE ?
             anon_mmap_fixed( start, size, unix_prot, 0 ) :
             anon_mmap_tryfixed( start, size, unix_prot, 0 )) == MAP_FAILED)
            goto failed;
    }
    return STATUS_SUCCESS;

failed:
    if (errno == ENOMEM)
    {
        ERR( "out of memory for %p-%p\n", base, (char *)base + size );
        status = STATUS_NO_MEMORY;
    }
    else if (errno == EEXIST) status = STATUS_CONFLICTING_ADDRESSES;
    else
    {
        ERR( "mmap error %s for %p-%p, unix_prot %#x\n",
             strerror(errno), base, (char *)base + size, unix_prot );
        status = STATUS_INVALID_PARAMETER;
    }
    unmap_area( base, start - (char *)base );
    return status;
}

static void *map_session_area( char *start, char *end, size_t size, int top_down, int unix_prot,
                               size_t align_mask );

/***********************************************************************
 *           map_view
 *
 * Create a view and mmap the corresponding memory area.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS map_view( struct file_view **view_ret, void *base, size_t size,
                          unsigned int alloc_type, unsigned int vprot,
                          ULONG_PTR limit_low, ULONG_PTR limit_high, size_t align_mask )
{
    int top_down = alloc_type & MEM_TOP_DOWN;
    void *ptr;
    int unix_prot = get_unix_prot( vprot );
    NTSTATUS status;
    BOOL window = wow64_window_translate( &base, &limit_low, &limit_high );

    if (!align_mask) align_mask = granularity_mask;
    assert( align_mask >= granularity_mask );

    if (alloc_type & MEM_REPLACE_PLACEHOLDER)
    {
        struct file_view *view;

        if (!(view = find_own_view( base, 0 ))) return STATUS_INVALID_PARAMETER;
        if (view->base != base || view->size != size) return STATUS_CONFLICTING_ADDRESSES;
        if (!(view->protect & VPROT_FREE_PLACEHOLDER)) return STATUS_INVALID_PARAMETER;

        TRACE( "found view %p, size %p, protect %#x.\n", view->base, (void *)view->size, view->protect );

        view->protect = vprot | VPROT_PLACEHOLDER;
        set_vprot( view, base, size, vprot );
        if (vprot & VPROT_WRITEWATCH)
        {
            kernel_writewatch_register_range( view, base, size );
            reset_write_watches( base, size );
        }
        *view_ret = view;
        return STATUS_SUCCESS;
    }

    if (limit_high && limit_low >= limit_high) return STATUS_INVALID_PARAMETER;

    if (use_kernel_writewatch && vprot & VPROT_WRITEWATCH)
        unix_prot = get_unix_prot( vprot & ~VPROT_WRITEWATCH );

    unix_prot &= ~PROT_EXEC;

    if (base)
    {
        if (is_beyond_limit( base, size, user_space_limit )) return STATUS_INVALID_PARAMETER;
        if (limit_low && base < (void *)limit_low) return STATUS_CONFLICTING_ADDRESSES;
        if (limit_high && is_beyond_limit( base, size, (void *)limit_high )) return STATUS_CONFLICTING_ADDRESSES;
        if (is_beyond_limit( base, size, host_addr_space_limit )) return STATUS_CONFLICTING_ADDRESSES;
        if ((status = map_fixed_area( base, size, unix_prot ))) return status;
        if (is_beyond_limit( base, size, working_set_limit )) working_set_limit = address_space_limit;
        ptr = base;
    }
    else
    {
        void *start = (char *)address_space_start + (window ? user_space_wow_base : 0);
        void *end = min( user_space_limit, host_addr_space_limit );
        size_t host_size = ROUND_SIZE( 0, size, host_page_mask );
        size_t view_size = host_size + align_mask + 1;

#if defined(_WIN64) && !defined(__APPLE__)
        /* where the host has memory below 4 GiB, keep off it: such an address means one in the window */
        if (user_space_wow_base && start < (void *)limit_4g) start = (void *)limit_4g;
#endif
        if (limit_low && (void *)limit_low > start) start = (void *)limit_low;
        if (limit_high && (void *)limit_high < end) end = (char *)limit_high + 1;

        if ((ptr = map_session_area( start, end, host_size, top_down, unix_prot, align_mask )))
        {
            TRACE( "got mem in reserved area %p-%p\n", ptr, (char *)ptr + size );
        }
        /* all of the window is reserved, so nothing else is free there */
        else if (window) return STATUS_NO_MEMORY;
        else if (start > address_space_start || end < host_addr_space_limit || top_down)
        {
            if (!(ptr = map_free_area( start, end, host_size, top_down, unix_prot, align_mask )))
                return STATUS_NO_MEMORY;
            TRACE( "got mem with map_free_area %p-%p\n", ptr, (char *)ptr + size );
        }
        else
        {
            if ((ptr = anon_mmap_alloc( view_size, unix_prot )) == MAP_FAILED)
            {
                status = (errno == ENOMEM) ? STATUS_NO_MEMORY : STATUS_INVALID_PARAMETER;
                ERR( "anon mmap error %s, size %p, unix_prot %#x\n",
                     strerror(errno), (void *)view_size, unix_prot );
                return status;
            }
            ptr = unmap_extra_space( ptr, view_size, host_size, align_mask );
            TRACE( "got mem with anon mmap %p-%p\n", ptr, (char *)ptr + size );
        }
    }
    status = create_view( view_ret, ptr, size, vprot );
    if (status != STATUS_SUCCESS) unmap_area( ptr, size );
    return status;
}


/***********************************************************************
 *           log_jit_pool_range
 *
 * Say in the host's log that the pool handed out a range for generated code: the translator's
 * dispatcher, its first code buffer, and then a new buffer each time one is full, for which it
 * translates again what still runs. The counters of the pool come only when a program ends, so
 * they say nothing of one that crashed or that the user closed. The threads are those of the
 * process that asked, and the live ranges and bytes those of the whole session.
 * virtual_mutex must be held by caller.
 */
static void log_jit_pool_range( size_t size )
{
    struct thread_data *data;
    unsigned int threads = 0;

    LIST_FOR_EACH_ENTRY( data, &teb_list, struct thread_data, entry ) threads++;
    paneport_code_range_log( size, threads, &jit_pool_stats );
}


/***********************************************************************
 *           map_jit_pool_view
 *
 * Create a view for generated ARM64EC code in the host's JIT code pool.
 * virtual_mutex must be held by caller.
 *
 * The view lies at the execute address of its range, where the memory is
 * readable and executable and stays so; the code is written through the
 * alias that __wine_jit_get_write_address returns. A request that the pool
 * cannot serve fails: no other memory can run code. The pool never serves one
 * from the room that it keeps for another process.
 */
static NTSTATUS map_jit_pool_view( struct file_view **view_ret, size_t size, unsigned int vprot,
                                   size_t align_mask )
{
    struct ntdll_process *process = get_process();
    NTSTATUS status;
    void *ptr;

    if (!(ptr = jit_pool_alloc( process, size, align_mask )))
    {
        ERR( "the JIT code pool has no room for %p bytes (%s of %s bytes in use)\n", (void *)size,
             wine_dbgstr_longlong( jit_pool_stats.code_bytes ), wine_dbgstr_longlong( jit_pool_stats.code_limit ));
        return STATUS_NO_MEMORY;
    }
    if ((status = create_view( view_ret, ptr, size, vprot )))
    {
        jit_pool_free( ptr, size, process->unix_process.slot );
        return status;
    }
    (*view_ret)->protect |= VPROT_JIT;
    TRACE( "got JIT code pool mem %p-%p\n", ptr, (char *)ptr + size );
    log_jit_pool_range( size );
    return STATUS_SUCCESS;
}


#if defined(__APPLE__) && defined(__aarch64__)

/***********************************************************************
 *           map_jit_view
 *
 * Create a view for generated ARM64EC code and mmap it with MAP_JIT.
 * virtual_mutex must be held by caller.
 *
 * Apple silicon lets a page be writable and executable at once only inside
 * a MAP_JIT mapping, and the kernel chooses where such a mapping goes: it
 * cannot be mapped at a fixed address or into an area we have reserved.
 * Each thread then sees its pages either as writable or as executable, as
 * __wine_jit_write_protect last set it for that thread.
 */
static NTSTATUS map_jit_view( struct file_view **view_ret, size_t size, unsigned int vprot,
                              size_t align_mask )
{
    size_t host_size = ROUND_SIZE( 0, size, host_page_mask );
    size_t view_size = host_size + align_mask + 1;
    NTSTATUS status;
    void *ptr;

    ptr = mmap( NULL, view_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0 );
    if (ptr == MAP_FAILED)
    {
        ERR( "MAP_JIT mmap error %s, size %p\n", strerror(errno), (void *)view_size );
        return STATUS_NO_MEMORY;
    }
    ptr = unmap_extra_space( ptr, view_size, host_size, align_mask );
    if (is_beyond_limit( ptr, size, user_space_limit ) ||
        is_beyond_limit( ptr, size, host_addr_space_limit ))
    {
        munmap( ptr, host_size );
        return STATUS_NO_MEMORY;
    }
    if ((status = create_view( view_ret, ptr, size, vprot )))
    {
        munmap( ptr, host_size );
        return status;
    }
    (*view_ret)->protect |= VPROT_JIT;
    mprotect_range( ptr, size, 0, 0 );
    TRACE( "got MAP_JIT mem %p-%p\n", ptr, (char *)ptr + size );
    return STATUS_SUCCESS;
}

#endif


/***********************************************************************
 *           map_file_into_view
 *
 * Wrapper for mmap() to map a file into a view, falling back to read if mmap fails.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS map_file_into_view( struct file_view *view, int fd, size_t start, size_t size,
                                    off_t offset, unsigned int vprot, BOOL removable )
{
    char *map_addr, *host_addr;
    size_t map_size, host_size;
    int prot = PROT_READ | PROT_WRITE;
    unsigned int flags = MAP_FIXED;

    assert( start < view->size );
    assert( start + size <= view->size );

    if (vprot & VPROT_WRITE) flags |= MAP_SHARED;
    else if (vprot & VPROT_WRITECOPY) flags |= MAP_PRIVATE;
    else
    {
        /* changes to the file are not guaranteed to be visible in read-only MAP_PRIVATE mappings,
         * but they are on Linux so we take advantage of it */
#ifdef __linux__
        flags |= MAP_PRIVATE;
#else
        flags |= MAP_SHARED;
        prot &= ~PROT_WRITE;
#endif
    }

    map_size = ROUND_SIZE( start, size, page_mask );
    map_addr = ROUND_ADDR( (char *)view->base + start, page_mask );
    host_addr = ROUND_ADDR( (char *)view->base + start, host_page_mask );
    /* last page doesn't need to be a full page */
    if (map_addr + map_size >= (char *)view->base + view->size) host_size = map_size;
    else host_size = ROUND_SIZE( 0, map_size, host_page_mask );

    /* only try mmap if media is not removable (or if we require write access),
       and if alignment is correct */
    if ((!removable || (flags & MAP_SHARED)) && host_addr == map_addr && host_size == map_size)
    {
        if (mmap( host_addr, host_size, prot, flags, fd, offset ) != MAP_FAILED)
            return STATUS_SUCCESS;

        switch (errno)
        {
        case EINVAL:  /* file offset is not page-aligned, fall back to read() */
            break;
        case ENOEXEC:
        case ENODEV:  /* filesystem doesn't support mmap(), fall back to read() */
            if (vprot & VPROT_WRITE)
            {
                ERR( "shared writable mmap not supported, broken filesystem?\n" );
                return STATUS_NOT_SUPPORTED;
            }
            break;
        case EACCES:
        case EPERM:  /* access error, fall back to read() */
            if (vprot & VPROT_WRITE) return STATUS_ACCESS_DENIED;
            break;
        default:
            ERR( "mmap error %s, range %p-%p, unix_prot %#x\n",
                 strerror(errno), map_addr, map_addr + map_size, prot );
            return STATUS_NO_MEMORY;
        }
    }

    if (vprot & VPROT_WRITE)
    {
        ERR( "unaligned shared mapping %p-%p not supported\n", map_addr, map_addr + map_size );
        return STATUS_INVALID_PARAMETER;
    }

    mprotect( map_addr, map_size, PROT_READ | PROT_WRITE );
    pread( fd, map_addr, size, offset );
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           can_share_file_range
 *
 * Check if a range of a view can be a shared mapping of a file. The system maps whole host pages, so
 * the range and the offset have to start at one, and only the last page of the view may be shorter.
 */
static BOOL can_share_file_range( const struct file_view *view, size_t start, size_t size, off_t offset )
{
    const char *addr = (const char *)view->base + start;

    if (((UINT_PTR)addr | offset) & host_page_mask) return FALSE;
    if (!(size & host_page_mask)) return TRUE;
    return addr + size >= (const char *)view->base + view->size;
}


/***********************************************************************
 *           get_committed_size
 *
 * Get the size of the committed range with equal masked vprot bytes starting at base.
 * Also return the protections for the first page.
 */
static SIZE_T get_committed_size( struct file_view *view, void *base, size_t max_size, BYTE *vprot, BYTE vprot_mask )
{
    SIZE_T offset, size;

    base = ROUND_ADDR( base, page_mask );
    offset = (char *)base - (char *)view->base;

    if (view->protect & SEC_RESERVE)
    {
        size = 0;

        *vprot = get_page_vprot( base );

        SERVER_START_REQ( get_mapping_committed_range )
        {
            req->base   = wine_server_client_ptr( view->base );
            req->offset = offset;
            if (!wine_server_call( req ))
            {
                size = min( reply->size, max_size );
                if (reply->committed)
                {
                    *vprot |= VPROT_COMMITTED;
                    set_page_vprot_bits( base, size, VPROT_COMMITTED, 0 );
                }
            }
        }
        SERVER_END_REQ;

        if (!size || !(vprot_mask & ~VPROT_COMMITTED)) return size;
    }
    else size = min( view->size - offset, max_size );

    return get_vprot_range_size( base, size, vprot_mask, vprot );
}


/***********************************************************************
 *           decommit_pages
 *
 * Decommit some pages of a given view.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS decommit_pages( struct file_view *view, char *base, size_t size )
{
    char *host_end, *host_start = (char *)ROUND_SIZE( 0, base, host_page_mask );

    if (!size)
    {
        size = view->size;
        host_end = host_start + view->size;
    }
    else host_end = ROUND_ADDR( base + size, host_page_mask );

    if (jit_pool_count && (view->protect & VPROT_JIT))
    {
        /* pool memory cannot be replaced by a fresh mapping: clear it through the alias, so
         * that it reads as zeroes when it is committed again */
        void *alias = host_start < host_end ? jit_pool_write_address( host_start, host_end - host_start ) : NULL;

        if (alias) memset( alias, 0, host_end - host_start );
        set_page_vprot_bits( base, size, 0, VPROT_COMMITTED );
        return STATUS_SUCCESS;
    }
    tier_release( view, host_start, host_end );
    if (host_start < host_end) anon_mmap_fixed( host_start, host_end - host_start, PROT_NONE, 0 );
    set_page_vprot_bits( base, size, 0, VPROT_COMMITTED | VPROT_CODEWATCH );
    if (host_start < host_end) kernel_writewatch_register_range( view, host_start, host_end - host_start );
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           remove_pages_from_view
 *
 * Remove some pages of a given view.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS remove_pages_from_view( struct file_view *view, char *base, size_t size )
{
    assert( size < view->size );

    if (view->base != base && base + size != (char *)view->base + view->size)
    {
        struct file_view *new_view = alloc_view();

        if (!new_view)
        {
            ERR( "out of memory for %p-%p\n", base, base + size );
            return STATUS_NO_MEMORY;
        }
        new_view->base    = base + size;
        new_view->size    = (char *)view->base + view->size - (char *)new_view->base;
        new_view->protect = view->protect;
        new_view->owner   = view->owner;

        unregister_view( view );
        view->size = base - (char *)view->base;
        register_view( view );
        register_view( new_view );

        VIRTUAL_DEBUG_DUMP_VIEW( view );
        VIRTUAL_DEBUG_DUMP_VIEW( new_view );
    }
    else
    {
        unregister_view( view );
        if (view->base == base)
        {
            view->base = base + size;
            view->size -= size;
        }
        else view->size = base - (char *)view->base;

        register_view( view );
        VIRTUAL_DEBUG_DUMP_VIEW( view );
    }
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           free_pages_preserve_placeholder
 *
 * Turn pages of a given view into a placeholder.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS free_pages_preserve_placeholder( struct file_view *view, char *base, size_t size )
{
    NTSTATUS status;

    if (!size) return STATUS_INVALID_PARAMETER_3;
    if (!(view->protect & VPROT_PLACEHOLDER)) return STATUS_CONFLICTING_ADDRESSES;
    if (view->protect & VPROT_FREE_PLACEHOLDER && size == view->size) return STATUS_CONFLICTING_ADDRESSES;

    if (size < view->size)
    {
        if ((UINT_PTR)base & host_page_mask ||
            ((size & host_page_mask) && base + size != (char *)view->base + view->size))
        {
            ERR( "unaligned partial free %p-%p\n", base, base + size );
            return STATUS_CONFLICTING_ADDRESSES;
        }

        status = remove_pages_from_view( view, base, size );
        if (status) return status;

        status = create_view( &view, base, size, VPROT_PLACEHOLDER | VPROT_FREE_PLACEHOLDER );
        if (status) return status;
    }

    view->protect = VPROT_PLACEHOLDER | VPROT_FREE_PLACEHOLDER;
    set_page_vprot( view->base, view->size, 0 );
    anon_mmap_fixed( view->base, ROUND_SIZE( 0, view->size, host_page_mask ), PROT_NONE, 0 );
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           free_pages
 *
 * Free some pages of a given view.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS free_pages( struct file_view *view, char *base, size_t size )
{
    char *host_base = (char *)ROUND_SIZE( 0, base, host_page_mask );
    char *host_end = base + size;
    NTSTATUS status;

    if (size == view->size)
    {
        assert( base == view->base );
        delete_view( view );
        return STATUS_SUCCESS;
    }

    /* a view of pool memory is freed as a whole */
    if (jit_pool_count && (view->protect & (VPROT_JIT | VPROT_POOL_IMAGE))) return STATUS_UNABLE_TO_FREE_VM;

    /* new view needs to start on page boundary */

    if (view->base == base)  /* shrink from the start */
    {
        if (size & host_page_mask)
        {
            ERR( "unaligned partial free %p-%p\n", base, base + size );
            return STATUS_CONFLICTING_ADDRESSES;
        }
    }
    else if (base + size < (char *)view->base + view->size)  /* create a hole */
    {
        if ((UINT_PTR)(base + size) & host_page_mask)
        {
            ERR( "unaligned partial free %p-%p\n", base, base + size );
            return STATUS_CONFLICTING_ADDRESSES;
        }
    }

    status = remove_pages_from_view( view, base, size );
    if (!status)
    {
        set_page_vprot( base, size, 0 );
        if (view->protect & VPROT_ARM64EC) clear_arm64ec_range( base, size );
        tier_release( view, host_base, host_end );
        if (host_base < host_end) unmap_area( host_base, host_end - host_base );
    }
    return status;
}


/***********************************************************************
 *           coalesce_placeholders
 *
 * Coalesce placeholder views.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS coalesce_placeholders( struct file_view *view, char *base, size_t size )
{
    struct rb_entry *next;
    struct file_view *curr_view, *next_view;
    unsigned int i, view_count = 0;
    size_t views_size = 0;

    if (!size) return STATUS_INVALID_PARAMETER_3;
    if (base != view->base) return STATUS_CONFLICTING_ADDRESSES;

    curr_view = view;
    while (curr_view->protect & VPROT_FREE_PLACEHOLDER)
    {
        ++view_count;
        views_size += curr_view->size;
        if (views_size >= size) break;
        if (!(next = rb_next( &curr_view->entry ))) break;
        next_view = RB_ENTRY_VALUE( next, struct file_view, entry );
        if ((char *)curr_view->base + curr_view->size != next_view->base) break;
        if (next_view->owner != view->owner) break;
        curr_view = next_view;
    }

    if (view_count < 2 || size != views_size) return STATUS_CONFLICTING_ADDRESSES;

    for (i = 1; i < view_count; ++i)
    {
        curr_view = RB_ENTRY_VALUE( rb_next( &view->entry ), struct file_view, entry );
        unregister_view( curr_view );
        free_view( curr_view );
    }

    unregister_view( view );
    view->size = views_size;
    register_view( view );

    VIRTUAL_DEBUG_DUMP_VIEW( view );

    return STATUS_SUCCESS;
}


/***********************************************************************
 *           allocate_dos_memory
 *
 * Allocate the DOS memory range.
 */
static NTSTATUS allocate_dos_memory( struct file_view **view, unsigned int vprot )
{
    size_t size;
    void *addr = NULL;
    void * const low_64k = (void *)0x10000;
    const size_t dosmem_size = 0x110000;
    int unix_prot = get_unix_prot( vprot ) & ~PROT_EXEC;

    /* check without the first 64K */

    if (map_fixed_area( low_64k, dosmem_size - 0x10000, unix_prot ))
    {
        TRACE( "failed to allocate DOS area at 64K\n" );
        return map_view( view, NULL, dosmem_size, 0, vprot, 0, 0, 0 );
    }

    /* now try to allocate the low 64K too */

    if (dos_space_start == low_64k)
    {
        addr = anon_mmap_tryfixed( (void *)host_page_size, 0x10000 - host_page_size, unix_prot, 0 );
        if (addr != MAP_FAILED) dos_space_start = addr;
        else TRACE( "failed to map low 64K range\n" );
    }
    if (dos_space_start == (void *)host_page_size)
    {
        if (!anon_mmap_fixed( NULL, host_page_size, unix_prot, 0 )) dos_space_start = NULL;
        else TRACE( "failed to map page 0\n" );
    }
    if (!dos_space_start) TRACE( "successfully mapped low 64K range\n" );

    /* now reserve the whole range */

    size = (char *)dosmem_size - (char *)dos_space_start;
    anon_mmap_fixed( dos_space_start, size, unix_prot, 0 );
    return create_view( view, dos_space_start, size, vprot );
}


/***********************************************************************
 *           map_pe_header
 *
 * Map the header of a PE file into memory.
 */
static NTSTATUS map_pe_header( void *ptr, size_t size, size_t map_size, int fd, BOOL *removable )
{
    if (!size) return STATUS_INVALID_IMAGE_FORMAT;

    map_size &= ~host_page_mask;

    if (!*removable && map_size)
    {
        if (mmap( ptr, map_size, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE, fd, 0 ) != MAP_FAILED)
        {
            if (size > map_size) pread( fd, (char *)ptr + map_size, size - map_size, map_size );
            return STATUS_SUCCESS;
        }
        switch (errno)
        {
        case EPERM:
        case EACCES:
            WARN( "noexec file system, falling back to read\n" );
            break;
        case ENOEXEC:
        case ENODEV:
            WARN( "file system doesn't support mmap, falling back to read\n" );
            break;
        default:
            ERR( "mmap error %s, range %p-%p\n", strerror(errno), ptr, (char *)ptr + size );
            return STATUS_NO_MEMORY;
        }
        *removable = TRUE;
    }
    pread( fd, ptr, size, 0 );
    return STATUS_SUCCESS;  /* page protections will be updated later */
}

/***********************************************************************
 * The addresses of a session of Paneport's single-process mode.
 *
 * Wine as a process of its own reserves every free range of the low 64 GiB, and a large range
 * above the kernel's, so that Windows code finds its addresses free. In single-process mode
 * the address space is the host's too, and the map of an iOS app may end at 63 GiB: reserving
 * every free range there would leave the host nothing to allocate from. So a session reserves
 * a bounded window instead, when it starts: the ranges that the host reserved for it before
 * anything else could take them, which stay out of use until a main image that wants to lie
 * there is mapped, and are its process's until that ends; then free ranges above the low 4 GiB, the lowest
 * first, until the session's budget is spent. A range that the kernel keeps to itself, as
 * iOS keeps 64 to 448 GiB, refuses the mapping and is passed over. A window that would leave the host less than
 * SESSION_HOST_ROOM of free addresses below the limit is given back, and the session fails.
 */

#define SESSION_MAX_RANGES  32
#define SESSION_MIN_PIECE   ((size_t)64 << 20)   /* no free range smaller than this is taken */
#define SESSION_HOST_ROOM   ((ULONG64)4 << 30)   /* what the window must leave the host */

struct session_range
{
    void   *base;
    size_t  size;
    BOOL    held;   /* reserved by the host, and kept for the main images */
    unsigned int owner;  /* the process whose main image opened such a range, 0 while it is closed */
    BOOL    window; /* or the window of a 32-bit process, the owner, with its guards (wow64_window.c) */
    BOOL    mapped; /* nobody had the addresses of such a window before */
};

static struct session_range session_ranges[SESSION_MAX_RANGES + PROCESS_SLOTS];  /* a window for each process */
static unsigned int session_range_count;
static UINT_PTR session_address_limit;  /* the limit of a session's addresses, or 0 without a session */
static struct wine_address_space_stats session_address_stats;


/***********************************************************************
 *           get_system_addr_space_limit
 *
 * Where the system says that the address space of this process ends.
 */
#ifdef __APPLE__
static UINT_PTR get_system_addr_space_limit(void)
{
    /* See MACH_VM_MAX_ADDRESS_RAW in xnu osfmk/mach/arm/vm_param.h */
    UINT_PTR limit = 0x7ffffe000000;
#if defined(__aarch64__) && defined(TASK_VM_INFO)
    /* the map of a process may end far below that: an iOS app's map ends at 63 GiB, or a
     * little above 448 GiB, depending on the system and on the app's entitlements */
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;

    memset( &info, 0, sizeof(info) );
    if (!task_info( mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count ) &&
        info.max_address > limit_4g && info.max_address < limit)
        limit = info.max_address;
#endif
    return limit;
}
#endif  /* __APPLE__ */


/***********************************************************************
 *           virtual_reserve_session_addresses
 *
 * Reserve the addresses of a session of Paneport's single-process mode, once, when the
 * session starts. limit is where the host says that its address space ends, or 0 for what
 * the system reports; budget is the size of the window, or 0 for the default; ranges holds
 * count pairs of the base and the size of the ranges that the host reserved for the session.
 * Returns FALSE when the ranges are not usable, or when the window would leave the host too
 * little; nothing stays reserved then.
 */
BOOL virtual_reserve_session_addresses( ULONG64 limit, ULONG64 budget, const ULONG64 *ranges, unsigned int count )
{
#if defined(__APPLE__) && defined(__aarch64__)
    const size_t align_mask = 0xffffff;  /* as reserve_area aligns above 4 GiB */
    UINT_PTR host_limit = get_system_addr_space_limit();
    vm_address_t address = limit_4g;
    ULONG64 taken = 0, room = 0;
    unsigned int i;

    if (session_address_limit) return FALSE;
    if (limit && limit < host_limit) host_limit = limit;
    host_limit &= ~granularity_mask;
    if (host_limit <= limit_4g) return FALSE;
    if (!budget) budget = host_limit <= ((UINT_PTR)64 << 30) ? (ULONG64)8 << 30 : (ULONG64)24 << 30;

    for (i = 0; i < count; i++)
    {
        ULONG64 base = ranges[2 * i], size = ranges[2 * i + 1];

        if (!size) continue;
        if (((base | size) & granularity_mask) || base < limit_4g || base + size < base ||
            base + size > host_limit || session_range_count == SESSION_MAX_RANGES)
        {
            session_range_count = 0;
            return FALSE;
        }
        session_ranges[session_range_count].base = (void *)(UINT_PTR)base;
        session_ranges[session_range_count].size = size;
        session_ranges[session_range_count].held = TRUE;
        session_range_count++;
        session_address_stats.host_bytes += size;
        taken += size;
    }

    while (address < host_limit)
    {
        vm_address_t region = address;
        vm_size_t region_size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t info_count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        vm_address_t hole = (address + align_mask) & ~(vm_address_t)align_mask;

        /* find the mapped region at or above the current address */
        if (vm_region_64( mach_task_self(), &region, &region_size, VM_REGION_BASIC_INFO_64,
                          (vm_region_info_t)&info, &info_count, &object ))
        {
            region = host_limit;
            region_size = 0;
        }
        if (region > host_limit) region = host_limit;

        if (hole < region)
        {
            size_t want = 0;

            BOOL usable = TRUE;

            if (taken < budget && session_range_count < SESSION_MAX_RANGES)
            {
                ULONG64 left = (budget - taken + align_mask) & ~(ULONG64)align_mask;

                want = (region - hole) & ~align_mask;
                if (want > left) want = left;
                if (want < SESSION_MIN_PIECE) want = 0;
            }
            if (want)
            {
                vm_address_t at = hole;

                if (!vm_map( mach_task_self(), &at, want, 0, VM_FLAGS_FIXED, MEMORY_OBJECT_NULL, 0, FALSE,
                             VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY ))
                {
                    session_ranges[session_range_count].base = (void *)hole;
                    session_ranges[session_range_count].size = want;
                    session_ranges[session_range_count].held = FALSE;
                    session_range_count++;
                    session_address_stats.pieces++;
                    session_address_stats.window_bytes += want;
                    taken += want;
                }
                else
                {
                    /* something took the range first, or the kernel keeps it: nobody has it */
                    want = 0;
                    usable = FALSE;
                }
            }
            if (usable) room += region - hole - want;
        }
        /* the walk ends once the window is whole and the host is known to have its room */
        if (room >= SESSION_HOST_ROOM && (taken >= budget || session_range_count == SESSION_MAX_RANGES)) break;
        if (region + region_size <= address) break;
        address = region + region_size;
    }

    session_address_stats.limit = host_limit;
    session_address_stats.budget = budget;
    session_address_stats.free_bytes = room;
    if (room < SESSION_HOST_ROOM)
    {
        for (i = 0; i < session_range_count; i++)
            if (!session_ranges[i].held)
                vm_deallocate( mach_task_self(), (vm_address_t)session_ranges[i].base, session_ranges[i].size );
        session_range_count = 0;
        return FALSE;
    }
    session_address_limit = host_limit;
#endif
    return TRUE;
}


/***********************************************************************
 *           virtual_get_address_space_stats
 */
void virtual_get_address_space_stats( struct wine_address_space_stats *stats )
{
    *stats = session_address_stats;
    stats->mutex_locks = virtual_mutex_locks;
    stats->mutex_waits = virtual_mutex_waits;
}


/***********************************************************************
 *           virtual_get_process_stats
 *
 * Any thread, one of no process too.
 */
void virtual_get_process_stats( const struct ntdll_process *process, struct wine_process_memory_stats *stats )
{
    *stats = owner_stats[process->unix_process.slot];
    stats->code_budget = process->code_budget;
}


/***********************************************************************
 *           change_range_state
 *
 * Give the parts of a range that have one state another one.
 */
static void change_range_state( const struct session_range *range, enum area_state old, enum area_state new )
{
    char *start = range->base, *end = start + range->size, *next;

    for ( ; start < end; start = next)
    {
        unsigned int area = find_mem_area( start );

        next = min( end, (char *)mem_area_end( area ));
        if (mem_area_state( area ) == old) set_mem_area_state( start, next - start, new );
    }
}


/***********************************************************************
 *           can_leave_base
 *
 * Whether a program does without the base that it prefers. The processes of single-process mode
 * share one address space, and nearly all 64-bit programs prefer the same base. One that Windows
 * moves at each start leaves it to one that has no relocations and can run nowhere else, such as
 * the game that a launcher starts.
 */
static BOOL can_leave_base( const struct pe_image_info *image )
{
    return paneport_mode && image->base >= limit_4g &&
           !(image->image_charact & (IMAGE_FILE_DLL | IMAGE_FILE_RELOCS_STRIPPED)) &&
           (image->dll_charact & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE);
}


/***********************************************************************
 *           open_session_range
 *
 * Open the range that the host reserved around the preferred base of a main image to the image's
 * process, right before the image is mapped. An EXE without relocations can be mapped nowhere
 * else, so until then the range is kept free of everything, and what the image leaves of it goes
 * to its process only: when that ends, the range has to be free for the next such image.
 * virtual_mutex must be held by caller.
 */
static void open_session_range( const struct pe_image_info *image )
{
    unsigned int i;

    if (can_leave_base( image )) return;
    for (i = 0; i < session_range_count; i++)
    {
        struct session_range *range = &session_ranges[i];

        if (!range->held || range->owner) continue;
        if (image->base < (ULONG_PTR)range->base || image->base - (ULONG_PTR)range->base >= range->size) continue;
        change_range_state( range, AREA_FREE, AREA_RESERVED );
        range->owner = get_process()->unix_process.slot;
    }
}


/***********************************************************************
 *           close_session_ranges
 *
 * Close the range that a process's main image opened, once the process has no view left. Another
 * process's view may lie there, if that asked for its address, and stays until its process ends.
 * A window is given back whole: no other process could have a view there, and the DOS area is
 * accessible without a view.
 * virtual_mutex must be held by caller.
 */
static void close_session_ranges( unsigned int owner )
{
    unsigned int i;

    for (i = 0; i < session_range_count; i++)
    {
        struct session_range *range = &session_ranges[i];

        if (!range->held || (range->owner && range->owner != owner)) continue;
        if (range->window)
        {
            if (range->mapped) munmap( range->base, range->size );
            else anon_mmap_fixed( range->base, range->size, PROT_NONE, MAP_NORESERVE );
            set_mem_area_state( range->base, range->size, range->mapped ? AREA_FREE : AREA_RESERVED );
            *range = session_ranges[--session_range_count];
            i--;
            continue;
        }
        change_range_state( range, AREA_RESERVED, AREA_FREE );
        range->owner = 0;
    }
}


/***********************************************************************
 *           map_session_area
 *
 * Map some space inside a reserved area, as map_reserved_area does, but not in a range that is kept
 * for the main image of another process, or that is its window. virtual_mutex must be held by caller.
 */
static void *map_session_area( char *start, char *end, size_t size, int top_down, int unix_prot,
                               size_t align_mask )
{
    unsigned int i;
    void *ptr;

    for (i = 0; i < session_range_count; i++)
    {
        const struct session_range *range = &session_ranges[i];
        char *low = range->base, *high = low + range->size;

        if (!range->held || start >= high || end <= low) continue;
        if (range->owner && range->owner == get_process()->unix_process.slot) continue;
        /* look on both sides of it */
        if (top_down)
        {
            if (end > high && (ptr = map_session_area( high, end, size, top_down, unix_prot, align_mask )))
                return ptr;
            return start < low ? map_session_area( start, low, size, top_down, unix_prot, align_mask ) : NULL;
        }
        if (start < low && (ptr = map_session_area( start, low, size, top_down, unix_prot, align_mask )))
            return ptr;
        return end > high ? map_session_area( high, end, size, top_down, unix_prot, align_mask ) : NULL;
    }
    return map_reserved_area( start, end, size, top_down, unix_prot, align_mask );
}


/***********************************************************************
 *           clip_to_windows
 *
 * Whether an address lies in the window of another 32-bit process, all of which is out of reach. A
 * range around the address ends where such a window begins, or is clipped to the one that it is in.
 * virtual_mutex must be held by caller.
 */
static BOOL clip_to_windows( char *addr, char **start, char **end )
{
    unsigned int i;
    BOOL ret = FALSE;

    for (i = 0; i < session_range_count; i++)
    {
        const struct session_range *range = &session_ranges[i];
        char *low = range->base, *high = low + range->size;

        if (!range->window || range->owner == get_process()->unix_process.slot) continue;
        if (addr >= high) *start = max( *start, high );
        else if (addr < low) *end = min( *end, low );
        else
        {
            *start = max( *start, low );
            *end = min( *end, high );
            ret = TRUE;
        }
    }
    return ret;
}

static BOOL is_other_window( const void *addr )
{
    char *start = NULL, *end = NULL;

    return clip_to_windows( (char *)addr, &start, &end );
}


/***********************************************************************
 *           is_closed_range
 *
 * Whether some of these addresses are kept for a main image that no process has mapped yet. Their
 * area says so too, but for the place of a view that another process kept there past the end of the
 * range's last owner and has freed since.
 * virtual_mutex must be held by caller.
 */
static BOOL is_closed_range( const char *start, const char *end )
{
    unsigned int i;

    for (i = 0; i < session_range_count; i++)
    {
        const struct session_range *range = &session_ranges[i];

        if (range->held && !range->owner && start < (char *)range->base + range->size &&
            end > (char *)range->base) return TRUE;
    }
    return FALSE;
}


/***********************************************************************
 *           virtual_take_window
 *
 * Reserve size bytes of host addresses at a multiple of size, with guard bytes on each side that
 * stay blocked, for the window of a 32-bit process, and return their address, or 0 when there is
 * no room. In a session of Paneport's single-process mode, addresses that nobody has are taken
 * first, so that the session's own window keeps its size, and the session's after that. Without
 * a session, Wine has reserved nearly everything, so its own come first.
 * In single-process mode the window is the current process's until that ends.
 * virtual_mutex must be held by caller.
 */
ULONG_PTR virtual_take_window( ULONG_PTR size, ULONG_PTR guard )
{
#ifdef _WIN64
    ULONG_PTR limit = (ULONG_PTR)min( user_space_limit, host_addr_space_limit );
    unsigned int pass;

    if (session_range_count == ARRAY_SIZE(session_ranges)) return 0;

    for (pass = 0; pass < 2; pass++)
    {
        enum area_state wanted = !session_address_limit == !pass ? AREA_RESERVED : AREA_FREE;
        ULONG_PTR base;

        for (base = size; base + size + guard <= limit; base += size)
        {
            char *start = (char *)base - guard;
            unsigned int i, area = find_mem_area( start );

            if (mem_area_state( area ) != wanted) continue;
            if ((char *)mem_area_end( area ) < start + size + 2 * guard) continue;
            for (i = 0; i < session_range_count; i++)  /* what is kept for the main images is no part of it */
                if (session_ranges[i].held && start < (char *)session_ranges[i].base + session_ranges[i].size &&
                    (char *)session_ranges[i].base < start + size + 2 * guard) break;
            if (i < session_range_count) continue;
            if (wanted == AREA_FREE &&
                anon_mmap_tryfixed( start, size + 2 * guard, PROT_NONE, MAP_NORESERVE ) == MAP_FAILED)
                continue;
            set_mem_area_state( start, size + 2 * guard, AREA_BLOCKED );
            set_mem_area_state( (char *)base + guard, size - guard, AREA_RESERVED );
            if (paneport_mode)
            {
                struct session_range *range = &session_ranges[session_range_count++];

                range->base   = start;
                range->size   = size + 2 * guard;
                range->held   = range->window = TRUE;
                range->mapped = (wanted == AREA_FREE);
                range->owner  = get_process()->unix_process.slot;
            }
            return base;
        }
    }
#endif
    return 0;
}


/***********************************************************************
 *           get_host_addr_space_limit
 */
static void *get_host_addr_space_limit(void)
{
#ifdef __APPLE__
    /* a session of Paneport's single-process mode has read the limit already, and the host
     * may have lowered it */
    if (session_address_limit) return (void *)session_address_limit;
    return (void *)get_system_addr_space_limit();
#elif defined _WIN64
    UINT_PTR addr = (UINT_PTR)1 << 63;

    while (addr >> 32)
    {
        void *ret = anon_mmap_tryfixed( (void *)addr, host_page_size, PROT_NONE, 0 );
        if (ret != MAP_FAILED)
        {
            munmap( ret, host_page_size );
            break;
        }
        else if (errno == EEXIST) break;
        addr >>= 1;
    }
    return (void *)((addr << 1) - (granularity_mask + 1));
#else
    if (__builtin_frame_address(0) < address_space_limit)
    {
        void *ret = anon_mmap_tryfixed( address_space_limit, host_page_size, PROT_NONE, MAP_NORESERVE );
        if (ret == MAP_FAILED && errno != EEXIST) return address_space_limit;
    }
    /* assume 4G space (and make sure that the last block is not available) */
    address_space_limit = (void *)0xffff0000;
    anon_mmap_tryfixed( address_space_limit, host_page_size, PROT_NONE, MAP_NORESERVE );
    return address_space_limit;
#endif
}

#ifdef __aarch64__

/***********************************************************************
 *           is_emulated_code
 *
 * Signal handlers call it too, so it takes no lock. The current process decides whether there is
 * anything to emulate: the code of a native process beside it has no bits in the map either.
 */
BOOL is_emulated_code( ULONG_PTR ptr )
{
    const struct file_view *view = ReadPointerAcquire( (void *const volatile *)&arm64ec_view );
    const UINT64 *map;
    ULONG_PTR page = ptr / page_size;
    if (!view || !is_arm64ec() || ptr >= (ULONG_PTR)user_space_limit) return FALSE;
    map = view->base;
    return !((map[page / 64] >> (page & 63)) & 1);
}


/***********************************************************************
 *           alloc_arm64ec_map
 */
static void alloc_arm64ec_map(void)
{
    unsigned int status;
    struct file_view *view;
    SIZE_T size = ((ULONG_PTR)address_space_limit + page_size) >> (page_shift + 3);  /* one bit per page */

    size = ROUND_SIZE( 0, size, host_page_mask );
    status = map_view( &view, NULL, size, MEM_TOP_DOWN, VPROT_READ | VPROT_COMMITTED, 0, 0, 0 );
    if (status)
    {
        ERR( "failed to allocate ARM64EC map: %08x\n", status );
        if (paneport_mode) paneport_fatal( "the ARM64EC code map could not be allocated" );
        exit(1);
    }
    share_view( view );
    InterlockedExchangePointer( (void **)&arm64ec_view, view );
}


/***********************************************************************
 *           update_arm64ec_ranges
 */
static void update_arm64ec_ranges( struct file_view *view, IMAGE_NT_HEADERS *nt,
                                   const IMAGE_DATA_DIRECTORY *dir, UINT *entry_point )
{
    const IMAGE_ARM64EC_METADATA *metadata;
    const IMAGE_CHPE_RANGE_ENTRY *map;
    char *base = view->base;
    const IMAGE_LOAD_CONFIG_DIRECTORY *cfg = (void *)(base + dir->VirtualAddress);
    ULONG i, size = min( dir->Size, cfg->Size );

    if (size <= offsetof( IMAGE_LOAD_CONFIG_DIRECTORY, CHPEMetadataPointer )) return;
    if (!cfg->CHPEMetadataPointer) return;
    if (!arm64ec_view) alloc_arm64ec_map();
    /* the process may have got its PEB before it, or another process, made the map */
    if (peb && !peb->EcCodeBitMap) peb->EcCodeBitMap = arm64ec_view->base;
    commit_arm64ec_map( view );
    metadata = (void *)(base + (cfg->CHPEMetadataPointer - nt->OptionalHeader.ImageBase));
    *entry_point = redirect_arm64ec_rva( base, nt->OptionalHeader.AddressOfEntryPoint, metadata );
    if (!metadata->CodeMap) return;
    map = (void *)(base + metadata->CodeMap);

    for (i = 0; i < metadata->CodeMapCount; i++)
    {
        if ((map[i].StartOffset & 0x3) != 1 /* arm64ec */) continue;
        set_arm64ec_range( base + (map[i].StartOffset & ~3), map[i].Length );
    }
}


/***********************************************************************
 *           apply_arm64x_relocations
 */
static void apply_arm64x_relocations( char *base, const IMAGE_BASE_RELOCATION *reloc, size_t size )
{
    const IMAGE_BASE_RELOCATION *reloc_end = (const IMAGE_BASE_RELOCATION *)((const char *)reloc + size);

    while (reloc < reloc_end - 1 && reloc->SizeOfBlock)
    {
        const USHORT *rel = (const USHORT *)(reloc + 1);
        const USHORT *rel_end = (const USHORT *)reloc + reloc->SizeOfBlock / sizeof(USHORT);
        char *page = image_write_ptr( base + reloc->VirtualAddress );

        while (rel < rel_end && *rel)
        {
            USHORT offset = *rel & 0xfff;
            USHORT type = (*rel >> 12) & 3;
            USHORT arg = *rel >> 14;
            int val;
            rel++;
            switch (type)
            {
            case IMAGE_DVRT_ARM64X_FIXUP_TYPE_ZEROFILL:
                memset( page + offset, 0, 1 << arg );
                break;
            case IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE:
                memcpy( page + offset, rel, 1 << arg );
                rel += (1 << arg) / sizeof(USHORT);
                break;
            case IMAGE_DVRT_ARM64X_FIXUP_TYPE_DELTA:
                val = (unsigned int)*rel++ * ((arg & 2) ? 8 : 4);
                if (arg & 1) val = -val;
                *(int *)(page + offset) += val;
                break;
            }
        }
        reloc = (const IMAGE_BASE_RELOCATION *)rel_end;
    }
}


/***********************************************************************
 *           update_arm64x_mapping
 */
static void update_arm64x_mapping( struct file_view *view, IMAGE_NT_HEADERS *nt,
                                   const IMAGE_DATA_DIRECTORY *dir, IMAGE_SECTION_HEADER *sections )
{
    const IMAGE_DYNAMIC_RELOCATION_TABLE *table;
    const char *ptr, *end;
    char *base = view->base;
    const IMAGE_LOAD_CONFIG_DIRECTORY *cfg = (void *)(base + dir->VirtualAddress);
    ULONG sec, offset, size = min( dir->Size, cfg->Size );

    if (size <= offsetof( IMAGE_LOAD_CONFIG_DIRECTORY, DynamicValueRelocTableSection )) return;
    offset = cfg->DynamicValueRelocTableOffset;
    sec = cfg->DynamicValueRelocTableSection;
    if (!sec || sec > nt->FileHeader.NumberOfSections) return;
    if (offset >= sections[sec - 1].Misc.VirtualSize) return;
    table = (const IMAGE_DYNAMIC_RELOCATION_TABLE *)(base + sections[sec - 1].VirtualAddress + offset);
    ptr = (const char *)(table + 1);
    end = ptr + table->Size;
    switch (table->Version)
    {
    case 1:
        while (ptr < end)
        {
            const IMAGE_DYNAMIC_RELOCATION64 *dyn = (const IMAGE_DYNAMIC_RELOCATION64 *)ptr;
            if (dyn->Symbol == IMAGE_DYNAMIC_RELOCATION_ARM64X)
            {
                apply_arm64x_relocations( base, (const IMAGE_BASE_RELOCATION *)(dyn + 1),
                                          dyn->BaseRelocSize );
                break;
            }
            ptr += sizeof(*dyn) + dyn->BaseRelocSize;
        }
        break;
    case 2:
        while (ptr < end)
        {
            const IMAGE_DYNAMIC_RELOCATION64_V2 *dyn = (const IMAGE_DYNAMIC_RELOCATION64_V2 *)ptr;
            if (dyn->Symbol == IMAGE_DYNAMIC_RELOCATION_ARM64X)
            {
                apply_arm64x_relocations( base, (const IMAGE_BASE_RELOCATION *)(dyn + 1),
                                          dyn->FixupInfoSize );
                break;
            }
            ptr += dyn->HeaderSize + dyn->FixupInfoSize;
        }
        break;
    default:
        FIXME( "unsupported version %u\n", table->Version );
        break;
    }
}

#endif  /* __aarch64__ */

/***********************************************************************
 *           get_data_dir
 */
static IMAGE_DATA_DIRECTORY *get_data_dir( IMAGE_NT_HEADERS *nt, SIZE_T total_size, ULONG dir )
{
    IMAGE_DATA_DIRECTORY *data;

    switch (nt->OptionalHeader.Magic)
    {
    case IMAGE_NT_OPTIONAL_HDR64_MAGIC:
        if (dir >= ((IMAGE_NT_HEADERS64 *)nt)->OptionalHeader.NumberOfRvaAndSizes) return NULL;
        data = &((IMAGE_NT_HEADERS64 *)nt)->OptionalHeader.DataDirectory[dir];
        break;
    case IMAGE_NT_OPTIONAL_HDR32_MAGIC:
        if (dir >= ((IMAGE_NT_HEADERS32 *)nt)->OptionalHeader.NumberOfRvaAndSizes) return NULL;
        data = &((IMAGE_NT_HEADERS32 *)nt)->OptionalHeader.DataDirectory[dir];
        break;
    default:
        return NULL;
    }
    if (!data->Size) return NULL;
    if (!data->VirtualAddress) return NULL;
    if (data->VirtualAddress >= total_size) return NULL;
    if (data->Size > total_size - data->VirtualAddress) return NULL;
    return data;
}


/***********************************************************************
 *           process_relocation_block
 *
 * Reimplementation of LdrProcessRelocationBlock.
 */
static IMAGE_BASE_RELOCATION *process_relocation_block( char *page, IMAGE_BASE_RELOCATION *rel,
                                                        INT_PTR delta )
{
    USHORT *reloc = (USHORT *)(rel + 1);
    unsigned int count;

    for (count = (rel->SizeOfBlock - sizeof(*rel)) / sizeof(USHORT); count; count--, reloc++)
    {
        USHORT offset = *reloc & 0xfff;
        switch (*reloc >> 12)
        {
        case IMAGE_REL_BASED_ABSOLUTE:
            break;
        case IMAGE_REL_BASED_HIGH:
            *(short *)(page + offset) += HIWORD(delta);
            break;
        case IMAGE_REL_BASED_LOW:
            *(short *)(page + offset) += LOWORD(delta);
            break;
        case IMAGE_REL_BASED_HIGHLOW:
            *(int *)(page + offset) += delta;
            break;
        case IMAGE_REL_BASED_DIR64:
            *(INT64 *)(page + offset) += delta;
            break;
        case IMAGE_REL_BASED_THUMB_MOV32:
        {
            DWORD *inst = (DWORD *)(page + offset);
            WORD lo = ((inst[0] << 1) & 0x0800) + ((inst[0] << 12) & 0xf000) +
                      ((inst[0] >> 20) & 0x0700) + ((inst[0] >> 16) & 0x00ff);
            WORD hi = ((inst[1] << 1) & 0x0800) + ((inst[1] << 12) & 0xf000) +
                      ((inst[1] >> 20) & 0x0700) + ((inst[1] >> 16) & 0x00ff);
            DWORD imm = MAKELONG( lo, hi ) + delta;

            lo = LOWORD( imm );
            hi = HIWORD( imm );
            inst[0] = (inst[0] & 0x8f00fbf0) + ((lo >> 1) & 0x0400) + ((lo >> 12) & 0x000f) +
                                               ((lo << 20) & 0x70000000) + ((lo << 16) & 0xff0000);
            inst[1] = (inst[1] & 0x8f00fbf0) + ((hi >> 1) & 0x0400) + ((hi >> 12) & 0x000f) +
                                               ((hi << 20) & 0x70000000) + ((hi << 16) & 0xff0000);
            break;
        }
        default:
            FIXME( "Unknown/unsupported relocation %x\n", *reloc );
            return NULL;
        }
    }
    return (IMAGE_BASE_RELOCATION *)reloc;  /* return address of next block */
}


/***********************************************************************
 *           map_image_into_view
 *
 * Map an executable (PE format) image into an existing view.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS map_image_into_view( struct file_view *view, const UNICODE_STRING *nt_name, int fd,
                                     struct pe_image_info *image_info, USHORT machine,
                                     int shared_fd, BOOL removable )
{
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    IMAGE_SECTION_HEADER *sections = NULL, *sec;
    IMAGE_DATA_DIRECTORY *imports, *dir;
    NTSTATUS status = STATUS_CONFLICTING_ADDRESSES;
    int i;
    off_t pos;
    struct stat st;
    char *header_end;
    char *ptr = view->base;
    SIZE_T header_size, header_map_size, total_size = view->size;
    SIZE_T align_mask = max( image_info->alignment - 1, page_mask );
    INT_PTR delta;

    TRACE_(module)( "mapping PE file %s at %p-%p\n", debugstr_us(nt_name), ptr, ptr + total_size );

    /* map the header */

    fstat( fd, &st );
    header_size = min( image_info->header_size, st.st_size );
    header_map_size = min( image_info->header_map_size, ROUND_SIZE( 0, st.st_size, host_page_mask ));
    if ((status = map_pe_header( view->base, header_size, header_map_size, fd, &removable )))
        return status;

    status = STATUS_INVALID_IMAGE_FORMAT;  /* generic error */
    dos = (IMAGE_DOS_HEADER *)ptr;
    nt = (IMAGE_NT_HEADERS *)(ptr + dos->e_lfanew);
    header_end = ptr + ROUND_SIZE( 0, header_size, align_mask );
    memset( ptr + header_size, 0, header_end - (ptr + header_size) );
    if ((char *)(nt + 1) > header_end) return status;
    sec = IMAGE_FIRST_SECTION( nt );
    if ((char *)(sec + nt->FileHeader.NumberOfSections) > header_end) return status;
    if ((char *)(sec + nt->FileHeader.NumberOfSections) > ptr + image_info->header_map_size)
    {
        /* copy section data since it will get overwritten by a section mapping */
        if (!(sections = malloc( sizeof(*sections) * nt->FileHeader.NumberOfSections )))
            return STATUS_NO_MEMORY;
        memcpy( sections, sec, sizeof(*sections) * nt->FileHeader.NumberOfSections );
        sec = sections;
    }
    imports = get_data_dir( nt, total_size, IMAGE_DIRECTORY_ENTRY_IMPORT );

    /* check for non page-aligned binary */

    if (image_info->image_flags & IMAGE_FLAGS_ImageMappedFlat)
    {
        /* unaligned sections, this happens for native subsystem binaries */
        /* in that case Windows simply maps in the whole file */

        total_size = min( total_size, ROUND_SIZE( 0, st.st_size, page_mask ));
        if (map_file_into_view( view, fd, 0, total_size, 0, VPROT_COMMITTED | VPROT_READ | VPROT_WRITECOPY,
                                removable ) != STATUS_SUCCESS) goto done;

        /* check that all sections are loaded at the right offset */
        if (nt->OptionalHeader.FileAlignment != nt->OptionalHeader.SectionAlignment) goto done;
        for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
        {
            if (sec[i].VirtualAddress != sec[i].PointerToRawData)
                goto done;  /* Windows refuses to load in that case too */
        }

        /* set the image protections */
        set_vprot( view, ptr, total_size, VPROT_COMMITTED | VPROT_READ | VPROT_WRITECOPY | VPROT_EXEC );

        /* no relocations are performed on non page-aligned binaries */
        status = STATUS_SUCCESS;
        goto done;
    }


    /* map all the sections */

    for (i = pos = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        static const SIZE_T sector_align = 0x1ff;
        SIZE_T map_size, file_start, file_size, end;

        if (!sec[i].Misc.VirtualSize)
            map_size = ROUND_SIZE( 0, sec[i].SizeOfRawData, align_mask );
        else
            map_size = ROUND_SIZE( 0, sec[i].Misc.VirtualSize, align_mask );

        /* file positions are rounded to sector boundaries regardless of OptionalHeader.FileAlignment */
        file_start = sec[i].PointerToRawData & ~sector_align;
        file_size = ROUND_SIZE( sec[i].PointerToRawData, sec[i].SizeOfRawData, sector_align );
        if (file_size > map_size) file_size = map_size;

        /* a few sanity checks */
        end = sec[i].VirtualAddress + ROUND_SIZE( sec[i].VirtualAddress, map_size, align_mask );
        if (sec[i].VirtualAddress > total_size || end > total_size || end < sec[i].VirtualAddress)
        {
            WARN_(module)( "%s section %.8s too large (%x+%lx/%lx)\n",
                           debugstr_us(nt_name), sec[i].Name, sec[i].VirtualAddress, map_size, total_size );
            goto done;
        }

        if ((sec[i].Characteristics & IMAGE_SCN_MEM_SHARED) &&
            (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE))
        {
            BOOL shared = can_share_file_range( view, sec[i].VirtualAddress, map_size, pos );

            TRACE_(module)( "%s mapping shared section %.8s at %p off %x (%x) size %lx (%lx) flags %x\n",
                            debugstr_us(nt_name), sec[i].Name, ptr + sec[i].VirtualAddress,
                            sec[i].PointerToRawData, (int)pos, file_size, map_size,
                            sec[i].Characteristics );
            /* Programs align their sections to 4 KiB, and a host page may be larger. A section that
             * has a host page in common with another one cannot be a shared mapping. Refusing the
             * image would keep the program from starting, so this process gets a copy of the section:
             * a program that looks there for other instances of itself finds none. */
            if (!shared)
                FIXME_(module)( "%s shared section %.8s does not lie on host pages, so other processes do not see its data\n",
                                debugstr_us(nt_name), sec[i].Name );
            if (map_file_into_view( view, shared_fd, sec[i].VirtualAddress, map_size, pos,
                                    VPROT_COMMITTED | VPROT_READ | (shared ? VPROT_WRITE : VPROT_WRITECOPY),
                                    FALSE ) != STATUS_SUCCESS)
            {
                ERR_(module)( "Could not map %s shared section %.8s\n", debugstr_us(nt_name), sec[i].Name );
                goto done;
            }

            /* check if the import directory falls inside this section */
            if (shared && imports && imports->VirtualAddress >= sec[i].VirtualAddress &&
                imports->VirtualAddress < sec[i].VirtualAddress + map_size)
            {
                UINT_PTR base = imports->VirtualAddress & ~host_page_mask;
                UINT_PTR end = base + ROUND_SIZE( imports->VirtualAddress, imports->Size, host_page_mask );
                if (end > sec[i].VirtualAddress + map_size) end = sec[i].VirtualAddress + map_size;
                if (end > base)
                    map_file_into_view( view, shared_fd, base, end - base,
                                        pos + (base - sec[i].VirtualAddress),
                                        VPROT_COMMITTED | VPROT_READ | VPROT_WRITECOPY, FALSE );
            }
            pos += map_size;
            continue;
        }

        TRACE_(module)( "mapping %s section %.8s at %p off %x size %x virt %x flags %x\n",
                        debugstr_us(nt_name), sec[i].Name, ptr + sec[i].VirtualAddress,
                        sec[i].PointerToRawData, sec[i].SizeOfRawData,
                        sec[i].Misc.VirtualSize, sec[i].Characteristics );

        if (!sec[i].PointerToRawData || !file_size) continue;

        /* Note: if the section is not aligned properly map_file_into_view will magically
         *       fall back to read(), so we don't need to check anything here.
         */
        end = file_start + file_size;
        if (sec[i].PointerToRawData >= st.st_size ||
            end > ((st.st_size + sector_align) & ~sector_align) ||
            end < file_start ||
            map_file_into_view( view, fd, sec[i].VirtualAddress, file_size, file_start,
                                VPROT_COMMITTED | VPROT_READ | VPROT_WRITECOPY,
                                removable ) != STATUS_SUCCESS)
        {
            ERR_(module)( "Could not map %s section %.8s, file probably truncated\n",
                          debugstr_us(nt_name), sec[i].Name );
            goto done;
        }

        if (file_size & align_mask)
        {
            end = ROUND_SIZE( 0, file_size, align_mask );
            if (end > map_size) end = map_size;
            TRACE_(module)("clearing %p - %p\n",
                           ptr + sec[i].VirtualAddress + file_size,
                           ptr + sec[i].VirtualAddress + end );
            memset( ptr + sec[i].VirtualAddress + file_size, 0, end - file_size );
        }
    }

#ifdef __aarch64__
    if ((dir = get_data_dir( nt, total_size, IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG )))
    {
        if (image_info->machine == IMAGE_FILE_MACHINE_ARM64 &&
            (machine == IMAGE_FILE_MACHINE_AMD64 ||
             (!machine && main_image_info.Machine == IMAGE_FILE_MACHINE_AMD64)))
        {
            update_arm64x_mapping( view, nt, dir, sec );
            /* reload changed machine from NT header */
            image_info->machine = nt->FileHeader.Machine;
        }
        if (image_info->machine == IMAGE_FILE_MACHINE_AMD64)
            update_arm64ec_ranges( view, nt, dir, &image_info->entry_point );
    }
#endif
    if (machine && machine != nt->FileHeader.Machine)
    {
        status = STATUS_NOT_SUPPORTED;
        goto done;
    }

    /* relocate to dynamic base */

    if (image_info->map_addr && (delta = image_info->map_addr - image_info->base))
    {
        TRACE_(module)( "relocating %s dynamic base %lx -> %lx mapped at %p\n", debugstr_us(nt_name),
                        (ULONG_PTR)image_info->base, (ULONG_PTR)image_info->map_addr, ptr );

        if (nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC)
            ((IMAGE_NT_HEADERS64 *)nt)->OptionalHeader.ImageBase = image_info->map_addr;
        else
            ((IMAGE_NT_HEADERS32 *)nt)->OptionalHeader.ImageBase = image_info->map_addr;

        if ((dir = get_data_dir( nt, total_size, IMAGE_DIRECTORY_ENTRY_BASERELOC )))
        {
            IMAGE_BASE_RELOCATION *rel = (IMAGE_BASE_RELOCATION *)(ptr + dir->VirtualAddress);
            IMAGE_BASE_RELOCATION *end = (IMAGE_BASE_RELOCATION *)((char *)rel + dir->Size);

            while (rel && rel < end - 1 && rel->SizeOfBlock && rel->VirtualAddress < total_size)
                rel = process_relocation_block( ptr + rel->VirtualAddress, rel, delta );
        }
    }

    /* set the image protections */

    /* First track all the section protections, then apply them. This ensures
     * that on hosts with a page size larger than the Windows one, the union
     * of protections within a host page is computed from the final values, so
     * that an executable page is never also writable (which macOS ARM64
     * rejects with W^X enforcement).
     *
     * Note that this only works when executable and writable sections do not
     * share a host page, i.e. when the image section alignment is at least the
     * host page size (16KB on Apple Silicon). ARM64 Windows binaries are
     * required to use such an alignment. A PE whose executable and writable
     * sections land in the same host page would need an executable and
     * writable page at once, which macOS W^X enforcement refuses; the only
     * alternative would be to toggle the page between RX and RW on every
     * access, which is unusable since a writable data section is written
     * continuously while the code on the same page runs. Such binaries simply
     * cannot be loaded on this platform. */
    set_vprot_track( view, ptr, ROUND_SIZE( 0, header_size, align_mask ), VPROT_COMMITTED | VPROT_READ );
    for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        SIZE_T size;
        BYTE vprot = VPROT_COMMITTED;

        if (sec[i].Misc.VirtualSize)
            size = ROUND_SIZE( sec[i].VirtualAddress, sec[i].Misc.VirtualSize, align_mask );
        else
            size = ROUND_SIZE( sec[i].VirtualAddress, sec[i].SizeOfRawData, align_mask );

        if (sec[i].Characteristics & IMAGE_SCN_MEM_READ)    vprot |= VPROT_READ;
        if (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE)   vprot |= VPROT_WRITECOPY;
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) vprot |= VPROT_EXEC;

        set_vprot_track( view, ptr + sec[i].VirtualAddress, size, vprot );
    }

    mprotect_range( ptr, ROUND_SIZE( 0, header_size, align_mask ), 0, 0 );
    for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        SIZE_T size;

        if (sec[i].Misc.VirtualSize)
            size = ROUND_SIZE( sec[i].VirtualAddress, sec[i].Misc.VirtualSize, align_mask );
        else
            size = ROUND_SIZE( sec[i].VirtualAddress, sec[i].SizeOfRawData, align_mask );

        if (mprotect_range( ptr + sec[i].VirtualAddress, size, 0, 0 ) && (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE))
            ERR( "failed to set %08x protection on %s section %.8s, noexec filesystem?\n",
                 sec[i].Characteristics, debugstr_us(nt_name), sec[i].Name );
    }
#ifdef VALGRIND_LOAD_PDB_DEBUGINFO
    VALGRIND_LOAD_PDB_DEBUGINFO(fd, ptr, total_size, ptr - (char *)wine_server_get_ptr( image_info->base ));
#endif
    status = STATUS_SUCCESS;

done:
    free( sections );
    return status;
}


#ifdef __aarch64__

/* The maximum protection that a page of data keeps. It is read-write, and not read-only for the
 * pages of read-only sections, because the loader makes such a page writable for a moment, to
 * patch the import table or a relocation in it, and a maximum that is lower would refuse that. */
#define POOL_DATA_MAX_PROT  (PROT_READ | PROT_WRITE)

/***********************************************************************
 *           set_pool_image_pages
 *
 * Give the host pages of a range of an image in the JIT code pool their kind, in place: no
 * page is replaced or unmapped. Every page is cleared first, through the alias, since the pool's
 * pages may hold what an earlier use left: the host's check wrote into some, and an image of the
 * same file that was unmapped has left its own. A page of data is then made readable and
 * writable where it lies, and its maximum protection is lowered to that, so that it is never
 * executable again. A page of native code keeps its protection, read and execute, and its
 * maximum is lowered to that: the loader writes it through the alias.
 *
 * The call that makes a page of data writable decides the load, since nothing could write the
 * page without it: a refusal is logged as an error, and the status is
 * STATUS_INVALID_PAGE_PROTECTION. A refusal to lower a maximum is counted and logged as a
 * warning, and the image still loads, since the protection that counts is the current one. The
 * maximum is asked for again every time a slot is taken again, so that a refusal is retried.
 *
 * Fails with STATUS_INVALID_IMAGE_FORMAT when a page already has the other kind, in this image
 * or in an earlier use of the slot: native code cannot share a host page with data, which can
 * never run code. virtual_mutex must be held by caller.
 */
static NTSTATUS set_pool_image_pages( struct file_view *view, BYTE *kinds, size_t start, size_t size, BYTE kind )
{
    struct jit_pool_region *region = find_jit_pool_region( view->base, view->size );
    char *base = view->base;
    size_t first = start / host_page_size;
    size_t last = (start + size + host_page_mask) / host_page_size;
    size_t limit = (view->size + host_page_mask) / host_page_size;
    size_t i, run;
    int code;

    if (!region || first >= limit) return STATUS_INVALID_IMAGE_FORMAT;
    if (last > limit) last = limit;

    for (i = first; i < last; i++)
    {
        BYTE before = jit_pool_page_kind( region, base + i * host_page_size );

        if (kinds[i] != POOL_PAGE_NONE && kinds[i] != kind) return STATUS_INVALID_IMAGE_FORMAT;
        if (before != POOL_PAGE_NONE && before != kind) return STATUS_INVALID_IMAGE_FORMAT;
    }
    for (i = first; i < last; i = run)
    {
        char *addr = base + i * host_page_size;
        size_t offset = addr - region->exec;
        size_t len;

        if (kinds[i] != POOL_PAGE_NONE)
        {
            run = i + 1;
            continue;
        }
        for (run = i; run < last && kinds[run] == POOL_PAGE_NONE; run++) kinds[run] = kind;
        len = (run - i) * host_page_size;
        memset( region->write + offset, 0, len );

        if (kind == POOL_PAGE_CODE)
        {
            code = jit_pool_protect( JIT_POOL_CALL_MAX_CODE, addr, len, PROT_READ | PROT_EXEC, TRUE );
            if (code) jit_pool_report( FALSE, JIT_POOL_CALL_MAX_CODE, addr, len, code );
            else jit_pool_stats.image_maxima_lowered += run - i;
        }
        else
        {
            /* the current protection first, which the maximum that the page has now allows, and
             * only then the maximum, which can never be raised again */
            code = jit_pool_protect( JIT_POOL_CALL_CURRENT, addr, len, PROT_READ | PROT_WRITE, FALSE );
            if (code)
            {
                jit_pool_report( TRUE, JIT_POOL_CALL_CURRENT, addr, len, code );
                return STATUS_INVALID_PAGE_PROTECTION;
            }
            code = jit_pool_protect( JIT_POOL_CALL_MAX_DATA, addr, len, POOL_DATA_MAX_PROT, TRUE );
            if (code) jit_pool_report( FALSE, JIT_POOL_CALL_MAX_DATA, addr, len, code );
            else jit_pool_stats.image_maxima_lowered += run - i;
            jit_pool_stats.image_data_pages += run - i;
        }
        memset( region->image_kind + (offset >> page_shift), kind, len >> page_shift );
    }
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           is_pool_image_data
 *
 * Whether a range of an image in the JIT code pool lies in pages that are loaded as data.
 */
static BOOL is_pool_image_data( const struct file_view *view, const BYTE *kinds, size_t start, size_t size )
{
    size_t i;

    if (!size || start >= view->size || size > view->size - start) return FALSE;
    for (i = start / host_page_size; i <= (start + size - 1) / host_page_size; i++)
        if (kinds[i] != POOL_PAGE_DATA) return FALSE;
    return TRUE;
}


/***********************************************************************
 *           get_pool_image_code_map
 *
 * Find the code map of a hybrid image whose header and non-executable sections are loaded:
 * the ranges of its ARM64, ARM64EC and x86-64 code. Returns NULL for an image without one.
 */
static const IMAGE_CHPE_RANGE_ENTRY *get_pool_image_code_map( struct file_view *view, const BYTE *kinds,
                                                              IMAGE_NT_HEADERS *nt, ULONG *count )
{
    const IMAGE_LOAD_CONFIG_DIRECTORY *cfg;
    const IMAGE_ARM64EC_METADATA *metadata;
    const IMAGE_DATA_DIRECTORY *dir;
    char *base = view->base;
    ULONG_PTR rva;
    ULONG size;

    if (!(dir = get_data_dir( nt, view->size, IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG ))) return NULL;
    if (!is_pool_image_data( view, kinds, dir->VirtualAddress, dir->Size )) return NULL;
    if (dir->Size < sizeof(cfg->Size)) return NULL;
    cfg = (const IMAGE_LOAD_CONFIG_DIRECTORY *)(base + dir->VirtualAddress);
    size = min( dir->Size, cfg->Size );
    if (size <= offsetof( IMAGE_LOAD_CONFIG_DIRECTORY, CHPEMetadataPointer )) return NULL;
    if (!cfg->CHPEMetadataPointer) return NULL;
    rva = cfg->CHPEMetadataPointer - nt->OptionalHeader.ImageBase;
    if (!is_pool_image_data( view, kinds, rva, sizeof(*metadata) )) return NULL;
    metadata = (const IMAGE_ARM64EC_METADATA *)(base + rva);
    if (!metadata->CodeMap || !metadata->CodeMapCount) return NULL;
    if (metadata->CodeMapCount > view->size / sizeof(IMAGE_CHPE_RANGE_ENTRY)) return NULL;
    if (!is_pool_image_data( view, kinds, metadata->CodeMap,
                             metadata->CodeMapCount * sizeof(IMAGE_CHPE_RANGE_ENTRY) )) return NULL;
    *count = metadata->CodeMapCount;
    return (const IMAGE_CHPE_RANGE_ENTRY *)(base + metadata->CodeMap);
}


/***********************************************************************
 *           is_native_code_section
 *
 * Whether a section holds code that the host runs itself: it is executable and, by the code
 * map of a hybrid image, does not hold x86-64 code only. A section of x86-64 code only, such
 * as the export thunks of an ARM64X file, is data to the translator, and stays writable for a
 * guest that patches it.
 */
static BOOL is_native_code_section( const IMAGE_SECTION_HEADER *sec, size_t map_size,
                                    const IMAGE_CHPE_RANGE_ENTRY *map, ULONG count )
{
    BOOL emulated = FALSE;
    ULONG i;

    if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) return FALSE;
    if (!map) return TRUE;
    for (i = 0; i < count; i++)
    {
        ULONG64 start = map[i].StartOffset & ~3;

        if (start >= (ULONG64)sec->VirtualAddress + map_size || start + map[i].Length <= sec->VirtualAddress)
            continue;
        if ((map[i].StartOffset & 3) != 2 /* x86-64 */) return TRUE;
        emulated = TRUE;
    }
    /* a section that the map does not name counts as native */
    return !emulated;
}


/***********************************************************************
 *           map_image_into_pool_view
 *
 * Map an image of the native machine into its view in the JIT code pool.
 * virtual_mutex must be held by caller.
 *
 * The header and the sections without native code are loaded into pool pages that are made
 * read-write in place, the sections of native code through the alias. The image is always
 * relocated here, to where it is, before any protection is set: its native code cannot be
 * written later, so nothing is left for the PE side to relocate.
 */
static NTSTATUS map_image_into_pool_view( struct file_view *view, const UNICODE_STRING *nt_name, int fd,
                                          struct pe_image_info *image_info, USHORT machine )
{
    struct jit_image_slot *slot = find_jit_image_slot( view->base );
    const IMAGE_CHPE_RANGE_ENTRY *code_map = NULL;
    IMAGE_SECTION_HEADER *sec = NULL;
    IMAGE_DATA_DIRECTORY *dir;
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    NTSTATUS status = STATUS_INVALID_IMAGE_FORMAT;
    struct stat st;
    char *ptr = view->base;
    char *alias = jit_pool_write_address( view->base, view->size );
    char *header_end;
    SIZE_T header_size, total_size = view->size;
    SIZE_T align_mask = max( image_info->alignment - 1, page_mask );
    SIZE_T host_pages = (total_size + host_page_mask) / host_page_size;
    SIZE_T code_size = 0, page, run;
    ULONG code_map_count = 0;
    BYTE *kinds;
    INT_PTR delta;
    int i, pass;

    TRACE_(module)( "mapping PE file %s at %p-%p in the JIT code pool\n", debugstr_us(nt_name), ptr, ptr + total_size );

    /* a file that is mapped flat has no section of its own for its code */
    if (image_info->image_flags & IMAGE_FLAGS_ImageMappedFlat) return status;
    if (!slot || !alias || fstat( fd, &st ))
    {
        paneport_pool_log( TRUE, "jit pool: no slot, alias or file status for the image at %p", ptr );
        return status;
    }
    if (!(kinds = calloc( host_pages, 1 )))
    {
        paneport_pool_log( TRUE, "jit pool: no memory for the host pages of the image at %p", ptr );
        return STATUS_NO_MEMORY;
    }

    /* the header */

    header_size = min( image_info->header_size, st.st_size );
    if (header_size < sizeof(*dos) || ROUND_SIZE( 0, header_size, align_mask ) > total_size) goto done;
    if ((status = set_pool_image_pages( view, kinds, 0, ROUND_SIZE( 0, header_size, align_mask ), POOL_PAGE_DATA )))
        goto done;
    status = STATUS_INVALID_IMAGE_FORMAT;
    if (pread( fd, ptr, header_size, 0 ) != (ssize_t)header_size) goto done;
    dos = (IMAGE_DOS_HEADER *)ptr;
    header_end = ptr + ROUND_SIZE( 0, header_size, align_mask );
    if (dos->e_lfanew < 0 || (SIZE_T)dos->e_lfanew > header_size) goto done;
    nt = (IMAGE_NT_HEADERS *)(ptr + dos->e_lfanew);
    if ((char *)(nt + 1) > header_end) goto done;
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) goto done;
    if ((char *)(IMAGE_FIRST_SECTION( nt ) + nt->FileHeader.NumberOfSections) > header_end) goto done;
    if (!(sec = malloc( sizeof(*sec) * (nt->FileHeader.NumberOfSections + 1) )))
    {
        paneport_pool_log( TRUE, "jit pool: no memory for the sections of the image at %p", ptr );
        status = STATUS_NO_MEMORY;
        goto done;
    }
    memcpy( sec, IMAGE_FIRST_SECTION( nt ), sizeof(*sec) * nt->FileHeader.NumberOfSections );

    /* the sections: first those that cannot hold code, among which the code map lies, then
     * the executable ones, each as native code or as data by the code map */

    for (pass = 0; pass < 2; pass++)
    {
        if (pass) code_map = get_pool_image_code_map( view, kinds, nt, &code_map_count );

        for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
        {
            static const SIZE_T sector_align = 0x1ff;
            SIZE_T map_size, file_start, file_size, end;
            BOOL native;

            if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) != !pass) continue;

            if (!sec[i].Misc.VirtualSize)
                map_size = ROUND_SIZE( 0, sec[i].SizeOfRawData, align_mask );
            else
                map_size = ROUND_SIZE( 0, sec[i].Misc.VirtualSize, align_mask );

            /* file positions are rounded to sector boundaries regardless of OptionalHeader.FileAlignment */
            file_start = sec[i].PointerToRawData & ~sector_align;
            file_size = ROUND_SIZE( sec[i].PointerToRawData, sec[i].SizeOfRawData, sector_align );
            if (file_size > map_size) file_size = map_size;

            end = sec[i].VirtualAddress + ROUND_SIZE( sec[i].VirtualAddress, map_size, align_mask );
            if (sec[i].VirtualAddress > total_size || end > total_size || end < sec[i].VirtualAddress)
            {
                WARN_(module)( "%s section %.8s too large (%x+%lx/%lx)\n",
                               debugstr_us(nt_name), sec[i].Name, sec[i].VirtualAddress, map_size, total_size );
                goto done;
            }
            if ((sec[i].Characteristics & IMAGE_SCN_MEM_SHARED) &&
                (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE))
            {
                ERR_(module)( "%s has the shared section %.8s, which an image in the JIT code pool cannot have\n",
                              debugstr_us(nt_name), sec[i].Name );
                status = STATUS_NOT_SUPPORTED;
                goto done;
            }
            if (!map_size) continue;

            native = is_native_code_section( &sec[i], map_size, code_map, code_map_count );
            if ((status = set_pool_image_pages( view, kinds, sec[i].VirtualAddress, map_size,
                                                native ? POOL_PAGE_CODE : POOL_PAGE_DATA )))
            {
                if (status == STATUS_INVALID_IMAGE_FORMAT)
                    ERR_(module)( "%s section %.8s shares a host page with %s, which the JIT code pool cannot hold\n",
                                  debugstr_us(nt_name), sec[i].Name, native ? "data" : "native code" );
                goto done;
            }
            status = STATUS_INVALID_IMAGE_FORMAT;

            TRACE_(module)( "loading %s section %.8s at %p off %x size %x virt %x flags %x as %s\n",
                            debugstr_us(nt_name), sec[i].Name, ptr + sec[i].VirtualAddress,
                            sec[i].PointerToRawData, sec[i].SizeOfRawData,
                            sec[i].Misc.VirtualSize, sec[i].Characteristics, native ? "native code" : "data" );

            if (!sec[i].PointerToRawData || !file_size) continue;

            end = file_start + file_size;
            if (sec[i].PointerToRawData >= st.st_size ||
                end > ((st.st_size + sector_align) & ~sector_align) ||
                end < file_start ||
                pread( fd, (native ? alias : ptr) + sec[i].VirtualAddress, file_size, file_start ) < 0)
            {
                ERR_(module)( "Could not load %s section %.8s, file probably truncated\n",
                              debugstr_us(nt_name), sec[i].Name );
                goto done;
            }
        }
    }

    /* what no section covers holds no code either */

    for (page = 0; page < host_pages; page++)
    {
        if (kinds[page] == POOL_PAGE_CODE) code_size += host_page_size;
        if (kinds[page] != POOL_PAGE_NONE) continue;
        if ((status = set_pool_image_pages( view, kinds, page * host_page_size, host_page_size, POOL_PAGE_DATA )))
            goto done;
    }
    status = STATUS_INVALID_IMAGE_FORMAT;

    if ((dir = get_data_dir( nt, total_size, IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG )))
    {
        if (image_info->machine == IMAGE_FILE_MACHINE_ARM64 &&
            (machine == IMAGE_FILE_MACHINE_AMD64 ||
             (!machine && main_image_info.Machine == IMAGE_FILE_MACHINE_AMD64)))
        {
            update_arm64x_mapping( view, nt, dir, sec );
            /* reload changed machine from NT header */
            image_info->machine = nt->FileHeader.Machine;
        }
        if (image_info->machine == IMAGE_FILE_MACHINE_AMD64)
            update_arm64ec_ranges( view, nt, dir, &image_info->entry_point );
    }
    if (machine && machine != nt->FileHeader.Machine)
    {
        status = STATUS_NOT_SUPPORTED;
        goto done;
    }

    /* relocate to where the image is */

    if ((delta = (ULONG_PTR)ptr - image_info->base))
    {
        if (nt->FileHeader.Characteristics & IMAGE_FILE_RELOCS_STRIPPED)
        {
            ERR_(module)( "%s has no relocations, so it cannot be placed in the JIT code pool\n", debugstr_us(nt_name) );
            status = STATUS_CONFLICTING_ADDRESSES;
            goto done;
        }
        TRACE_(module)( "relocating %s from %lx to %p\n", debugstr_us(nt_name), (ULONG_PTR)image_info->base, ptr );

        nt->OptionalHeader.ImageBase = (ULONG_PTR)ptr;
        if ((dir = get_data_dir( nt, total_size, IMAGE_DIRECTORY_ENTRY_BASERELOC )))
        {
            IMAGE_BASE_RELOCATION *rel = (IMAGE_BASE_RELOCATION *)(ptr + dir->VirtualAddress);
            IMAGE_BASE_RELOCATION *end = (IMAGE_BASE_RELOCATION *)((char *)rel + dir->Size);

            while (rel && rel < end - 1 && rel->SizeOfBlock && rel->VirtualAddress < total_size)
                rel = process_relocation_block( image_write_ptr( ptr + rel->VirtualAddress ), rel, delta );
        }
    }

    /* set the image protections: the pages of native code keep theirs, readable and
     * executable, and their view records the sections' as bookkeeping only */

    set_vprot_track( view, ptr, ROUND_SIZE( 0, header_size, align_mask ), VPROT_COMMITTED | VPROT_READ );
    for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        SIZE_T size;
        BYTE vprot = VPROT_COMMITTED;

        if (sec[i].Misc.VirtualSize)
            size = ROUND_SIZE( sec[i].VirtualAddress, sec[i].Misc.VirtualSize, align_mask );
        else
            size = ROUND_SIZE( sec[i].VirtualAddress, sec[i].SizeOfRawData, align_mask );

        if (sec[i].Characteristics & IMAGE_SCN_MEM_READ)    vprot |= VPROT_READ;
        if (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE)   vprot |= VPROT_WRITECOPY;
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) vprot |= VPROT_EXEC;

        set_vprot_track( view, ptr + sec[i].VirtualAddress, size, vprot );
    }
    /* a page of data that stays read-write is no breach of anything, so the load goes on */
    if (mprotect_range( ptr, total_size, 0, 0 ))
    {
        int err = errno;

        ERR( "failed to set the protections of %s in the JIT code pool\n", debugstr_us(nt_name) );
        paneport_pool_log( FALSE, "jit pool: the protections of an image could not be set (errno %d)", err );
    }

    /* the code that was written through the alias runs from here on */

    for (page = 0; page < host_pages; page = run)
    {
        if (kinds[page] != POOL_PAGE_CODE)
        {
            run = page + 1;
            continue;
        }
        for (run = page; run < host_pages && kinds[run] == POOL_PAGE_CODE; run++) /* nothing */;
#ifdef __APPLE__
        sys_icache_invalidate( ptr + page * host_page_size, (run - page) * host_page_size );
#elif defined(HAVE___CLEAR_CACHE)
        __clear_cache( ptr + page * host_page_size, ptr + run * host_page_size );
#endif
    }

    slot->code_size = code_size;
    jit_pool_stats.image_code_bytes += code_size;
    if (jit_pool_stats.image_code_bytes > jit_pool_stats.image_code_peak_bytes)
        jit_pool_stats.image_code_peak_bytes = jit_pool_stats.image_code_bytes;
    status = STATUS_SUCCESS;

done:
    free( sec );
    free( kinds );
    return status;
}


/***********************************************************************
 *           map_pool_image_view
 *
 * Create the view of an image of the native machine in the JIT code pool, at the execute
 * address of the slot that its file has there, or of a new one.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS map_pool_image_view( struct file_view **view_ret, SIZE_T size, int fd )
{
    unsigned int vprot = SEC_IMAGE | SEC_FILE | VPROT_COMMITTED | VPROT_READ | VPROT_EXEC | VPROT_WRITECOPY;
    struct jit_image_slot *slot;
    struct stat st;
    NTSTATUS status;

    if (fstat( fd, &st )) return STATUS_INVALID_IMAGE_FORMAT;
    if (!(slot = jit_pool_alloc_image( size, &st )))
    {
        ERR( "the JIT code pool has no room for an image of %p bytes (%s bytes of images, %s of generated code)\n",
             (void *)size, wine_dbgstr_longlong( jit_pool_stats.image_slot_bytes ),
             wine_dbgstr_longlong( jit_pool_stats.code_bytes ));
        paneport_pool_log( TRUE, "jit pool: no room in the %u image regions for an image of %llu bytes "
                           "(%llu bytes of image slots, %llu of generated code, %u regions)",
                           jit_pool_image_regions, (unsigned long long)size,
                           (unsigned long long)jit_pool_stats.image_slot_bytes,
                           (unsigned long long)jit_pool_stats.code_bytes, jit_pool_count );
        return STATUS_NO_MEMORY;
    }
    if ((status = create_view( view_ret, slot->base, size, vprot | VPROT_POOL_IMAGE )))
    {
        paneport_pool_log( TRUE, "jit pool: the view of an image at %p could not be created (status %x)",
                           slot->base, (unsigned int)status );
        jit_pool_release_image( slot->base, size );
        return status;
    }
    TRACE( "got JIT code pool mem %p-%p for an image\n", slot->base, slot->base + size );
    return STATUS_SUCCESS;
}

#endif  /* __aarch64__ */


/***********************************************************************
 *             free_pe_mapping_info
 */
static void free_pe_mapping_info( struct pe_mapping_info *info )
{
    if (info->shared_file) NtClose( info->shared_file );
    free( info );
}


/***********************************************************************
 *             get_mapping_info
 */
static unsigned int get_mapping_info( HANDLE handle, ACCESS_MASK access, unsigned int *sec_flags,
                                      mem_size_t *full_size, struct pe_mapping_info **info_ret )
{
    struct pe_mapping_info *info;
    SIZE_T total, size = 2048;
    unsigned int status;

    *info_ret = NULL;
    for (;;)
    {
        if (!(info = malloc( offsetof(struct pe_mapping_info, image) + size ))) return STATUS_NO_MEMORY;

        SERVER_START_REQ( get_mapping_info )
        {
            req->handle = wine_server_obj_handle( handle );
            req->access = access;
            wine_server_set_reply( req, &info->image, size );
            status = wine_server_call( req );
            *sec_flags   = reply->flags;
            *full_size   = reply->size;
            total        = reply->total;
            info->shared_file = wine_server_ptr_handle( reply->shared_file );
            info->version_len = reply->ver_len;
            info->nt_name.Length = info->nt_name.MaximumLength = reply->name_len;
        }
        SERVER_END_REQ;
        if (!status && total <= size) break;
        free_pe_mapping_info( info );
        if (status) return status;
        size = total;
    }

    if (total)
    {
        info->version_res     = info->data;
        info->nt_name.Buffer  = (WCHAR *)(info->data + info->version_len);
        info->exp_name.Buffer = info->data + info->version_len + info->nt_name.Length;
        info->exp_name.Length = total - sizeof(info->image) - info->version_len - info->nt_name.Length;
        info->exp_name.MaximumLength = info->exp_name.Length;
        *info_ret = info;
    }
    else free_pe_mapping_info( info );

    return STATUS_SUCCESS;
}


/***********************************************************************
 *             map_image_view
 *
 * Map a view for a PE image at an appropriate address.
 */
static NTSTATUS map_image_view( struct file_view **view_ret, struct pe_image_info *image_info, SIZE_T size,
                                ULONG_PTR limit_low, ULONG_PTR limit_high, ULONG alloc_type )
{
    unsigned int vprot = SEC_IMAGE | SEC_FILE | VPROT_COMMITTED | VPROT_READ | VPROT_EXEC | VPROT_WRITECOPY;
    void *base;
    NTSTATUS status;
    ULONG_PTR start, end;
    BOOL top_down = (image_info->image_charact & IMAGE_FILE_DLL) &&
                    (image_info->image_flags & IMAGE_FLAGS_ImageDynamicallyRelocated);

    /* the main image of a 32-bit process comes before every other image */
    if (!is_machine_64bit( image_info->machine ) && is_wow64() && (status = wow64_window_reserve()))
        return status;

    limit_low = max( limit_low, (ULONG_PTR)address_space_start );  /* make sure the DOS area remains free */
    if (!limit_high) limit_high = (ULONG_PTR)user_space_limit;

    /* first try the specified base */

    if (image_info->map_addr)
    {
        base = wine_server_get_ptr( image_info->map_addr );
        if ((ULONG_PTR)base != image_info->map_addr) base = NULL;
    }
    else
    {
        base = wine_server_get_ptr( image_info->base );
        if ((ULONG_PTR)base != image_info->base || can_leave_base( image_info )) base = NULL;
    }
    if (base)
    {
        status = map_view( view_ret, base, size, alloc_type, vprot, limit_low, limit_high, 0 );
        if (!status) return status;
    }

    /* then some appropriate address range */

    if (image_info->base >= limit_4g)
    {
        start = max( limit_low, limit_4g );
        end = limit_high;
    }
    else
    {
        start = limit_low;
        end = min( limit_high, get_wow_user_space_limit() );
    }
    if (start < end && (start != limit_low || end != limit_high))
    {
        status = map_view( view_ret, NULL, size, top_down ? MEM_TOP_DOWN : 0, vprot, start, end, 0 );
        if (!status) return status;
    }

    /* then any suitable address */

    return map_view( view_ret, NULL, size, top_down ? MEM_TOP_DOWN : 0, vprot, limit_low, limit_high, 0 );
}


/***********************************************************************
 *             virtual_map_image
 *
 * Map a PE image section into memory.
 */
static NTSTATUS virtual_map_image( HANDLE mapping, void **addr_ptr, SIZE_T *size_ptr,
                                   ULONG_PTR limit_low, ULONG_PTR limit_high, ULONG alloc_type,
                                   struct pe_mapping_info *pe_mapping, USHORT machine,
                                   BOOL is_builtin, off_t offset)
{
    int unix_fd = -1, needs_close;
    int shared_fd = -1, shared_needs_close = 0;
    SIZE_T size = pe_mapping->image.map_size;
    struct file_view *view;
    unsigned int status;
    sigset_t sigset;
#ifdef __aarch64__
    /* with the host's JIT code pool, an image whose code the host runs itself lies in the pool */
    const BOOL pool_image = jit_pool_count && (pe_mapping->image.machine == IMAGE_FILE_MACHINE_ARM64 ||
                                               pe_mapping->image.is_hybrid);
#else
    const BOOL pool_image = FALSE;
#endif

    if (offset >= size)
        return STATUS_INVALID_PARAMETER;

    if ((status = server_get_unix_fd( mapping, 0, &unix_fd, &needs_close, NULL, NULL )))
        return status;

    if (pe_mapping->shared_file &&
        ((status = server_get_unix_fd( pe_mapping->shared_file, FILE_READ_DATA|FILE_WRITE_DATA,
                                       &shared_fd, &shared_needs_close, NULL, NULL ))))
    {
        if (needs_close) close( unix_fd );
        return status;
    }

    if (!pe_mapping->image.map_addr &&
        (pe_mapping->image.image_charact & IMAGE_FILE_DLL) &&
        (pe_mapping->image.image_flags & IMAGE_FLAGS_ImageDynamicallyRelocated))
    {
        SERVER_START_REQ( get_image_map_address )
        {
            req->handle = wine_server_obj_handle( mapping );
            if (!wine_server_call( req )) pe_mapping->image.map_addr = reply->addr;
        }
        SERVER_END_REQ;
    }

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    /* an image in the pool lies where its slot is, whatever base it prefers */
    if (addr_ptr == &main_module && !pool_image) open_session_range( &pe_mapping->image );

#ifdef __aarch64__
    /* the pool's addresses are given, and a view of it is unmapped as a whole */
    if (pool_image && (offset || (alloc_type & MEM_REPLACE_PLACEHOLDER))) status = STATUS_NOT_SUPPORTED;
    else if (pool_image) status = map_pool_image_view( &view, size, unix_fd );
    else
#endif
    status = map_image_view( &view, &pe_mapping->image, size, limit_low, limit_high, alloc_type );
    if (status) goto done;

#ifdef __aarch64__
    if (pool_image)
        status = map_image_into_pool_view( view, &pe_mapping->nt_name, unix_fd, &pe_mapping->image, machine );
    else
#endif
    status = map_image_into_view( view, &pe_mapping->nt_name, unix_fd, &pe_mapping->image,
                                  machine, shared_fd, needs_close );
    if (status == STATUS_SUCCESS)
    {
        if (offset)
        {
            free_pages( view, view->base, offset );
            size -= offset;
        }

        pe_mapping->image.base = wine_server_client_ptr( view->base );
        SERVER_START_REQ( map_image_view )
        {
            req->mapping = wine_server_obj_handle( mapping );
            req->base    = pe_mapping->image.base;
            req->size    = size;
            req->entry   = pe_mapping->image.entry_point;
            req->machine = pe_mapping->image.machine;
            req->offset  = offset;
            status = wine_server_call( req );
        }
        SERVER_END_REQ;
        /* an image in the pool is relocated to where it is, with nothing left to the PE side */
        if (pool_image && status == STATUS_IMAGE_NOT_AT_BASE) status = STATUS_SUCCESS;
    }
    if (NT_SUCCESS(status))
    {
        if (is_builtin && !offset) add_builtin_module( view->base, NULL );
        *addr_ptr = view->base;
        *size_ptr = size;
        VIRTUAL_DEBUG_DUMP_VIEW( view );
    }
    else delete_view( view );

done:
    /* before the unlock, at which a thread that has been ended leaves */
    if (needs_close) close( unix_fd );
    if (shared_needs_close) close( shared_fd );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *             virtual_map_section
 *
 * Map a file section into memory.
 */
static unsigned int virtual_map_section( HANDLE handle, PVOID *addr_ptr, ULONG_PTR limit_low,
                                         ULONG_PTR limit_high, SIZE_T commit_size,
                                         const LARGE_INTEGER *offset_ptr, SIZE_T *size_ptr,
                                         ULONG alloc_type, ULONG protect, USHORT machine )
{
    unsigned int res;
    mem_size_t full_size;
    ACCESS_MASK access;
    SIZE_T size;
    struct pe_mapping_info *pe_mapping;
    void *base;
    int unix_handle = -1, needs_close;
    unsigned int vprot, sec_flags;
    struct file_view *view;
    LARGE_INTEGER offset;
    sigset_t sigset;

    switch(protect)
    {
    case PAGE_NOACCESS:
    case PAGE_READONLY:
    case PAGE_WRITECOPY:
        access = SECTION_MAP_READ;
        break;
    case PAGE_READWRITE:
        access = SECTION_MAP_WRITE;
        break;
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_WRITECOPY:
        access = SECTION_MAP_READ | SECTION_MAP_EXECUTE;
        break;
    case PAGE_EXECUTE_READWRITE:
        access = SECTION_MAP_WRITE | SECTION_MAP_EXECUTE;
        break;
    default:
        return STATUS_INVALID_PAGE_PROTECTION;
    }

    res = get_mapping_info( handle, access, &sec_flags, &full_size, &pe_mapping );
    if (res) return res;

    offset.QuadPart = offset_ptr ? offset_ptr->QuadPart : 0;

    if (pe_mapping)
    {
        SECTION_IMAGE_INFORMATION info;
        ULONG64 prev = 0;
        struct thread_data *data = get_thread_data();
        TEB64 *teb64 = get_teb64( data->teb );

        if (teb64)
        {
            prev = teb64->Tib.ArbitraryUserPointer;
            teb64->Tib.ArbitraryUserPointer = PtrToUlong(data->teb->Tib.ArbitraryUserPointer);
        }
        /* check if we can replace that mapping with the builtin */
        res = load_builtin( pe_mapping, machine, &info, addr_ptr, size_ptr,
                            limit_low, limit_high, offset.QuadPart );
        if (res == STATUS_IMAGE_ALREADY_LOADED)
            res = virtual_map_image( handle, addr_ptr, size_ptr, limit_low, limit_high,
                                     alloc_type, pe_mapping, machine, FALSE, offset.QuadPart );
        free_pe_mapping_info( pe_mapping );
        if (teb64) teb64->Tib.ArbitraryUserPointer = prev;
        return res;
    }

    base = *addr_ptr;
    if (offset.QuadPart >= full_size) return STATUS_INVALID_PARAMETER;
    if (*size_ptr)
    {
        size = *size_ptr;
        if (size > full_size - offset.QuadPart) return STATUS_INVALID_VIEW_SIZE;
    }
    else
    {
        size = full_size - offset.QuadPart;
        if (size != full_size - offset.QuadPart)  /* truncated */
        {
            WARN( "Files larger than 4Gb (%s) not supported on this platform\n",
                  wine_dbgstr_longlong(full_size) );
            return STATUS_INVALID_PARAMETER;
        }
    }
    if (!(size = ROUND_SIZE( 0, size, page_mask ))) return STATUS_INVALID_PARAMETER;  /* wrap-around */

    get_vprot_flags( protect, &vprot, FALSE );
    vprot |= sec_flags;
    if (!(sec_flags & SEC_RESERVE)) vprot |= VPROT_COMMITTED;

    if ((res = server_get_unix_fd( handle, 0, &unix_handle, &needs_close, NULL, NULL ))) return res;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    res = map_view( &view, base, size, alloc_type, vprot, limit_low, limit_high, 0 );
    if (res) goto done;

    TRACE( "handle=%p size=%lx offset=%s\n", handle, size, wine_dbgstr_longlong(offset.QuadPart) );
    res = map_file_into_view( view, unix_handle, 0, size, offset.QuadPart, vprot, needs_close );
    if (res == STATUS_SUCCESS)
    {
        /* file mappings must always be accessible */
        mprotect_range( view->base, view->size, VPROT_COMMITTED, 0 );

        SERVER_START_REQ( map_view )
        {
            req->mapping = wine_server_obj_handle( handle );
            req->access  = access;
            req->base    = wine_server_client_ptr( view->base );
            req->size    = size;
            req->start   = offset.QuadPart;
            res = wine_server_call( req );
        }
        SERVER_END_REQ;
    }
    else ERR( "mapping %p %lx %s failed\n", view->base, size, wine_dbgstr_longlong(offset.QuadPart) );

    if (NT_SUCCESS(res))
    {
        *addr_ptr = view->base;
        *size_ptr = size;
        VIRTUAL_DEBUG_DUMP_VIEW( view );
    }
    else delete_view( view );

done:
    if (needs_close) close( unix_handle );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return res;
}


/***********************************************************************
 *           virtual_init
 *
 * What every process of the Unix process shares. What a process has of its own is set up in
 * virtual_alloc_first_thread_data and virtual_alloc_first_teb.
 */
void virtual_init(void)
{
    void * const low_64k = (void *)0x10000;
    const struct preload_info **preload_info_ptr = dlsym( RTLD_DEFAULT, "wine_main_preload_info" );
    const struct preload_info *preload_info = preload_info_ptr ? *preload_info_ptr : NULL;

    init_thread_data_key();
    init_virtual_mutex();

#ifdef __aarch64__
    host_page_size = sysconf( _SC_PAGESIZE );
    host_page_mask = host_page_size - 1;
    TRACE( "host page size: %uk\n", (UINT)host_page_size / 1024 );
#endif
    host_addr_space_limit = get_host_addr_space_limit();
    TRACE( "host addr space limit: %p\n", host_addr_space_limit );

    mem_areas = anon_mmap_alloc( mem_areas_size * sizeof(*mem_areas), PROT_READ | PROT_WRITE );
    memcpy( mem_areas, initial_mem_areas, mem_areas_count * sizeof(*mem_areas) );

    if (preload_info) for (int i = 0; preload_info[i].size; i++)
    {
        void *addr = preload_info[i].addr;
        size_t size = preload_info[i].size;

        dos_space_start = min( dos_space_start, addr );
        if (addr < low_64k)
        {
            size -= (char *)low_64k - (char *)addr;
            addr = low_64k;
        }
        set_mem_area_state( addr, size, AREA_RESERVED );
    }
    else if (is_win64)
    {
#if defined(__APPLE__) && defined(__aarch64__)
        /* On Apple Silicon the low 4GB is the kernel page zero, the dyld shared
         * cache occupies ~6-12GB, and 64-448GB is kernel-reserved. Reserve the
         * usable ranges that Windows images and top-down allocations need;
         * unmappable ranges are skipped by reserve_area(). */
        if (paneport_mode && session_address_limit)
        {
            /* the session reserved its bounded window when it started; the ranges that the
             * host reserved for main images come into use when such an image is mapped. Nothing
             * is reserved above the kernel's ranges beside it: the map of an iOS app may end a
             * few GiB above them, and all of that would be taken */
            for (unsigned int i = 0; i < session_range_count; i++)
            {
                if (session_ranges[i].held) continue;
                set_mem_area_state( session_ranges[i].base, session_ranges[i].size, AREA_RESERVED );
            }
        }
        else
        {
            reserve_area( (void *)0x000000010000, (void *)0x1000000000 );
            reserve_area( (void *)0x7000000000, (void *)0x600000000000 );
        }
#else
        reserve_area( (void *)0x00010000, (void *)0x200000000 );
#endif
    }
    else
    {
        reserve_area( (void *)0x00010000, (void *)0x40000000 );
        reserve_area( (void *)0x7f000000, (void *)0x7fff0000 );
    }

    if (is_win64) /* top-down area */
    {
        void *start = (void *)0x7ff000000000;
        void *end = (void *)0x7ff600000000;

        if (start > host_addr_space_limit)
        {
            end = ROUND_ADDR( host_addr_space_limit, limit_4g - 1 );
            start = (char *)end - limit_4g;
        }
        reserve_area( start, end );
    }

#ifdef _WIN64
    pages_vprot_size = ((size_t)host_addr_space_limit >> page_shift >> pages_vprot_shift) + 1;
    pages_vprot = calloc( pages_vprot_size, sizeof(*pages_vprot) );
#else
    pages_vprot = anon_mmap_alloc( 1U << (32 - page_shift), PROT_READ | PROT_WRITE );
#endif
    assert( pages_vprot != MAP_FAILED );
    view_block_start = anon_mmap_alloc( view_block_size, PROT_READ | PROT_WRITE );
    view_block_end = view_block_start + view_block_size / sizeof(*view_block_start);
    assert( view_block_start != MAP_FAILED );
    wine_rb_init( &views_tree, compare_view );
    kernel_writewatch_init();
}


/***********************************************************************
 *           get_host_page_size
 */
UINT_PTR get_host_page_size(void)
{
    return host_page_size;
}


/***********************************************************************
 *           virtual_get_system_info
 */
void virtual_get_system_info( SYSTEM_BASIC_INFORMATION *info, BOOL wow64 )
{
#if defined(HAVE_SYSINFO) \
    && defined(HAVE_STRUCT_SYSINFO_TOTALRAM) && defined(HAVE_STRUCT_SYSINFO_MEM_UNIT)
    struct sysinfo sinfo;

    if (!sysinfo(&sinfo))
    {
        ULONG64 total = (ULONG64)sinfo.totalram * sinfo.mem_unit;
        info->MmHighestPhysicalPage = max(1, total / page_size);
    }
#elif defined(__APPLE__)
    /* sysconf(_SC_PHYS_PAGES) is buggy on macOS: in a 32-bit process, it
     * returns an error on Macs with >4GB of RAM.
     */
    INT64 memsize;
    size_t len = sizeof(memsize);

    if (!sysctlbyname( "hw.memsize", &memsize, &len, NULL, 0 ))
        info->MmHighestPhysicalPage = max(1, memsize / page_size);
#elif defined(_SC_PHYS_PAGES)
    LONG64 phys_pages = sysconf( _SC_PHYS_PAGES );

    info->MmHighestPhysicalPage = max(1, phys_pages);
#else
    info->MmHighestPhysicalPage = 0x7fffffff / page_size;
#endif
    /* Paneport's single-process mode reports the physical memory that the host derived from the
     * app's memory limit, so that what Windows code sizes itself by fits the limit */
    if (paneport_mode && paneport_physical_memory)
        info->MmHighestPhysicalPage = paneport_physical_memory / page_size + 1;

    info->unknown                 = 0;
    info->KeMaximumIncrement      = 0;  /* FIXME */
    info->PageSize                = page_size;
    info->MmLowestPhysicalPage    = 1;
    info->MmNumberOfPhysicalPages = info->MmHighestPhysicalPage - info->MmLowestPhysicalPage;
    info->AllocationGranularity   = granularity_mask + 1;
    info->LowestUserAddress       = (void *)0x10000;
    info->ActiveProcessorsAffinityMask = get_system_affinity_mask();
    info->NumberOfProcessors      = cpu_count;
    if (wow64) info->HighestUserAddress = (char *)get_wow_user_space_limit() - 1;
    else info->HighestUserAddress = (char *)user_space_limit - 1;
}


/***********************************************************************
 *           virtual_map_builtin_module
 */
NTSTATUS virtual_map_builtin_module( HANDLE mapping, void **module, SIZE_T *size,
                                     SECTION_IMAGE_INFORMATION *info, ULONG_PTR limit_low,
                                     ULONG_PTR limit_high, WORD machine, BOOL prefer_native, off_t offset )
{
    mem_size_t full_size;
    unsigned int sec_flags;
    struct pe_mapping_info *pe_mapping;
    NTSTATUS status;

    if ((status = get_mapping_info( mapping, SECTION_MAP_READ, &sec_flags, &full_size, &pe_mapping )))
        return status;

    if (!pe_mapping) return STATUS_INVALID_PARAMETER;

    *module = NULL;
    *size = 0;

    if (!pe_mapping->image.wine_builtin) /* ignore non-builtins */
    {
        if (!pe_mapping->image.wine_fakedll)
            WARN_(module)( "%s found in WINEDLLPATH but not a builtin, ignoring\n",
                           debugstr_us(&pe_mapping->nt_name) );
        status = STATUS_DLL_NOT_FOUND;
    }
    else if (prefer_native && (pe_mapping->image.dll_charact & IMAGE_DLLCHARACTERISTICS_PREFER_NATIVE))
    {
        TRACE_(module)( "%s has prefer-native flag, ignoring builtin\n",
                        debugstr_us(&pe_mapping->nt_name) );
        status = STATUS_IMAGE_ALREADY_LOADED;
    }
    else
    {
        status = virtual_map_image( mapping, module, size, limit_low, limit_high, 0,
                                    pe_mapping, machine, TRUE, offset );
        virtual_fill_image_information( &pe_mapping->image, info );
    }

    free_pe_mapping_info( pe_mapping );
    return status;
}


/***********************************************************************
 *           virtual_map_main_module
 */
NTSTATUS virtual_map_main_module( HANDLE mapping, USHORT machine )
{
    unsigned int status;
    mem_size_t full_size;
    unsigned int sec_flags;
    struct pe_mapping_info *pe_mapping;
    SIZE_T size = 0;
    ULONG_PTR limit_high = 0;

    if ((status = get_mapping_info( mapping, SECTION_MAP_READ, &sec_flags, &full_size, &pe_mapping )))
        return status;

    if (!pe_mapping) return STATUS_INVALID_PARAMETER;

    if (!is_machine_64bit( pe_mapping->image.machine )) limit_high = (limit_2g - 1) & ~granularity_mask;
    main_module = NULL;

    /* check if we can replace that mapping with the builtin */
    status = load_builtin( pe_mapping, machine, &main_image_info, &main_module, &size, 0, limit_high, 0 );
    if (status == STATUS_IMAGE_ALREADY_LOADED)
    {
        status = virtual_map_image( mapping, &main_module, &size, 0, limit_high, 0,
                                    pe_mapping, machine, FALSE, 0 );
        virtual_fill_image_information( &pe_mapping->image, &main_image_info );
    }
    free_pe_mapping_info( pe_mapping );
    return status;
}


/***********************************************************************
 *           virtual_create_builtin_view
 */
NTSTATUS virtual_create_builtin_view( void *module, const UNICODE_STRING *nt_name,
                                      struct pe_image_info *info, void *so_handle )
{
    NTSTATUS status;
    sigset_t sigset;
    IMAGE_DOS_HEADER *dos = module;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((char *)dos + dos->e_lfanew);
    SIZE_T size = info->map_size;
    IMAGE_SECTION_HEADER *sec;
    struct file_view *view;
    void *base = wine_server_get_ptr( info->base );
    int i;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    status = create_view( &view, base, size, SEC_IMAGE | SEC_FILE | VPROT_SYSTEM |
                          VPROT_COMMITTED | VPROT_READ | VPROT_WRITECOPY | VPROT_EXEC );
    if (!status)
    {
        TRACE( "created %p-%p for %s\n", base, (char *)base + size, debugstr_us(nt_name) );

        /* The PE header is always read-only, no write, no execute. */
        set_page_vprot( base, page_size, VPROT_COMMITTED | VPROT_READ );

        sec = IMAGE_FIRST_SECTION( nt );
        for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
        {
            BYTE flags = VPROT_COMMITTED;

            if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) flags |= VPROT_EXEC;
            if (sec[i].Characteristics & IMAGE_SCN_MEM_READ) flags |= VPROT_READ;
            if (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) flags |= VPROT_WRITE;
            set_page_vprot( (char *)base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, flags );
        }

        SERVER_START_REQ( map_builtin_view )
        {
            wine_server_add_data( req, info, sizeof(*info) );
            wine_server_add_data( req, nt_name->Buffer, nt_name->Length );
            status = wine_server_call( req );
        }
        SERVER_END_REQ;

        if (!status)
        {
            add_builtin_module( view->base, so_handle );
            VIRTUAL_DEBUG_DUMP_VIEW( view );
            if (is_beyond_limit( base, size, working_set_limit )) working_set_limit = address_space_limit;
        }
        else delete_view( view );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    return status;
}


/***********************************************************************
 *           virtual_relocate_module
 */
NTSTATUS virtual_relocate_module( void *module )
{
    char *ptr = module;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(ptr + ((IMAGE_DOS_HEADER *)module)->e_lfanew);
    IMAGE_DATA_DIRECTORY *relocs;
    IMAGE_BASE_RELOCATION *rel, *end;
    IMAGE_SECTION_HEADER *sec;
    ULONG total_size = ROUND_SIZE( 0, nt->OptionalHeader.SizeOfImage, page_mask );
    ULONG *protect_old, i;
    ULONG_PTR image_base;
    INT_PTR delta;

    if (nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        image_base = ((const IMAGE_NT_HEADERS64 *)nt)->OptionalHeader.ImageBase;
    else
        image_base = ((const IMAGE_NT_HEADERS32 *)nt)->OptionalHeader.ImageBase;


    /* the base of a 32-bit image is an address of its process */
    if (is_wow64_window_ptr( module )) image_base += user_space_wow_base;
    if (!(delta = (ULONG_PTR)module - image_base)) return STATUS_SUCCESS;

    if (nt->FileHeader.Characteristics & IMAGE_FILE_RELOCS_STRIPPED)
    {
        ERR( "Need to relocate module from %p to %p, but relocation records are stripped\n",
             (void *)image_base, module );
        return STATUS_CONFLICTING_ADDRESSES;
    }

    TRACE( "%p -> %p\n", (void *)image_base, module );

    if (!(relocs = get_data_dir( nt, total_size, IMAGE_DIRECTORY_ENTRY_BASERELOC ))) return STATUS_SUCCESS;

    if (!(protect_old = malloc( nt->FileHeader.NumberOfSections * sizeof(*protect_old ))))
        return STATUS_NO_MEMORY;

    sec = IMAGE_FIRST_SECTION( nt );
    for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        void *addr = (char *)module + sec[i].VirtualAddress;
        SIZE_T size = sec[i].SizeOfRawData;
        NtProtectVirtualMemory( NtCurrentProcess(), &addr, &size, PAGE_READWRITE, &protect_old[i] );
    }


    rel = (IMAGE_BASE_RELOCATION *)((char *)module + relocs->VirtualAddress);
    end = (IMAGE_BASE_RELOCATION *)((char *)rel + relocs->Size);

    while (rel && rel < end - 1 && rel->SizeOfBlock && rel->VirtualAddress < total_size)
        rel = process_relocation_block( (char *)module + rel->VirtualAddress, rel, delta );

    for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        void *addr = (char *)module + sec[i].VirtualAddress;
        SIZE_T size = sec[i].SizeOfRawData;
        NtProtectVirtualMemory( NtCurrentProcess(), &addr, &size, protect_old[i], &protect_old[i] );
    }
    free( protect_old );
    return STATUS_SUCCESS;
}


/* set some initial values in a new TEB */
static void init_teb( struct thread_data *data, void *ptr )
{
    TEB *teb = ptr;

#ifdef _WIN64
    if (wow_peb)
    {
        TEB32 *teb32 = (TEB32 *)((char *)ptr + teb_offset);

        teb32->Peb = PtrToUlong( wow_peb );
        teb32->Tib.Self = PtrToUlong( teb32 );
        teb32->Tib.ExceptionList = ~0u;
        teb32->Tib.FiberData = 0x1e00;
        teb32->ClientId.UniqueProcess = data->process->pid;
        teb32->ClientId.UniqueThread  = data->tid;
        teb32->ActivationContextStackPointer = PtrToUlong( &teb32->ActivationContextStack );
        teb32->ActivationContextStack.FrameListCache.Flink =
            teb32->ActivationContextStack.FrameListCache.Blink =
                PtrToUlong( &teb32->ActivationContextStack.FrameListCache );
        teb32->StaticUnicodeString.Buffer = PtrToUlong( teb32->StaticUnicodeBuffer );
        teb32->StaticUnicodeString.MaximumLength = sizeof( teb32->StaticUnicodeBuffer );
        teb32->RealClientId  = teb32->ClientId;
        teb32->GdiBatchCount = PtrToUlong( teb );
        teb32->WowTebOffset  = -teb_offset;
        teb->Tib.ExceptionList = (void *)teb32;
        teb->WowTebOffset = teb_offset;
    }
#else
    if (wow_peb)
    {
        TEB64 *teb64 = ptr;

        teb = (TEB *)((char *)ptr + teb_offset);
        teb64->Peb = PtrToUlong( wow_peb );
        teb64->Tib.Self = PtrToUlong( teb64 );
        teb64->Tib.ExceptionList = PtrToUlong( teb );
        teb64->Tib.FiberData = 0x1e00;
        teb64->ClientId.UniqueProcess = data->process->pid;
        teb64->ClientId.UniqueThread  = data->tid;
        teb64->ActivationContextStackPointer = PtrToUlong( &teb64->ActivationContextStack );
        teb64->ActivationContextStack.FrameListCache.Flink =
            teb64->ActivationContextStack.FrameListCache.Blink =
                PtrToUlong( &teb64->ActivationContextStack.FrameListCache );
        teb64->StaticUnicodeString.Buffer = PtrToUlong( teb64->StaticUnicodeBuffer );
        teb64->StaticUnicodeString.MaximumLength = sizeof( teb64->StaticUnicodeBuffer );
        teb64->TlsSlots[WOW64_TLS_FILESYSREDIR] = data->filesys_redir;
        teb64->RealClientId = teb64->ClientId;
        teb64->WowTebOffset = teb_offset;
        teb->GdiBatchCount = PtrToUlong( teb64 );
        teb->WowTebOffset  = -teb_offset;
    }
    teb->Tib.ExceptionList = (void *)~0u;
#endif
    teb->Peb = peb;
    ((struct teb_data *)&teb->GdiTebBatch)->process = &data->process->unix_process;
    teb->Tib.Self = &teb->Tib;
    teb->Tib.StackBase = (void *)~0ul;
    teb->Tib.FiberData = (void *)0x1e00;
    teb->ClientId = make_client_id( data->process->pid, data->tid );
    teb->ActivationContextStackPointer = &teb->ActivationContextStack;
    InitializeListHead( &teb->ActivationContextStack.FrameListCache );
    teb->StaticUnicodeString.Buffer = teb->StaticUnicodeBuffer;
    teb->StaticUnicodeString.MaximumLength = sizeof(teb->StaticUnicodeBuffer);
    teb->RealClientId = teb->ClientId;
    data->teb = teb;
    list_add_head( &teb_list, &data->entry );
}

static struct thread_data *init_thread_data( void *ptr, struct ntdll_process *process )
{
    struct thread_data *data = ptr;
    data->process    = process;
    data->request_fd = -1;
    data->reply_fd   = -1;
    data->wait_fd[0] = -1;
    data->wait_fd[1] = -1;
    data->alert_fd   = -1;
#ifdef VALGRIND_STACK_REGISTER
    VALGRIND_STACK_REGISTER( (char *)data + signal_stack_mask + 1, (char *)data + kernel_stack_size );
#endif
    return data;
}

/* enable use of a large address space when allowed by the application */
static void set_large_address_space(void)
{
    char *window = (char *)user_space_wow_base;

    if (is_machine_64bit( main_image_info.Machine ))
    {
        wow64_window_drop( get_process() );
        return;
    }

    if (main_image_info.Machine == IMAGE_FILE_MACHINE_I386)
    {
        /* reserve the DOS area, and make it accessible (except the low 64K)
         * to hide bugs in broken apps like Excel 2003 */
        char *end, *start = window + (UINT_PTR)address_space_start;  /* low 64K */
        address_space_start = (void *)0x110000;
        end = min( window + (UINT_PTR)address_space_start, (char *)main_module );
        if (end > start) map_fixed_area( start, end - start, PROT_READ | PROT_WRITE );
    }

    if (is_win64)
    {
        if (main_image_info.ImageCharacteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE)
        {
            user_space_wow_limit = limit_4g - 1;
            /* block a bit of top memory: some apps break if the entire high 2G is available */
            set_mem_area_state( window + 0xfffe0000, 0x20000, AREA_BLOCKED );
        }
        else
        {
            user_space_wow_limit = limit_2g - 1;
            set_mem_area_state( window + 0x7fff0000, 0x10000, AREA_BLOCKED );
        }
    }
    else if (!(main_image_info.ImageCharacteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE))
    {
        reserve_area( (void *)limit_2g, host_addr_space_limit );
        return;
    }
    user_space_limit = working_set_limit = address_space_limit;
}


/***********************************************************************
 *           reserve_user_shared_data
 *
 * Every process of the Unix process sees the shared user data at one address, which never changes.
 */
static int reserve_user_shared_data(void)
{
    unsigned int status;
    struct file_view *view;
    sigset_t sigset;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    /* reserve space for shared user data */
#if defined(__APPLE__) && defined(__aarch64__)
    /* let the OS pick an address for the shared user data */
    user_shared_data = NULL;
#endif
    status = map_view( &view, user_shared_data, page_size, 0, VPROT_READ | VPROT_COMMITTED, 0, 0, 0 );
    if (status)
    {
        ERR( "wine: failed to map the shared user data: %08x\n", status );
        if (paneport_mode) paneport_fatal( "the shared user data could not be mapped" );
        exit(1);
    }
#if defined(__APPLE__) && defined(__aarch64__)
    user_shared_data = view->base;
#endif

    share_view( view );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return TRUE;
}


/***********************************************************************
 *           virtual_alloc_first_thread_data
 *
 * Returns NULL in single-process mode when there is no room.
 */
struct thread_data *virtual_alloc_first_thread_data(void)
{
    static struct unix_once shared_data_once = UNIX_ONCE_INIT;
    struct ntdll_process *process = get_process();
    unsigned int status;
    struct thread_data *thread_data = NULL;
    struct file_view *view;
    sigset_t sigset;

    process->space_start = (void *)0x10000;
    list_init( &process->teb_threads );
    unix_once( &shared_data_once, reserve_user_shared_data );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    status = map_view( &view, NULL, signal_stack_mask + 1 + kernel_stack_size, MEM_TOP_DOWN,
                       VPROT_READ | VPROT_WRITE | VPROT_COMMITTED, 4 * limit_4g, 0, 0 );
    assert( !status || paneport_mode );
    if (!status) thread_data = init_thread_data( view->base, process );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    /* only after the lock is given back, which is counted in the data that the thread had until now */
    if (thread_data) pthread_setspecific( thread_data_key, thread_data );
    return thread_data;
}


/***********************************************************************
 *           virtual_alloc_first_teb
 */
void virtual_alloc_first_teb(void)
{
    void *ptr;
    unsigned int status;
    struct file_view *view;
    struct thread_data *data = get_thread_data();
    ULONG_PTR limit_low = 0, limit_high = 0;
    sigset_t sigset;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    set_large_address_space();

    teb_block_size = ROUND_SIZE( 0, sizeof(TEB), page_mask );
    if (is_wow64()) teb_block_size += ROUND_SIZE( 0, sizeof(WOW_TEB), page_mask );
    teb_block_size += page_size;  /* for debug info */

    if (user_space_wow_limit) limit_high = user_space_wow_limit & ~granularity_mask;
    else if (use_aslr()) limit_low = limit_4g;

    status = map_view( &view, NULL, 16 * teb_block_size, 0,
                       VPROT_READ | VPROT_WRITE, limit_low, limit_high, 0 );
    if (status && paneport_mode)
    {
        /* the other processes go on */
        server_leave_uninterrupted_section( &virtual_mutex, &sigset );
        ERR( "no room for the TEBs of the process: %08x\n", status );
        NtTerminateProcess( GetCurrentProcess(), status );
    }
    assert( !status );
    teb_block = view->base;
    teb_block_pos = 14;
    ptr = (char *)teb_block + 14 * teb_block_size;
    peb = (PEB *)((char *)ptr + teb_block_size);
    if (is_wow64())
    {
#ifdef _WIN64
        wow_peb = (PEB32 *)((char *)peb + page_size);
#else
        wow_peb = (PEB64 *)peb;
        peb = (PEB *)((char *)peb + page_size);
#endif
    }
    set_protection( view, ptr, 2 * teb_block_size, PAGE_READWRITE );

    if (arm64ec_view && !is_wow64()) peb->EcCodeBitMap = arm64ec_view->base;
    init_teb( data, ptr );
    VIRTUAL_DEBUG_DUMP_VIEW( view );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    wow64_window_map_shared_data();
}


/***********************************************************************
 *           virtual_alloc_teb
 */
NTSTATUS virtual_alloc_teb( struct thread_data *data )
{
    sigset_t sigset;
    void *ptr;
    SIZE_T size;
    NTSTATUS status = STATUS_SUCCESS;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (next_free_teb)
    {
        ptr = next_free_teb;
        next_free_teb = *(void **)ptr;
        memset( ptr, 0, teb_block_size );
    }
    else
    {
        if (!teb_block_pos)
        {
            struct file_view *view;
            ULONG_PTR limit_low = 0, limit_high = 0;

            if (user_space_wow_limit) limit_high = user_space_wow_limit & ~granularity_mask;
            else if (use_aslr()) limit_low = limit_4g;

            if ((status = map_view( &view, NULL, 32 * teb_block_size, 0,
                                    VPROT_READ | VPROT_WRITE, limit_low, limit_high, 0 )))
            {
                server_leave_uninterrupted_section( &virtual_mutex, &sigset );
                return status;
            }
            teb_block = view->base;
            teb_block_pos = 32;
        }
        ptr = ((char *)teb_block + --teb_block_pos * teb_block_size);
        size = teb_block_size;
        NtAllocateVirtualMemory( NtCurrentProcess(), (void **)&ptr, 0, &size,
                                 MEM_COMMIT, PAGE_READWRITE );
    }
    init_teb( data, ptr );

    if ((status = signal_alloc_thread( data->teb )))
    {
        *(void **)ptr = next_free_teb;
        next_free_teb = ptr;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *           virtual_alloc_thread_data
 */
struct thread_data *virtual_alloc_thread_data(void)
{
    NTSTATUS status;
    sigset_t sigset;
    struct file_view *view;
    struct thread_data *data = NULL;
    SIZE_T size = signal_stack_mask + 1 + kernel_stack_size;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    status = map_view( &view, NULL, size, 0, VPROT_READ | VPROT_WRITE | VPROT_COMMITTED, limit_4g, 0, 0 );
    if (!status)
    {
        data = init_thread_data( view->base, get_process() );
        VIRTUAL_DEBUG_DUMP_VIEW( view );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return data;
}


/***********************************************************************
 *           free_process_memory
 *
 * Free a block of private memory of a process. The address may come from memory that the process can
 * write, so it frees no view of another one. virtual_mutex must be held by caller.
 */
static void free_process_memory( struct ntdll_process *process, void *base )
{
    struct file_view *view = find_view( base, 0 );

    if (!view || view->base != base || view->owner != process->unix_process.slot) return;
    if (is_view_valloc( view )) delete_view( view );
}


/***********************************************************************
 *           virtual_free_thread_data
 *
 * Free the stacks, the TEB and the data of a thread that has ended or never ran, on another thread
 * of its process. In single-process mode those of a thread that was killed stay until its process's
 * memory goes (see join_threads).
 */
void virtual_free_thread_data( struct thread_data *data )
{
    struct ntdll_process *process = data->process;
    TEB *teb;
    void *ptr;
    sigset_t sigset;
    WOW_TEB *wow_teb;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!(teb = data->teb)) goto done;

    if (teb->DeallocationStack) free_process_memory( process, teb->DeallocationStack );
#ifdef __aarch64__
    if (teb->ChpeV2CpuAreaInfo) free_process_memory( process, teb->ChpeV2CpuAreaInfo );
#endif
    /* a 32-bit address, which counts from the start of the process's window */
    if ((wow_teb = get_wow_teb( teb )) && wow_teb->DeallocationStack)
        free_process_memory( process, (char *)process->wow_base + wow_teb->DeallocationStack );

    signal_free_thread( teb );
    list_remove( &data->entry );
    ptr = teb;
    if (is_old_wow64()) ptr = (char *)ptr - teb_offset;
    *(void **)ptr = process->free_tebs;
    process->free_tebs = ptr;

 done:
    free_process_memory( process, data );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
}


/***********************************************************************
 *           virtual_reap_process
 *
 * Free up to max_views views of a process of single-process mode, once no thread of it is left.
 * Returns TRUE while some remain: the caller, which belongs to no process, comes back for them, so
 * that the threads of the other processes wait for a part of the work at most.
 */
BOOL virtual_reap_process( struct ntdll_process *process, unsigned int max_views )
{
    unsigned int owner = process->unix_process.slot;
    struct wine_rb_entry *ptr, *next;
    struct builtin_module *builtin;
    struct file_view *view;
    sigset_t sigset;
    BOOL ret;

    assert( owner );  /* the views without an owner stay as long as the Unix process */
    if (!mem_areas) return FALSE;  /* the session's first process did not get as far as virtual_init */

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    for (ptr = rb_head( views_tree.root ); ptr && max_views; ptr = next)
    {
        next = rb_next( ptr );
        view = WINE_RB_ENTRY_VALUE( ptr, struct file_view, entry );
        if (view->owner != owner) continue;
        if ((view->protect & SEC_IMAGE) && (builtin = get_builtin_module( view->base )))
        {
            builtin->refcount = 1;  /* every reference was the process's */
            release_builtin_module( view->base );
        }
        delete_view( view );
        max_views--;
    }
    if (!(ret = owner_stats[owner].views != 0))
    {
        process->teb_memory = NULL;
        process->tebs_left = 0;
        process->free_tebs = NULL;
        list_init( &process->teb_threads );
        wow64_window_drop( process );
        close_session_ranges( owner );
        jit_pool_check_images( process );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}


/* LDT support */

#if defined(__i386__) || defined(__x86_64__)

struct ldt_copy
{
    unsigned int    base[LDT_SIZE];
    struct ldt_bits bits[LDT_SIZE];
};
C_ASSERT( sizeof(struct ldt_copy) == 8 * LDT_SIZE );

static struct ldt_copy *ldt_copy;

UINT ldt_bitmap[LDT_SIZE / 32] = { ~0u };

/***********************************************************************
 *           ldt_update_entry
 */
WORD ldt_update_entry( WORD sel, LDT_ENTRY entry )
{
    unsigned int index = sel >> 3;

    if (!ldt_copy)
    {
        struct file_view *view;

        if (map_view( &view, NULL, sizeof(*ldt_copy), MEM_TOP_DOWN,
                      VPROT_COMMITTED | VPROT_READ | VPROT_WRITE,
                      is_win64 ? limit_2g : 0, limit_4g, 0 )) return 0;
        share_view( view );  /* there is one LDT for all processes */
        ldt_copy = view->base;
        if (is_win64) wow_peb->SpareUlongs[0] = PtrToUlong( ldt_copy );
        else peb->SpareUlongs[0] = PtrToUlong( ldt_copy );
    }

    ldt_set_entry( sel, entry );
    ldt_copy->base[index]             = ldt_get_base( entry );
    ldt_copy->bits[index].limit       = entry.LimitLow | (entry.HighWord.Bits.LimitHi << 16);
    ldt_copy->bits[index].type        = entry.HighWord.Bits.Type;
    ldt_copy->bits[index].granularity = entry.HighWord.Bits.Granularity;
    ldt_copy->bits[index].default_big = entry.HighWord.Bits.Default_Big;
    ldt_bitmap[index / 32] |= 1u << (index & 31);
    return sel;
}

/***********************************************************************
 *           ldt_get_entry
 */
NTSTATUS ldt_get_entry( WORD sel, CLIENT_ID client_id, LDT_ENTRY *entry )
{
    NTSTATUS status = STATUS_SUCCESS;
    unsigned int base = 0;
    struct ldt_bits bits = { 0 };
    unsigned int idx = sel >> 3;

    if (HandleToULong(client_id.UniqueProcess) == get_process()->pid)
    {
        if (ldt_copy)
        {
            base = ldt_copy->base[idx];
            bits = ldt_copy->bits[idx];
        }
    }
    else
    {
        HANDLE process;
        ULONG ptr = 0;
        PEB32 *peb32 = NULL;

        if ((status = NtOpenProcess( &process, PROCESS_ALL_ACCESS, NULL, &client_id ))) return status;

        if (!is_win64)
        {
            PROCESS_BASIC_INFORMATION pbi;

            NtQueryInformationProcess( process, ProcessBasicInformation, &pbi, sizeof(pbi), NULL );
            peb32 = (PEB32 *)pbi.PebBaseAddress;
        }
        else NtQueryInformationProcess( process, ProcessWow64Information, &peb32, sizeof(peb32), NULL );

        if (!NtReadVirtualMemory( process, &peb32->SpareUlongs[0], &ptr, sizeof(ptr), NULL ) && ptr)
        {
            struct ldt_copy *ldt = ULongToPtr( ptr );
            NtReadVirtualMemory( process, &ldt->base[idx], &base, sizeof(base), NULL );
            NtReadVirtualMemory( process, &ldt->bits[idx], &bits, sizeof(bits), NULL );
        }
        NtClose( process );
    }

    if (base || bits.limit || bits.type) *entry = ldt_make_entry( base, bits );
    else status = STATUS_UNSUCCESSFUL;

    return status;
}

/******************************************************************************
 *           NtSetLdtEntries   (NTDLL.@)
 *           ZwSetLdtEntries   (NTDLL.@)
 */
NTSTATUS WINAPI NtSetLdtEntries( ULONG sel1, ULONG entry1_low, ULONG entry1_high, ULONG sel2, ULONG entry2_low, ULONG entry2_high )
{
    sigset_t sigset;
    union { LDT_ENTRY entry; ULONG ul[2]; } entry;

    if (is_win64 && !is_wow64()) return STATUS_NOT_IMPLEMENTED;
    if (sel1 >> 16 || sel2 >> 16) return STATUS_INVALID_LDT_DESCRIPTOR;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (sel1)
    {
        entry.ul[0] = entry1_low;
        entry.ul[1] = entry1_high;
        ldt_update_entry( sel1, entry.entry );
    }
    if (sel2)
    {
        entry.ul[0] = entry2_low;
        entry.ul[1] = entry2_high;
        ldt_update_entry( sel2, entry.entry );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return STATUS_SUCCESS;
}

#else /* defined(__i386__) || defined(__x86_64__) */

/******************************************************************************
 *           NtSetLdtEntries   (NTDLL.@)
 *           ZwSetLdtEntries   (NTDLL.@)
 */
NTSTATUS WINAPI NtSetLdtEntries( ULONG sel1, ULONG entry1_low, ULONG entry1_high, ULONG sel2, ULONG entry2_low, ULONG entry2_high )
{
    return STATUS_NOT_IMPLEMENTED;
}

#endif /* defined(__i386__) || defined(__x86_64__) */


/***********************************************************************
 *           virtual_clear_tls_index
 */
NTSTATUS virtual_clear_tls_index( ULONG index )
{
    struct thread_data *data;
    sigset_t sigset;

    if (index < TLS_MINIMUM_AVAILABLE)
    {
        server_enter_uninterrupted_section( &virtual_mutex, &sigset );
        LIST_FOR_EACH_ENTRY( data, &teb_list, struct thread_data, entry )
        {
            TEB *teb = data->teb;
#ifdef _WIN64
            WOW_TEB *wow_teb = get_wow_teb( teb );
            if (wow_teb) wow_teb->TlsSlots[index] = 0;
            else
#endif
            teb->TlsSlots[index] = 0;
        }
        server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    }
    else
    {
        index -= TLS_MINIMUM_AVAILABLE;
        if (index >= 8 * sizeof(peb->TlsExpansionBitmapBits)) return STATUS_INVALID_PARAMETER;

        server_enter_uninterrupted_section( &virtual_mutex, &sigset );
        LIST_FOR_EACH_ENTRY( data, &teb_list, struct thread_data, entry )
        {
            TEB *teb = data->teb;
#ifdef _WIN64
            WOW_TEB *wow_teb = get_wow_teb( teb );
            if (wow_teb)
            {
                if (wow_teb->TlsExpansionSlots)
                    ((ULONG *)ULongToPtr( wow_teb->TlsExpansionSlots ))[index] = 0;
            }
            else
#endif
            if (teb->TlsExpansionSlots) teb->TlsExpansionSlots[index] = 0;
        }
        server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    }
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           virtual_alloc_thread_stack
 */
NTSTATUS virtual_alloc_thread_stack( INITIAL_TEB *stack, ULONG_PTR limit_low, ULONG_PTR limit_high,
                                     SIZE_T reserve_size, SIZE_T commit_size, BOOL guard_page )
{
    struct file_view *view;
    NTSTATUS status;
    sigset_t sigset;
    SIZE_T size;

    if (!reserve_size) reserve_size = main_image_info.MaximumStackSize;
    if (!commit_size) commit_size = main_image_info.CommittedStackSize;

    size = max( reserve_size, commit_size );
    if (size < 1024 * 1024) size = 1024 * 1024;  /* Xlib needs a large stack */
    size = ROUND_SIZE( 0, size, granularity_mask );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    status = map_view( &view, NULL, size, 0, VPROT_READ | VPROT_WRITE | VPROT_COMMITTED,
                       limit_low, limit_high, 0 );
    if (status != STATUS_SUCCESS) goto done;

#ifdef VALGRIND_STACK_REGISTER
    VALGRIND_STACK_REGISTER( view->base, (char *)view->base + view->size );
#endif

    /* setup no access guard page */
    if (guard_page)
    {
        set_page_vprot( view->base, host_page_size, 0 );
        set_page_vprot( (char *)view->base + host_page_size, host_page_size,
                        VPROT_READ | VPROT_WRITE | VPROT_COMMITTED | VPROT_GUARD );
        mprotect_range( view->base, 2 * host_page_size , 0, 0 );
    }
    VIRTUAL_DEBUG_DUMP_VIEW( view );

    /* note: limit is lower than base since the stack grows down */
    stack->OldStackBase = 0;
    stack->OldStackLimit = 0;
    stack->DeallocationStack = view->base;
    stack->StackBase = (char *)view->base + view->size;
    stack->StackLimit = (char *)view->base + (guard_page ? 2 * host_page_size : 0);
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


static const WCHAR shared_data_nameW[] = {'\\','K','e','r','n','e','l','O','b','j','e','c','t','s',
                                          '\\','_','_','w','i','n','e','_','u','s','e','r','_','s','h','a','r','e','d','_','d','a','t','a',0};

/***********************************************************************
 *           unixcall_get_shared_user_data
 *
 * Return the address of the shared user data page. On Apple Silicon the
 * fixed Windows address 0x7ffe0000 cannot be mapped (kernel page zero), so
 * the data lives at an OS-chosen address and the PE side needs to fetch it.
 */
NTSTATUS unixcall_get_shared_user_data( void *args )
{
    struct get_shared_user_data_params *params = args;

    params->data = &user_shared_data;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           unixcall_jit_write_protect
 *
 * Make the MAP_JIT views executable (enable) or writable (!enable) for the
 * current thread. Emulators call it around every write to their code.
 */
NTSTATUS unixcall_jit_write_protect( void *args )
{
#if defined(__APPLE__) && defined(__aarch64__) && !TARGET_OS_IPHONE
    const struct jit_write_protect_params *params = args;

    /* pool memory has no switch: it is written through its alias */
    if (jit_pool_count) return STATUS_NOT_SUPPORTED;
    pthread_jit_write_protect_np( params->enable );
    return STATUS_SUCCESS;
#else
    return STATUS_NOT_SUPPORTED;
#endif
}

/***********************************************************************
 *           unixcall_jit_get_write_address
 *
 * Return the address at which a range of the JIT code pool is writable.
 * The range is given by its execute address, as NtAllocateVirtualMemoryEx
 * returned it, and must lie inside one region of the pool.
 */
NTSTATUS unixcall_jit_get_write_address( void *args )
{
    const struct jit_get_write_address_params *params = args;
    void *ptr;

    if (!jit_pool_count) return STATUS_NOT_SUPPORTED;
    if (!(ptr = jit_pool_write_address( params->addr, params->size ))) return STATUS_INVALID_PARAMETER;
    *params->write = ptr;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           unixcall_jit_get_code_limit
 *
 * Return how many bytes of the JIT code pool the generated code of the
 * process can count on: the room that is kept for it, or the pool without
 * the part that is kept for images when nothing is.
 */
NTSTATUS unixcall_jit_get_code_limit( void *args )
{
    const struct jit_get_code_limit_params *params = args;
    const size_t budget = get_process()->code_budget;

    if (!jit_pool_count) return STATUS_NOT_SUPPORTED;
    *params->limit = budget ? budget : jit_pool_stats.code_limit;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           map_user_shared_data
 */
static int map_user_shared_data(void)
{
    UNICODE_STRING name_str = RTL_CONSTANT_STRING( shared_data_nameW );
    OBJECT_ATTRIBUTES attr = { sizeof(attr), 0, &name_str };
    unsigned int status;
    HANDLE section;
    int res, fd, needs_close;

    if ((status = NtOpenSection( &section, SECTION_ALL_ACCESS, &attr )))
    {
        if (is_thread_killed( get_thread_data() )) return FALSE;  /* the next process maps it */
        ERR( "failed to open the USD section: %08x\n", status );
        if (paneport_mode) paneport_fatal( "the section of the shared user data could not be opened" );
        exit(1);
    }
    if ((res = server_get_unix_fd( section, 0, &fd, &needs_close, NULL, NULL )) ||
        (user_shared_data != mmap( user_shared_data, page_size, PROT_READ, MAP_SHARED|MAP_FIXED, fd, 0 )))
    {
        if (res && is_thread_killed( get_thread_data() )) return FALSE;
        ERR( "failed to remap the process USD: %d\n", res );
        if (paneport_mode) paneport_fatal( "the shared user data could not be mapped again" );
        exit(1);
    }
    if (needs_close) close( fd );
    NtClose( section );
    return TRUE;
}


/***********************************************************************
 *           virtual_map_user_shared_data
 *
 * Map the server's section on the page of the shared user data, which later processes find there.
 */
void virtual_map_user_shared_data(void)
{
    static struct unix_once once = UNIX_ONCE_INIT;

    unix_once( &once, map_user_shared_data );
}


/******************************************************************
 *		virtual_init_user_shared_data
 *
 * Initialize user shared data before running wineboot.
 */
void virtual_init_user_shared_data(void)
{
    UNICODE_STRING name_str = RTL_CONSTANT_STRING( shared_data_nameW );
    OBJECT_ATTRIBUTES attr = { sizeof(attr), 0, &name_str };
    SYSTEM_BASIC_INFORMATION info;
    KUSER_SHARED_DATA *data;
    unsigned int status;
    HANDLE section;
    int res, fd, needs_close;

    if ((status = NtOpenSection( &section, SECTION_ALL_ACCESS, &attr )))
    {
        if (is_thread_killed( get_thread_data() )) return;  /* the next process does it */
        ERR( "failed to open the USD section: %08x\n", status );
        if (paneport_mode) paneport_fatal( "the section of the shared user data could not be opened" );
        exit(1);
    }
    if ((res = server_get_unix_fd( section, 0, &fd, &needs_close, NULL, NULL )) ||
        (data = mmap( NULL, sizeof(*data), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 )) == MAP_FAILED)
    {
        if (res && is_thread_killed( get_thread_data() )) return;
        ERR( "failed to remap the process USD: %d\n", res );
        if (paneport_mode) paneport_fatal( "the shared user data could not be mapped for writing" );
        exit(1);
    }
    if (needs_close) close( fd );
    NtClose( section );

    virtual_get_system_info( &info, FALSE );

    data->TickCountMultiplier   = 1 << 24;
    data->LargePageMinimum      = 2 * 1024 * 1024;
    data->SystemCall            = 1;
    data->NumberOfPhysicalPages = info.MmNumberOfPhysicalPages;
    data->NXSupportPolicy       = NX_SUPPORT_POLICY_OPTIN;
    data->ActiveProcessorCount  = cpu_count;
    data->ActiveGroupCount      = 1;

    switch (native_machine)
    {
    case IMAGE_FILE_MACHINE_I386:  data->NativeProcessorArchitecture = PROCESSOR_ARCHITECTURE_INTEL; break;
    case IMAGE_FILE_MACHINE_AMD64: data->NativeProcessorArchitecture = PROCESSOR_ARCHITECTURE_AMD64; break;
    case IMAGE_FILE_MACHINE_ARMNT: data->NativeProcessorArchitecture = PROCESSOR_ARCHITECTURE_ARM; break;
    case IMAGE_FILE_MACHINE_ARM64: data->NativeProcessorArchitecture = PROCESSOR_ARCHITECTURE_ARM64; break;
    }

    init_shared_data_cpuinfo( data );
    munmap( data, sizeof(*data) );
}


struct thread_stack_info
{
    char  *start;
    char  *limit;
    char  *end;
    SIZE_T guaranteed;
    BOOL   is_wow;
};

/***********************************************************************
 *           is_inside_thread_stack
 */
static BOOL is_inside_thread_stack( struct thread_data *data, void *ptr, struct thread_stack_info *stack )
{
    TEB *teb;
    WOW_TEB *wow_teb;
    size_t min_guaranteed = max( page_size * (is_win64 ? 2 : 1), host_page_size );

    if (!(teb = data->teb)) return FALSE;
    stack->start = teb->DeallocationStack;
    stack->limit = teb->Tib.StackLimit;
    stack->end   = teb->Tib.StackBase;
    stack->guaranteed = max( teb->GuaranteedStackBytes, min_guaranteed );
    stack->is_wow = FALSE;
    if ((char *)ptr >= stack->start && (char *)ptr < stack->end) return TRUE;

    if (!(wow_teb = get_wow_teb( teb ))) return FALSE;
    stack->start = ULongToPtr( wow_teb->DeallocationStack );
    stack->limit = ULongToPtr( wow_teb->Tib.StackLimit );
    stack->end   = ULongToPtr( wow_teb->Tib.StackBase );
    stack->guaranteed = max( wow_teb->GuaranteedStackBytes, min_guaranteed );
    stack->is_wow = TRUE;
    return ((char *)ptr >= stack->start && (char *)ptr < stack->end);
}


/***********************************************************************
 *           grow_thread_stack
 */
static NTSTATUS grow_thread_stack( struct thread_data *data, char *page, struct thread_stack_info *stack_info )
{
    NTSTATUS ret = 0;

    set_page_vprot_bits( page, host_page_size, VPROT_COMMITTED, VPROT_GUARD );
    mprotect_range( page, host_page_size, 0, 0 );
    if (page >= stack_info->start + host_page_size + stack_info->guaranteed)
    {
        set_page_vprot_bits( page - host_page_size, host_page_size, VPROT_COMMITTED | VPROT_GUARD, 0 );
        mprotect_range( page - host_page_size, host_page_size, 0, 0 );
    }
    else  /* inside guaranteed space -> overflow exception */
    {
        page = stack_info->start + host_page_size;
        set_page_vprot_bits( page, stack_info->guaranteed, VPROT_COMMITTED, VPROT_GUARD );
        mprotect_range( page, stack_info->guaranteed, 0, 0 );
        ret = STATUS_STACK_OVERFLOW;
    }
    if (stack_info->is_wow)
    {
        WOW_TEB *wow_teb = get_wow_teb( data->teb );
        wow_teb->Tib.StackLimit = PtrToUlong( page );
    }
    else data->teb->Tib.StackLimit = page;
    return ret;
}


/***********************************************************************
 *           virtual_handle_fault
 */
NTSTATUS virtual_handle_fault( struct thread_data *data, EXCEPTION_RECORD *rec, void *stack )
{
    NTSTATUS ret = STATUS_ACCESS_VIOLATION;
    ULONG_PTR err = rec->ExceptionInformation[0];
    void *addr = (void *)rec->ExceptionInformation[1];
    char *page = ROUND_ADDR( addr, host_page_mask );
    BYTE vprot;

    /* the protections of the pool's pages of code never change, so a fault on one cannot be
     * resolved here: it is a write to an execute address */
    if (is_jit_pool_page( addr )) return STATUS_ACCESS_VIOLATION;

    lock_virtual_mutex();  /* no need for signal masking inside signal handler */
    vprot = get_host_page_vprot( page );

#if defined(__APPLE__) && defined(__x86_64__)
    /* Rosetta on Apple Silicon misreports certain write faults as read faults. */
    if (err == EXCEPTION_READ_FAULT && (get_unix_prot( vprot ) & PROT_READ))
    {
        WARN( "treating read fault in a readable page as a write fault, addr %p\n", addr );
        err = EXCEPTION_WRITE_FAULT;
    }
#endif

    if (!is_inside_signal_stack( data, stack ) && (vprot & VPROT_GUARD))
    {
        struct thread_stack_info stack_info;
        if (!is_inside_thread_stack( data, page, &stack_info ))
        {
            /* On a larger host page the guard may be on another page than the address. Windows raises
             * nothing then, so the access runs again without the guard, which is lost. */
            BOOL is_guard = (get_page_vprot( addr ) & VPROT_GUARD) != 0;

            set_page_vprot_bits( page, host_page_size, 0, VPROT_GUARD );
            mprotect_range( page, host_page_size, 0, 0 );
            ret = is_guard ? STATUS_GUARD_PAGE_VIOLATION : STATUS_SUCCESS;
        }
        else ret = grow_thread_stack( data, page, &stack_info );
    }
    else if (err == EXCEPTION_WRITE_FAULT)
    {
        if (vprot & VPROT_WRITEWATCH)
        {
            if (enable_write_exceptions && is_vprot_exec_write( vprot ) && !data->allow_writes)
            {
                rec->NumberParameters = 3;
                rec->ExceptionInformation[2] = STATUS_EXECUTABLE_MEMORY_WRITE;
                ret = STATUS_IN_PAGE_ERROR;
            }
            else
            {
                set_page_vprot_bits( page, host_page_size, 0, VPROT_WRITEWATCH );
                mprotect_range( page, host_page_size, 0, 0 );
            }
        }
        /* ignore fault if page is writable now */
        if (get_unix_prot( get_host_page_vprot( page )) & PROT_WRITE)
        {
            if ((vprot & VPROT_WRITEWATCH) || is_write_watch_range( page, 1 ))
                ret = STATUS_SUCCESS;
            /* another thread ended the code watch between this thread's write and now; protecting
             * the page again tells that apart from a protection that the host refused */
            else if (is_code_watch_range( page, 1 ) && !mprotect_range( page, host_page_size, 0, 0 ))
                ret = STATUS_SUCCESS;
        }
        else if ((vprot & VPROT_CODEWATCH) &&
                 (get_unix_prot( get_page_vprot( addr ) & ~(VPROT_WRITEWATCH | VPROT_CODEWATCH) ) & PROT_WRITE))
        {
            /* the translator of this process cannot end the watch of another one's page */
            if (is_inside_syscall( data, (ULONG_PTR)stack ) || is_inside_signal_stack( data, stack ) ||
                !find_own_view( page, 0 ))
            {
                if (!lose_code_watch( page )) ret = STATUS_SUCCESS;
            }
            else
            {
                /* the translator drops what it translated from the page and ends the watch */
                rec->NumberParameters = 3;
                rec->ExceptionInformation[2] = STATUS_EXECUTABLE_MEMORY_WRITE;
            }
        }
    }
    mutex_unlock( &virtual_mutex );
    rec->ExceptionCode = ret;
    return ret;
}


/***********************************************************************
 *           check_exception_frame
 *
 * In single-process mode: whether the frame of an exception can be written. A program's stack pointer
 * may be anything, and a handler that crashed on it would end every process, not only a thread.
 * Returns FALSE when it cannot be: the thread then leaves once its signal handler has returned.
 * The write ends a watch of its pages, as a system call's does. A signal handler calls this.
 */
static BOOL check_exception_frame( struct thread_data *data, char *stack, size_t size, EXCEPTION_RECORD *rec )
{
    char *page;
    BYTE vprot;
    BOOL ret = TRUE;

    if (!paneport_mode) return TRUE;
    lock_virtual_mutex();  /* no need for signal masking inside signal handler */
    for (page = ROUND_ADDR( stack, host_page_mask ); page < stack + size; page += host_page_size)
    {
        vprot = get_host_page_vprot( page );
        if (!(get_unix_prot( vprot & ~(VPROT_WRITEWATCH | VPROT_CODEWATCH) ) & PROT_WRITE) ||
            is_jit_pool_page( page ))
        {
            ret = FALSE;
            break;
        }
        if (vprot & VPROT_CODEWATCH) lose_code_watch( page );
        if (vprot & VPROT_WRITEWATCH)
        {
            set_page_vprot_bits( page, host_page_size, 0, VPROT_WRITEWATCH );
            mprotect_range( page, host_page_size, 0, 0 );
        }
    }
    mutex_unlock( &virtual_mutex );
    if (ret) return TRUE;
    ERR( "exception %x at %p has no room on the stack at %p, the thread ends\n",
         rec->ExceptionCode, rec->ExceptionAddress, stack );
    mark_thread_killed( data );
    return FALSE;
}


/***********************************************************************
 *           virtual_setup_exception
 */
void *virtual_setup_exception( struct thread_data *data, void *stack_ptr, size_t size, EXCEPTION_RECORD *rec )
{
    char *stack = stack_ptr;
    struct thread_stack_info stack_info;

    if (!is_inside_thread_stack( data, stack, &stack_info ))
    {
        if (is_inside_signal_stack( data, stack ))
        {
            ERR( "nested exception on signal stack addr %p stack %p\n", rec->ExceptionAddress, stack );
            if (paneport_mode)
            {
                /* the other processes need a lock that the handler holds */
                if (data->lock_depth > data->signal_depth) paneport_fatal( "a signal handler crashed" );
                data->lock_depth = data->signal_depth = 0;
            }
            abort_thread(1);
        }
        WARN( "exception outside of stack limits addr %p stack %p (%p-%p-%p)\n",
              rec->ExceptionAddress, stack, data->teb->DeallocationStack,
              data->teb->Tib.StackLimit, data->teb->Tib.StackBase );
        stack -= size;
        return check_exception_frame( data, stack, size, rec ) ? stack : NULL;
    }

    stack -= size;

    if (stack < stack_info.start + host_page_size)
    {
        /* stack overflow on last page, unrecoverable */
        UINT diff = stack_info.start + host_page_size - stack;
        ERR( "stack overflow %u bytes addr %p stack %p (%p-%p-%p)\n",
             diff, rec->ExceptionAddress, stack, stack_info.start, stack_info.limit, stack_info.end );
        if (paneport_mode)  /* the thread leaves once its signal handler has returned */
        {
            mark_thread_killed( data );
            return NULL;
        }
        abort_thread(1);
    }
    else if (stack < stack_info.limit)
    {
        char *page = ROUND_ADDR( stack, host_page_mask );
        lock_virtual_mutex();  /* no need for signal masking inside signal handler */
        if ((get_host_page_vprot( page ) & VPROT_GUARD) && grow_thread_stack( data, page, &stack_info ))
        {
            rec->ExceptionCode = STATUS_STACK_OVERFLOW;
            rec->NumberParameters = 0;
        }
        mutex_unlock( &virtual_mutex );
    }
#if defined(VALGRIND_MAKE_MEM_UNDEFINED)
    VALGRIND_MAKE_MEM_UNDEFINED( stack, size );
#elif defined(VALGRIND_MAKE_WRITABLE)
    VALGRIND_MAKE_WRITABLE( stack, size );
#endif
    return check_exception_frame( data, stack, size, rec ) ? stack : NULL;
}


/***********************************************************************
 *           check_write_access
 *
 * Check if the memory range is writable, temporarily disabling write watches if necessary.
 */
static NTSTATUS check_write_access( void *base, size_t size, BOOL *has_write_watch )
{
    size_t i;
    char *addr = ROUND_ADDR( base, host_page_mask );

    size = ROUND_SIZE( base, size, host_page_mask );
    for (i = 0; i < size; i += host_page_size)
    {
        BYTE vprot = get_host_page_vprot( addr + i );
        if (vprot & VPROT_WRITEWATCH) *has_write_watch = TRUE;
        if (!(get_unix_prot( vprot & ~(VPROT_WRITEWATCH | VPROT_CODEWATCH) ) & PROT_WRITE))
            return STATUS_INVALID_USER_BUFFER;
        /* the pool's pages of code are never writable where they are, whatever their view records */
        if (is_jit_pool_page( addr + i )) return STATUS_INVALID_USER_BUFFER;
        if (vprot & VPROT_CODEWATCH) lose_code_watch( addr + i );
    }
    if (*has_write_watch)
        mprotect_range( addr, size, 0, VPROT_WRITEWATCH );  /* temporarily enable write access */
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           virtual_locked_server_call
 */
unsigned int virtual_locked_server_call( void *req_ptr )
{
    struct __server_request_info * const req = req_ptr;
    sigset_t sigset;
    void *addr = req->reply_data;
    data_size_t size = req->u.req.request_header.reply_size;
    BOOL has_write_watch = FALSE;
    unsigned int ret;

    if (!size) return wine_server_call( req_ptr );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!(ret = check_write_access( addr, size, &has_write_watch )))
    {
        ret = server_call_unlocked( req );
        if (has_write_watch) update_write_watches( addr, size, wine_server_reply_size( req ));
    }
    else memset( &req->u.reply, 0, sizeof(req->u.reply) );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}


/***********************************************************************
 *           virtual_locked_read
 */
ssize_t virtual_locked_read( int fd, void *addr, size_t size )
{
    sigset_t sigset;
    BOOL has_write_watch = FALSE;
    int err = EFAULT;

    ssize_t ret = read( fd, addr, size );
    if (ret != -1 || use_kernel_writewatch || errno != EFAULT) return ret;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!check_write_access( addr, size, &has_write_watch ))
    {
        ret = read( fd, addr, size );
        err = errno;
        if (has_write_watch) update_write_watches( addr, size, max( 0, ret ));
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    errno = err;
    return ret;
}


/***********************************************************************
 *           virtual_locked_pread
 */
ssize_t virtual_locked_pread( int fd, void *addr, size_t size, off_t offset )
{
    sigset_t sigset;
    BOOL has_write_watch = FALSE;
    int err = EFAULT;

    ssize_t ret = pread( fd, addr, size, offset );
    if (ret != -1 || use_kernel_writewatch || errno != EFAULT) return ret;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!check_write_access( addr, size, &has_write_watch ))
    {
        ret = pread( fd, addr, size, offset );
        err = errno;
        if (has_write_watch) update_write_watches( addr, size, max( 0, ret ));
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    errno = err;
    return ret;
}


/***********************************************************************
 *           virtual_locked_recvmsg
 */
ssize_t virtual_locked_recvmsg( int fd, struct msghdr *hdr, int flags )
{
    sigset_t sigset;
    size_t i;
    BOOL has_write_watch = FALSE;
    int err = EFAULT;

    ssize_t ret = recvmsg( fd, hdr, flags );
    if (ret != -1 || use_kernel_writewatch || errno != EFAULT) return ret;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    for (i = 0; i < hdr->msg_iovlen; i++)
        if (check_write_access( hdr->msg_iov[i].iov_base, hdr->msg_iov[i].iov_len, &has_write_watch ))
            break;
    if (i == hdr->msg_iovlen)
    {
        ret = recvmsg( fd, hdr, flags );
        err = errno;
    }
    if (has_write_watch)
        while (i--) update_write_watches( hdr->msg_iov[i].iov_base, hdr->msg_iov[i].iov_len, 0 );

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    errno = err;
    return ret;
}


/***********************************************************************
 *           virtual_is_valid_code_address
 */
BOOL virtual_is_valid_code_address( const void *addr, SIZE_T size )
{
    struct file_view *view;
    BOOL ret = FALSE;
    sigset_t sigset;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if ((view = find_view( addr, size )))
        ret = !(view->protect & VPROT_SYSTEM);  /* system views are not visible to the app */
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}


/***********************************************************************
 *           virtual_check_buffer_for_read
 *
 * Check if a memory buffer can be read, triggering page faults if needed for DIB section access.
 */
BOOL virtual_check_buffer_for_read( const void *ptr, SIZE_T size )
{
    if (!size) return TRUE;
    if (!ptr) return FALSE;

    __TRY
    {
        volatile const char *p = ptr;
        char dummy __attribute__((unused));
        SIZE_T count = size;

        while (count > host_page_size)
        {
            dummy = *p;
            p += host_page_size;
            count -= host_page_size;
        }
        dummy = p[0];
        dummy = p[count - 1];
    }
    __EXCEPT
    {
        return FALSE;
    }
    __ENDTRY
    return TRUE;
}


/***********************************************************************
 *           virtual_check_buffer_for_write
 *
 * Check if a memory buffer can be written to, triggering page faults if needed for write watches.
 */
BOOL virtual_check_buffer_for_write( void *ptr, SIZE_T size )
{
    if (!size) return TRUE;
    if (!ptr) return FALSE;

    __TRY
    {
        volatile char *p = ptr;
        SIZE_T count = size;

        while (count > host_page_size)
        {
            *p |= 0;
            p += host_page_size;
            count -= host_page_size;
        }
        p[0] |= 0;
        p[count - 1] |= 0;
    }
    __EXCEPT
    {
        return FALSE;
    }
    __ENDTRY
    return TRUE;
}


/***********************************************************************
 *           virtual_uninterrupted_read_memory
 *
 * Similar to NtReadVirtualMemory, but without wineserver calls. Moreover
 * permissions are checked before accessing each page, to ensure that no
 * exceptions can happen.
 */
SIZE_T virtual_uninterrupted_read_memory( const void *addr, void *buffer, SIZE_T size )
{
    struct file_view *view;
    sigset_t sigset;
    SIZE_T bytes_read = 0;

    if (!size) return 0;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if ((view = find_view( addr, size )))
    {
        if (!(view->protect & VPROT_SYSTEM))
        {
            while (bytes_read < size && (get_unix_prot( get_host_page_vprot( addr )) & PROT_READ))
            {
                SIZE_T block_size = min( size - bytes_read, host_page_size - ((UINT_PTR)addr & host_page_mask) );
                memcpy( buffer, addr, block_size );

                addr   = (const void *)((const char *)addr + block_size);
                buffer = (void *)((char *)buffer + block_size);
                bytes_read += block_size;
            }
        }
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return bytes_read;
}


/***********************************************************************
 *           virtual_uninterrupted_write_memory
 *
 * Similar to NtWriteVirtualMemory, but without wineserver calls. Moreover
 * permissions are checked before accessing each page, to ensure that no
 * exceptions can happen.
 */
NTSTATUS virtual_uninterrupted_write_memory( void *addr, const void *buffer, SIZE_T size )
{
    BOOL has_write_watch = FALSE;
    sigset_t sigset;
    NTSTATUS ret;

    if (!size) return STATUS_SUCCESS;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!(ret = check_write_access( addr, size, &has_write_watch )))
    {
        memcpy( addr, buffer, size );
        if (has_write_watch) update_write_watches( addr, size, size );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}


/***********************************************************************
 *           virtual_set_force_exec
 *
 * Whether to force exec prot on all views.
 */
void virtual_set_force_exec( BOOL enable )
{
    struct file_view *view;
    sigset_t sigset;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!force_exec_prot != !enable)  /* change all existing views */
    {
        force_exec_prot = enable;

        WINE_RB_FOR_EACH_ENTRY( view, &views_tree, struct file_view, entry )
        {
            /* file mappings are always accessible */
            BYTE commit = is_view_valloc( view ) ? 0 : VPROT_COMMITTED;

            if (!is_own_view( view )) continue;
            mprotect_range( view->base, view->size, commit, 0 );
        }
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
}


/***********************************************************************
 *           virtual_manage_exec_writes
 */
void virtual_enable_write_exceptions( BOOL enable )
{
    struct file_view *view;
    sigset_t sigset;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!enable_write_exceptions && enable)  /* change all existing views */
    {
        WINE_RB_FOR_EACH_ENTRY( view, &views_tree, struct file_view, entry )
            if (is_own_view( view ) && set_page_vprot_exec_write_protect( view->base, view->size ))
                mprotect_range( view->base, view->size, 0, 0 );
    }
    enable_write_exceptions = enable;
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
}


/***********************************************************************
 *             allocate_virtual_memory
 *
 * NtAllocateVirtualMemory[Ex] implementation.
 */
static NTSTATUS allocate_virtual_memory( void **ret, SIZE_T *size_ptr, ULONG type, ULONG protect,
                                         ULONG_PTR limit_low, ULONG_PTR limit_high,
                                         ULONG_PTR align, ULONG attributes )
{
    void *base;
    unsigned int vprot;
    BOOL is_dos_memory = FALSE;
    BOOL tier = FALSE;  /* whether the commit may go to Paneport's memory tier */
    const BOOL ec_map = arm64ec_view && !is_wow64();  /* another process may have made the map */
    struct file_view *view;
    sigset_t sigset;
    SIZE_T size = *size_ptr;
    NTSTATUS status = STATUS_SUCCESS;

    /* Round parameters to a page boundary */

    if (is_beyond_limit( 0, size, working_set_limit )) return STATUS_WORKING_SET_LIMIT_RANGE;

    if (*ret)
    {
        if (type & MEM_RESERVE && !(type & MEM_REPLACE_PLACEHOLDER)) /* Round down to 64k boundary */
            base = ROUND_ADDR( *ret, granularity_mask );
        else
            base = ROUND_ADDR( *ret, page_mask );
        size = (((UINT_PTR)*ret + size + page_mask) & ~page_mask) - (UINT_PTR)base;

        /* disallow low 64k, wrap-around and kernel space */
        if (((char *)base < (char *)0x10000) ||
            ((char *)base + size < (char *)base) ||
            is_beyond_limit( base, size, address_space_limit ))
        {
            /* address 1 is magic to mean DOS area */
            if (!base && *ret == (void *)1 && size == 0x110000) is_dos_memory = TRUE;
            else return STATUS_INVALID_PARAMETER;
        }
    }
    else
    {
        base = NULL;
        size = ROUND_SIZE( 0, size, page_mask );
    }

    /* Compute the alloc type flags */

    if (!(type & (MEM_COMMIT | MEM_RESERVE | MEM_RESET))
        || (type & MEM_REPLACE_PLACEHOLDER && !(type & MEM_RESERVE)))
    {
        WARN("called with wrong alloc type flags (%08x) !\n", type);
        return STATUS_INVALID_PARAMETER;
    }
    switch (type & (MEM_PHYSICAL | MEM_LARGE_PAGES))
    {
    case MEM_PHYSICAL:
        if (type & (MEM_COMMIT | MEM_RESET)) return STATUS_INVALID_PARAMETER;
        break;
    case MEM_LARGE_PAGES:
        if (size & (user_shared_data->LargePageMinimum - 1)) return STATUS_INVALID_PARAMETER;
        if (!(type & MEM_COMMIT)) return STATUS_INVALID_PARAMETER;
        return STATUS_PRIVILEGE_NOT_HELD;
    case MEM_PHYSICAL | MEM_LARGE_PAGES:
        if (size & granularity_mask) return STATUS_INVALID_PARAMETER;
        break;
    }
    if (type & MEM_RESERVE_PLACEHOLDER && (protect != PAGE_NOACCESS)) return STATUS_INVALID_PARAMETER;
    if (!ec_map && (attributes & MEM_EXTENDED_PARAMETER_EC_CODE))
    {
        /* the translator of a 32-bit process on ARM64 marks its code the same way, so that the code
         * comes from the memory that can run it; such a process has no map of ARM64EC code. The
         * 32-bit code itself gets none, since that memory is out of its reach: its requests name an
         * address of the process or a limit, and the translator's name neither. */
        if (current_machine != IMAGE_FILE_MACHINE_ARM64 || !is_wow64()) return STATUS_INVALID_PARAMETER;
        if (base || limit_low || limit_high) return STATUS_INVALID_PARAMETER;
    }

    /* Reserve the memory */

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    if ((type & MEM_RESERVE) || !base)
    {
        if (!(status = get_vprot_flags( protect, &vprot, FALSE )))
        {
            if (type & MEM_COMMIT) vprot |= VPROT_COMMITTED;
            if (type & MEM_WRITE_WATCH) vprot |= VPROT_WRITEWATCH;
            if (type & MEM_RESERVE_PLACEHOLDER) vprot |= VPROT_PLACEHOLDER | VPROT_FREE_PLACEHOLDER;
            if (protect & PAGE_NOCACHE) vprot |= SEC_NOCACHE;

            if (vprot & VPROT_WRITECOPY) status = STATUS_INVALID_PAGE_PROTECTION;
            else if (is_dos_memory) status = allocate_dos_memory( &view, vprot );
            /* with the host's JIT code pool, ARM64EC code comes from the pool or not at all: the
             * pool's addresses are given, so it can only serve a request that leaves the address
             * to us */
            else if (jit_pool_count && (attributes & MEM_EXTENDED_PARAMETER_EC_CODE))
            {
                if (!base && !limit_low && !limit_high && !(type & (MEM_WRITE_WATCH | MEM_RESERVE_PLACEHOLDER)))
                    status = map_jit_pool_view( &view, size, vprot, align ? align - 1 : granularity_mask );
                else status = STATUS_NO_MEMORY;
            }
#if defined(__APPLE__) && defined(__aarch64__)
            /* the kernel places a MAP_JIT mapping itself, so it can only serve
             * a request that leaves the address to us */
            else if ((attributes & MEM_EXTENDED_PARAMETER_EC_CODE) && !base && !limit_low &&
                     !limit_high && !(type & (MEM_WRITE_WATCH | MEM_RESERVE_PLACEHOLDER)))
                status = map_jit_view( &view, size, vprot, align ? align - 1 : granularity_mask );
#endif
            else status = map_view( &view, base, size, type, vprot, limit_low, limit_high,
                                    align ? align - 1 : granularity_mask );

            if (status == STATUS_SUCCESS)
            {
                base = view->base;
                if (vprot & VPROT_EXEC || force_exec_prot) mprotect_range( base, size, 0, 0 );
                tier = (type & MEM_COMMIT) && !is_dos_memory;
            }
        }
    }
    else if (type & MEM_RESET)
    {
        if (!(view = find_own_view( base, size ))) status = STATUS_NOT_MAPPED_VIEW;
        else if (!is_jit_pool_address( base )) madvise( base, size, MADV_DONTNEED );
    }
    else  /* commit the pages */
    {
        if (!(view = find_visible_view( base, size ))) status = STATUS_NOT_MAPPED_VIEW;
        else if (view->protect & SEC_FILE) status = STATUS_ALREADY_COMMITTED;
        else if (view->protect & VPROT_FREE_PLACEHOLDER) status = STATUS_CONFLICTING_ADDRESSES;
        else
        {
            tier = tier_range_fresh( view, base, size );
            if (!(status = set_protection( view, base, size, protect )) && (view->protect & SEC_RESERVE))
            {
                SERVER_START_REQ( add_mapping_committed_range )
                {
                    req->base   = wine_server_client_ptr( view->base );
                    req->offset = (char *)base - (char *)view->base;
                    req->size   = size;
                    wine_server_call( req );
                }
                SERVER_END_REQ;
            }
        }
    }

    if (!status && ec_map && (attributes & MEM_EXTENDED_PARAMETER_EC_CODE))
    {
        commit_arm64ec_map( view );
        set_arm64ec_range( base, size );
    }

    if (!status && tier) tier_commit( view, base, size, get_page_vprot( base ) );

    if (!status) VIRTUAL_DEBUG_DUMP_VIEW( view );

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    if (status == STATUS_SUCCESS)
    {
        *ret = base;
        *size_ptr = size;
    }
    else if (status == STATUS_NO_MEMORY)
        ERR( "out of memory for allocation, base %p size %08lx\n", base, size );

    return status;
}


/***********************************************************************
 *             NtAllocateVirtualMemory   (NTDLL.@)
 *             ZwAllocateVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtAllocateVirtualMemory( HANDLE process, PVOID *ret, ULONG_PTR zero_bits,
                                         SIZE_T *size_ptr, ULONG type, ULONG protect )
{
    static const ULONG type_mask = MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_TOP_DOWN |
                                   MEM_PHYSICAL | MEM_LARGE_PAGES | MEM_WRITE_WATCH;
    ULONG_PTR limit;

    TRACE("%p %p %08lx %x %08x\n", process, *ret, *size_ptr, type, protect );

    if (!*size_ptr) return STATUS_INVALID_PARAMETER;
    if (zero_bits > 21 && zero_bits < 32) return STATUS_INVALID_PARAMETER_3;
    if (zero_bits > 32 && zero_bits < granularity_mask) return STATUS_INVALID_PARAMETER_3;
#ifndef _WIN64
    if (!is_old_wow64() && zero_bits >= 32) return STATUS_INVALID_PARAMETER_3;
#endif
    if (type & ~type_mask) return STATUS_INVALID_PARAMETER;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;
        unsigned int status;

        if (is_old_wow64() && !zero_bits) zero_bits = ~0u;

        memset( &call, 0, sizeof(call) );

        call.virtual_alloc.type         = APC_VIRTUAL_ALLOC;
        call.virtual_alloc.addr         = wine_server_client_ptr( *ret );
        call.virtual_alloc.size         = *size_ptr;
        call.virtual_alloc.zero_bits    = zero_bits;
        call.virtual_alloc.op_type      = type;
        call.virtual_alloc.prot         = protect;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_alloc.status == STATUS_SUCCESS)
        {
            *ret      = wine_server_get_ptr( result.virtual_alloc.addr );
            *size_ptr = result.virtual_alloc.size;
        }
        else
        {
            WARN( "cross-process allocation failed, process=%p base=%p size=%08lx status=%08x",
                  process, *ret, *size_ptr, result.virtual_alloc.status );
        }
        return result.virtual_alloc.status;
    }

    if (!*ret)
        limit = get_zero_bits_limit( zero_bits );
    else
        limit = 0;

    return allocate_virtual_memory( ret, size_ptr, type, protect, 0, limit, 0, 0 );
}


static NTSTATUS get_extended_params( const MEM_EXTENDED_PARAMETER *parameters, ULONG count,
                                     ULONG_PTR *limit_low, ULONG_PTR *limit_high, ULONG_PTR *align,
                                     ULONG *attributes, USHORT *machine )
{
    ULONG i, present = 0;

    if (count && !parameters) return STATUS_INVALID_PARAMETER;

    for (i = 0; i < count; ++i)
    {
        if (parameters[i].Type >= 32) return STATUS_INVALID_PARAMETER;
        if (present & (1u << parameters[i].Type)) return STATUS_INVALID_PARAMETER;
        present |= 1u << parameters[i].Type;

        switch (parameters[i].Type)
        {
        case MemExtendedParameterAddressRequirements:
        {
            MEM_ADDRESS_REQUIREMENTS *r = parameters[i].Pointer;

            if (r->Alignment)
            {
                if ((r->Alignment & (r->Alignment - 1)) || r->Alignment - 1 < granularity_mask)
                {
                    WARN( "Invalid alignment %lu.\n", r->Alignment );
                    return STATUS_INVALID_PARAMETER;
                }
                *align = r->Alignment;
            }
            if (r->LowestStartingAddress)
            {
                *limit_low = (ULONG_PTR)r->LowestStartingAddress;
                if (*limit_low >= (ULONG_PTR)user_space_limit || (*limit_low & granularity_mask))
                {
                    WARN( "Invalid limit %p.\n", r->LowestStartingAddress );
                    return STATUS_INVALID_PARAMETER;
                }
            }
            if (r->HighestEndingAddress)
            {
                *limit_high = (ULONG_PTR)r->HighestEndingAddress;
                if (*limit_high > (ULONG_PTR)user_space_limit ||
                    *limit_high <= *limit_low ||
                    ((*limit_high + 1) & (page_mask - 1)))
                {
                    WARN( "Invalid limit %p.\n", r->HighestEndingAddress );
                    return STATUS_INVALID_PARAMETER;
                }
            }
            break;
        }

        case MemExtendedParameterAttributeFlags:
            *attributes = parameters[i].ULong;
            break;

        case MemExtendedParameterImageMachine:
            *machine = parameters[i].ULong;
            break;

        case MemExtendedParameterNumaNode:
        case MemExtendedParameterPartitionHandle:
        case MemExtendedParameterUserPhysicalHandle:
            FIXME( "Parameter type %d is not supported.\n", parameters[i].Type );
            break;

        default:
            WARN( "Invalid parameter type %u\n", parameters[i].Type );
            return STATUS_INVALID_PARAMETER;
        }
    }
    return STATUS_SUCCESS;
}


/***********************************************************************
 *             NtAllocateVirtualMemoryEx   (NTDLL.@)
 *             ZwAllocateVirtualMemoryEx   (NTDLL.@)
 */
NTSTATUS WINAPI NtAllocateVirtualMemoryEx( HANDLE process, PVOID *ret, SIZE_T *size_ptr, ULONG type,
                                           ULONG protect, MEM_EXTENDED_PARAMETER *parameters,
                                           ULONG count )
{
    static const ULONG type_mask = MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_TOP_DOWN |
                                   MEM_PHYSICAL | MEM_LARGE_PAGES | MEM_WRITE_WATCH |
                                   MEM_RESERVE_PLACEHOLDER | MEM_REPLACE_PLACEHOLDER;
    ULONG_PTR limit_low = 0;
    ULONG_PTR limit_high = 0;
    ULONG_PTR align = 0;
    ULONG attributes = 0;
    USHORT machine = 0;
    unsigned int status;

    TRACE( "%p %p %08lx %x %08x %p %u\n",
          process, *ret, *size_ptr, type, protect, parameters, count );

    status = get_extended_params( parameters, count, &limit_low, &limit_high,
                                  &align, &attributes, &machine );
    if (status) return status;

    if (type & ~type_mask) return STATUS_INVALID_PARAMETER;
    if (*ret && (align || limit_low || limit_high)) return STATUS_INVALID_PARAMETER;
    if (!*size_ptr) return STATUS_INVALID_PARAMETER;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        if (is_old_wow64() && !limit_high && !*ret) limit_high = ~0u;

        memset( &call, 0, sizeof(call) );

        call.virtual_alloc_ex.type         = APC_VIRTUAL_ALLOC_EX;
        call.virtual_alloc_ex.addr         = wine_server_client_ptr( *ret );
        call.virtual_alloc_ex.size         = *size_ptr;
        call.virtual_alloc_ex.limit_low    = limit_low;
        call.virtual_alloc_ex.limit_high   = limit_high;
        call.virtual_alloc_ex.align        = align;
        call.virtual_alloc_ex.op_type      = type;
        call.virtual_alloc_ex.prot         = protect;
        call.virtual_alloc_ex.attributes   = attributes;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_alloc_ex.status == STATUS_SUCCESS)
        {
            *ret      = wine_server_get_ptr( result.virtual_alloc_ex.addr );
            *size_ptr = result.virtual_alloc_ex.size;
        }
        return result.virtual_alloc_ex.status;
    }

    return allocate_virtual_memory( ret, size_ptr, type, protect,
                                    limit_low, limit_high, align, attributes );
}


/***********************************************************************
 *             NtFreeVirtualMemory   (NTDLL.@)
 *             ZwFreeVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtFreeVirtualMemory( HANDLE process, PVOID *addr_ptr, SIZE_T *size_ptr, ULONG type )
{
    struct file_view *view;
    char *base;
    sigset_t sigset;
    unsigned int status = STATUS_SUCCESS;
    LPVOID addr = *addr_ptr;
    SIZE_T size = *size_ptr;

    TRACE("%p %p %08lx %x\n", process, addr, size, type );

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_free.type      = APC_VIRTUAL_FREE;
        call.virtual_free.addr      = wine_server_client_ptr( addr );
        call.virtual_free.size      = size;
        call.virtual_free.op_type   = type;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_free.status == STATUS_SUCCESS)
        {
            *addr_ptr = wine_server_get_ptr( result.virtual_free.addr );
            *size_ptr = result.virtual_free.size;
        }
        return result.virtual_free.status;
    }

    /* Fix the parameters */

    if (size) size = ROUND_SIZE( addr, size, page_mask );
    base = ROUND_ADDR( addr, page_mask );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    /* avoid freeing the DOS area when a broken app passes a NULL pointer */
    if (!base)
    {
#ifndef _WIN64
        /* address 1 is magic to mean release reserved space */
        if (addr == (void *)1 && !size && type == MEM_RELEASE) virtual_release_address_space();
        else
#endif
        status = STATUS_INVALID_PARAMETER;
    }
    else if (!(view = find_own_view( base, 0 ))) status = STATUS_MEMORY_NOT_ALLOCATED;
    else if (!is_view_valloc( view )) status = STATUS_INVALID_PARAMETER;
    else if (!size && base != view->base) status = STATUS_FREE_VM_NOT_AT_BASE;
    else if ((char *)view->base + view->size - base < size && !(type & MEM_COALESCE_PLACEHOLDERS))
             status = STATUS_UNABLE_TO_FREE_VM;
    else switch (type)
    {
    case MEM_DECOMMIT:
        status = decommit_pages( view, base, size );
        break;
    case MEM_RELEASE:
        if (!size) size = view->size;
        status = free_pages( view, base, size );
        break;
    case MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER:
        status = free_pages_preserve_placeholder( view, base, size );
        break;
    case MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS:
        status = coalesce_placeholders( view, base, size );
        break;
    case MEM_COALESCE_PLACEHOLDERS:
        status = STATUS_INVALID_PARAMETER_4;
        break;
    default:
        status = STATUS_INVALID_PARAMETER;
        break;
    }

    if (status == STATUS_SUCCESS)
    {
        *addr_ptr = base;
        *size_ptr = size;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *             NtProtectVirtualMemory   (NTDLL.@)
 *             ZwProtectVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtProtectVirtualMemory( HANDLE process, PVOID *addr_ptr, SIZE_T *size_ptr,
                                        ULONG new_prot, ULONG *old_prot )
{
    struct file_view *view;
    sigset_t sigset;
    unsigned int status = STATUS_SUCCESS;
    char *base;
    BYTE vprot;
    SIZE_T size = *size_ptr;
    LPVOID addr = *addr_ptr;
    DWORD old;

    TRACE("%p %p %08lx %08x\n", process, addr, size, new_prot );

    if (!old_prot)
        return STATUS_ACCESS_VIOLATION;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_protect.type = APC_VIRTUAL_PROTECT;
        call.virtual_protect.addr = wine_server_client_ptr( addr );
        call.virtual_protect.size = size;
        call.virtual_protect.prot = new_prot;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_protect.status == STATUS_SUCCESS)
        {
            *addr_ptr = wine_server_get_ptr( result.virtual_protect.addr );
            *size_ptr = result.virtual_protect.size;
            *old_prot = result.virtual_protect.prot;
        }
        else *old_prot = PAGE_NOACCESS;
        return result.virtual_protect.status;
    }

    /* Fix the parameters */

    size = ROUND_SIZE( addr, size, page_mask );
    base = ROUND_ADDR( addr, page_mask );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    if ((view = find_visible_view( base, size )))
    {
        /* Make sure all the pages are committed */
        if (get_committed_size( view, base, size, &vprot, VPROT_COMMITTED ) >= size && (vprot & VPROT_COMMITTED))
        {
            old = get_win32_prot( vprot, view->protect );
            status = set_protection( view, base, size, new_prot );
        }
        else status = STATUS_NOT_COMMITTED;
    }
    else status = STATUS_INVALID_PARAMETER;

    if (!status) VIRTUAL_DEBUG_DUMP_VIEW( view );

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    if (status == STATUS_SUCCESS)
    {
        *addr_ptr = base;
        *size_ptr = size;
        *old_prot = old;
    }
    else *old_prot = PAGE_NOACCESS;
    return status;
}


static struct file_view *get_memory_region_size( char *base, char **region_start, char **region_end,
                                                 BOOL *fake_reserved )
{
    struct wine_rb_entry *ptr;
    struct file_view *view;

    *fake_reserved = FALSE;
    *region_start = NULL;
    *region_end = working_set_limit;

    ptr = views_tree.root;
    while (ptr)
    {
        view = WINE_RB_ENTRY_VALUE( ptr, struct file_view, entry );
        if ((char *)view->base > base)
        {
            *region_end = view->base;
            ptr = ptr->left;
        }
        else if ((char *)view->base + view->size <= base)
        {
            *region_start = (char *)view->base + view->size;
            ptr = ptr->right;
        }
        else
        {
            *region_start = view->base;
            *region_end = (char *)view->base + view->size;
            if (is_visible_view( view )) return view;
            /* what another process has is not free, and nothing to see */
            *fake_reserved = TRUE;
            return NULL;
        }
    }
    if (is_wow64_window_ptr( base ))  /* a free range of the window ends with it */
    {
        *region_start = max( *region_start, (char *)user_space_wow_base );
        *region_end   = min( *region_end, (char *)user_space_wow_base + limit_4g );
    }
    /* nor is anything of another process's window free */
    *fake_reserved = clip_to_windows( base, region_start, region_end );
#ifdef __i386__
    {
        unsigned int area = find_mem_area( base );

        /* on i386, pretend that space outside of a reserved area is allocated,
         * so that the app doesn't believe it's fully available */
        if (mem_area_state( area ) != AREA_FREE)
        {
            *region_start = max( *region_start, (char *)mem_area_base( area ));
            *region_end   = min( *region_end, (char *)mem_area_end( area ));
            return NULL;
        }

        /* report the remaining part of the 64K after the view as free */
        if ((UINT_PTR)*region_start & granularity_mask)
        {
            char *next = (char *)ROUND_ADDR( *region_start, granularity_mask ) + granularity_mask + 1;

            if (base < next)
            {
                *region_end = min( next, *region_end );
                return NULL;
            }
            *region_start = base;
        }
        /* pretend it's allocated */
        if (mem_area_end( area ) <= address_space_start) area++;
        *region_end = min( *region_end, (char *)mem_area_end( area ));
        *fake_reserved = TRUE;
    }
#endif
    return NULL;
}


static unsigned int fill_basic_memory_info( const void *addr, MEMORY_BASIC_INFORMATION *info )
{
    char *base, *alloc_base, *alloc_end;
    struct file_view *view;
    BOOL fake_reserved;
    sigset_t sigset;

    base = ROUND_ADDR( addr, page_mask );

    if (is_beyond_limit( base, 1, working_set_limit )) return STATUS_INVALID_PARAMETER;

    /* Find the view containing the address */

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    view = get_memory_region_size( base, &alloc_base, &alloc_end, &fake_reserved );

    /* Fill the info structure */

    info->BaseAddress = base;
    info->RegionSize  = alloc_end - base;

    if (!view)
    {
        if (fake_reserved)
        {
            info->State             = MEM_RESERVE;
            info->Protect           = PAGE_NOACCESS;
            info->AllocationBase    = alloc_base;
            info->AllocationProtect = PAGE_NOACCESS;
            info->Type              = MEM_PRIVATE;
        }
        else
        {
            info->State             = MEM_FREE;
            info->Protect           = PAGE_NOACCESS;
            info->AllocationBase    = 0;
            info->AllocationProtect = 0;
            info->Type              = 0;
        }
    }
    else
    {
        BYTE vprot;

        info->AllocationBase = alloc_base;
        info->RegionSize = get_committed_size( view, base, ~(size_t)0, &vprot, (BYTE)~(VPROT_WRITEWATCH | VPROT_CODEWATCH) );
        info->State = (vprot & VPROT_COMMITTED) ? MEM_COMMIT : MEM_RESERVE;
        info->Protect = (vprot & VPROT_COMMITTED) ? get_win32_prot( vprot, view->protect ) : 0;
        info->AllocationProtect = get_win32_prot( view->protect, view->protect );
        if (view->protect & SEC_IMAGE) info->Type = MEM_IMAGE;
        else if (view->protect & (SEC_FILE | SEC_RESERVE | SEC_COMMIT)) info->Type = MEM_MAPPED;
        else info->Type = MEM_PRIVATE;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    return STATUS_SUCCESS;
}

/* get basic information about a memory block */
static unsigned int get_basic_memory_info( HANDLE process, LPCVOID addr,
                                           MEMORY_BASIC_INFORMATION *info,
                                           SIZE_T len, SIZE_T *res_len )
{
    unsigned int status;

    if (len < sizeof(*info))
        return STATUS_INFO_LENGTH_MISMATCH;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_query.type = APC_VIRTUAL_QUERY;
        call.virtual_query.addr = wine_server_client_ptr( addr );
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_query.status == STATUS_SUCCESS)
        {
            info->BaseAddress       = wine_server_get_ptr( result.virtual_query.base );
            info->AllocationBase    = wine_server_get_ptr( result.virtual_query.alloc_base );
            info->RegionSize        = result.virtual_query.size;
            info->Protect           = result.virtual_query.prot;
            info->AllocationProtect = result.virtual_query.alloc_prot;
            info->State             = (DWORD)result.virtual_query.state << 12;
            info->Type              = (DWORD)result.virtual_query.alloc_type << 16;
#ifndef _WIN64
            if (result.virtual_query.base >= ~granularity_mask) return STATUS_INVALID_PARAMETER;
            if ((result.virtual_query.base + result.virtual_query.size) >> 32)  /* overflow */
                info->RegionSize = ~granularity_mask - result.virtual_query.base;
#endif
            if (res_len) *res_len = sizeof(*info);
        }
        return result.virtual_query.status;
    }

    if ((status = fill_basic_memory_info( addr, info ))) return status;

    if (res_len) *res_len = sizeof(*info);
    return STATUS_SUCCESS;
}

static unsigned int get_memory_region_info( HANDLE process, LPCVOID addr, MEMORY_REGION_INFORMATION *info,
                                            SIZE_T len, SIZE_T *res_len )
{
    char *base, *region_start, *region_end;
    struct file_view *view;
    BYTE vprot, vprot_mask;
    BOOL fake_reserved;
    sigset_t sigset;
    SIZE_T size;

    if (len < FIELD_OFFSET(MEMORY_REGION_INFORMATION, CommitSize))
        return STATUS_INFO_LENGTH_MISMATCH;

    if (process != NtCurrentProcess())
    {
        FIXME("Unimplemented for other processes.\n");
        return STATUS_NOT_IMPLEMENTED;
    }

    base = ROUND_ADDR( addr, page_mask );

    if (is_beyond_limit( base, 1, working_set_limit )) return STATUS_INVALID_PARAMETER;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    if ((view = get_memory_region_size( base, &region_start, &region_end, &fake_reserved )))
    {
        info->AllocationBase = view->base;
        info->AllocationProtect = get_win32_prot( view->protect, view->protect );
        info->RegionType = 0; /* FIXME */
        if (len >= FIELD_OFFSET(MEMORY_REGION_INFORMATION, CommitSize))
            info->RegionSize = view->size;
        if (len >= FIELD_OFFSET(MEMORY_REGION_INFORMATION, PartitionId))
        {
            base = region_start;
            info->CommitSize = 0;
            vprot_mask = VPROT_COMMITTED;
            if (!is_view_valloc( view )) vprot_mask |= PAGE_WRITECOPY;
            while (base != region_end &&
                   (size = get_committed_size( view, base, ~(size_t)0, &vprot, vprot_mask )))
            {
                if ((vprot & vprot_mask) == vprot_mask) info->CommitSize += size;
                base += size;
            }
        }
    }
    else
    {
        if (!fake_reserved)
        {
            server_leave_uninterrupted_section( &virtual_mutex, &sigset );
            return STATUS_INVALID_ADDRESS;
        }
        info->AllocationBase = region_start;
        info->AllocationProtect = PAGE_NOACCESS;
        info->RegionType = 0; /* FIXME */
        info->RegionSize = region_end - region_start;
        if (len >= FIELD_OFFSET(MEMORY_REGION_INFORMATION, PartitionId)) info->CommitSize = 0;
    }

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    if (res_len) *res_len = sizeof(*info);
    return STATUS_SUCCESS;
}

struct working_set_info_ref
{
    char *addr;
    SIZE_T orig_index;
};

#if defined(HAVE_LIBPROCSTAT)
struct fill_working_set_info_data
{
    struct procstat *pstat;
    struct kinfo_proc *kip;
    unsigned int vmentry_count;
    struct kinfo_vmentry *vmentries;
};

static void init_fill_working_set_info_data( struct fill_working_set_info_data *d, char *end )
{
    unsigned int proc_count;

    d->kip = NULL;
    d->vmentry_count = 0;
    d->vmentries = NULL;

    if ((d->pstat = procstat_open_sysctl()))
        d->kip = procstat_getprocs( d->pstat, KERN_PROC_PID, getpid(), &proc_count );
    if (d->kip)
        d->vmentries = procstat_getvmmap( d->pstat, d->kip, &d->vmentry_count );
    if (!d->vmentries)
        WARN( "couldn't get process vmmap, errno %d\n", errno );
}

static void free_fill_working_set_info_data( struct fill_working_set_info_data *d )
{
    if (d->vmentries)
        procstat_freevmmap( d->pstat, d->vmentries );
    if (d->kip)
        procstat_freeprocs( d->pstat, d->kip );
    if (d->pstat)
        procstat_close( d->pstat );
}

static void fill_working_set_info( struct fill_working_set_info_data *d, struct file_view *view, BYTE vprot,
                                   struct working_set_info_ref *ref, SIZE_T count,
                                   MEMORY_WORKING_SET_EX_INFORMATION *info )
{
    SIZE_T i;
    int j;

    for (i = 0; i < count; ++i)
    {
        MEMORY_WORKING_SET_EX_INFORMATION *p = &info[ref[i].orig_index];
        struct kinfo_vmentry *entry = NULL;

        for (j = 0; j < d->vmentry_count; j++)
        {
            if (d->vmentries[j].kve_start <= (ULONG_PTR)p->VirtualAddress && (ULONG_PTR)p->VirtualAddress <= d->vmentries[j].kve_end)
            {
                entry = &d->vmentries[j];
                break;
            }
        }

        p->VirtualAttributes.Valid = !(vprot & VPROT_GUARD) && (vprot & 0x0f) && entry && entry->kve_type != KVME_TYPE_SWAP;
        p->VirtualAttributes.Shared = !is_view_valloc( view );
        if (p->VirtualAttributes.Shared && p->VirtualAttributes.Valid)
            p->VirtualAttributes.ShareCount = 1; /* FIXME */
        if (p->VirtualAttributes.Valid)
            p->VirtualAttributes.Win32Protection = get_win32_prot( vprot, view->protect );
    }
}
#else
static int pagemap_fd = -2;

struct fill_working_set_info_data
{
    UINT64 pm_buffer[256];
    SIZE_T buffer_start;
    ssize_t buffer_len;
    SIZE_T end_page;
};

static void init_fill_working_set_info_data( struct fill_working_set_info_data *d, char *end )
{
    d->buffer_start = 0;
    d->buffer_len = 0;
    d->end_page = (UINT_PTR)end / host_page_size;
    memset( d->pm_buffer, 0, sizeof(d->pm_buffer) );

    if (pagemap_fd != -2) return;

#ifdef O_CLOEXEC
    if ((pagemap_fd = open( "/proc/self/pagemap", O_RDONLY | O_CLOEXEC, 0 )) == -1 && errno == EINVAL)
#endif
        pagemap_fd = open( "/proc/self/pagemap", O_RDONLY, 0 );

    if (pagemap_fd == -1) WARN( "unable to open /proc/self/pagemap\n" );
    else fcntl(pagemap_fd, F_SETFD, FD_CLOEXEC);  /* in case O_CLOEXEC isn't supported */
}

static void free_fill_working_set_info_data( struct fill_working_set_info_data *d )
{
}

static void fill_working_set_info( struct fill_working_set_info_data *d, struct file_view *view, BYTE vprot,
                                   struct working_set_info_ref *ref, SIZE_T count,
                                   MEMORY_WORKING_SET_EX_INFORMATION *info )
{
    MEMORY_WORKING_SET_EX_INFORMATION *p;
    UINT64 pagemap;
    SIZE_T i, page;
    ssize_t len;

    for (i = 0; i < count; ++i)
    {
        page = (UINT_PTR)ref[i].addr / host_page_size;
        p = &info[ref[i].orig_index];

        assert(page >= d->buffer_start);
        if (page >= d->buffer_start + d->buffer_len)
        {
            d->buffer_start = page;
            len = min( sizeof(d->pm_buffer), (d->end_page - page) * sizeof(pagemap) );
            if (pagemap_fd != -1)
            {
                d->buffer_len = pread( pagemap_fd, d->pm_buffer, len, page * sizeof(pagemap) );
                if (d->buffer_len != len)
                {
                    d->buffer_len = max( d->buffer_len, 0 );
                    memset( d->pm_buffer + d->buffer_len / sizeof(pagemap), 0, len - d->buffer_len );
                }
            }
            d->buffer_len = len / sizeof(pagemap);
        }
        pagemap = d->pm_buffer[page - d->buffer_start];

        p->VirtualAttributes.Valid = !(vprot & VPROT_GUARD) && (vprot & 0x0f) && (pagemap >> 63);
        p->VirtualAttributes.Shared = !is_view_valloc( view ) && ((pagemap >> 61) & 1);
        if (p->VirtualAttributes.Shared && p->VirtualAttributes.Valid)
            p->VirtualAttributes.ShareCount = 1; /* FIXME */
        if (p->VirtualAttributes.Valid)
            p->VirtualAttributes.Win32Protection = get_win32_prot( vprot, view->protect );
    }
}
#endif

static int compare_working_set_info_ref( const void *a, const void *b )
{
    const struct working_set_info_ref *r1 = a, *r2 = b;

    if (r1->addr < r2->addr) return -1;
    return r1->addr > r2->addr;
}

static NTSTATUS get_working_set_ex( HANDLE process, LPCVOID addr,
                                    MEMORY_WORKING_SET_EX_INFORMATION *info,
                                    SIZE_T len, SIZE_T *res_len )
{
    struct working_set_info_ref ref_buffer[256], *ref = ref_buffer, *r;
    struct fill_working_set_info_data data;
    char *start, *end;
    SIZE_T i, count;
    struct file_view *view, *prev_view;
    sigset_t sigset;
    BYTE vprot;
    SIZE_T committed;

    if (process != NtCurrentProcess())
    {
        FIXME( "(process=%p,addr=%p) Unimplemented information class: MemoryWorkingSetExInformation\n", process, addr );
        return STATUS_INVALID_INFO_CLASS;
    }

    if (len < sizeof(*info)) return STATUS_INFO_LENGTH_MISMATCH;

    count = len / sizeof(*info);

    if (count > ARRAY_SIZE(ref_buffer)) ref = malloc( count * sizeof(*ref) );
    for (i = 0; i < count; ++i)
    {
        ref[i].orig_index = i;
        ref[i].addr = ROUND_ADDR( info[i].VirtualAddress, page_mask );
        info[i].VirtualAttributes.Flags = 0;
    }
    qsort( ref, count, sizeof(*ref), compare_working_set_info_ref );
    start = ref[0].addr;
    end = ref[count - 1].addr + page_size;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    init_fill_working_set_info_data( &data, end );

    view = find_view_range( start, end - start );
    while (view && (char *)view->base > start)
    {
        prev_view = RB_ENTRY_VALUE( rb_prev( &view->entry ), struct file_view, entry );
        if (!prev_view || (char *)prev_view->base + prev_view->size <= start) break;
        view = prev_view;
    }

    r = ref;
    while (view && (char *)view->base < end)
    {
        if (start < (char *)view->base) start = view->base;
        while (r != ref + count && r->addr < start) ++r;
        while (is_visible_view( view ) && start != (char *)view->base + view->size && r != ref + count
               && r->addr < (char *)view->base + view->size)
        {
            committed = get_committed_size( view, start, end - start, &vprot,
                                            (BYTE)~(VPROT_WRITEWATCH | VPROT_CODEWATCH) );
            if (!committed) goto done;  /* the server does not answer a thread that has been ended */
            start += committed;
            i = 0;
            while (r + i != ref + count && r[i].addr < start) ++i;
            if (vprot & VPROT_COMMITTED) fill_working_set_info( &data, view, vprot, r, i, info );
            r += i;
        }
        if (r == ref + count) break;
        view = RB_ENTRY_VALUE( rb_next( &view->entry ), struct file_view, entry );
    }

done:
    free_fill_working_set_info_data( &data );
    if (ref != ref_buffer) free( ref );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    if (res_len)
        *res_len = len;
    return STATUS_SUCCESS;
}

static unsigned int get_memory_section_name( HANDLE process, LPCVOID addr,
                                             MEMORY_SECTION_NAME *info, SIZE_T len, SIZE_T *ret_len )
{
    unsigned int status;

    if (!info) return STATUS_ACCESS_VIOLATION;

    SERVER_START_REQ( get_mapping_filename )
    {
        req->process = wine_server_obj_handle( process );
        req->addr = wine_server_client_ptr( addr );
        if (len > sizeof(*info) + sizeof(WCHAR))
            wine_server_set_reply( req, info + 1, len - sizeof(*info) - sizeof(WCHAR) );
        status = wine_server_call( req );
        if (!status || status == STATUS_BUFFER_OVERFLOW)
        {
            if (ret_len) *ret_len = sizeof(*info) + reply->len + sizeof(WCHAR);
            if (len < sizeof(*info)) status = STATUS_INFO_LENGTH_MISMATCH;
            if (!status)
            {
                info->SectionFileName.Buffer = (WCHAR *)(info + 1);
                info->SectionFileName.Length = reply->len;
                info->SectionFileName.MaximumLength = reply->len + sizeof(WCHAR);
                info->SectionFileName.Buffer[reply->len / sizeof(WCHAR)] = 0;
            }
        }
    }
    SERVER_END_REQ;
    return status;
}

static unsigned int get_memory_image_info( HANDLE process, LPCVOID addr, MEMORY_IMAGE_INFORMATION *info,
                                           SIZE_T len, SIZE_T *res_len )
{
    unsigned int status;

    if (len < sizeof(*info)) return STATUS_INFO_LENGTH_MISMATCH;
    memset( info, 0, sizeof(*info) );

    SERVER_START_REQ( get_image_view_info )
    {
        req->process = wine_server_obj_handle( process );
        req->addr = wine_server_client_ptr( addr );
        status = wine_server_call( req );
        if (!status && reply->base)
        {
            info->ImageBase = wine_server_get_ptr( reply->base );
            info->SizeOfImage = reply->size;
            info->ImageSigningLevel = 12;
        }
    }
    SERVER_END_REQ;

    if (status == STATUS_NOT_MAPPED_VIEW)
    {
        MEMORY_BASIC_INFORMATION basic_info;

        status = get_basic_memory_info( process, addr, &basic_info, sizeof(basic_info), NULL );
        if (status || basic_info.State == MEM_FREE) status = STATUS_INVALID_ADDRESS;
    }

    if (!status && res_len) *res_len = sizeof(*info);
    return status;
}


/***********************************************************************
 *             NtQueryVirtualMemory   (NTDLL.@)
 *             ZwQueryVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtQueryVirtualMemory( HANDLE process, LPCVOID addr,
                                      MEMORY_INFORMATION_CLASS info_class,
                                      PVOID buffer, SIZE_T len, SIZE_T *res_len )
{
    NTSTATUS status;

    TRACE("(%p, %p, info_class=%d, %p, %ld, %p)\n",
          process, addr, info_class, buffer, len, res_len);

    /* a walk of a 32-bit process starts at 0, which its pointers do not translate */
    if (user_space_wow_base && (ULONG_PTR)addr < limit_4g) addr = (const char *)addr + user_space_wow_base;

    switch(info_class)
    {
        case MemoryBasicInformation:
            return get_basic_memory_info( process, addr, buffer, len, res_len );

        case MemoryWorkingSetExInformation:
            return get_working_set_ex( process, addr, buffer, len, res_len );

        case MemoryMappedFilenameInformation:
            return get_memory_section_name( process, addr, buffer, len, res_len );

        case MemoryRegionInformation:
            return get_memory_region_info( process, addr, buffer, len, res_len );

        case MemoryImageInformation:
            return get_memory_image_info( process, addr, buffer, len, res_len );

        case MemoryWineLoadUnixLib:
        case MemoryWineLoadUnixLibWow64:
            if (len != sizeof(unixlib_handle_t)) return STATUS_INFO_LENGTH_MISMATCH;
            if (process == GetCurrentProcess())
            {
                void *module = (void *)addr;
                const void *funcs = NULL;

                status = load_builtin_unixlib( module, info_class == MemoryWineLoadUnixLibWow64, &funcs );
                if (!status) *(unixlib_handle_t *)buffer = (UINT_PTR)funcs;
                return status;
            }
            return STATUS_INVALID_HANDLE;

        case MemoryWineLoadUnixLibByName:
        case MemoryWineLoadUnixLibByNameWow64:
            if (process == GetCurrentProcess())
            {
                UINT64 res[2];
                const UNICODE_STRING *name = addr;
                NTSTATUS (*entry)(void) = NULL;
                const void *funcs;
                void *handle;

                if ((status = load_unixlib_by_name( name, &handle ))) return status;
                res[0] = (UINT_PTR)handle;
                if (!(status = get_unixlib_funcs( handle, info_class == MemoryWineLoadUnixLibByNameWow64,
                                                  &funcs, &entry )))
                {
                    res[1] = (UINT_PTR)funcs;
                    status = init_unix_library( handle, entry );
                }
                if (status) dlclose( handle );
                else memcpy( buffer, res, min( len, sizeof(res) ));
                return status;
            }
            return STATUS_INVALID_HANDLE;

        case MemoryWineUnloadUnixLib:
            if (process == GetCurrentProcess())
            {
                const unixlib_module_t *handle = addr;

                if (!dlclose( (void *)(UINT_PTR)*handle )) return STATUS_SUCCESS;
            }
            return STATUS_INVALID_HANDLE;

        default:
            FIXME("(%p,%p,info_class=%d,%p,%ld,%p) Unknown information class\n",
                  process, addr, info_class, buffer, len, res_len);
            return STATUS_INVALID_INFO_CLASS;
    }
}


/***********************************************************************
 *           can_lock_range
 *
 * Whether NtLockVirtualMemory and NtUnlockVirtualMemory may leave a range to the system, which
 * refuses one with nothing there: in single-process mode, it would take another process's memory
 * and the host's.
 */
static BOOL can_lock_range( const void *addr, size_t size )
{
    sigset_t sigset;
    BOOL ret;

    if (!paneport_mode) return TRUE;
    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    ret = is_visible_range( addr, size );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}


/***********************************************************************
 *             NtLockVirtualMemory   (NTDLL.@)
 *             ZwLockVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtLockVirtualMemory( HANDLE process, PVOID *addr, SIZE_T *size, ULONG unknown )
{
    unsigned int status = STATUS_SUCCESS;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_lock.type = APC_VIRTUAL_LOCK;
        call.virtual_lock.addr = wine_server_client_ptr( *addr );
        call.virtual_lock.size = *size;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_lock.status == STATUS_SUCCESS)
        {
            *addr = wine_server_get_ptr( result.virtual_lock.addr );
            *size = result.virtual_lock.size;
        }
        return result.virtual_lock.status;
    }

    *size = ROUND_SIZE( *addr, *size, page_mask );
    *addr = ROUND_ADDR( *addr, page_mask );

    if (!can_lock_range( *addr, *size ) ||
        mlock( ROUND_ADDR( *addr, host_page_mask ), ROUND_SIZE( *addr, *size, host_page_mask ) ))
        status = STATUS_ACCESS_DENIED;
    return status;
}


/***********************************************************************
 *             NtUnlockVirtualMemory   (NTDLL.@)
 *             ZwUnlockVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtUnlockVirtualMemory( HANDLE process, PVOID *addr, SIZE_T *size, ULONG unknown )
{
    unsigned int status = STATUS_SUCCESS;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_unlock.type = APC_VIRTUAL_UNLOCK;
        call.virtual_unlock.addr = wine_server_client_ptr( *addr );
        call.virtual_unlock.size = *size;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_unlock.status == STATUS_SUCCESS)
        {
            *addr = wine_server_get_ptr( result.virtual_unlock.addr );
            *size = result.virtual_unlock.size;
        }
        return result.virtual_unlock.status;
    }

    *size = ROUND_SIZE( *addr, *size, page_mask );
    *addr = ROUND_ADDR( *addr, page_mask );

    if (!can_lock_range( *addr, *size ) ||
        munlock( ROUND_ADDR( *addr, host_page_mask ), ROUND_SIZE( *addr, *size, host_page_mask ) ))
        status = STATUS_ACCESS_DENIED;
    return status;
}


/***********************************************************************
 *             NtMapViewOfSection   (NTDLL.@)
 *             ZwMapViewOfSection   (NTDLL.@)
 */
NTSTATUS WINAPI NtMapViewOfSection( HANDLE handle, HANDLE process, PVOID *addr_ptr, ULONG_PTR zero_bits,
                                    SIZE_T commit_size, const LARGE_INTEGER *offset_ptr, SIZE_T *size_ptr,
                                    SECTION_INHERIT inherit, ULONG alloc_type, ULONG protect )
{
    unsigned int res;
    SIZE_T mask = granularity_mask;
    LARGE_INTEGER offset;
    UINT_PTR addr = (UINT_PTR)*addr_ptr;

    offset.QuadPart = offset_ptr ? offset_ptr->QuadPart : 0;

    TRACE("handle=%p process=%p addr=%p off=%s size=0x%lx alloc_type=0x%x access=0x%x\n",
          handle, process, *addr_ptr, wine_dbgstr_longlong(offset.QuadPart), *size_ptr, alloc_type, protect );

    /* Check parameters */
    if (zero_bits > 21 && zero_bits < 32)
        return STATUS_INVALID_PARAMETER_4;

    /* If both addr_ptr and zero_bits are passed, they have match. The zero bits are those of the
     * address in the 32-bit process, not of the host address in its window. */
    if (is_wow64_window_ptr( *addr_ptr )) addr -= user_space_wow_base;
    if (zero_bits && zero_bits < 32 && (addr >> (32 - zero_bits)))
        return STATUS_INVALID_PARAMETER_4;
    if (zero_bits >= 32 && (addr & ~zero_bits))
        return STATUS_INVALID_PARAMETER_4;

    if (!is_win64 && !is_wow64())
    {
        if (zero_bits >= 32) return STATUS_INVALID_PARAMETER_4;
        if (alloc_type & AT_ROUND_TO_PAGE)
        {
            *addr_ptr = ROUND_ADDR( *addr_ptr, page_mask );
            mask = page_mask;
        }
    }
    else if (alloc_type & AT_ROUND_TO_PAGE) return STATUS_INVALID_PARAMETER_9;

    if (alloc_type & MEM_REPLACE_PLACEHOLDER) mask = page_mask;
    if (offset.u.LowPart & mask) return STATUS_MAPPED_ALIGNMENT;
    if ((UINT_PTR)*addr_ptr & mask) return STATUS_MAPPED_ALIGNMENT;
    if ((UINT_PTR)*addr_ptr & host_page_mask)
    {
        ERR( "unaligned placeholder at %p\n", *addr_ptr );
        return STATUS_MAPPED_ALIGNMENT;
    }

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        if (is_old_wow64() && !zero_bits) zero_bits = ~0u;

        memset( &call, 0, sizeof(call) );

        call.map_view.type         = APC_MAP_VIEW;
        call.map_view.handle       = wine_server_obj_handle( handle );
        call.map_view.addr         = wine_server_client_ptr( *addr_ptr );
        call.map_view.size         = *size_ptr;
        call.map_view.offset       = offset.QuadPart;
        call.map_view.zero_bits    = zero_bits;
        call.map_view.alloc_type   = alloc_type;
        call.map_view.prot         = protect;
        res = server_queue_process_apc( process, &call, &result );
        if (res != STATUS_SUCCESS) return res;

        if (NT_SUCCESS(result.map_view.status))
        {
            *addr_ptr = wine_server_get_ptr( result.map_view.addr );
            *size_ptr = result.map_view.size;
        }
        return result.map_view.status;
    }

    return virtual_map_section( handle, addr_ptr, 0, get_zero_bits_limit( zero_bits ), commit_size,
                                offset_ptr, size_ptr, alloc_type, protect, 0 );
}

/***********************************************************************
 *             NtMapViewOfSectionEx   (NTDLL.@)
 *             ZwMapViewOfSectionEx   (NTDLL.@)
 */
NTSTATUS WINAPI NtMapViewOfSectionEx( HANDLE handle, HANDLE process, PVOID *addr_ptr,
                                      const LARGE_INTEGER *offset_ptr, SIZE_T *size_ptr,
                                      ULONG alloc_type, ULONG protect,
                                      MEM_EXTENDED_PARAMETER *parameters, ULONG count )
{
    ULONG_PTR limit_low = 0, limit_high = 0, align = 0;
    ULONG attributes = 0;
    USHORT machine = 0;
    unsigned int status;
    SIZE_T mask = granularity_mask;
    LARGE_INTEGER offset;

    offset.QuadPart = offset_ptr ? offset_ptr->QuadPart : 0;

    TRACE( "handle=%p process=%p addr=%p off=%s size=0x%lx alloc_type=0x%x access=0x%x\n",
           handle, process, *addr_ptr, wine_dbgstr_longlong(offset.QuadPart), *size_ptr, alloc_type, protect );

    status = get_extended_params( parameters, count, &limit_low, &limit_high,
                                  &align, &attributes, &machine );
    if (status) return status;

    if (align) return STATUS_INVALID_PARAMETER;
    if (*addr_ptr && (limit_low || limit_high)) return STATUS_INVALID_PARAMETER;

    if (alloc_type & AT_ROUND_TO_PAGE)
    {
        if (is_win64 || is_wow64()) return STATUS_INVALID_PARAMETER;
        *addr_ptr = ROUND_ADDR( *addr_ptr, page_mask );
        mask = page_mask;
    }

    if (alloc_type & MEM_REPLACE_PLACEHOLDER) mask = page_mask;
    if (offset.u.LowPart & mask) return STATUS_MAPPED_ALIGNMENT;
    if ((UINT_PTR)*addr_ptr & mask) return STATUS_MAPPED_ALIGNMENT;
    if ((UINT_PTR)*addr_ptr & host_page_mask)
    {
        ERR( "unaligned placeholder at %p\n", *addr_ptr );
        return STATUS_MAPPED_ALIGNMENT;
    }

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        if (is_old_wow64() && !limit_high && !*addr_ptr) limit_high = ~0u;

        memset( &call, 0, sizeof(call) );

        call.map_view_ex.type         = APC_MAP_VIEW_EX;
        call.map_view_ex.handle       = wine_server_obj_handle( handle );
        call.map_view_ex.addr         = wine_server_client_ptr( *addr_ptr );
        call.map_view_ex.size         = *size_ptr;
        call.map_view_ex.offset       = offset.QuadPart;
        call.map_view_ex.limit_low    = limit_low;
        call.map_view_ex.limit_high   = limit_high;
        call.map_view_ex.alloc_type   = alloc_type;
        call.map_view_ex.prot         = protect;
        call.map_view_ex.machine      = machine;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (NT_SUCCESS(result.map_view_ex.status))
        {
            *addr_ptr = wine_server_get_ptr( result.map_view_ex.addr );
            *size_ptr = result.map_view_ex.size;
        }
        return result.map_view_ex.status;
    }

    return virtual_map_section( handle, addr_ptr, limit_low, limit_high, 0,
                                offset_ptr, size_ptr, alloc_type, protect, machine );
}


/***********************************************************************
 *             unmap_view_of_section
 *
 * NtUnmapViewOfSection[Ex] implementation.
 */
static NTSTATUS unmap_view_of_section( HANDLE process, PVOID addr, ULONG flags )
{
    struct file_view *view;
    unsigned int status = STATUS_NOT_MAPPED_VIEW;
    sigset_t sigset;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.unmap_view.type = APC_UNMAP_VIEW;
        call.unmap_view.addr = wine_server_client_ptr( addr );
        call.unmap_view.flags = flags;
        status = server_queue_process_apc( process, &call, &result );
        if (status == STATUS_SUCCESS) status = result.unmap_view.status;
        return status;
    }

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!(view = find_own_view( addr, 0 )) || is_view_valloc( view )) goto done;

    if (flags & MEM_PRESERVE_PLACEHOLDER && !(view->protect & VPROT_PLACEHOLDER))
    {
        status = STATUS_CONFLICTING_ADDRESSES;
        goto done;
    }
    if (view->protect & VPROT_SYSTEM)
    {
        struct builtin_module *builtin = get_builtin_module( view->base );

        if (builtin && builtin->refcount > 1)
        {
            TRACE( "not freeing in-use builtin %p\n", view->base );
            builtin->refcount--;
            server_leave_uninterrupted_section( &virtual_mutex, &sigset );
            return STATUS_SUCCESS;
        }
    }

    SERVER_START_REQ( unmap_view )
    {
        req->base = wine_server_client_ptr( view->base );
        status = wine_server_call( req );
    }
    SERVER_END_REQ;
    if (!status)
    {
        if (view->protect & SEC_IMAGE) release_builtin_module( view->base );
        if (flags & MEM_PRESERVE_PLACEHOLDER) free_pages_preserve_placeholder( view, view->base, view->size );
        else delete_view( view );
    }
    else FIXME( "failed to unmap %p %x\n", view->base, status );
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *             NtUnmapViewOfSection   (NTDLL.@)
 *             ZwUnmapViewOfSection   (NTDLL.@)
 */
NTSTATUS WINAPI NtUnmapViewOfSection( HANDLE process, PVOID addr )
{
    return unmap_view_of_section( process, addr, 0 );
}

/***********************************************************************
 *             NtUnmapViewOfSectionEx   (NTDLL.@)
 *             ZwUnmapViewOfSectionEx   (NTDLL.@)
 */
NTSTATUS WINAPI NtUnmapViewOfSectionEx( HANDLE process, PVOID addr, ULONG flags )
{
    static const ULONG type_mask = MEM_UNMAP_WITH_TRANSIENT_BOOST | MEM_PRESERVE_PLACEHOLDER;

    if (flags & ~type_mask)
    {
        WARN( "Unsupported flags %#x.\n", flags );
        return STATUS_INVALID_PARAMETER;
    }
    if (flags & MEM_UNMAP_WITH_TRANSIENT_BOOST) FIXME( "Ignoring MEM_UNMAP_WITH_TRANSIENT_BOOST.\n" );
    return unmap_view_of_section( process, addr, flags );
}

/******************************************************************************
 *             virtual_fill_image_information
 *
 * Helper for NtQuerySection.
 */
void virtual_fill_image_information( const struct pe_image_info *pe_info, SECTION_IMAGE_INFORMATION *info )
{
    info->TransferAddress             = wine_server_get_ptr( pe_info->base + pe_info->entry_point );
    info->ZeroBits                    = pe_info->zerobits;
    info->MaximumStackSize            = pe_info->stack_size;
    info->CommittedStackSize          = pe_info->stack_commit;
    info->SubSystemType               = pe_info->subsystem;
    info->MinorSubsystemVersion       = pe_info->subsystem_minor;
    info->MajorSubsystemVersion       = pe_info->subsystem_major;
    info->MajorOperatingSystemVersion = pe_info->osversion_major;
    info->MinorOperatingSystemVersion = pe_info->osversion_minor;
    info->ImageCharacteristics        = pe_info->image_charact;
    info->DllCharacteristics          = pe_info->dll_charact;
    info->Machine                     = pe_info->machine;
    info->ImageContainsCode           = pe_info->contains_code;
    info->ImageFlags                  = pe_info->image_flags;
    info->LoaderFlags                 = pe_info->loader_flags;
    info->ImageFileSize               = pe_info->file_size;
    info->CheckSum                    = pe_info->checksum;
#ifndef _WIN64 /* don't return 64-bit values to 32-bit processes */
    if (is_machine_64bit( pe_info->machine ))
    {
        info->TransferAddress = (void *)0x81231234;  /* sic */
        info->MaximumStackSize = 0x100000;
        info->CommittedStackSize = 0x10000;
    }
#endif
}

/******************************************************************************
 *             NtQuerySection   (NTDLL.@)
 *             ZwQuerySection   (NTDLL.@)
 */
NTSTATUS WINAPI NtQuerySection( HANDLE handle, SECTION_INFORMATION_CLASS class, void *ptr,
                                SIZE_T size, SIZE_T *ret_size )
{
    unsigned int status;
    struct pe_image_info image_info;

    switch (class)
    {
    case SectionBasicInformation:
        if (size < sizeof(SECTION_BASIC_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
        break;
    case SectionImageInformation:
        if (size < sizeof(SECTION_IMAGE_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
        break;
    default:
	FIXME( "class %u not implemented\n", class );
	return STATUS_NOT_IMPLEMENTED;
    }
    if (!ptr) return STATUS_ACCESS_VIOLATION;

    SERVER_START_REQ( get_mapping_info )
    {
        req->handle = wine_server_obj_handle( handle );
        req->access = SECTION_QUERY;
        wine_server_set_reply( req, &image_info, sizeof(image_info) );
        if (!(status = wine_server_call( req )))
        {
            if (class == SectionBasicInformation)
            {
                SECTION_BASIC_INFORMATION *info = ptr;
                info->Attributes    = reply->flags;
                info->BaseAddress   = NULL;
                info->Size.QuadPart = reply->size;
                if (ret_size) *ret_size = sizeof(*info);
            }
            else if (reply->flags & SEC_IMAGE)
            {
                SECTION_IMAGE_INFORMATION *info = ptr;
                virtual_fill_image_information( &image_info, info );
                if (ret_size) *ret_size = sizeof(*info);
            }
            else status = STATUS_SECTION_NOT_IMAGE;
        }
    }
    SERVER_END_REQ;

    return status;
}


/***********************************************************************
 *             NtFlushVirtualMemory   (NTDLL.@)
 *             ZwFlushVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtFlushVirtualMemory( HANDLE process, LPCVOID *addr_ptr,
                                      SIZE_T *size_ptr, IO_STATUS_BLOCK *io )
{
    struct file_view *view;
    unsigned int status = STATUS_SUCCESS;
    sigset_t sigset;
    void *addr = ROUND_ADDR( *addr_ptr, page_mask );

    if (io)
        FIXME("Currently output io values not set.\n");

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_flush.type = APC_VIRTUAL_FLUSH;
        call.virtual_flush.addr = wine_server_client_ptr( addr );
        call.virtual_flush.size = *size_ptr;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_flush.status == STATUS_SUCCESS)
        {
            *addr_ptr = wine_server_get_ptr( result.virtual_flush.addr );
            *size_ptr = result.virtual_flush.size;
        }
        return result.virtual_flush.status;
    }

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!(view = find_visible_view( addr, *size_ptr ))) status = STATUS_INVALID_PARAMETER;
    else
    {
        if (!*size_ptr) *size_ptr = view->size;
        *addr_ptr = addr;
#ifdef MS_ASYNC
        if (msync( ROUND_ADDR( addr, host_page_mask ), ROUND_SIZE( addr, *size_ptr, host_page_mask ), MS_ASYNC ))
            status = STATUS_NOT_MAPPED_DATA;
#endif
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *             NtGetWriteWatch   (NTDLL.@)
 *             ZwGetWriteWatch   (NTDLL.@)
 */
NTSTATUS WINAPI NtGetWriteWatch( HANDLE process, ULONG flags, PVOID base, SIZE_T size, PVOID *addresses,
                                 ULONG_PTR *count, ULONG *granularity )
{
    NTSTATUS status = STATUS_SUCCESS;
    sigset_t sigset;

    size = ROUND_SIZE( base, size, page_mask );
    base = ROUND_ADDR( base, page_mask );

    if (!count || !granularity) return STATUS_ACCESS_VIOLATION;
    if (!*count || !size) return STATUS_INVALID_PARAMETER;
    if (flags & ~WRITE_WATCH_FLAG_RESET) return STATUS_INVALID_PARAMETER;

    if (!addresses) return STATUS_ACCESS_VIOLATION;

    TRACE( "%p %x %p-%p %p %lu\n", process, flags, base, (char *)base + size,
           addresses, *count );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    if (find_visible_view( base, size ) && is_write_watch_range( base, size ))
    {
        ULONG_PTR pos = 0;
        char *addr = base;
        char *end = addr + size;

        if (use_kernel_writewatch)
            kernel_get_write_watches( base, size, addresses, count, flags & WRITE_WATCH_FLAG_RESET );
        else
        {
            while (pos < *count && addr < end)
            {
                if (!(get_page_vprot( addr ) & VPROT_WRITEWATCH)) addresses[pos++] = addr;
                addr += page_size;
            }
            size = addr - (char *)base;
            *count = pos;
        }
        if (flags & WRITE_WATCH_FLAG_RESET && (enable_write_exceptions || !use_kernel_writewatch))
        {
            if (use_kernel_writewatch)
                set_page_vprot_exec_write_protect( base, size );
            else
                set_page_vprot_bits( base, size, VPROT_WRITEWATCH, 0 );
            mprotect_range( base, size, 0, 0 );
        }
        *granularity = page_size;
    }
    else status = STATUS_INVALID_PARAMETER;

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *             NtResetWriteWatch   (NTDLL.@)
 *             ZwResetWriteWatch   (NTDLL.@)
 */
NTSTATUS WINAPI NtResetWriteWatch( HANDLE process, PVOID base, SIZE_T size )
{
    NTSTATUS status = STATUS_SUCCESS;
    sigset_t sigset;

    size = ROUND_SIZE( base, size, page_mask );
    base = ROUND_ADDR( base, page_mask );

    TRACE( "%p %p-%p\n", process, base, (char *)base + size );

    if (!size) return STATUS_INVALID_PARAMETER;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    if (find_visible_view( base, size ) && is_write_watch_range( base, size ))
        reset_write_watches( base, size );
    else
        status = STATUS_INVALID_PARAMETER;

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *             NtReadVirtualMemory   (NTDLL.@)
 *             ZwReadVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtReadVirtualMemory( HANDLE process, const void *addr, void *buffer,
                                     SIZE_T size, SIZE_T *bytes_read )
{
    unsigned int status;

    if (!virtual_check_buffer_for_write( buffer, size ))
    {
        status = STATUS_ACCESS_VIOLATION;
        size = 0;
    }
    else if (process == GetCurrentProcess())
    {
        __TRY
        {
            memmove( buffer, addr, size );
            status = STATUS_SUCCESS;
        }
        __EXCEPT
        {
            status = STATUS_PARTIAL_COPY;
            size = 0;
        }
        __ENDTRY
    }
    else
    {
        SERVER_START_REQ( read_process_memory )
        {
            req->handle = wine_server_obj_handle( process );
            req->addr   = wine_server_client_ptr( addr );
            wine_server_set_reply( req, buffer, size );
            if ((status = wine_server_call( req ))) size = 0;
        }
        SERVER_END_REQ;
    }
    if (bytes_read) *bytes_read = size;
    return status;
}


/***********************************************************************
 *           end_target_code_watches
 *
 * End the code watches for a write into another process, as end_code_watches does. An address that a
 * 32-bit program gives, or one below 4 GiB, means that offset in the window of the target, and only
 * the server knows which process that is. So the watch of the offset ends in every window: the
 * translator of a process whose memory stays as it is only translates the page once more.
 */
static void end_target_code_watches( char *addr, size_t size )
{
    unsigned int i;

    if ((ULONG_PTR)addr >= limit_4g && !is_wow64_window_ptr( addr ))
    {
        end_code_watches( addr, size );
        return;
    }
    for (i = 0; i < session_range_count; i++)
    {
        const struct ntdll_process *process = get_process_of_slot( session_ranges[i].owner );

        if (!session_ranges[i].window || !process->wow_base) continue;
        end_code_watches( (char *)process->wow_base + (ULONG)(ULONG_PTR)addr, size );
    }
}


/***********************************************************************
 *             NtWriteVirtualMemory   (NTDLL.@)
 *             ZwWriteVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtWriteVirtualMemory( HANDLE process, void *addr, const void *buffer,
                                      SIZE_T size, SIZE_T *bytes_written )
{
    unsigned int status;

    if (virtual_check_buffer_for_read( buffer, size ))
    {
        /* in single-process mode the memory of every process lies here */
        const BOOL local = paneport_mode || process == GetCurrentProcess();
        sigset_t sigset;

        if (local)
        {
            server_enter_uninterrupted_section( &virtual_mutex, &sigset );
            if (process == GetCurrentProcess()) end_code_watches( addr, size );
            else end_target_code_watches( addr, size );
        }
        SERVER_START_REQ( write_process_memory )
        {
            req->handle     = wine_server_obj_handle( process );
            req->addr       = wine_server_client_ptr( addr );
            wine_server_add_data( req, buffer, size );
            status = wine_server_call( req );
            size = reply->written;
        }
        SERVER_END_REQ;
        if (local) server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    }
    else
    {
        status = STATUS_PARTIAL_COPY;
        size = 0;
    }
    if (bytes_written) *bytes_written = size;
    return status;
}


/***********************************************************************
 *             NtAreMappedFilesTheSame   (NTDLL.@)
 *             ZwAreMappedFilesTheSame   (NTDLL.@)
 */
NTSTATUS WINAPI NtAreMappedFilesTheSame(PVOID addr1, PVOID addr2)
{
    struct file_view *view1, *view2;
    unsigned int status;
    sigset_t sigset;

    TRACE("%p %p\n", addr1, addr2);

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    view1 = find_visible_view( addr1, 0 );
    view2 = find_visible_view( addr2, 0 );

    if (!view1 || !view2)
        status = STATUS_INVALID_ADDRESS;
    else if (is_view_valloc( view1 ) || is_view_valloc( view2 ))
        status = STATUS_CONFLICTING_ADDRESSES;
    else if (view1 == view2)
        status = STATUS_SUCCESS;
    else if ((view1->protect & VPROT_SYSTEM) || (view2->protect & VPROT_SYSTEM))
        status = STATUS_NOT_SAME_DEVICE;
    else
    {
        SERVER_START_REQ( is_same_mapping )
        {
            req->base1 = wine_server_client_ptr( view1->base );
            req->base2 = wine_server_client_ptr( view2->base );
            status = wine_server_call( req );
        }
        SERVER_END_REQ;
    }

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


static NTSTATUS prefetch_memory( HANDLE process, ULONG_PTR count,
                                 PMEMORY_RANGE_ENTRY addresses, ULONG flags )
{
    ULONG_PTR i;
    PVOID base;
    SIZE_T size;
    static unsigned int once;

    if (!once++)
    {
        FIXME( "(process=%p,flags=%u) NtSetInformationVirtualMemory(VmPrefetchInformation) partial stub\n",
                process, flags );
    }

    for (i = 0; i < count; i++)
    {
        if (!addresses[i].NumberOfBytes) return STATUS_INVALID_PARAMETER_4;
    }

    if (process != NtCurrentProcess()) return STATUS_SUCCESS;

    for (i = 0; i < count; i++)
    {
        base = ROUND_ADDR( addresses[i].VirtualAddress, host_page_mask );
        size = ROUND_SIZE( addresses[i].VirtualAddress, addresses[i].NumberOfBytes, host_page_mask );
        madvise( base, size, MADV_WILLNEED );
    }

    return STATUS_SUCCESS;
}

static NTSTATUS set_dirty_state_information( ULONG_PTR count, MEMORY_RANGE_ENTRY *addresses )
{
    ULONG_PTR i;
    sigset_t sigset;
    NTSTATUS ret = STATUS_SUCCESS;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    for (i = 0; i < count; i++)
    {
        void *base = ROUND_ADDR( addresses[i].VirtualAddress, page_mask );
        SIZE_T size = ROUND_SIZE( addresses[i].VirtualAddress, addresses[i].NumberOfBytes, page_mask );
        struct file_view *view = find_visible_view( base, size );

        if (!view)
        {
            ret = STATUS_MEMORY_NOT_ALLOCATED;
            break;
        }
        if (use_kernel_writewatch) reset_write_watches( base, size );
        else if (set_page_vprot_exec_write_protect( base, size ))
            mprotect_range( base, size, 0, 0 );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}

/***********************************************************************
 *           NtSetInformationVirtualMemory   (NTDLL.@)
 *           ZwSetInformationVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtSetInformationVirtualMemory( HANDLE process,
                                               VIRTUAL_MEMORY_INFORMATION_CLASS info_class,
                                               ULONG_PTR count, PMEMORY_RANGE_ENTRY addresses,
                                               PVOID ptr, ULONG size )
{
    TRACE("(%p, info_class=%d, %lu, %p, %p, %u)\n",
          process, info_class, count, addresses, ptr, size);

    switch (info_class)
    {
    case VmPrefetchInformation:
        if (!ptr) return STATUS_INVALID_PARAMETER_5;
        if (size != sizeof(ULONG)) return STATUS_INVALID_PARAMETER_6;
        if (!count) return STATUS_INVALID_PARAMETER_3;
        return prefetch_memory( process, count, addresses, *(ULONG *)ptr );

    case VmPageDirtyStateInformation:
        if (process != GetCurrentProcess()) return STATUS_NOT_SUPPORTED;
        if (!enable_write_exceptions) return STATUS_NOT_SUPPORTED;
        if (!ptr) return STATUS_INVALID_PARAMETER_5;
        if (size != sizeof(ULONG)) return STATUS_INVALID_PARAMETER_6;
        if (*(ULONG *)ptr) return STATUS_INVALID_PARAMETER_5;
        if (!count) return STATUS_INVALID_PARAMETER_3;
        return set_dirty_state_information( count, addresses );

    default:
        FIXME("(%p,info_class=%d,%lu,%p,%p,%u) Unknown information class\n",
              process, info_class, count, addresses, ptr, size);
        return STATUS_INVALID_PARAMETER_2;
    }
}


/**********************************************************************
 *           NtFlushInstructionCache  (NTDLL.@)
 */
NTSTATUS WINAPI NtFlushInstructionCache( HANDLE handle, const void *addr, SIZE_T size )
{
#if defined(__x86_64__) || defined(__i386__)
    /* no-op */
#elif defined(__APPLE__) && defined(__aarch64__)
    /* Not HAVE___CLEAR_CACHE: the iOS build has none, and flushed nothing, so that the code
     * that FEX generates ran stale on a device. */
    if (handle == GetCurrentProcess())
    {
        size_t flushed = virtual_flush_icache( addr, size );

        if (flushed)
        {
            InterlockedIncrement64( &jit_pool_icache_flushes );
            InterlockedExchangeAdd64( &jit_pool_icache_flush_bytes, flushed );
        }
    }
    else
    {
        static int once;
        if (!once++) FIXME( "%p %p %ld other process not supported\n", handle, addr, size );
    }
#elif defined(HAVE___CLEAR_CACHE)
    if (handle == GetCurrentProcess())
    {
        __clear_cache( (char *)addr, (char *)addr + size );
    }
    else
    {
        static int once;
        if (!once++) FIXME( "%p %p %ld other process not supported\n", handle, addr, size );
    }
#elif defined(__aarch64__)
# error "NtFlushInstructionCache has no way to flush the instruction cache on this aarch64 platform"
#else
    static int once;
    if (!once++) FIXME( "%p %p %ld\n", handle, addr, size );
#endif
    return STATUS_SUCCESS;
}


#ifdef __APPLE__

static kern_return_t (*p_thread_get_register_pointer_values)( thread_t, uintptr_t*, size_t*, uintptr_t* );
static struct unix_once tgrpvs_init_once = UNIX_ONCE_INIT;

static int tgrpvs_init(void)
{
    p_thread_get_register_pointer_values = dlsym( RTLD_DEFAULT, "thread_get_register_pointer_values" );
    if (!p_thread_get_register_pointer_values)
        FIXME( "thread_get_register_pointer_values not supported for NtFlushProcessWriteBuffers\n" );
    return TRUE;  /* a failure is final too */
}

/**********************************************************************
 *           NtFlushProcessWriteBuffers  (NTDLL.@)
 */
NTSTATUS WINAPI NtFlushProcessWriteBuffers(void)
{
    /* Taken from https://github.com/dotnet/runtime/blob/7be37908e5a1cbb83b1062768c1649827eeaceaa/src/coreclr/pal/src/thread/process.cpp#L2799 */
    mach_msg_type_number_t count, i;
    thread_act_array_t threads;

    unix_once( &tgrpvs_init_once, tgrpvs_init );
    if (!p_thread_get_register_pointer_values) return STATUS_SUCCESS;

    /* Get references to all threads of this process */
    if (task_threads( mach_task_self(), &threads, &count )) return STATUS_SUCCESS;

    for (i = 0; i < count; i++)
    {
        uintptr_t reg_values[128];
        size_t reg_count = ARRAY_SIZE( reg_values );
        uintptr_t sp;

        /* Request the thread's register pointer values to force the thread to go through a memory barrier */
        p_thread_get_register_pointer_values( threads[i], &sp, &reg_count, reg_values );
        mach_port_deallocate( mach_task_self(), threads[i] );
    }
    vm_deallocate( mach_task_self(), (vm_address_t)threads, count * sizeof(threads[0]) );
    return STATUS_SUCCESS;
}

#elif defined(__linux__) && defined(__NR_membarrier)

#define MEMBARRIER_CMD_PRIVATE_EXPEDITED            0x08
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED   0x10

static struct unix_once membarrier_init_once = UNIX_ONCE_INIT;

static int membarrier( int cmd, unsigned int flags, int cpu_id )
{
    return syscall( __NR_membarrier, cmd, flags, cpu_id );
}

static int membarrier_init(void)
{
    if (membarrier( MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0 ))
        FIXME( "membarrier not supported for NtFlushProcessWriteBuffers\n" );
    return TRUE;  /* a failure is final too */
}

/**********************************************************************
 *           NtFlushProcessWriteBuffers  (NTDLL.@)
 */
NTSTATUS WINAPI NtFlushProcessWriteBuffers(void)
{
    unix_once( &membarrier_init_once, membarrier_init );
    membarrier( MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0 );
    return STATUS_SUCCESS;
}

#else /* __linux__ */

/**********************************************************************
 *           NtFlushProcessWriteBuffers  (NTDLL.@)
 */
NTSTATUS WINAPI NtFlushProcessWriteBuffers(void)
{
    static int once = 0;
    if (!once++) FIXME( "stub\n" );
    return STATUS_SUCCESS;
}

#endif

/**********************************************************************
 *           NtCreatePagingFile  (NTDLL.@)
 */
NTSTATUS WINAPI NtCreatePagingFile( UNICODE_STRING *name, LARGE_INTEGER *min_size,
                                    LARGE_INTEGER *max_size, LARGE_INTEGER *actual_size )
{
    FIXME( "(%s %p %p %p) stub\n", debugstr_us(name), min_size, max_size, actual_size );
    return STATUS_SUCCESS;
}

#ifndef _WIN64

/***********************************************************************
 *             NtWow64AllocateVirtualMemory64   (NTDLL.@)
 *             ZwWow64AllocateVirtualMemory64   (NTDLL.@)
 */
NTSTATUS WINAPI NtWow64AllocateVirtualMemory64( HANDLE process, ULONG64 *ret, ULONG64 zero_bits,
                                                ULONG64 *size_ptr, ULONG type, ULONG protect )
{
    void *base;
    SIZE_T size;
    unsigned int status;

    TRACE("%p %s %s %x %08x\n", process,
          wine_dbgstr_longlong(*ret), wine_dbgstr_longlong(*size_ptr), type, protect );

    if (!*size_ptr) return STATUS_INVALID_PARAMETER_4;
    if (zero_bits > 21 && zero_bits < 32) return STATUS_INVALID_PARAMETER_3;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_alloc.type         = APC_VIRTUAL_ALLOC;
        call.virtual_alloc.addr         = *ret;
        call.virtual_alloc.size         = *size_ptr;
        call.virtual_alloc.zero_bits    = zero_bits;
        call.virtual_alloc.op_type      = type;
        call.virtual_alloc.prot         = protect;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_alloc.status == STATUS_SUCCESS)
        {
            *ret      = result.virtual_alloc.addr;
            *size_ptr = result.virtual_alloc.size;
        }
        return result.virtual_alloc.status;
    }

    base = (void *)(ULONG_PTR)*ret;
    size = *size_ptr;
    if ((ULONG_PTR)base != *ret) return STATUS_CONFLICTING_ADDRESSES;
    if (size != *size_ptr) return STATUS_WORKING_SET_LIMIT_RANGE;

    status = NtAllocateVirtualMemory( process, &base, zero_bits, &size, type, protect );
    if (!status)
    {
        *ret = (ULONG_PTR)base;
        *size_ptr = size;
    }
    return status;
}


/***********************************************************************
 *             NtWow64ReadVirtualMemory64   (NTDLL.@)
 *             ZwWow64ReadVirtualMemory64   (NTDLL.@)
 */
NTSTATUS WINAPI NtWow64ReadVirtualMemory64( HANDLE process, ULONG64 addr, void *buffer,
                                            ULONG64 size, ULONG64 *bytes_read )
{
    unsigned int status;

    if (size > MAXLONG) size = MAXLONG;

    if (virtual_check_buffer_for_write( buffer, size ))
    {
        SERVER_START_REQ( read_process_memory )
        {
            req->handle = wine_server_obj_handle( process );
            req->addr   = addr;
            wine_server_set_reply( req, buffer, size );
            if ((status = wine_server_call( req ))) size = 0;
        }
        SERVER_END_REQ;
    }
    else
    {
        status = STATUS_ACCESS_VIOLATION;
        size = 0;
    }
    if (bytes_read) *bytes_read = size;
    return status;
}


/***********************************************************************
 *             NtWow64WriteVirtualMemory64   (NTDLL.@)
 *             ZwWow64WriteVirtualMemory64   (NTDLL.@)
 */
NTSTATUS WINAPI NtWow64WriteVirtualMemory64( HANDLE process, ULONG64 addr, const void *buffer,
                                             ULONG64 size, ULONG64 *bytes_written )
{
    unsigned int status;

    if (size > MAXLONG) size = MAXLONG;

    if (virtual_check_buffer_for_read( buffer, size ))
    {
        SERVER_START_REQ( write_process_memory )
        {
            req->handle     = wine_server_obj_handle( process );
            req->addr       = addr;
            wine_server_add_data( req, buffer, size );
            if ((status = wine_server_call( req ))) size = 0;
        }
        SERVER_END_REQ;
    }
    else
    {
        status = STATUS_PARTIAL_COPY;
        size = 0;
    }
    if (bytes_written) *bytes_written = size;
    return status;
}


/***********************************************************************
 *             NtWow64GetNativeSystemInformation   (NTDLL.@)
 *             ZwWow64GetNativeSystemInformation   (NTDLL.@)
 */
NTSTATUS WINAPI NtWow64GetNativeSystemInformation( SYSTEM_INFORMATION_CLASS class, void *info,
                                                   ULONG len, ULONG *retlen )
{
    NTSTATUS status;

    switch (class)
    {
    case SystemCpuInformation:
        status = NtQuerySystemInformation( class, info, len, retlen );
        if (!status && is_old_wow64())
        {
            SYSTEM_CPU_INFORMATION *cpu = info;

            if (cpu->ProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL)
                cpu->ProcessorArchitecture = PROCESSOR_ARCHITECTURE_AMD64;
        }
        return status;
    case SystemBasicInformation:
    case SystemEmulationBasicInformation:
    case SystemEmulationProcessorInformation:
        return NtQuerySystemInformation( class, info, len, retlen );
    case SystemNativeBasicInformation:
        return NtQuerySystemInformation( SystemBasicInformation, info, len, retlen );
    default:
        if (is_old_wow64()) return STATUS_INVALID_INFO_CLASS;
        return NtQuerySystemInformation( class, info, len, retlen );
    }
}

/***********************************************************************
 *             NtWow64IsProcessorFeaturePresent   (NTDLL.@)
 *             ZwWow64IsProcessorFeaturePresent   (NTDLL.@)
 */
NTSTATUS WINAPI NtWow64IsProcessorFeaturePresent( UINT feature )
{
    return feature < PROCESSOR_FEATURE_MAX && user_shared_data->ProcessorFeatures[feature];
}

#endif  /* _WIN64 */
