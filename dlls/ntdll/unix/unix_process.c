/*
 * The records of the Windows processes that share one Unix process, for Paneport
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

#include <pthread.h>
#include <stdarg.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "unix_private.h"

/* The record of the one Windows process outside of single-process mode, and of the code that runs
 * before the first thread has its data, such as the parsing of the command line. */
struct ntdll_process first_process = { { 1 } };

/* set once thread_data_key exists: a key that nobody made may name another library's data */
BOOL thread_data_key_valid;


/***********************************************************************
 *           __wine_unix_process
 *
 * The record of the calling thread's process, for a thread that has no TEB in its thread-specific
 * data yet, and on the systems where the TEB is not found there (wine/unix_process.h).
 */
DECLSPEC_EXPORT struct unix_process *__wine_unix_process(void)
{
    struct thread_data *data = thread_data_key_valid ? get_thread_data() : NULL;

    return data ? &data->process->unix_process : &first_process.unix_process;
}
