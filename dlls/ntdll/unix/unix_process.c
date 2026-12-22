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

#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "unix_private.h"
#include "wine/list.h"

/* The record of the one Windows process outside of single-process mode, and of the code that runs
 * before the first thread has its data, such as the parsing of the command line. */
struct ntdll_process first_process = { { 1 } };

/* set once thread_data_key exists: a key that nobody made may name another library's data */
BOOL thread_data_key_valid;

/* A Unix library that keeps state of a process or that has an entry point of its own. The record
 * holds a reference to the library, so that its state stays while a process has any. */
struct unix_library
{
    struct list          entry;
    void                *handle;     /* as dlopen returns it, one for each library */
    BOOL                 init_done;  /* __wine_unix_lib_init ran */
    unix_process_init_t *init;       /* __wine_unix_process_init, or NULL */
    unix_process_reap_t *reap;       /* __wine_unix_process_reap, or NULL */
    ULONG64              processes;  /* the slots of the processes that have state in it */
};

static struct list unix_libraries = LIST_INIT( unix_libraries );
static pthread_mutex_t unix_library_mutex = PTHREAD_MUTEX_INITIALIZER;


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


/***********************************************************************
 *           __wine_unix_lock_enter
 *
 * Counts a lock that the calling thread is about to take. A thread without thread data is no
 * Windows thread, or runs a process's first steps, where nothing ends it.
 */
DECLSPEC_EXPORT void __wine_unix_lock_enter(void)
{
    enter_unix_lock();
}


/***********************************************************************
 *           __wine_unix_lock_leave
 */
DECLSPEC_EXPORT void __wine_unix_lock_leave(void)
{
    leave_unix_lock();
}


/***********************************************************************
 *           find_unix_library
 *
 * The record of a library that needs one, made at its first use. unix_library_mutex must be held
 * by caller.
 */
static struct unix_library *find_unix_library( void *handle )
{
    struct unix_library *library;
    Dl_info info;
    void *init;

    LIST_FOR_EACH_ENTRY( library, &unix_libraries, struct unix_library, entry )
        if (library->handle == handle) return library;

    if (!(library = calloc( 1, sizeof(*library) ))) return NULL;
    library->handle = handle;
    library->init   = init = dlsym( handle, "__wine_unix_process_init" );
    library->reap   = dlsym( handle, "__wine_unix_process_reap" );
    /* a second reference, which nothing gives back */
    if (init && dladdr( init, &info )) dlopen( info.dli_fname, RTLD_NOW );
    list_add_tail( &unix_libraries, &library->entry );
    return library;
}


/***********************************************************************
 *           init_unix_library
 *
 * Prepares a Unix library that the calling process has loaded: its own entry point runs once for
 * the library, and its entry point for a process once for each process.
 */
NTSTATUS init_unix_library( void *handle, NTSTATUS (*entry)(void) )
{
    struct unix_process *process = get_unix_process();
    struct unix_library *library;
    NTSTATUS status = STATUS_SUCCESS;

    if (!entry && !dlsym( handle, "__wine_unix_process_init" )) return STATUS_SUCCESS;

    unix_mutex_lock( &unix_library_mutex );
    if (!(library = find_unix_library( handle ))) status = STATUS_NO_MEMORY;
    else if (!library->init_done)
    {
        if (entry) status = entry();
        library->init_done = !status;
    }
    if (!status && library->init && !(library->processes & ((ULONG64)1 << process->slot)))
    {
        if (!(status = library->init( process ))) library->processes |= (ULONG64)1 << process->slot;
    }
    unix_mutex_unlock( &unix_library_mutex );
    return status;
}
