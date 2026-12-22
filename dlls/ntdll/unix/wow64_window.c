/*
 * The window of a 32-bit process in the host's address space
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
 * Apple silicon keeps the low 4 GiB of every process unmapped, so the memory of a 32-bit process
 * lies in a window: 4 GiB of host addresses at a multiple of 4 GiB, where the address a of the
 * process is the host's address user_space_wow_base + a. include/wine/wow64window.h says how a
 * pointer of the process becomes a host address and back.
 *
 * The window is reserved when the main image turns out to be a 32-bit one, right before it is
 * mapped, and stays for the life of the process. In single-process mode each 32-bit process has a
 * window of its own, whose addresses go back when the process has ended. All of it is
 * inaccessible until the memory manager maps something there, and so are 64 KiB on each side, so
 * that an access that runs over an end of the window faults and never reaches memory that is not
 * the process's. The lowest 64 KiB stay unmapped, as on Windows.
 *
 * The memory manager speaks host addresses, with one exception that this file resolves: limits,
 * and the bases of images, come as addresses of the process, because they are read from a file
 * or derived from the highest address that the process may use. An address below 4 GiB can only
 * be one of those here, since the host has no memory there.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdarg.h>
#include <stdlib.h>

#include "ntstatus.h"
#include "windef.h"
#include "winnt.h"
#include "winternl.h"
#include "unix_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(virtual);


/***********************************************************************
 *           needs_window
 *
 * Whether a 32-bit process of this host needs a window. Elsewhere the low 4 GiB are usable, and
 * a variable asks for the window, so that the code can be tested there.
 */
static BOOL needs_window(void)
{
#if defined(__APPLE__) && defined(__aarch64__)
    return TRUE;
#elif defined(_WIN64)
    const char *value = getenv( "PANEPORT_WOW64_WINDOW" );

    return value && *value == '1';
#else
    return FALSE;
#endif
}


/***********************************************************************
 *           wow64_window_reserve
 *
 * Reserves the window of the current process, before its main image is mapped. The memory manager
 * names the candidates that it can take, and they are tried from the lowest. virtual_mutex must
 * be held by caller.
 */
NTSTATUS wow64_window_reserve(void)
{
#ifdef _WIN64
    struct ntdll_process *process = get_process();
    ULONG_PTR base;

    if (process->wow_base || !needs_window()) return STATUS_SUCCESS;
    if (!(base = virtual_take_window( limit_4g, 0x10000 )))
    {
        ERR( "no 4 GiB of free addresses at a multiple of 4 GiB for a 32-bit process\n" );
        paneport_window_log( TRUE, "wow64 window: no room, the address space has no 4 GiB of free "
                             "addresses at a multiple of 4 GiB, which a 32-bit program needs" );
        return STATUS_NO_MEMORY;
    }
    if (paneport_mode && !paneport_add_guest_reservation( base, limit_4g, &process->wow_reservation ))
        return STATUS_NO_MEMORY;
    process->wow_base = base;
    TRACE( "the window of the 32-bit process is %p-%p\n", (void *)base, (void *)(base + limit_4g) );
    paneport_window_log( FALSE, "wow64 window: base 0x%llx size 0x%llx", (unsigned long long)base,
                         (unsigned long long)limit_4g );
#endif
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           wow64_window_drop
 *
 * Forgets the window of a process whose main image has a 32-bit header but runs as a 64-bit one,
 * as a .NET program for any CPU does. The addresses stay reserved, for that process. The end of a
 * process of single-process mode takes its window away here too, on a thread of no process, before
 * the memory manager gives the addresses back.
 */
void wow64_window_drop( struct ntdll_process *process )
{
#ifdef _WIN64
    if (!process->wow_base) return;
    if (paneport_mode) paneport_remove_guest_reservation( process->wow_reservation );
    process->wow_base = 0;
#endif
}


/***********************************************************************
 *           wow64_window_translate
 *
 * Turns a base and limits that are addresses of the 32-bit process into host addresses. limit_low
 * and limit_high of 0 mean no limit, limit_high is inclusive or not as the caller has it, and
 * lowest is the lowest address of the process that a request without a base may get. Returns
 * whether the request is for memory in the window.
 */
BOOL wow64_window_translate( void **base, ULONG_PTR *limit_low, ULONG_PTR *limit_high, ULONG_PTR lowest )
{
#ifdef _WIN64
    const ULONG_PTR window = user_space_wow_base;

    if (!window) return FALSE;
    if (*base)
    {
        if ((ULONG_PTR)*base < limit_4g) *base = (char *)*base + window;
        /* the limits of a 64-bit module whose base is elsewhere are those of the host */
        if (!is_wow64_window_ptr( *base )) return FALSE;
        if (*limit_low && *limit_low < limit_4g) *limit_low += window;
        if (*limit_high && *limit_high <= limit_4g) *limit_high += window;
        return TRUE;
    }
    if (!*limit_high) return FALSE;
    if (*limit_high <= limit_4g)
    {
        *limit_low += window;
        *limit_high += window;
    }
    if (*limit_high <= window || *limit_high > window + limit_4g) return FALSE;
    if (*limit_low < window + lowest) *limit_low = window + lowest;
    return TRUE;
#else
    return FALSE;
#endif
}


/***********************************************************************
 *           wow64_window_map_shared_data
 *
 * Maps the shared user data a second time at the address where 32-bit code reads it, 0x7ffe0000.
 * The host's own view lies where the system placed it.
 */
void wow64_window_map_shared_data(void)
{
#ifdef _WIN64
    static const WCHAR nameW[] = {'\\','K','e','r','n','e','l','O','b','j','e','c','t','s',
                                  '\\','_','_','w','i','n','e','_','u','s','e','r','_','s','h','a','r','e','d','_','d','a','t','a',0};
    UNICODE_STRING name = RTL_CONSTANT_STRING( nameW );
    OBJECT_ATTRIBUTES attr = { sizeof(attr), 0, &name };
    void *addr = (void *)0x7ffe0000;
    SIZE_T size = 0x1000;
    NTSTATUS status;
    HANDLE section;

    if (!user_space_wow_base) return;

    if (!(status = NtOpenSection( &section, SECTION_MAP_READ, &attr )))
    {
        status = NtMapViewOfSection( section, NtCurrentProcess(), &addr, 0, 0, NULL, &size, ViewShare, 0,
                                     PAGE_READONLY );
        NtClose( section );
    }
    if (!status) return;
    ERR( "failed to map the shared user data for the 32-bit process: %08x\n", status );
    if (paneport_mode)
    {
        /* the other processes go on */
        paneport_window_log( TRUE, "wow64 window: the shared user data could not be mapped (%08x)", status );
        NtTerminateProcess( GetCurrentProcess(), status );
    }
    else exit(1);
#endif
}
