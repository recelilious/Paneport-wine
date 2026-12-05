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
 * inactive, and makes them anew when it is active again.
 *
 * The layer's functions run on threads of Wine and, for a change of the audio's state, on the
 * host's main thread, which is no thread of Wine: neither the layer nor a back end uses Wine's
 * debug channels.
 */

#ifndef __WINE_COREAUDIO_OUTPUT_H
#define __WINE_COREAUDIO_OUTPUT_H

#include <AudioUnit/AudioUnit.h>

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
    unsigned int id;     /* counts the outputs of the process from 1 */
    void *device;        /* the back end's, or NULL while the audio is inactive */
    int failed;          /* whether the last start failed */
    struct output *prev, *next;
};

/* Whether the streams of this process play through the virtual device. Where it returns 0, which
 * only macOS does, the driver drives the Mac's devices as upstream does. */
extern int output_available(void);

/* Opens an output and, while the audio is active, starts its device. */
extern OSStatus output_open( const AudioStreamBasicDescription *desc, UInt32 channel_mask,
                             UInt32 period_frames, AURenderCallback render, void *user,
                             struct output **ret );
extern void output_close( struct output *output );

/* Makes the device anew when it stopped by itself, as a change of the audio route can do. */
extern void output_check( struct output *output );

#endif /* __WINE_COREAUDIO_OUTPUT_H */
