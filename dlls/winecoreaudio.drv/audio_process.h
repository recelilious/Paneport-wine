/*
 * What the audio driver keeps for one Windows process, for Paneport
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

#ifndef __WINE_COREAUDIO_AUDIO_PROCESS_H
#define __WINE_COREAUDIO_AUDIO_PROCESS_H

#include <stdint.h>

#include "wine/list.h"
#include "wine/unix_process.h"

/* In single-process mode several Windows processes play through one copy of the driver. This is what
 * belongs to one of them, behind its slot in the process's record. */
struct audio_process
{
    int         ended;      /* it has ended for Windows, and no device starts for it any more, though
                             * a thread of it may still run; atomic */
    uintptr_t   zero_bits;  /* the bound of its buffers' addresses, of a 32-bit process, or 0 */
    struct list streams;    /* guarded by streams_mutex (coreaudio.c) */
    void       *midi;       /* what the MIDI driver keeps for it (coremidi.c), or NULL on iOS */
};

static inline int audio_process_ended( const struct audio_process *process )
{
    return __atomic_load_n( &process->ended, __ATOMIC_ACQUIRE );
}

/* The state of the calling thread's process, or NULL for want of memory. It never is NULL again
 * once it was made. A thread that belongs to no process, such as one that pulls a stream's frames,
 * must not ask. */
extern struct audio_process *get_audio_process(void);

/* The MIDI driver's part of the start and of the end of a process. The first returns 0 for want of
 * memory. The second is a step of __wine_unix_process_reap (coreaudio.c). */
extern int midi_init_process( struct audio_process *process );
extern int midi_reap_process( struct audio_process *process, enum unix_process_reap step );

#endif /* __WINE_COREAUDIO_AUDIO_PROCESS_H */
