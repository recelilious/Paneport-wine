/*
 * The start and the end of a Windows process in win32u, for Paneport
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

#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>

#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "win32u_private.h"
#include "ntuser_private.h"

/***********************************************************************
 *           is_thread_terminating
 *
 * Whether the calls of the calling thread fail because the thread is being ended by force, which
 * happens while it holds a lock. What the processes share must not keep the result of such a call.
 */
BOOL is_thread_terminating(void)
{
    THREAD_BASIC_INFORMATION info;

    return NtQueryInformationThread( GetCurrentThread(), ThreadBasicInformation, &info, sizeof(info),
                                     NULL ) == STATUS_THREAD_IS_TERMINATING;
}

static void init_recursive_mutex( pthread_mutex_t *mutex )
{
    pthread_mutexattr_t attr;

    pthread_mutexattr_init( &attr );
    pthread_mutexattr_settype( &attr, PTHREAD_MUTEX_RECURSIVE );
    pthread_mutex_init( mutex, &attr );
    pthread_mutexattr_destroy( &attr );
}


static void init_once( struct unix_once *once )
{
    pthread_mutex_init( &once->mutex, NULL );
}


/***********************************************************************
 *           __wine_unix_process_init
 *
 * Makes the state of a process that loads the library. It holds what must be there before the first
 * call; init_user does the rest at the process's first use of GDI or USER, as upstream does.
 */
DECLSPEC_EXPORT int __wine_unix_process_init( struct unix_process *unix_process )
{
    struct win32u_process *process;

    if (!(process = calloc( 1, sizeof(*process) ))) return STATUS_NO_MEMORY;

#ifdef _WIN64
    if (NtCurrentTeb()->WowTebOffset)
    {
        SYSTEM_BASIC_INFORMATION info;

        NtQuerySystemInformation( SystemEmulationBasicInformation, &info, sizeof(info), NULL );
        process->addr_limit = (ULONG_PTR)info.HighestUserAddress | 0x7fffffff;
    }
#endif
    pthread_mutex_init( &process->threads_lock, NULL );
    list_init( &process->threads );
    init_recursive_mutex( &process->user_lock );

    init_once( &process->classes.init_once );
    init_once( &process->classes.builtin_once );
    list_init( &process->classes.list );
    pthread_mutex_init( &process->classes.winprocs_lock, NULL );
    process->classes.winprocs_used = NTUSER_NB_PROCS;

    init_recursive_mutex( &process->gdi.lock );
    pthread_mutex_init( &process->dc.attr_lock, NULL );
    list_init( &process->dc.attr_buckets );
    init_font_process( &process->fonts );
    pthread_mutex_init( &process->glyphs.lock, NULL );
    list_init( &process->glyphs.fonts );

    pthread_mutex_init( &process->d3dkmt.lock, NULL );
    list_init( &process->d3dkmt.sources );

    list_init( &process->dce.dces );
    pthread_mutex_init( &process->dce.surfaces_mutex, NULL );
    list_init( &process->dce.surfaces );

    process->sysparams.layout    = ~0u;
    process->sysparams.decorated = TRUE;
    process->sysparams.grab      = TRUE;
    pthread_mutex_init( &process->sysparams.dc_lock, NULL );
    pthread_mutex_init( &process->display.lock, NULL );
    list_init( &process->display.gpu_list );
    list_init( &process->display.source_list );
    list_init( &process->display.monitor_list );

    pthread_mutex_init( &process->windows.clients_lock, NULL );
    list_init( &process->windows.used_clients );
    list_init( &process->windows.unused_clients );

    pthread_mutex_init( &process->clipboard.lock, NULL );
    list_init( &process->clipboard.formats );
    list_init( &process->clipboard.stale_formats );
    list_init( &process->cursors.icons );

    pthread_mutex_init( &process->imm.lock, NULL );
    list_init( &process->imm.threads );
    list_init( &process->imm.updates );
    process->input.mouse_in_pointer    = -1;
    process->input.text_cursor.timeout = 500;
    pthread_mutex_init( &process->rawinput.lock, NULL );
    list_init( &process->rawinput.devices );

    pthread_mutex_init( &process->session.lock, NULL );
    list_init( &process->session.blocks );

    unix_process->libs[UNIX_PROCESS_WIN32U] = process;
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           __wine_unix_process_reap
 *
 * Frees the state of a process at its end. No other process sees anything of the state, so the
 * steps before the last have nothing to do: what is on the screen is the display driver's. What
 * OpenGL and Vulkan made for the process stays; neither is there where processes share the library.
 */
DECLSPEC_EXPORT int __wine_unix_process_reap( struct unix_process *unix_process, enum unix_process_reap step )
{
    struct win32u_process *process = unix_process->libs[UNIX_PROCESS_WIN32U];

    if (step != UNIX_PROCESS_REAP_FREE || !process) return 1;

    if (!free_process_fonts( process )) return 0;  /* before anything else, as only this can fail */
    free_process_threads( process );
    free_process_user_objects( process );
    free_process_dces( process );
    free_process_classes( process );
    free_process_gdi_objects( process );  /* with the last references to window surfaces */
    free_process_dc_attrs( process );
    free_process_glyphs( process );
    free_process_session_blocks( process );
    free_process_clipboard( process );
    free_process_imm( process );
    free_process_rawinput( process );
    free_process_d3dkmt( process );
    free_process_display( process );

    pthread_mutex_destroy( &process->threads_lock );
    pthread_mutex_destroy( &process->user_lock );
    pthread_mutex_destroy( &process->classes.init_once.mutex );
    pthread_mutex_destroy( &process->classes.builtin_once.mutex );
    pthread_mutex_destroy( &process->classes.winprocs_lock );
    pthread_mutex_destroy( &process->gdi.lock );
    pthread_mutex_destroy( &process->dc.attr_lock );
    pthread_mutex_destroy( &process->glyphs.lock );
    pthread_mutex_destroy( &process->sysparams.dc_lock );
    pthread_mutex_destroy( &process->display.lock );
    pthread_mutex_destroy( &process->d3dkmt.lock );
    pthread_mutex_destroy( &process->dce.surfaces_mutex );
    pthread_mutex_destroy( &process->windows.clients_lock );
    pthread_mutex_destroy( &process->clipboard.lock );
    pthread_mutex_destroy( &process->imm.lock );
    pthread_mutex_destroy( &process->rawinput.lock );
    pthread_mutex_destroy( &process->session.lock );

    unix_process->libs[UNIX_PROCESS_WIN32U] = NULL;
    free( process );
    return 1;
}
