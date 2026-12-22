/*
 * One record for each Windows process on the Unix side, for Paneport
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

#ifndef __WINE_WINE_UNIX_PROCESS_H
#define __WINE_WINE_UNIX_PROCESS_H

/* In single-process mode several Windows processes share one Unix process, and with it the
 * globals of every Unix library. What a library keeps for one Windows process therefore lives in
 * that process's record. Outside of single-process mode there is one record. */

/* the Unix libraries that keep state of a process, beside ntdll, which owns the record */
enum unix_process_lib
{
    UNIX_PROCESS_WIN32U,
    UNIX_PROCESS_DISPLAY,    /* the display driver */
    UNIX_PROCESS_AUDIO,      /* the audio driver */
    UNIX_PROCESS_OPENGL,
    UNIX_PROCESS_WINEMETAL,
    UNIX_PROCESS_LIB_COUNT
};

/* the part of the record that every Unix library sees; ntdll's part follows it */
struct unix_process
{
    unsigned int slot;                          /* index in the table of processes */
    void        *libs[UNIX_PROCESS_LIB_COUNT];  /* the state of each library, or NULL */
};

/* The record of the calling thread's process. ntdll's Unix library exports it. A thread that
 * belongs to no Windows process, such as one of the host's, has none and must not ask. */
extern struct unix_process *__wine_unix_process(void);

/* The same without a call where it matters: from its first PE code on, a thread of Apple's arm64
 * keeps its TEB in slot 6 of the thread-specific data that TPIDRRO_EL0 points at, and the TEB's
 * GdiTebBatch keeps the record at offset 0x388 (struct teb_data in ntdll's unix_private.h). */
static inline struct unix_process *get_unix_process(void)
{
#if defined(__APPLE__) && defined(__aarch64__)
    char **tsd;

    __asm__( "mrs %0, tpidrro_el0" : "=r" (tsd) );
    tsd = (char **)((unsigned long)tsd & ~7ul);
    if (tsd[6]) return *(struct unix_process **)(tsd[6] + 0x388);
#endif
    return __wine_unix_process();
}

#endif /* __WINE_WINE_UNIX_PROCESS_H */
