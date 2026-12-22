/*
 * The Steam token for the Dock host in Paneport's single-process mode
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

#include <stdarg.h>

#include "ntstatus.h"
#include "winternl.h"
#include "unixlib.h"

#ifdef _WIN64

/***********************************************************************
 *           __wine_paneport_take_steam_token  (NTDLL.@)
 *
 * Take the Steam refresh token that Paneport's native host keeps for the
 * Dock host. It succeeds once: the host zeroes its copy, and the next call
 * finds none. The caller zeroes the buffer when it is done with it.
 *
 * PARAMS
 *  buffer   [O] Receives the token, without a terminating NUL.
 *  capacity [I] Bytes that the buffer holds; 16384 are always enough.
 *  size     [O] Receives the token's bytes, 0 when there is none.
 *
 * RETURNS
 *  STATUS_SUCCESS, also without a token. STATUS_BUFFER_TOO_SMALL, with the
 *  size that the token needs, which leaves the token in place.
 *  STATUS_ACCESS_VIOLATION for a pointer that cannot be written to, and
 *  STATUS_NOT_SUPPORTED outside of single-process mode.
 *
 *  The pointers are checked before the token is taken, so that status leaves
 *  the token in place, unless another thread changes the protection of the
 *  memory during the call: then the token is lost, and later calls find none.
 *
 * Nothing on the way writes the token or its size to a debug channel, and
 * ntdll.spec keeps the export out of the relay trace.
 */
NTSTATUS __cdecl __wine_paneport_take_steam_token( void *buffer, ULONG capacity, ULONG *size )
{
    struct paneport_take_steam_token_params params = { buffer, capacity, size };

    return WINE_UNIX_CALL( unix_paneport_take_steam_token, &params );
}

#endif  /* _WIN64 */
