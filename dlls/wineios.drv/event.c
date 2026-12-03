/*
 * iOS driver for Paneport: the event queue of each thread
 *
 * Copyright 2026 recelilious and the Paneport contributors
 * Copyright 2011, 2012, 2013 Ken Thomases for CodeWeavers Inc.
 *
 * set_queue_fd is adapted from set_queue_display_fd of dlls/winemac.drv/macdrv_main.c.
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

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "iosdrv.h"
#include "wine/list.h"

WINE_DEFAULT_DEBUG_CHANNEL(iosdrv);

/* Each thread that has a window has a pipe, whose read end is the file descriptor of its message
 * queue on the server. The host's main thread writes a byte to each pipe when the display changes,
 * and the threads then run iosdrv_ProcessEvents. Input (M6.1) wakes them the same way. */
struct thread_data
{
    struct list entry;
    int         read_fd;
    int         write_fd;
};

static struct list threads = LIST_INIT( threads );  /* guarded by iosdrv_mutex */
static pthread_key_t thread_data_key;
static pthread_once_t thread_data_once = PTHREAD_ONCE_INIT;

static void create_thread_data_key(void)
{
    pthread_key_create( &thread_data_key, NULL );
}

static struct thread_data *get_thread_data(void)
{
    pthread_once( &thread_data_once, create_thread_data_key );
    return pthread_getspecific( thread_data_key );
}


static BOOL set_queue_fd( int fd )
{
    unsigned int status;
    HANDLE handle;

    if (wine_server_fd_to_handle( fd, GENERIC_READ | SYNCHRONIZE, 0, &handle )) return FALSE;
    SERVER_START_REQ( set_queue_fd )
    {
        req->handle = wine_server_obj_handle( handle );
        status = wine_server_call( req );
    }
    SERVER_END_REQ;
    NtClose( handle );
    return !status;
}


BOOL iosdrv_init_thread(void)
{
    struct thread_data *data = get_thread_data();
    int i, fds[2];

    if (data) return TRUE;
    if (!(data = malloc( sizeof(*data) ))) return FALSE;
    if (pipe( fds ))
    {
        ERR( "could not create the pipe of a thread, errno %d\n", errno );
        free( data );
        return FALSE;
    }
    for (i = 0; i < 2; i++)
    {
        fcntl( fds[i], F_SETFD, FD_CLOEXEC );
        fcntl( fds[i], F_SETFL, O_NONBLOCK );
    }
    /* a process's descriptors go when the app ends: a write never raises a SIGPIPE in the host */
    fcntl( fds[1], F_SETNOSIGPIPE, 1 );
    data->read_fd = fds[0];
    data->write_fd = fds[1];

    if (!set_queue_fd( data->read_fd ))
    {
        ERR( "could not set the file descriptor of the message queue\n" );
        close( fds[0] );
        close( fds[1] );
        free( data );
        return FALSE;
    }

    pthread_setspecific( thread_data_key, data );
    pthread_mutex_lock( &iosdrv_mutex );
    list_add_tail( &threads, &data->entry );
    pthread_mutex_unlock( &iosdrv_mutex );
    return TRUE;
}


/***********************************************************************
 *           ThreadDetach   (IOSDRV.@)
 */
void iosdrv_ThreadDetach(void)
{
    struct thread_data *data = get_thread_data();

    if (!data) return;
    pthread_mutex_lock( &iosdrv_mutex );
    list_remove( &data->entry );
    pthread_mutex_unlock( &iosdrv_mutex );
    close( data->read_fd );
    close( data->write_fd );
    free( data );
    pthread_setspecific( thread_data_key, NULL );
}


void iosdrv_wake_threads(void)
{
    struct thread_data *data;

    /* a full pipe already wakes its thread */
    LIST_FOR_EACH_ENTRY( data, &threads, struct thread_data, entry ) (void)!write( data->write_fd, "", 1 );
}


/* Puts the windows in order after the display changed, on the one thread that took the change. The
 * desktop window has no thread in single-process mode, so this thread does what its window
 * procedure does elsewhere. */
static void handle_display_change(void)
{
    SIZE old = iosdrv_desktop_size(), size = iosdrv_monitor_size();

    if (old.cx != size.cx || old.cy != size.cy)
    {
        TRACE( "%ux%u -> %ux%u\n", (int)old.cx, (int)old.cy, (int)size.cx, (int)size.cy );
        NtUserCallNoParam( NtUserCallNoParam_DisplayModeChanged );
        iosdrv_set_desktop_size( size );
        iosdrv_fit_windows( old );
        NtUserMessageCall( HWND_BROADCAST, WM_DISPLAYCHANGE, 32, MAKELPARAM( size.cx, size.cy ),
                           NULL, NtUserSendNotifyMessage, FALSE );
    }

    /* a layer that has just been attached shows nothing yet */
    pthread_mutex_lock( &iosdrv_mutex );
    iosdrv_compose();
    pthread_mutex_unlock( &iosdrv_mutex );
}


/***********************************************************************
 *           ProcessEvents   (IOSDRV.@)
 */
BOOL iosdrv_ProcessEvents( DWORD mask )
{
    struct thread_data *data = get_thread_data();
    char buffer[64];

    if (!data) return FALSE;
    while (read( data->read_fd, buffer, sizeof(buffer) ) > 0) /* nothing */;

    if (iosdrv_take_display_change()) handle_display_change();

    /* the pipe is empty, so the server may wait for it again */
    return TRUE;
}
