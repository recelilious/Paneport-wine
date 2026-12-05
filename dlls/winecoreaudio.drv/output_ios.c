/*
 * The RemoteIO back end of the output layer, on iOS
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

#include <TargetConditionals.h>

#if TARGET_OS_IPHONE

#include <AudioToolbox/AudioToolbox.h>

#include "output.h"

/* A unit with the output's format on the input scope of its output element, which converts to
 * the rate and the layout of the hardware. */
static OSStatus create_unit( const AudioStreamBasicDescription *desc, AudioUnit *ret )
{
    AudioComponentDescription description = {0};
    AudioComponent component;
    AudioUnit unit;
    OSStatus sc;

    description.componentType = kAudioUnitType_Output;
    description.componentSubType = kAudioUnitSubType_RemoteIO;
    description.componentManufacturer = kAudioUnitManufacturer_Apple;

    if (!(component = AudioComponentFindNext( NULL, &description ))) return kAudio_ParamError;
    if ((sc = AudioComponentInstanceNew( component, &unit )) != noErr) return sc;

    sc = AudioUnitSetProperty( unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0,
                               desc, sizeof(*desc) );
    if (sc != noErr)
    {
        AudioComponentInstanceDispose( unit );
        return sc;
    }
    *ret = unit;
    return noErr;
}

static OSStatus remoteio_start( const struct output *output, void **device )
{
    AURenderCallbackStruct callback;
    AudioChannelLayout layout = {0};
    AudioUnit unit;
    OSStatus sc;

    if ((sc = create_unit( &output->desc, &unit )) != noErr) return sc;

    /* AudioChannelBitmap and dwChannelMask have identical positions. A unit that takes no
     * layout plays the channels in their order. */
    layout.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelBitmap;
    layout.mChannelBitmap = output->channel_mask;
    AudioUnitSetProperty( unit, kAudioUnitProperty_AudioChannelLayout, kAudioUnitScope_Input, 0,
                          &layout, sizeof(layout) );

    callback.inputProc = output->render;
    callback.inputProcRefCon = output->user;
    sc = AudioUnitSetProperty( unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0,
                               &callback, sizeof(callback) );
    if (sc == noErr) sc = AudioUnitInitialize( unit );
    if (sc == noErr)
    {
        sc = AudioOutputUnitStart( unit );
        if (sc != noErr) AudioUnitUninitialize( unit );
    }
    if (sc != noErr)
    {
        AudioComponentInstanceDispose( unit );
        return sc;
    }
    *device = unit;
    return noErr;
}

static void remoteio_stop( void *device )
{
    AudioOutputUnitStop( device );
    AudioUnitUninitialize( device );
    AudioComponentInstanceDispose( device );
}

static int remoteio_running( void *device )
{
    UInt32 running = 0, size = sizeof(running);

    if (AudioUnitGetProperty( device, kAudioOutputUnitProperty_IsRunning, kAudioUnitScope_Global, 0,
                              &running, &size ) != noErr) return 0;
    return running != 0;
}

static int remoteio_supports( const AudioStreamBasicDescription *desc )
{
    AudioUnit unit;

    if (create_unit( desc, &unit ) != noErr) return 0;
    AudioComponentInstanceDispose( unit );
    return 1;
}

const struct output_backend output_backend =
{
    remoteio_start,
    remoteio_stop,
    remoteio_running,
    remoteio_supports,
};

int output_available(void)
{
    return 1;
}

#endif /* TARGET_OS_IPHONE */
