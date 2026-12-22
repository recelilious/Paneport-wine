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

/*
 * Each render stream of the virtual device has one output. A back end makes the output's device,
 * which pulls the stream's frames with its render callback until it is stopped: the RemoteIO unit
 * on iOS (output_ios.c), and on macOS a thread that writes the frames to a file
 * (output_capture.c). The layer (output.c) stops the devices while the host reports the audio
 * inactive, and makes them anew when it is active again. While it is active, the layer also makes
 * anew a device that stopped by itself or did not start.
 *
 * The layer's functions run on threads of Wine, for a change of the audio's state on the host's
 * main thread, and at the end of a process on the thread of the session that looks after the ends.
 * The last two are no threads of Wine: neither the layer nor a back end uses Wine's debug channels.
 */

#ifndef __WINE_COREAUDIO_OUTPUT_H
#define __WINE_COREAUDIO_OUTPUT_H

#include <AudioUnit/AudioUnit.h>

struct audio_process;
struct output;

struct output_backend
{
    /* Makes the output's device and starts it. Returns noErr and the device, or an error. */
    OSStatus (*start)( const struct output *output, void **device );
    /* Stops and destroys a device. The render callback does not run once it returns. */
    void (*stop)( void *device );
    /* Whether a device that was started still runs. */
    int (*running)( void *device );
    /* Whether a device takes frames of a format. */
    int (*supports)( const AudioStreamBasicDescription *desc );
};

/* The one back end of this build. */
extern const struct output_backend output_backend;

struct output
{
    AudioStreamBasicDescription desc; /* of the frames that the render callback writes */
    UInt32 channel_mask;
    UInt32 period_frames;
    AURenderCallback render;
    void *user;
    const struct audio_process *process; /* the Windows process whose stream it plays */
    unsigned int id;     /* counts the outputs of the session from 1 */
    void *device;        /* the back end's, or NULL while the audio is inactive or after a failed start */
    int failed;          /* whether the last start failed */
    struct output *prev, *next;
};

/* Whether the session's streams play through the virtual device. Where it returns 0, which only
 * macOS does, the driver drives the Mac's devices as upstream does. */
extern int output_available(void);

/* Opens an output and, while the audio is active, starts its device. A device that does not start
 * does not fail the call, which fails only for want of memory: the output stays, without sound,
 * until a later check or change of the audio's state starts it. */
extern OSStatus output_open( const struct audio_process *process,
                             const AudioStreamBasicDescription *desc, UInt32 channel_mask,
                             UInt32 period_frames, AURenderCallback render, void *user,
                             struct output **ret );
extern void output_close( struct output *output );

/* The end of a process, once it is marked as ended. The first function stops the devices of its
 * outputs, and the second, which nothing of the process may run beside, frees the outputs. They wait
 * for no lock: they return 0 when another thread has the layer's, and are called again later. */
extern int output_end_process( const struct audio_process *process );
extern int output_free_process( const struct audio_process *process );

/* While the audio is active, makes anew every device that stopped by itself, as a change of the
 * audio route can do, or that did not start. Looks at most once a second, so that a driver can
 * call it often, and from any of its threads that holds no stream's lock. */
extern void output_check(void);

#endif /* __WINE_COREAUDIO_OUTPUT_H */
