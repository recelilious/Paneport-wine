/*
 * iOS driver for Paneport: start and entry points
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

#include <stdlib.h>

#include "iosdrv.h"

pthread_mutex_t iosdrv_mutex = PTHREAD_MUTEX_INITIALIZER;

static sigset_t lock_set;  /* the mask of the thread that holds the lock, guarded by it */


/* The signals that ntdll's server_block_set holds, thread control's SIGUSR1 and SIGUSR2 among them. */
void iosdrv_block_signals( sigset_t *old_set )
{
    sigset_t set;

    sigemptyset( &set );
    sigaddset( &set, SIGALRM );
    sigaddset( &set, SIGIO );
    sigaddset( &set, SIGINT );
    sigaddset( &set, SIGHUP );
    sigaddset( &set, SIGQUIT );
    sigaddset( &set, SIGUSR1 );
    sigaddset( &set, SIGUSR2 );
    sigaddset( &set, SIGCHLD );
    pthread_sigmask( SIG_BLOCK, &set, old_set );
}

void iosdrv_lock(void)
{
    sigset_t old_set;

    iosdrv_block_signals( &old_set );
    unix_mutex_lock( &iosdrv_mutex );
    lock_set = old_set;
}

/* For the main thread's job, which must not wait for a thread that holds the lock. */
BOOL iosdrv_trylock(void)
{
    sigset_t old_set;

    iosdrv_block_signals( &old_set );
    if (!unix_mutex_trylock( &iosdrv_mutex ))
    {
        pthread_sigmask( SIG_SETMASK, &old_set, NULL );
        return FALSE;
    }
    lock_set = old_set;
    return TRUE;
}

void iosdrv_unlock(void)
{
    sigset_t old_set = lock_set;

    unix_mutex_unlock( &iosdrv_mutex );
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );
}

/* Waits for a condition with the lock held, which other threads take meanwhile. It stays counted for
 * this thread, which has it again afterwards. */
int iosdrv_wait( pthread_cond_t *cond, const struct timespec *deadline )
{
    sigset_t old_set = lock_set;
    int ret = pthread_cond_timedwait( cond, &iosdrv_mutex, deadline );

    lock_set = old_set;
    return ret;
}


/* The state of a process, made at the first call. Two threads of the process can come here at once. */
static struct iosdrv_process *make_process( struct unix_process *process )
{
    void **slot = &process->libs[UNIX_PROCESS_DISPLAY], *other = NULL;
    struct iosdrv_process *state;

    if ((state = __atomic_load_n( slot, __ATOMIC_ACQUIRE ))) return state;
    if (!(state = calloc( 1, sizeof(*state) ))) return NULL;
    list_init( &state->mode_entry );
    if (__atomic_compare_exchange_n( slot, &other, state, FALSE, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE )) return state;
    free( state );
    return other;
}

struct iosdrv_process *iosdrv_get_process(void)
{
    return make_process( get_unix_process() );
}

/***********************************************************************
 *           __wine_unix_process_init
 *
 * For a process that loads the driver's PE half. ntdll takes a second reference to a library that has
 * this entry point, which keeps the driver when that process ends and its copy of the PE half goes.
 */
DECLSPEC_EXPORT int __wine_unix_process_init( struct unix_process *process )
{
    return make_process( process ) ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}


/* win32u's null driver stands in for every entry that is missing: the keyboard has none, since the
 * US tables of win32u serve it, and input reaches the server through NtUserSendHardwareInput. */
static const struct user_driver_funcs iosdrv_funcs =
{
    .dc_funcs.priority = GDI_PRIORITY_GRAPHICS_DRV,

    .pChangeDisplaySettings = iosdrv_ChangeDisplaySettings,
    .pUpdateDisplayDevices = iosdrv_UpdateDisplayDevices,
    .pCreateWindow = iosdrv_CreateWindow,
    .pDestroyWindow = iosdrv_DestroyWindow,
    .pDestroyCursorIcon = iosdrv_DestroyCursorIcon,
    .pSetCursor = iosdrv_SetCursor,
    .pSetCursorPos = iosdrv_SetCursorPos,
    .pProcessEvents = iosdrv_ProcessEvents,
    .pSetDesktopWindow = iosdrv_SetDesktopWindow,
    .pWindowMessage = iosdrv_WindowMessage,
    .pWindowPosChanging = iosdrv_WindowPosChanging,
    .pWindowPosChanged = iosdrv_WindowPosChanged,
    .pCreateWindowSurface = iosdrv_CreateWindowSurface,
    .pThreadDetach = iosdrv_ThreadDetach,
};

/* The driver starts once for the session: a second start would take the display anew and forget a
 * change of focus that no thread has posted yet. The host's handlers belong to the session, and
 * win32u keeps one driver for every process. */
static int start_driver(void)
{
    if (!iosdrv_init_display()) return FALSE;
    /* a session without input still shows its windows */
    iosdrv_init_input();
    __wine_set_user_driver( &iosdrv_funcs, WINE_GDI_DRIVER_VERSION );
    return TRUE;
}

/* The PE half calls this in each process that loads it. The first process alone may do so, since the
 * driver never calls back into its PE half: the other processes find the driver set in win32u. */
static NTSTATUS iosdrv_init( void *arg )
{
    static struct unix_once start_once = UNIX_ONCE_INIT;

    return unix_once( &start_once, start_driver ) ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    iosdrv_init,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count );

#ifdef _WIN64

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    iosdrv_init,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count );

#endif /* _WIN64 */
