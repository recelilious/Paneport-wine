/*
 * The Unix side of the Steam token for the Dock host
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
 * Paneport's native host keeps the Steam refresh token and gives it out once, through the bridge.
 * The token is a secret: nothing here logs it or its size, and every copy is zeroed.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "wine/unix_paneport.h"
#include "unix_private.h"


/***********************************************************************
 *           unixcall_paneport_take_steam_token
 *
 * The host copies the token inside a lock that its main thread takes too, so no suspension or
 * termination may stop the thread there, and no fault may leave the call: the signals of thread
 * control stay blocked, and the host writes into a buffer of this function, not into the
 * program's. The signals stay blocked until that buffer is zeroed, so that a thread that is
 * terminated leaves nothing on its stack.
 *
 * The program's pointers are checked before the host gives the token out. When another thread of the
 * program takes the write access away between that check and the write, the token is lost: the host
 * has zeroed its copy, and the call gives STATUS_ACCESS_VIOLATION, whatever the write's own status.
 */
NTSTATUS unixcall_paneport_take_steam_token( void *args )
{
    struct paneport_take_steam_token_params *params = args;
    const pp_wine_bridge_t *bridge = __wine_paneport_get_bridge();
    char token[PP_WINE_STEAM_TOKEN_MAX_BYTES];
    uint32_t capacity = min( params->capacity, sizeof(token) ), size = 0;
    sigset_t old_set;
    NTSTATUS status;

    if (!bridge) return STATUS_NOT_SUPPORTED;
    /* the token is for the program that the host launched, and for none that this starts */
    if (!get_process()->launched) return STATUS_ACCESS_DENIED;

    /* A token that is taken is gone from the host, so what can be refused is refused first. */
    if (!virtual_check_buffer_for_write( params->size, sizeof(*params->size) ) ||
        !virtual_check_buffer_for_write( params->buffer, capacity ))
        return STATUS_ACCESS_VIOLATION;

    pthread_sigmask( SIG_BLOCK, &server_block_set, &old_set );
    if (!bridge->take_steam_token( token, capacity, &size ))
    {
        if (virtual_uninterrupted_write_memory( params->buffer, token, size ) ||
            virtual_uninterrupted_write_memory( params->size, &size, sizeof(size) ))
            status = STATUS_ACCESS_VIOLATION;
        else status = STATUS_SUCCESS;
    }
    else if (size > capacity)
    {
        if (virtual_uninterrupted_write_memory( params->size, &size, sizeof(size) ))
            status = STATUS_ACCESS_VIOLATION;
        else status = STATUS_BUFFER_TOO_SMALL;
    }
    else status = STATUS_INVALID_PARAMETER;
    SecureZeroMemory( token, sizeof(token) );
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );
    return status;
}
