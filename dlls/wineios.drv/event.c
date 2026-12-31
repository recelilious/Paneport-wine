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

WINE_DEFAULT_DEBUG_CHANNEL(iosdrv);

/* Each thread that has a window has a pipe, whose read end is the file descriptor of its message
 * queue on the server. The host writes a byte to each pipe when the display changes, on its main
 * thread, or when input arrives, on the thread that submits it, and the threads then run
 * iosdrv_ProcessEvents. The first of them to run after a layer came or went also posts the change
 * of the program's focus to its window (window.c).
 *
 * The list holds the threads of every process, and any of them can do what the change or the input
 * asks for: the messages of a change go to the windows of all processes, and the server finds the
 * window that gets the input.
 *
 * The list has a lock of its own and not iosdrv_mutex, which a present can hold for a second while
 * the input handler runs on a thread of the app. Lock order: input_mutex (input.c), then
 * iosdrv_mutex, then threads_mutex, whose holder takes no other lock. */
struct thread_data
{
    struct list entry;
    struct iosdrv_process *process;
    int         read_fd;
    int         write_fd;
    BOOL        cursor_moved;  /* the server may have moved the cursor, used by the thread alone */
};

static struct list threads = LIST_INIT( threads );  /* guarded by threads_mutex */
static pthread_mutex_t threads_mutex = PTHREAD_MUTEX_INITIALIZER;
static sigset_t threads_set;  /* the mask of the thread that holds the lock, guarded by it */
static pthread_key_t thread_data_key;
static struct unix_once thread_data_once = UNIX_ONCE_INIT;

/* Thread control ends and suspends a guest thread with a signal, which must not come while it
 * holds the lock: the host's main thread takes it too. */
static void threads_lock(void)
{
    sigset_t old_set;

    iosdrv_block_signals( &old_set );
    unix_mutex_lock( &threads_mutex );
    threads_set = old_set;
}

static BOOL threads_trylock(void)
{
    sigset_t old_set;

    iosdrv_block_signals( &old_set );
    if (!unix_mutex_trylock( &threads_mutex ))
    {
        pthread_sigmask( SIG_SETMASK, &old_set, NULL );
        return FALSE;
    }
    threads_set = old_set;
    return TRUE;
}

static void threads_unlock(void)
{
    sigset_t old_set = threads_set;

    unix_mutex_unlock( &threads_mutex );
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );
}

static int create_thread_data_key(void)
{
    return !pthread_key_create( &thread_data_key, NULL );
}

static struct thread_data *get_thread_data(void)
{
    if (!unix_once( &thread_data_once, create_thread_data_key )) return NULL;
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
    static LONG repeat_set;
    struct thread_data *data = get_thread_data();
    struct iosdrv_process *process;
    int i, fds[2];

    if (data) return TRUE;
    if (!unix_once( &thread_data_once, create_thread_data_key )) return FALSE;
    if (!(process = iosdrv_get_process())) return FALSE;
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
    data->process = process;
    data->read_fd = fds[0];
    data->write_fd = fds[1];
    data->cursor_moved = FALSE;

    /* before the calls of the server: a thread that is ended in one of them leaves its pipe in the
     * list, for the end of its process */
    pthread_setspecific( thread_data_key, data );
    threads_lock();
    list_add_tail( &threads, &data->entry );
    threads_unlock();

    if (!set_queue_fd( data->read_fd ))
    {
        ERR( "could not set the file descriptor of the message queue\n" );
        iosdrv_ThreadDetach();
        return FALSE;
    }

    /* the host sends one event per press, so the server makes the repeats of a held key, for the
     * windows of every process. The note comes last, since the thread can end in the call: another
     * one then makes it, and a second call changes nothing. */
    if (!ReadNoFence( &repeat_set ))
    {
        NtUserCallOneParam( TRUE, NtUserCallOneParam_SetKeyboardAutoRepeat );
        InterlockedExchange( &repeat_set, 1 );
    }

    /* the host wakes the threads once per drain, and may have done so while none had a pipe */
    (void)!write( data->write_fd, "", 1 );
    return TRUE;
}


static void free_thread_data( struct thread_data *data )
{
    close( data->read_fd );
    close( data->write_fd );
    free( data );
}

/***********************************************************************
 *           ThreadDetach   (IOSDRV.@)
 */
void iosdrv_ThreadDetach(void)
{
    struct thread_data *data = get_thread_data();

    if (!data) return;
    threads_lock();
    list_remove( &data->entry );
    threads_unlock();
    free_thread_data( data );
    pthread_setspecific( thread_data_key, NULL );
}

