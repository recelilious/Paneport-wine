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
#include <signal.h>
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
#include "wine/list.h"
#include "wine/server.h"
#include "wine/unix_process.h"
#include "picture.h"
#include "unixlib.h"

/* What the driver keeps for one Windows process, behind its slot in the process's record. It is made
 * when the process first needs it, since a process may never load the driver's PE half, and lasts
 * until the process's last thread has left. The windows, the views of swapchains, the pictures of
 * cursors and the pipes of threads point at the state of the process that made them, so that its
 * end can take away what is its own and nothing else. iosdrv_mutex guards it.
 *
 * The host's handlers and the main thread's job belong to the session. They run on threads of no
 * process, which have no such state, and serve every process. */
struct iosdrv_process
{
    BOOL        ended;           /* it has ended for Windows and shows nothing any more, though a thread
                                  * of it may still run; set under the lock, also read without */
    struct list mode_entry;      /* in the list of the processes that set a display mode (display.c) */
    UINT        mode_index;      /* the last mode that it set, as the driver keeps the current one */
    UINT        mode_depth;
    UINT        mode_frequency;
    SIZE        old_size;        /* the monitor's old size, while a thread of it tells the windows of
                                  * a change, else 0 (event.c) */
};

/* messages that the driver posts to its windows */
enum iosdrv_window_messages
{
    WM_IOSDRV_FIT_MONITOR = WM_WINE_FIRST_DRIVER_MSG,  /* covers the monitor again after a resize */
    WM_IOSDRV_ACTIVATE,  /* wparam: TRUE gives the program focus, FALSE takes it; lparam: TRUE after a process's end */
};

/* The main lock of the driver. It guards the display, the window list, the layer and the cursor.
 * The host's main thread takes it in the display handler, so no thread waits for the main thread,
 * calls win32u or calls the server while it holds it.
 *
 * Only the process's main thread changes a layer, in the job of layer_ios.m on the main dispatch
 * queue, which the host's main thread serves while a display is attached. The job never waits for
 * the lock and does not hold it while it commits its transaction: the commit lays out the app's
 * views, which may call the host's display functions and so the display handler.
 *
 * So the display handler only notes that the program gains or loses focus with the display. A
 * thread that has a window posts the change, and the window's own thread makes the calls of win32u
 * that tell the program, never the main thread. */
extern pthread_mutex_t iosdrv_mutex;

/* Every thread takes the lock with these. Thread control ends and suspends a guest thread through
 * a signal, which they block while the thread holds the lock: the host's main thread waits for it.
 * They count the lock as wine/unix_process.h says, so that a thread of a process that ends does not
 * leave with it: every process of the session needs it. A thread of the host is not counted. */
extern void iosdrv_lock(void);
extern BOOL iosdrv_trylock(void);
extern void iosdrv_unlock(void);
extern void iosdrv_block_signals( sigset_t *old_set );
extern int iosdrv_wait( pthread_cond_t *cond, const struct timespec *deadline );

/* the state of the calling thread's process, or NULL without memory; not for a thread of the host */
extern struct iosdrv_process *iosdrv_get_process(void);
extern BOOL iosdrv_process_ended( const struct iosdrv_process *process );

/* At the end of a process, the functions with "end" in their names take away what it shows, and those
 * with "free" what it left in memory once its last thread has left. They run with the lock held on
 * the thread of the session that looks after the ends. It belongs to no process, so they call neither
 * win32u nor the server, and it waits for no lock. */

/* display.c */
extern BOOL iosdrv_init_display(void);
extern BOOL iosdrv_take_display_change( struct iosdrv_process *process, int *activation, SIZE *unfinished,
                                        BOOL *check_depth );
extern void iosdrv_restore_depth(void);  /* on a thread that has a window, without a lock */
extern void iosdrv_end_display( struct iosdrv_process *process );
extern BOOL iosdrv_active_wanted(void);
extern void iosdrv_activate_later(void);  /* lock held */
extern void iosdrv_compose_later(void);  /* lock held */
extern void iosdrv_get_mode_size( SIZE *size );  /* lock held */
extern UINT iosdrv_get_mode_depth(void);  /* lock held */
extern void iosdrv_get_windows_canvas( struct iosdrv_canvas *canvas );  /* lock held */
extern SIZE iosdrv_monitor_size(void);
extern void iosdrv_update_picture(void);  /* lock held */
extern void iosdrv_get_picture( struct iosdrv_picture *picture );  /* with the signals blocked */
extern void iosdrv_get_canvas( double width, double height, struct iosdrv_canvas *canvas );  /* lock held */
extern void iosdrv_wait_for_present(void);
extern void iosdrv_report_present(void);

