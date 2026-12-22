/*
 * The output layer of the virtual device of Paneport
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

#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "wine/unix_paneport.h"
#include "wine/unix_process.h"

#include "audio_process.h"
#include "output.h"

/* The least time between two checks of the outputs, in nanoseconds: a device that refuses to
 * start is not made anew every period. */
#define CHECK_INTERVAL 1000000000

static pthread_mutex_t output_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct unix_once bridge_once = UNIX_ONCE_INIT;
static const pp_wine_bridge_t *bridge; /* NULL outside of single-process mode */
static struct output *outputs;
static unsigned int output_count;

/* No thread ends or is suspended while it holds the lock or is inside the host, whose main
 * thread takes the lock too. */
static void block_signals( sigset_t *old_set )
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

static void lock_outputs( sigset_t *old_set )
{
    block_signals( old_set );
    unix_mutex_lock( &output_mutex );
}

static void unlock_outputs( const sigset_t *old_set )
{
    unix_mutex_unlock( &output_mutex );
    pthread_sigmask( SIG_SETMASK, old_set, NULL );
}

static int audio_active(void)
{
    return !bridge || bridge->get_audio_active();
}

/* Starts the device of an output, with the lock held. A failure is reported once, until a start
 * succeeds: the session goes on without that stream's sound until a later check or change of the
 * audio's state starts it. A process that has ended gets no device again. */
static OSStatus start_device( struct output *output )
{
    OSStatus sc;
    char text[128];

    if (audio_process_ended( output->process )) return noErr;
    if ((sc = output_backend.start( output, &output->device )) == noErr)
    {
        output->failed = 0;
        return noErr;
    }
    output->device = NULL;
    if (!output->failed && bridge)
    {
        snprintf( text, sizeof(text), "audio: the output could not be started (error %d)", (int)sc );
        bridge->log( PP_WINE_LOG_WARNING, text );
    }
    output->failed = 1;
    return sc;
}

static void stop_device( struct output *output )
{
    if (!output->device) return;
    output_backend.stop( output->device );
    output->device = NULL;
}

static void remove_output( struct output *output )
{
    if (output->prev) output->prev->next = output->next;
    else outputs = output->next;
    if (output->next) output->next->prev = output->prev;
}

/* The bridge's audio handler, on the host's main thread, after each change. Every device is made
 * anew, so an interruption, a reset of the media services and a device that refused to start
 * take one path. */
static void audio_handler( uint32_t active, void *user_data )
{
    struct output *output;

    unix_mutex_lock( &output_mutex );
    for (output = outputs; output; output = output->next)
    {
        stop_device( output );
        if (active) start_device( output );
    }
    unix_mutex_unlock( &output_mutex );
}

/* Registers the handler, once and without the lock: the host waits in set_audio_handler while it
 * calls a handler, which takes the lock. The handler stays for the life of the session. A host that
 * refuses the handler is not asked again, so this never fails. */
static int register_handler(void)
{
    if (!(bridge = __wine_paneport_get_bridge())) return 1;
    if (bridge->set_audio_handler( audio_handler, NULL ))
        bridge->log( PP_WINE_LOG_WARNING, "audio: the host takes no audio handler" );
    return 1;
}

OSStatus output_open( const struct audio_process *process,
                      const AudioStreamBasicDescription *desc, UInt32 channel_mask,
                      UInt32 period_frames, AURenderCallback render, void *user,
                      struct output **ret )
{
    struct output *output;
    sigset_t old_set;

    if (!(output = calloc( 1, sizeof(*output) ))) return -1;
    output->desc = *desc;
    output->channel_mask = channel_mask;
    output->period_frames = period_frames;
    output->render = render;
    output->user = user;
    output->process = process;

    block_signals( &old_set );
    unix_once( &bridge_once, register_handler );
    unix_mutex_lock( &output_mutex );

    output->id = ++output_count;
    /* The state is read under the lock: a change after this read calls the handler, which then
     * finds the output in the list. */
    if (audio_active()) start_device( output );
    /* an output whose device did not start stays, so that it can be started later */
    output->next = outputs;
    if (outputs) outputs->prev = output;
    outputs = output;

    unlock_outputs( &old_set );

    *ret = output;
    return noErr;
}

void output_close( struct output *output )
{
    sigset_t old_set;

    lock_outputs( &old_set );
    stop_device( output );
    remove_output( output );
    unlock_outputs( &old_set );
    free( output );
}

int output_end_process( const struct audio_process *process )
{
    struct output *output;

    if (!unix_mutex_trylock( &output_mutex )) return 0;
    for (output = outputs; output; output = output->next)
        if (output->process == process) stop_device( output );
    unix_mutex_unlock( &output_mutex );
    return 1;
}

int output_free_process( const struct audio_process *process )
{
    struct output *output, *next;

    if (!unix_mutex_trylock( &output_mutex )) return 0;
    for (output = outputs; output; output = next)
    {
        next = output->next;
        if (output->process != process) continue;
        stop_device( output );
        remove_output( output );
        free( output );
    }
    unix_mutex_unlock( &output_mutex );
    return 1;
}

/* Checks every output, not only the caller's: a stream that is not event-driven has no thread of
 * its own that could. */
void output_check(void)
{
    static _Atomic uint64_t next_check;
    uint64_t now = clock_gettime_nsec_np( CLOCK_UPTIME_RAW ), due = atomic_load( &next_check );
    struct output *output;
    sigset_t old_set;

    if (now < due || !atomic_compare_exchange_strong( &next_check, &due, now + CHECK_INTERVAL ))
        return;

    lock_outputs( &old_set );
    if (audio_active())
    {
        for (output = outputs; output; output = output->next)
        {
            if (output->device && output_backend.running( output->device )) continue;
            stop_device( output ); /* does nothing where the last start failed */
            start_device( output );
        }
    }
    unlock_outputs( &old_set );
}
