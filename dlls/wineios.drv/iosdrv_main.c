/*
 * iOS driver for Paneport: start and entry points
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

#include "iosdrv.h"

pthread_mutex_t iosdrv_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Input (M6.1 of Paneport) adds the keyboard, mouse and cursor entries. win32u's null driver
 * stands in for every entry that is missing. */
static const struct user_driver_funcs iosdrv_funcs =
{
    .dc_funcs.priority = GDI_PRIORITY_GRAPHICS_DRV,

    .pChangeDisplaySettings = iosdrv_ChangeDisplaySettings,
    .pUpdateDisplayDevices = iosdrv_UpdateDisplayDevices,
    .pCreateWindow = iosdrv_CreateWindow,
    .pDestroyWindow = iosdrv_DestroyWindow,
    .pProcessEvents = iosdrv_ProcessEvents,
    .pSetDesktopWindow = iosdrv_SetDesktopWindow,
    .pWindowMessage = iosdrv_WindowMessage,
    .pWindowPosChanging = iosdrv_WindowPosChanging,
    .pWindowPosChanged = iosdrv_WindowPosChanged,
    .pCreateClientSurface = iosdrv_CreateClientSurface,
    .pCreateWindowSurface = iosdrv_CreateWindowSurface,
    .pVulkanInit = iosdrv_VulkanInit,
    .pThreadDetach = iosdrv_ThreadDetach,
};

static NTSTATUS iosdrv_init( void *arg )
{
    if (!iosdrv_init_display()) return STATUS_DEVICE_NOT_READY;
    __wine_set_user_driver( &iosdrv_funcs, WINE_GDI_DRIVER_VERSION );
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    iosdrv_init,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count );

#ifdef _WIN64

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    iosdrv_init,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count );

#endif /* _WIN64 */
