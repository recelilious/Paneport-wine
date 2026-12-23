/*
 * The MIDI entry points on iOS, which has no MIDI devices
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

/* MIDI is not part of Paneport's audio: these report no device. The Mac's MIDI driver
 * (coremidi.c) needs the Mac's synthesizer, which iOS does not have. */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <TargetConditionals.h>

#if TARGET_OS_IPHONE

#include <stdarg.h>

#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "mmsystem.h"
#include "mmddk.h"
#include "mmdeviceapi.h"
#include "audioclient.h"
#include "wine/unixlib.h"

#include "unixlib.h"
#include "audio_process.h"

int midi_init_process( struct audio_process *process )
{
    return 1;
}

int midi_reap_process( struct audio_process *process, enum unix_process_reap step )
{
    return 1;
}

/* What a message returns: of the one that asks for the number of devices, that number. */
static UINT no_device_message( UINT msg )
{
    switch (msg)
    {
    case DRVM_INIT:
    case DRVM_EXIT:
    case DRVM_ENABLE:
    case DRVM_DISABLE:
        return MMSYSERR_NOERROR;
    case MODM_GETNUMDEVS:
    case MIDM_GETNUMDEVS:
        return 0;
    default:
        return MMSYSERR_BADDEVICEID;
    }
}

NTSTATUS unix_midi_init( void *args )
{
    struct midi_init_params *params = args;

    *params->err = DRV_SUCCESS;
    return STATUS_SUCCESS;
}

NTSTATUS unix_midi_release( void *args )
{
    return STATUS_SUCCESS;
}

NTSTATUS unix_midi_out_message( void *args )
{
    struct midi_out_message_params *params = args;

    params->notify->send_notify = FALSE;
    *params->err = no_device_message( params->msg );
    return STATUS_SUCCESS;
}

NTSTATUS unix_midi_in_message( void *args )
{
    struct midi_in_message_params *params = args;

    params->notify->send_notify = FALSE;
    *params->err = no_device_message( params->msg );
    return STATUS_SUCCESS;
}

/* Nothing ever notifies, so the thread that waits for notifications ends at once. */
NTSTATUS unix_midi_notify_wait( void *args )
{
    struct midi_notify_wait_params *params = args;

    *params->quit = TRUE;
    return STATUS_SUCCESS;
}

#ifdef _WIN64

typedef UINT PTR32;

struct midi_message_params32
{
    UINT dev_id;
    UINT msg;
    UINT user;
    UINT param_1;
    UINT param_2;
    PTR32 err;
    PTR32 notify;
};

static NTSTATUS no_device_message32( void *args )
{
    struct midi_message_params32 *params32 = args;
    UINT *err = ULongToPtr( params32->err );
    BOOL *send_notify = ULongToPtr( params32->notify ); /* the first member of the context */

    *send_notify = FALSE;
    *err = no_device_message( params32->msg );
    return STATUS_SUCCESS;
}

NTSTATUS unix_wow64_midi_init( void *args )
{
    struct
    {
        PTR32 err;
    } *params32 = args;
    struct midi_init_params params =
    {
        .err = ULongToPtr( params32->err )
    };

    return unix_midi_init( &params );
}

NTSTATUS unix_wow64_midi_out_message( void *args )
{
    return no_device_message32( args );
}

NTSTATUS unix_wow64_midi_in_message( void *args )
{
    return no_device_message32( args );
}

NTSTATUS unix_wow64_midi_notify_wait( void *args )
{
    struct
    {
        PTR32 quit;
        PTR32 notify;
    } *params32 = args;
    struct midi_notify_wait_params params =
    {
        .quit = ULongToPtr( params32->quit )
    };

    return unix_midi_notify_wait( &params );
}

#endif /* _WIN64 */

#endif /* TARGET_OS_IPHONE */