/* event.c */
extern BOOL iosdrv_init_thread(void);
extern void iosdrv_wake_threads(void);  /* on any thread of the host; takes the list's own lock */
extern BOOL iosdrv_try_wake_threads(void);  /* the same, or FALSE when another thread has that lock */
extern BOOL iosdrv_free_threads( struct iosdrv_process *process );  /* FALSE as well then */
extern void iosdrv_look_for_cursor(void);

/* input.c */
extern BOOL iosdrv_init_input(void);
extern BOOL iosdrv_button_held(void);  /* on any thread */
extern void iosdrv_process_input( struct iosdrv_process *process );  /* on a thread that has a window, without a lock */

/* cursor.c */
extern void iosdrv_update_cursor_position( BOOL reveal );  /* without a lock */
extern void iosdrv_end_cursor( struct iosdrv_process *process );
extern void iosdrv_free_cursors( struct iosdrv_process *process );

/* window.c */
extern void iosdrv_compose(void);       /* lock held, and given up while it waits for the GPU */
extern void iosdrv_update_overlay(void);  /* lock held */
extern void iosdrv_free_windows( struct iosdrv_process *process );
extern void iosdrv_end_focus(void);
extern BOOL iosdrv_window_visible( HWND hwnd );  /* lock held */
extern HWND iosdrv_toplevel_window( HWND hwnd );
extern BOOL iosdrv_client_rect( HWND hwnd, struct iosdrv_rect *rect );  /* without a lock */
extern BOOL iosdrv_windows_above( HWND hwnd, struct iosdrv_rect *bounds );  /* lock held */
extern SIZE iosdrv_desktop_size(void);
extern void iosdrv_set_desktop_size( SIZE size );
extern void iosdrv_fit_windows( SIZE old_size );
extern void iosdrv_post_activation( BOOL active );  /* without a lock */

/* layer_ios.m, lock held */
extern void iosdrv_layer_set( void *layer );
extern BOOL iosdrv_layer_present( const void *bits, UINT width, UINT height, UINT stride );
extern void *iosdrv_layer_get(void);
extern void iosdrv_layer_device_name( char *name, size_t size );
extern void iosdrv_layer_wait(void);
extern void iosdrv_layer_post(void);
extern unsigned int iosdrv_layer_request( unsigned int request, void *view, void *device, unsigned long pixel_format,
                                          void *colorspace, double width, double height );
extern BOOL iosdrv_layer_has( unsigned int request );

/* cursor_ios.m: the image functions need no lock, the rest has it held; the cursor is a sublayer of
 * the layer, which iosdrv_layer_set hands over on the host's main thread, or at the start on the
 * thread that loads the driver. These only note what the cursor shall look like, and the main
 * thread's job changes the layers */
extern void *iosdrv_cursor_image_create( const void *bgra, UINT width, UINT height );
extern void iosdrv_cursor_image_release( void *image );
extern void iosdrv_cursor_set_image( void *image, int hot_x, int hot_y, UINT width, UINT height );
extern void iosdrv_cursor_move( int x, int y );
extern void iosdrv_cursor_reveal(void);
extern void iosdrv_cursor_refresh(void);
extern void iosdrv_cursor_set_picture( const struct iosdrv_picture *mapping );
extern void iosdrv_cursor_set_layer( void *layer );
extern BOOL iosdrv_cursor_take(void);   /* on the main thread */
extern void iosdrv_cursor_apply(void);  /* on the main thread, without the lock */

/* overlay_ios.m, lock held: the windows above a swapchain's, in a sublayer like the cursor's, and by
 * the same rules */
extern void iosdrv_overlay_set( void *new_image, const struct iosdrv_rect *new_rect );
extern void iosdrv_overlay_set_picture( const struct iosdrv_picture *mapping );
extern void iosdrv_overlay_set_layer( void *layer );
extern BOOL iosdrv_overlay_take(void);   /* on the main thread */
extern void iosdrv_overlay_apply(void);  /* on the main thread, without the lock */

/* metal_ios.m, lock held */
extern HWND iosdrv_view_toplevel( struct iosdrv_rect *window );
extern void iosdrv_update_views( HWND hwnd );  /* without the lock */
extern BOOL iosdrv_view_has_layer(void);
extern BOOL iosdrv_view_owns_layer( const void *view );
extern void iosdrv_wait_presents(void);
extern BOOL iosdrv_presents_pending(void);
extern void iosdrv_free_views( struct iosdrv_process *process );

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
extern BOOL iosdrv_CreateWindowSurface( HWND hwnd, BOOL layered, const RECT *surface_rect,
                                        struct window_surface **surface );
extern void iosdrv_SetCursor( HWND hwnd, HCURSOR cursor );
extern BOOL iosdrv_SetCursorPos( INT x, INT y );
extern void iosdrv_DestroyCursorIcon( HCURSOR cursor );
extern void iosdrv_ThreadDetach(void);

#endif /* __WINE_IOSDRV_H */
