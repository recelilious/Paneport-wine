/*
 * Unix interface for Win32 syscalls
 *
 * Copyright (C) 2021 Alexandre Julliard
 * Changed for Paneport on 2026-12-22: keeps the records of a process's threads in its state, so that its end can free them.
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

#include <stdarg.h>

#include "ntstatus.h"
#include "windef.h"
#include "winnt.h"
#include "ntgdi_private.h"
#include "ntuser_private.h"
#include "ntuser.h"
#include "wine/asm.h"
#include "wine/unixlib.h"
#include "win32syscalls.h"

#if defined(__aarch64__) && defined(__APPLE__)

/* macOS doesn't follow the standard ABI for stack packing: types
 * smaller that 64-bit are packed on the stack. The first 8 args are
 * in registers, so it only affects a few functions.
 */

#define WRAP_FUNC(name,code) \
    extern NTSTATUS wrap_##name(void); \
    __ASM_GLOBAL_FUNC( wrap_##name, code "b " __ASM_NAME(#name) )

WRAP_FUNC( NtGdiAlphaBlend, /* int, int, DWORD, HANDLE */
           "ldp x8, x9, [sp, #0x08]\n\t"
           "ldr x10, [sp, #0x18]\n\t"
           "stp w8, w9, [sp, #0x4]\n\t"
           "str x10, [sp, #0x10]\n\t" )
WRAP_FUNC( NtGdiArcInternal, /* INT, INT */
           "ldr w8, [sp, #8]\n\t"
           "str w8, [sp, #4]\n\t" )
WRAP_FUNC( NtGdiBitBlt, /* DWORD, DWORD, FLONG */
           "ldp x8, x9, [sp, #8]\n\t"
           "stp w8, w9, [sp, #4]\n\t" )
WRAP_FUNC( NtGdiCreateDIBitmapInternal, /* UINT, ULONG, HANDLE */
           "ldp x8, x9, [sp, #8]\n\t"
           "str w8, [sp, #4]\n\t"
           "str x9, [sp, #8]\n\t" )
WRAP_FUNC( NtGdiExtCreatePen, /* ULONG, BOOL, HBRUSH */
           "ldp x8, x9, [sp, #8]\n\t"
           "str w8, [sp, #4]\n\t"
           "str x9, [sp, #8]\n\t" )
WRAP_FUNC( NtGdiMaskBlt, /* HBITMAP, INT, INT, DWORD, DWORD */
           "ldp x8, x9, [sp, #0x8]\n\t"
           "ldp x10, x11, [sp, #0x18]\n\t"
           "stp w8, w9, [sp, #0x8]\n\t"
           "stp w10, w11, [sp, #0x10]\n\t" )
WRAP_FUNC( NtGdiPlgBlt,/* INT, INT, DWORD */
           "ldp x8, x9, [sp, #8]\n\t"
           "stp w8, w9, [sp, #4]\n\t" )
WRAP_FUNC( NtGdiSetDIBitsToDeviceInternal, /* UINT, void*, BITMAPINFO*, UINT, UINT, UINT, BOOL, HANDLE */
           "ldp x8, x9, [sp, #0x20]\n\t"
           "ldp x10, x11, [sp, #0x30]\n\t"
           "str w8, [sp, #0x1c]\n\t"
           "stp w9, w10, [sp, #0x20]\n\t"
           "str x11, [sp, #0x28]\n\t" )
WRAP_FUNC( NtGdiStretchBlt, /* INT, INT, DWORD, COLORREF */
           "ldr w8, [sp, #0x8]\n\t"
           "ldp x9, x10, [sp, #0x10]\n\t"
           "str w8, [sp, #0x4]\n\t"
           "stp w9, w10, [sp, #0x8]\n\t" )
WRAP_FUNC( NtGdiStretchDIBitsInternal, /* INT, void*, BITMAPINFO*, UINT, DWORD, UINT, UINT, HANDLE */
           "ldp x8, x9, [sp, #0x20]\n\t"
           "ldp x10, x11, [sp, #0x30]\n\t"
           "str w8, [sp, #0x1c]\n\t"
           "stp w9, w10, [sp, #0x20]\n\t"
           "str x11, [sp, #0x28]\n\t" )
WRAP_FUNC( NtGdiTransparentBlt, /* int, int, UINT */
           "ldp x8, x9, [sp, #8]\n\t"
           "stp w8, w9, [sp, #4]\n\t" )
WRAP_FUNC( NtUserDeferWindowPosAndBand, /* UINT, UINT */
           "ldr w8, [sp, #8]\n\t"
           "str w8, [sp, #4]\n\t" )

#define NtGdiAlphaBlend wrap_NtGdiAlphaBlend
#define NtGdiArcInternal wrap_NtGdiArcInternal
#define NtGdiBitBlt wrap_NtGdiBitBlt
#define NtGdiCreateDIBitmapInternal wrap_NtGdiCreateDIBitmapInternal
#define NtGdiExtCreatePen wrap_NtGdiExtCreatePen
#define NtGdiMaskBlt wrap_NtGdiMaskBlt
#define NtGdiPlgBlt wrap_NtGdiPlgBlt
#define NtGdiSetDIBitsToDeviceInternal wrap_NtGdiSetDIBitsToDeviceInternal
#define NtGdiStretchBlt wrap_NtGdiStretchBlt
#define NtGdiStretchDIBitsInternal wrap_NtGdiStretchDIBitsInternal
#define NtGdiTransparentBlt wrap_NtGdiTransparentBlt
#define NtUserDeferWindowPosAndBand wrap_NtUserDeferWindowPosAndBand

#undef WRAP_FUNC

#endif  /* __aarch64__ && __APPLE__ */

static void stub_syscall( const char *name )
{
    CONTEXT context = { .ContextFlags = CONTEXT_FULL };
    EXCEPTION_RECORD rec =
    {
        .ExceptionCode = EXCEPTION_WINE_STUB,
        .ExceptionFlags = EXCEPTION_NONCONTINUABLE,
        .NumberParameters = 2,
        .ExceptionInformation[0] = (ULONG_PTR)"win32u",
        .ExceptionInformation[1] = (ULONG_PTR)name,
    };
    NtGetContextThread( GetCurrentThread(), &context );
#ifdef __i386__
    rec.ExceptionAddress = (void *)context.Eip;
#elif defined __x86_64__
    rec.ExceptionAddress = (void *)context.Rip;
#elif defined __arm__ || defined __aarch64__
    rec.ExceptionAddress = (void *)context.Pc;
#endif
    NtRaiseException( &rec, &context, TRUE );
}

#define SYSCALL_STUB(name) static void name(void) { stub_syscall( #name ); }
ALL_SYSCALL_STUBS

static ULONG_PTR syscalls[] =
{
#define SYSCALL_ENTRY(id,name,args) (ULONG_PTR)name,
    ALL_SYSCALLS
#undef SYSCALL_ENTRY
};

static BYTE arguments[ARRAY_SIZE(syscalls)] =
{
#define SYSCALL_ENTRY(id,name,args) args,
    ALL_SYSCALLS
#undef SYSCALL_ENTRY
};

static const char *syscall_names[] =
{
#define SYSCALL_ENTRY(id,name,args) #name,
    ALL_SYSCALLS
#undef SYSCALL_ENTRY
};

static const char *usercall_names[NtUserCallCount] =
{
#define USER32_CALLBACK_ENTRY(name) "NtUser" #name,
    ALL_USER32_CALLBACKS
#undef USER32_CALLBACK_ENTRY
};

static pthread_key_t user_thread_info_key;

/* runs once for the library; __wine_unix_process_init follows it for each process */
NTSTATUS __wine_unix_lib_init(void)
{
    KeAddSystemServiceTable( syscalls, NULL, ARRAY_SIZE(syscalls), arguments, 1 );
    ntdll_add_syscall_debug_info( 1, syscall_names, usercall_names );
    pthread_key_create( &user_thread_info_key, NULL );
    user_lock_init();
    return STATUS_SUCCESS;
}

static void add_user_thread_info( struct win32u_process *process, struct user_thread_info *info )
{
    unix_mutex_lock( &process->threads_lock );
    list_add_tail( &process->threads, &info->entry );
    unix_mutex_unlock( &process->threads_lock );
}

/* free a thread's record with what only the thread uses; it must be on no list */
void free_user_thread_info( struct user_thread_info *info )
{
    destroy_thread_pointers( info );
    free( info->rawinput );
    free( info->session_data );
    free( info->mouse_tracking_info );
    free( info->opengl_data );  /* not the contexts in it, which only the thread's own detach destroys */
    free( info );
}

/* free the records of the threads that were ended by force, which did not come to their detach */
void free_process_threads( struct win32u_process *process )
{
    struct user_thread_info *info, *next;

    LIST_FOR_EACH_ENTRY_SAFE( info, next, &process->threads, struct user_thread_info, entry )
        free_user_thread_info( info );
}

/* Drop the calling thread's record. This is the last step of the thread's detach, and it frees all
 * at once: a thread may be ended by force in one of the earlier steps, and then the end of the
 * process frees what the record names. */
void release_user_thread_info(void)
{
    struct win32u_process *process = get_win32u_process();
    struct user_thread_info *info = pthread_getspecific( user_thread_info_key );

    if (!info) return;
    pthread_setspecific( user_thread_info_key, NULL );
    unix_mutex_lock( &process->threads_lock );
    list_remove( &info->entry );
    unix_mutex_unlock( &process->threads_lock );
    free_user_thread_info( info );
}

struct user_thread_info *get_user_thread_info(void)
{
    struct user_thread_info *info = pthread_getspecific( user_thread_info_key );

    if (!info)
    {
        TEB *teb = NtCurrentTeb();

        info = calloc( 1, sizeof(*info) );
        pthread_setspecific( user_thread_info_key, info );
        list_init( &info->known_pointers );

        if (teb)
        {
#ifndef _WIN64
            if (teb->GdiBatchCount)
            {
                TEB64 *teb64 = (TEB64 *)(UINT_PTR)teb->GdiBatchCount;
                info->client_info = (struct ntuser_thread_info *)teb64->Win32ClientInfo;
            }
            else
#endif
            info->client_info = (struct ntuser_thread_info *)teb->Win32ClientInfo;
            add_user_thread_info( get_win32u_process(), info );
        }
    }
    return info;
}
