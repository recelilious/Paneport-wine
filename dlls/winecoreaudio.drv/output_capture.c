/*
 * The capture back end of the output layer, on macOS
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

/*
 * For Paneport's harness, which runs where no one listens and perhaps nothing plays: while the
 * process's environment names a file in PANEPORT_AUDIO_CAPTURE, each device is a thread that
 * pulls its render callback once for each period and appends what it gets to the file. The
 * variable is one of the host's process, which a Windows program cannot set. iOS builds have no
 * such back end.
 *
 * The file is a sequence of records, one for each pull: a header of 32 bytes in the byte order of
 * the machine, then the frames in the output's format.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <TargetConditionals.h>

#if !TARGET_OS_IPHONE

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "wine/unix_process.h"

#include "output.h"

#define CAPTURE_VARIABLE "PANEPORT_AUDIO_CAPTURE"
#define CAPTURE_MAGIC 0x43415050 /* "PPAC" */

struct capture_record
{
    uint32_t magic;
    uint32_t output;   /* the output's number, from 1 */
    uint32_t rate;     /* in frames a second */
    uint16_t channels;
    uint16_t bits;     /* of a sample */
    uint32_t is_float;
    uint32_t frames;
    uint64_t time;     /* of the pull, in nanoseconds of the monotonic clock */
};

struct capture
{
    pthread_t thread;
    atomic_int quit;
    struct output output; /* a copy: the list's links are not used */
};

static pthread_mutex_t file_mutex = PTHREAD_MUTEX_INITIALIZER;
static int capture_file = -1;

static const char *capture_path(void)
{
    const char *path = getenv( CAPTURE_VARIABLE );

    return path && path[0] ? path : NULL;
}

static uint64_t now_ns(void)
{
    return clock_gettime_nsec_np( CLOCK_UPTIME_RAW );
}

static void write_record( const struct capture_record *record, const void *frames, size_t size )
{
    char *data;

    if (!(data = malloc( sizeof(*record) + size ))) return;
    memcpy( data, record, sizeof(*record) );
    memcpy( data + sizeof(*record), frames, size );
    unix_mutex_lock( &file_mutex );
    if (capture_file != -1 && write( capture_file, data, sizeof(*record) + size ) != (ssize_t)(sizeof(*record) + size))
    {
        /* the harness finds the file short */
        close( capture_file );
        capture_file = -1;
    }
    unix_mutex_unlock( &file_mutex );
    free( data );
}

static void *capture_thread( void *arg )
{
    struct capture *capture = arg;
    const struct output *output = &capture->output;
    size_t size = (size_t)output->period_frames * output->desc.mBytesPerFrame;
    uint64_t period = (uint64_t)output->period_frames * 1000000000 / (uint64_t)output->desc.mSampleRate;
    uint64_t next = now_ns();
    void *frames = calloc( 1, size );

    while (frames && !atomic_load( &capture->quit ))
    {
        AudioUnitRenderActionFlags flags = 0;
        AudioTimeStamp stamp = {0};
        AudioBufferList list;
        struct capture_record record;
        struct timespec delay;
        uint64_t now;

        list.mNumberBuffers = 1;
        list.mBuffers[0].mNumberChannels = output->desc.mChannelsPerFrame;
        list.mBuffers[0].mDataByteSize = size;
        list.mBuffers[0].mData = frames;

        record.magic = CAPTURE_MAGIC;
        record.output = output->id;
        record.rate = output->desc.mSampleRate;
        record.channels = output->desc.mChannelsPerFrame;
        record.bits = output->desc.mBitsPerChannel;
        record.is_float = (output->desc.mFormatFlags & kAudioFormatFlagIsFloat) != 0;
        record.frames = output->period_frames;
        record.time = now_ns();

        output->render( output->user, &flags, &stamp, 0, output->period_frames, &list );
        write_record( &record, frames, size );

        /* Like a device, which does not pull faster to make up for a stall: a pull that came
         * a little late is followed sooner, but after one that came a period or more late the
         * next is a whole period away. */
        next += period;
        now = now_ns();
        if (next < now) next = now + period;
        if (next > now)
        {
            delay.tv_sec = (next - now) / 1000000000;
            delay.tv_nsec = (next - now) % 1000000000;
            nanosleep( &delay, NULL );
        }
    }

    free( frames );
    return NULL;
}

static OSStatus capture_start( const struct output *output, void **device )
{
    struct capture *capture;
    sigset_t set, old_set;
    int ret;

    unix_mutex_lock( &file_mutex );
    if (capture_file == -1 && capture_path())
        capture_file = open( capture_path(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600 );
    ret = capture_file;
    unix_mutex_unlock( &file_mutex );
    if (ret == -1) return kAudio_FileNotFoundError;

    if (!(capture = calloc( 1, sizeof(*capture) ))) return kAudio_MemFullError;
    capture->output = *output;

    /* The thread is no thread of Wine, whose signals it must not take. */
    sigfillset( &set );
    pthread_sigmask( SIG_BLOCK, &set, &old_set );
    ret = pthread_create( &capture->thread, NULL, capture_thread, capture );
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );
    if (ret)
    {
        free( capture );
        return kAudio_MemFullError;
    }
    *device = capture;
    return noErr;
}

static void capture_stop( void *device )
{
    struct capture *capture = device;

    atomic_store( &capture->quit, 1 );
    pthread_join( capture->thread, NULL );
    free( capture );
}

static int capture_running( void *device )
{
    return 1;
}

static int capture_supports( const AudioStreamBasicDescription *desc )
{
    return desc->mFormatID == kAudioFormatLinearPCM;
}

const struct output_backend output_backend =
{
    capture_start,
    capture_stop,
    capture_running,
    capture_supports,
};

int output_available(void)
{
    return capture_path() != NULL;
}

#endif /* !TARGET_OS_IPHONE */
