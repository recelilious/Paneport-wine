/*
 * iOS driver for Paneport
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
 * The driver shows the windows of a session of Paneport's single-process mode in the one
 * CAMetalLayer that the native host hands over through the bridge of paneport/wine_bridge.h. The
 * layer is one full-screen monitor. The driver uses QuartzCore and Metal and neither UIKit nor
 * AppKit, so that the macOS harness of Paneport runs it with a layer of its own.
 */

#ifndef __WINE_IOSDRV_H
#define __WINE_IOSDRV_H

#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "wingdi.h"
#include "ntgdi.h"
#include "ntuser.h"
#include "wine/debug.h"
#include "wine/gdi_driver.h"
#include "wine/server.h"
#include "unixlib.h"

/* messages that the driver posts to its windows */
enum iosdrv_window_messages
{
    WM_IOSDRV_FIT_MONITOR = WM_WINE_FIRST_DRIVER_MSG,  /* covers the monitor again after a resize */
};

/* The one lock of the driver. It guards the display, the window list, the thread list and the
 * layer. The host's main thread takes it in the display handler, so no thread waits for the main
 * thread, calls win32u or calls the server while it holds it. */
extern pthread_mutex_t iosdrv_mutex;

/* display.c */
extern BOOL iosdrv_init_display(void);
extern BOOL iosdrv_take_display_change(void);
extern void iosdrv_get_mode_size( SIZE *size );  /* lock held */
extern SIZE iosdrv_monitor_size(void);

/* event.c */
extern BOOL iosdrv_init_thread(void);
extern void iosdrv_wake_threads(void);  /* lock held, on any thread of the host */

/* window.c */
extern void iosdrv_compose(void);       /* lock held */
extern SIZE iosdrv_desktop_size(void);
extern void iosdrv_set_desktop_size( SIZE size );
extern void iosdrv_fit_windows( SIZE old_size );

/* layer_ios.m, lock held */
extern void iosdrv_layer_set( void *layer );
extern BOOL iosdrv_layer_present( const void *bits, UINT width, UINT height, UINT stride );
extern void *iosdrv_layer_get(void);
extern void iosdrv_layer_device_name( char *name, size_t size );

/* the client surface that presents into the layer, or NULL, lock held */
extern struct client_surface *iosdrv_client;

extern void *iosdrv_client_surface_acquire_layer( struct client_surface *client );

extern LONG iosdrv_ChangeDisplaySettings( LPDEVMODEW displays, LPCWSTR primary_name, HWND hwnd,
                                          DWORD flags, LPVOID lparam );
extern UINT iosdrv_UpdateDisplayDevices( const struct gdi_device_manager *device_manager, void *param );
extern BOOL iosdrv_CreateWindow( HWND hwnd );
extern void iosdrv_DestroyWindow( HWND hwnd );
extern BOOL iosdrv_ProcessEvents( DWORD mask );
extern void iosdrv_SetDesktopWindow( HWND hwnd );
extern LRESULT iosdrv_WindowMessage( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam );
extern BOOL iosdrv_WindowPosChanging( HWND hwnd, UINT swp_flags, BOOL shaped, const struct window_rects *rects );
extern void iosdrv_WindowPosChanged( HWND hwnd, HWND insert_after, HWND owner_hint, UINT swp_flags,
                                     const struct window_rects *new_rects, struct window_surface *surface );
extern struct client_surface *iosdrv_CreateClientSurface( HWND hwnd, int pixel_format, BOOL raw );
extern BOOL iosdrv_CreateWindowSurface( HWND hwnd, BOOL layered, const RECT *surface_rect,
                                        struct window_surface **surface );
extern void iosdrv_ThreadDetach(void);
extern UINT iosdrv_VulkanInit( UINT version, void *vulkan_handle, const struct vulkan_driver_funcs **driver_funcs );

#endif /* __WINE_IOSDRV_H */