/* Frees what the threads left that did not come to iosdrv_ThreadDetach, as a killed one does not. */
BOOL iosdrv_free_threads( struct iosdrv_process *process )
{
    struct thread_data *data, *next;

    if (!threads_trylock()) return FALSE;
    LIST_FOR_EACH_ENTRY_SAFE( data, next, &threads, struct thread_data, entry )
    {
        if (data->process != process) continue;
        list_remove( &data->entry );
        free_thread_data( data );
    }
    threads_unlock();
    return TRUE;
}


/* The threads of every process, with the list's lock held. A full pipe already wakes its thread. */
static void wake_threads(void)
{
    struct thread_data *data;

    LIST_FOR_EACH_ENTRY( data, &threads, struct thread_data, entry ) (void)!write( data->write_fd, "", 1 );
}

void iosdrv_wake_threads(void)
{
    threads_lock();
    wake_threads();
    threads_unlock();
}

BOOL iosdrv_try_wake_threads(void)
{
    if (!threads_trylock()) return FALSE;
    wake_threads();
    threads_unlock();
    return TRUE;
}


/* After a change of the mode the server may have the cursor elsewhere, which it decides only once the
 * driver has returned. The thread that changed the mode then looks when it next waits for messages.
 * One without a window has no pipe, and the layer follows with the next movement. */
void iosdrv_look_for_cursor(void)
{
    struct thread_data *data = get_thread_data();

    if (!data) return;
    data->cursor_moved = TRUE;
    (void)!write( data->write_fd, "", 1 );
}


/* Puts the windows in order after the display changed, on the one thread that took the change. The
 * desktop window has no thread in single-process mode, so this thread does what its window
 * procedure does elsewhere.
 *
 * The size of the desktop window tells whether the monitor's size changed, so a thread that is ended
 * after it has set that size and before it has told all windows would leave a change that no other
 * thread finds. Its process therefore keeps the old size meanwhile, and the process's end hands that
 * on as the unfinished one. */
static void handle_display_change( struct iosdrv_process *process, SIZE unfinished )
{
    SIZE old = iosdrv_desktop_size(), size;
    UINT depth;

    iosdrv_lock();
    size = iosdrv_monitor_size();
    depth = iosdrv_get_mode_depth();
    iosdrv_unlock();

    if (old.cx != size.cx || old.cy != size.cy || unfinished.cx)
    {
        TRACE( "%ux%u -> %ux%u\n", (int)old.cx, (int)old.cy, (int)size.cx, (int)size.cy );
        NtUserCallNoParam( NtUserCallNoParam_DisplayModeChanged );

        iosdrv_lock();
        process->old_size = unfinished.cx ? unfinished : old;
        iosdrv_unlock();

        iosdrv_set_desktop_size( size );
        iosdrv_fit_windows( old );
        if (unfinished.cx) iosdrv_fit_windows( unfinished );
        NtUserMessageCall( HWND_BROADCAST, WM_DISPLAYCHANGE, depth, MAKELPARAM( size.cx, size.cy ),
                           NULL, NtUserSendNotifyMessage, FALSE );

        iosdrv_lock();
        process->old_size.cx = 0;
        iosdrv_unlock();

        iosdrv_update_cursor_position( FALSE );
    }

    /* a layer that has just been attached shows nothing yet */
    iosdrv_lock();
    iosdrv_compose();
    iosdrv_unlock();
}


/***********************************************************************
 *           ProcessEvents   (IOSDRV.@)
 */
BOOL iosdrv_ProcessEvents( DWORD mask )
{
    struct thread_data *data = get_thread_data();
    char buffer[64];
    SIZE unfinished;
    BOOL check_depth;
    int activation;

    if (!data) return FALSE;
    while (read( data->read_fd, buffer, sizeof(buffer) ) > 0) /* nothing */;

    if (iosdrv_take_display_change( data->process, &activation, &unfinished, &check_depth ))
        handle_display_change( data->process, unfinished );
    /* after the windows were fitted to the monitor, whose posts thus come first */
    if (activation >= 0) iosdrv_post_activation( activation );
    /* also when the size stayed. After the fitting, since it tells the windows of a change itself. */
    if (check_depth) iosdrv_restore_depth();

    if (data->cursor_moved)
    {
        data->cursor_moved = FALSE;
        iosdrv_update_cursor_position( FALSE );
    }

    /* after the pipe was emptied, so that a wake that comes meanwhile is not lost */
    iosdrv_process_input( data->process );

    /* the pipe is empty, so the server may wait for it again */
    return TRUE;
}
