/*
 * iOS driver for Paneport: windows and their surfaces
 *
 * Copyright 2026 recelilious and the Paneport contributors
 * Copyright 2011, 2012, 2013 Ken Thomases for CodeWeavers Inc.
 *
 * iosdrv_set_desktop_size is adapted from macdrv_SetDesktopWindow of dlls/winemac.drv/window.c.
 * deactivate_app and activate_app follow macdrv_app_deactivated, macdrv_window_lost_focus,
 * macdrv_window_got_focus and macdrv_window_did_unminimize of the same file.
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

WINE_DEFAULT_DEBUG_CHANNEL(iosdrv);

/* A top-level window. The driver keeps a copy of the pixels of its surface, and composes the
 * copies of the visible windows, from the bottom to the top, into the image of the whole monitor
 * that it presents, with black beside the monitor where the mode has another shape than the
 * screen. That is slow and enough: a game presents into the layer itself, through a view of
 * metal_ios.m, and what GDI draws is a launcher or a message box. While a game has the layer, only
 * the windows above its own show, in a layer of their own (overlay_ios.m). */
struct window
{
    struct list entry;    /* in the list of windows, the topmost first */
    struct iosdrv_process *process;
    HWND        hwnd;
    RECT        rect;     /* where the surface lies on the monitor */
    BOOL        visible;
    BYTE        alpha;    /* of the whole window, over that of its pixels */
    SIZE        size;     /* of the pixels, which can be more than the window's: win32u rounds it up */
    POINT       origin;   /* of the pixels, relative to the window */
    DWORD      *pixels;   /* with premultiplied alpha, and 0 where the window has a hole */
};

/* guarded by iosdrv_mutex */
static struct list windows = LIST_INIT( windows );
static DWORD *screen;
static SIZE screen_size;
static HWND inactive_window;  /* the window that the driver took focus from or gives it to, or 0 */
static BOOL inactive_covered; /* that window covered the monitor when the driver took focus */
static BOOL focus_open;       /* a process ended, and no thread has looked whether focus went with it */


/* A window of a process that has ended stays in the list until the process's last thread has left,
 * and nobody finds it any more. */
static struct window *find_window( HWND hwnd )
{
    struct window *window;

    LIST_FOR_EACH_ENTRY( window, &windows, struct window, entry )
        if (window->hwnd == hwnd && !window->process->ended) return window;
    return NULL;
}

static BOOL is_toplevel( HWND hwnd )
{
    HWND desktop = NtUserGetDesktopWindow();
    return hwnd != desktop && NtUserGetAncestor( hwnd, GA_PARENT ) == desktop;
}

static DWORD blend_pixel( DWORD dst, DWORD src )
{
    DWORD inverse = 255 - (src >> 24), ret = 0;
    UINT shift;

    for (shift = 0; shift < 32; shift += 8)
    {
        DWORD value = ((src >> shift) & 0xff) + (((dst >> shift) & 0xff) * inverse + 127) / 255;
        ret |= min( value, 255 ) << shift;
    }
    return ret;
}


static DWORD scale_pixel( DWORD pixel, BYTE alpha )
{
    DWORD ret = 0;
    UINT shift;

    for (shift = 0; shift < 32; shift += 8) ret |= ((((pixel >> shift) & 0xff) * alpha + 127) / 255) << shift;
    return ret;
}

/* The part of the area of the monitor that the window has pixels for. Lock held. */
static BOOL painted_rect( const struct window *window, const RECT *area, RECT *rect )
{
    int x0 = window->rect.left + window->origin.x, y0 = window->rect.top + window->origin.y;

    if (!window->visible || !window->pixels || !window->alpha || window->process->ended) return FALSE;
    rect->left = max( max( window->rect.left, x0 ), area->left );
    rect->top = max( max( window->rect.top, y0 ), area->top );
    rect->right = min( min( window->rect.right, x0 + window->size.cx ), area->right );
    rect->bottom = min( min( window->rect.bottom, y0 + window->size.cy ), area->bottom );
    return rect->left < rect->right && rect->top < rect->bottom;
}

/* Paints the window over an image of the area of the monitor, with premultiplied alpha, but only
 * inside the clip, which lies in the area. Lock held. */
static void paint_window( DWORD *bits, const RECT *area, const RECT *clip, const struct window *window )
{
    int x0 = window->rect.left + window->origin.x, y0 = window->rect.top + window->origin.y, x, y;
    RECT rect;

    if (!painted_rect( window, clip, &rect )) return;
    for (y = rect.top; y < rect.bottom; y++)
    {
        const DWORD *src = window->pixels + (size_t)(y - y0) * window->size.cx;
        DWORD *dst = bits + (size_t)(y - area->top) * (area->right - area->left);

        for (x = rect.left; x < rect.right; x++)
        {
            DWORD pixel = src[x - x0];

            if (window->alpha != 255) pixel = scale_pixel( pixel, window->alpha );
            dst[x - area->left] = (pixel >> 24) == 255 ? pixel : blend_pixel( dst[x - area->left], pixel );
        }
    }
}


BOOL iosdrv_window_visible( HWND hwnd )
{
    struct window *window = find_window( hwnd );
    return window && window->visible;
}

HWND iosdrv_toplevel_window( HWND hwnd )
{
    return NtUserGetAncestor( hwnd, GA_ROOT );
}


/* The place of a window's client area on the monitor. FALSE when it has none, as while the window is
 * minimized. */
BOOL iosdrv_client_rect( HWND hwnd, struct iosdrv_rect *rect )
{
    UINT dpi = NtUserGetWinMonitorDpi( hwnd, MDT_RAW_DPI );
    RECT client;

    if (NtUserGetWindowLongW( NtUserGetAncestor( hwnd, GA_ROOT ), GWL_STYLE ) & WS_MINIMIZE) return FALSE;
    if (!NtUserGetClientRect( hwnd, &client, dpi ) || IsRectEmpty( &client )) return FALSE;
    NtUserMapWindowPoints( hwnd, 0, (POINT *)&client, 2, dpi );
    /* a window that is laid out from the right has its left edge there */
    rect->left = min( client.left, client.right );
    rect->top = client.top;
    rect->right = max( client.left, client.right );
    rect->bottom = client.bottom;
    return TRUE;
}


/* The rectangle around what the windows above a top-level window show. Lock held. */
BOOL iosdrv_windows_above( HWND hwnd, struct iosdrv_rect *bounds )
{
    struct window *window, *own = find_window( hwnd );
    RECT area = {0}, rect;
    BOOL found = FALSE;
    SIZE size;

    if (!own) return FALSE;
    iosdrv_get_mode_size( &size );
    area.right = size.cx;
    area.bottom = size.cy;

    LIST_FOR_EACH_ENTRY( window, &windows, struct window, entry )
    {
        if (window == own) break;  /* not by its handle, which a window of an ended process can share */
        if (!painted_rect( window, &area, &rect )) continue;
        bounds->left = found ? min( bounds->left, rect.left ) : rect.left;
        bounds->top = found ? min( bounds->top, rect.top ) : rect.top;
        bounds->right = found ? max( bounds->right, rect.right ) : rect.right;
        bounds->bottom = found ? max( bounds->bottom, rect.bottom ) : rect.bottom;
        found = TRUE;
    }
    return found;
}

/* Shows the windows above that of the swapchain that has the layer, or none without one. Lock held. */
static void show_windows_above( HWND hwnd )
{
    struct iosdrv_rect bounds = {0};
    struct window *window, *own = find_window( hwnd );
    void *image = NULL;
    BOOL above = FALSE;
    DWORD *bits;
    RECT area;

    if (hwnd && iosdrv_windows_above( hwnd, &bounds ))
    {
        SetRect( &area, bounds.left, bounds.top, bounds.right, bounds.bottom );
        if ((bits = calloc( (size_t)(area.right - area.left) * (area.bottom - area.top), sizeof(*bits) )))
        {
            LIST_FOR_EACH_ENTRY_REV( window, &windows, struct window, entry )
            {
                if (above) paint_window( bits, &area, &area, window );
                else above = window == own;
            }
            image = iosdrv_cursor_image_create( bits, area.right - area.left, area.bottom - area.top );
            free( bits );
        }
    }
    iosdrv_overlay_set( image, &bounds );
}

/* Has the picture and the windows above it follow the windows and the views. Also at the end of a
 * process, whose windows then leave the screen though no other thread may have a window. It waits for
 * the picture's lock alone, which a thread holds with its signals blocked and for a copy. Lock held. */
void iosdrv_update_overlay(void)
{
    struct iosdrv_rect rect;

    iosdrv_update_picture();
    show_windows_above( iosdrv_view_toplevel( &rect ));
}


/***********************************************************************
 *           iosdrv_compose
 *
 * Presents the windows, or shows those above a swapchain's while one has the layer. Every change of
 * the windows that the driver knows comes here, so the picture follows them here too.
 */
void iosdrv_compose(void)
{
    struct iosdrv_canvas canvas;
    struct window *window;
    RECT area, monitor = {0};
    SIZE size;
    int x;

    iosdrv_update_overlay();

    /* a swapchain has the layer, or had it until now */
    if (!iosdrv_layer_get() || iosdrv_view_has_layer()) return;
    iosdrv_wait_presents();
    if (!iosdrv_layer_get() || iosdrv_view_has_layer()) return;

    iosdrv_get_mode_size( &size );
    iosdrv_get_windows_canvas( &canvas );
    if (canvas.width != screen_size.cx || canvas.height != screen_size.cy)
    {
        free( screen );
        screen_size.cx = screen_size.cy = 0;
        if (!(screen = malloc( (size_t)canvas.width * canvas.height * sizeof(*screen) ))) return;
        screen_size.cx = canvas.width;
        screen_size.cy = canvas.height;
    }
    for (x = 0; x < screen_size.cx * screen_size.cy; x++) screen[x] = 0xff000000;

    /* the image in the monitor's coordinates. A window that hangs over the monitor's edge ends
     * there, so that it stays black beside the mode */
    SetRect( &area, -(int)canvas.x, -(int)canvas.y, canvas.width - canvas.x, canvas.height - canvas.y );
    monitor.right = size.cx;
    monitor.bottom = size.cy;
    LIST_FOR_EACH_ENTRY_REV( window, &windows, struct window, entry )
        paint_window( screen, &area, &monitor, window );

    if (!iosdrv_layer_present( screen, screen_size.cx, screen_size.cy, screen_size.cx * sizeof(*screen) ))
        WARN( "the layer gave no drawable\n" );
}


/***********************************************************************
 *           window surface
 */
static void iosdrv_surface_set_clip( struct window_surface *surface, const RECT *rects, UINT count )
{
}

static BOOL iosdrv_surface_flush( struct window_surface *surface, const RECT *rect, const RECT *dirty,
                                  const BITMAPINFO *color_info, const void *color_bits, BOOL shape_changed,
                                  const BITMAPINFO *shape_info, const void *shape_bits )
{
    int x, y, width = color_info->bmiHeader.biWidth, height = abs( color_info->bmiHeader.biHeight );
    int shape_stride = shape_bits ? shape_info->bmiHeader.biSizeImage / abs( shape_info->bmiHeader.biHeight ) : 0;
    const DWORD *bits = color_bits;
    struct window *window;

    iosdrv_lock();
    if ((window = find_window( surface->hwnd )))
    {
        if (window->size.cx != width || window->size.cy != height)
        {
            free( window->pixels );
            window->pixels = calloc( width, height * sizeof(*window->pixels) );
            window->size.cx = window->pixels ? width : 0;
            window->size.cy = window->pixels ? height : 0;
        }
        if (window->pixels)
        {
            /* a hole that closes shows pixels that are not dirty */
            int left = shape_changed ? 0 : max( dirty->left, 0 );
            int right = shape_changed ? width : min( dirty->right, width );
            int top = shape_changed ? 0 : max( dirty->top, 0 );
            int bottom = shape_changed ? height : min( dirty->bottom, height );

            for (y = top; y < bottom; y++)
            {
                const BYTE *shape = shape_bits ? (const BYTE *)shape_bits + (size_t)y * shape_stride : NULL;
                const DWORD *src = bits + (size_t)y * width;
                DWORD *dst = window->pixels + (size_t)y * width;

                for (x = left; x < right; x++)
                {
                    if (shape && !(shape[x / 8] & (0x80 >> (x % 8)))) dst[x] = 0;
                    else dst[x] = surface->alpha_mask ? src[x] : src[x] | 0xff000000;
                }
            }
        }
        window->origin.x = surface->rect.left;
        window->origin.y = surface->rect.top;
        window->alpha = surface->alpha_bits >> 24;
        if (window->visible) iosdrv_compose();
    }
    iosdrv_unlock();
    return TRUE;
}

static void iosdrv_surface_destroy( struct window_surface *surface )
{
}

static const struct window_surface_funcs iosdrv_surface_funcs =
{
    .size = sizeof(struct window_surface),
    .set_clip = iosdrv_surface_set_clip,
    .flush = iosdrv_surface_flush,
    .destroy = iosdrv_surface_destroy,
};


/***********************************************************************
 *           CreateWindowSurface   (IOSDRV.@)
 */
BOOL iosdrv_CreateWindowSurface( HWND hwnd, BOOL layered, const RECT *surface_rect,
                                 struct window_surface **surface )
{
    char buffer[FIELD_OFFSET( BITMAPINFO, bmiColors[256] )];
    BITMAPINFO *info = (BITMAPINFO *)buffer;
    struct window_surface *previous;

    TRACE( "hwnd %p, layered %u, surface_rect %s\n", hwnd, layered, wine_dbgstr_rect( surface_rect ) );

    if ((previous = *surface) && previous->funcs == &iosdrv_surface_funcs) return TRUE;
    if (previous) window_surface_release( previous );

    memset( info, 0, sizeof(*info) );
    info->bmiHeader.biSize        = sizeof(info->bmiHeader);
    info->bmiHeader.biWidth       = surface_rect->right - surface_rect->left;
    info->bmiHeader.biHeight      = -(surface_rect->bottom - surface_rect->top); /* top-down */
    info->bmiHeader.biPlanes      = 1;
    info->bmiHeader.biBitCount    = 32;
    info->bmiHeader.biSizeImage   = info->bmiHeader.biWidth * abs( info->bmiHeader.biHeight ) * 4;
    info->bmiHeader.biCompression = BI_RGB;

    *surface = window_surface_create( &iosdrv_surface_funcs, hwnd, surface_rect, info, 0 );
    return TRUE;
}


/* The size of the desktop window, which is the monitor's size that its windows last saw. */
SIZE iosdrv_desktop_size(void)
{
    SIZE size = {0};

    SERVER_START_REQ( get_window_rectangles )
    {
        req->handle = wine_server_user_handle( NtUserGetDesktopWindow() );
        req->relative = COORDS_CLIENT;
        if (!wine_server_call( req ))
        {
            size.cx = reply->window.right;
            size.cy = reply->window.bottom;
        }
    }
    SERVER_END_REQ;
    return size;
}

void iosdrv_set_desktop_size( SIZE size )
{
    SERVER_START_REQ( set_window_pos )
    {
        req->handle        = wine_server_user_handle( NtUserGetDesktopWindow() );
        req->previous      = 0;
        req->swp_flags     = SWP_NOZORDER;
        req->window.right  = size.cx;
        req->window.bottom = size.cy;
        req->client        = req->window;
        wine_server_call( req );
    }
    SERVER_END_REQ;
}


/***********************************************************************
 *           SetDesktopWindow   (IOSDRV.@)
 *
 * The server created the desktop window without a size.
 */
void iosdrv_SetDesktopWindow( HWND hwnd )
{
    SIZE size = iosdrv_desktop_size();

    TRACE( "%p\n", hwnd );
    if (!size.cx && !size.cy) iosdrv_set_desktop_size( iosdrv_monitor_size() );
}


/***********************************************************************
 *           iosdrv_fit_windows
 *
 * Has the windows that covered the monitor at its old size cover it again, each on its thread.
 */
void iosdrv_fit_windows( SIZE old_size )
{
    struct window *window;
    HWND hwnds[16];
    UINT i, count = 0;

    iosdrv_lock();
    LIST_FOR_EACH_ENTRY( window, &windows, struct window, entry )
    {
        if (!window->visible || window->process->ended || count == ARRAY_SIZE(hwnds)) continue;
        if (window->rect.left > 0 || window->rect.top > 0) continue;
        if (window->rect.right < old_size.cx || window->rect.bottom < old_size.cy) continue;
        hwnds[count++] = window->hwnd;
    }
    iosdrv_unlock();

    for (i = 0; i < count; i++) NtUserPostMessage( hwnds[i], WM_IOSDRV_FIT_MONITOR, 0, 0 );
}


/* The window that has focus, or 0 for a minimized one, which keeps it until another window takes it */
static HWND focused_window(void)
{
    HWND hwnd = NtUserGetForegroundWindow();

    return hwnd && (NtUserGetWindowLongW( hwnd, GWL_STYLE ) & WS_MINIMIZE) ? 0 : hwnd;
}

/* The topmost window that can have focus. This is win32u's choice when a window goes, except that a
 * window with WS_EX_NOACTIVATE only gets focus from its program. When the player would see no window
 * at all, it is the topmost minimized one: the phone has no taskbar to restore it from. */
static HWND next_window(void)
{
    HWND hwnd = NtUserGetWindowRelative( NtUserGetDesktopWindow(), GW_CHILD ), minimized = 0;
    BOOL seen = FALSE;
    RECT rect;

    for (; hwnd; hwnd = NtUserGetWindowRelative( hwnd, GW_HWNDNEXT ))
    {
        DWORD style = NtUserGetWindowLongW( hwnd, GWL_STYLE );
        BOOL focus = !(style & WS_DISABLED) && !(NtUserGetWindowLongW( hwnd, GWL_EXSTYLE ) & WS_EX_NOACTIVATE);

        if (!(style & WS_VISIBLE) || (style & (WS_POPUP | WS_CHILD)) == WS_CHILD) continue;
        if (!NtUserGetWindowRect( hwnd, &rect, NtUserGetDpiForWindow( hwnd ) ) || IsRectEmpty( &rect )) continue;
        if (focus && !(style & WS_MINIMIZE)) return hwnd;
        if (!(style & WS_MINIMIZE)) seen = TRUE;
        else if (focus && !minimized) minimized = hwnd;
    }
    return seen ? 0 : minimized;
}


/***********************************************************************
 *           iosdrv_post_activation
 *
 * Tells the program that it lost focus when the layer went, as when another app comes to the
 * front, or that it has focus again when the layer came back, on the thread that took the change.
 * The active window and the focus belong to the input of the window's thread, so the driver posts
 * to the window concerned, and that thread makes the change.
 *
 * A window that is destroyed passes focus on to the next one. The windows of a process that ends
 * without that are destroyed by the server, which passes nothing on, and on other systems the
 * window manager then picks the next window. Here the driver does, after iosdrv_end_focus.
 */
void iosdrv_post_activation( BOOL active )
{
    BOOL open;
    HWND hwnd;

    TRACE( "active %d\n", active );

    if (!active)
    {
        hwnd = NtUserGetForegroundWindow();
        if (hwnd) NtUserPostMessage( hwnd, WM_IOSDRV_ACTIVATE, FALSE, 0 );
        return;
    }

    iosdrv_lock();
    hwnd = inactive_window;
    open = focus_open;
    focus_open = FALSE;
    iosdrv_unlock();
    if (hwnd && !NtUserPostMessage( hwnd, WM_IOSDRV_ACTIVATE, TRUE, 0 ))
    {
        /* the window is gone; one whose thread is ending takes the post and drops it, and keeps
         * its entry until the post of the next attach fails */
        iosdrv_lock();
        if (inactive_window == hwnd) inactive_window = 0;
        iosdrv_unlock();
        hwnd = 0;
    }

    if (hwnd || !open || focused_window() || !(hwnd = next_window())) return;
    TRACE( "next window %p\n", hwnd );
    iosdrv_lock();
    inactive_window = hwnd;
    inactive_covered = FALSE;
    iosdrv_unlock();
    NtUserPostMessage( hwnd, WM_IOSDRV_ACTIVATE, TRUE, TRUE );
}

/* The end of a process may leave no window with focus. The thread that next posts the program's focus
 * looks, once the layer is there. Lock held. */
void iosdrv_end_focus(void)
{
    focus_open = TRUE;
    iosdrv_activate_later();
}


/* Takes focus from the program, on the thread of the window that had it when the layer went. */
static void deactivate_app( HWND hwnd )
{
    HWND foreground = NtUserGetForegroundWindow();
    SIZE size = iosdrv_monitor_size();
    struct window *window;

    if (!foreground) return;
    if (NtUserGetWindowThread( foreground, NULL ) != NtUserGetWindowThread( hwnd, NULL ))
    {
        /* focus went to another thread meanwhile, which takes it there */
        NtUserPostMessage( foreground, WM_IOSDRV_ACTIVATE, FALSE, 0 );
        return;
    }

    iosdrv_lock();
    inactive_window = foreground;
    window = find_window( foreground );
    inactive_covered = window && window->rect.left <= 0 && window->rect.top <= 0 &&
                       window->rect.right >= size.cx && window->rect.bottom >= size.cy;
    iosdrv_unlock();

    if (iosdrv_active_wanted())
    {
        /* the layer came back after the test of the post, and the thread that took that change
         * may have found no window to give focus back to: either it saw this one, or this sees it */
        iosdrv_lock();
        if (inactive_window == foreground) inactive_window = 0;
        iosdrv_unlock();
        return;
    }

    /* no menu, capture or clip of the cursor stays */
    NtUserMessageCall( foreground, WM_CANCELMODE, 0, 0, NULL, NtUserSendMessage, FALSE );
    NtUserReleaseCapture();
    NtUserClipCursor( NULL );
    /* WM_NCACTIVATE, WM_ACTIVATE, WM_ACTIVATEAPP and WM_KILLFOCUS, and no window is active then: the
     * desktop window has no thread here, so it cannot take the foreground as in winemac.drv */
    NtUserSetActiveWindow( 0 );
}


/* Gives focus back to the window that the driver took it from, on that window's thread, when the
 * layer came back, or to the next window after the end of a process. */
static void activate_app( HWND hwnd, BOOL next )
{
    HWND saved;
    BOOL covered;
    DWORD style;

    iosdrv_lock();
    saved = inactive_window;
    covered = inactive_covered;
    iosdrv_unlock();
    if (!saved) return;

    if (saved != hwnd)
    {
        if (NtUserIsWindow( saved )) NtUserPostMessage( saved, WM_IOSDRV_ACTIVATE, TRUE, 0 );
        else
        {
            iosdrv_lock();
            if (inactive_window == saved) inactive_window = 0;
            iosdrv_unlock();
        }
        return;
    }

    iosdrv_lock();
    if (inactive_window == hwnd) inactive_window = 0;
    iosdrv_unlock();

    style = NtUserGetWindowLongW( hwnd, GWL_STYLE );
    if (!(style & WS_VISIBLE) || (style & WS_DISABLED)) return;

    if (style & WS_MINIMIZE)
    {
        /* another window came after the end of the process */
        if (next && focused_window()) return;
        /* the program minimised it, as when it lost focus, and no taskbar restores it on the phone; the
         * restore activates it, as a click on the taskbar does, even if the program has activated
         * another window meanwhile */
        if (!focused_window()) NtUserSetForegroundWindowInternal( hwnd );
        NtUserMessageCall( hwnd, WM_SYSCOMMAND, SC_RESTORE, 0, NULL, NtUserSendMessage, FALSE );
        /* a fit after a change of the monitor's size passed it over, while it lay off the monitor;
         * only a window that covered the monitor is fitted, as in iosdrv_fit_windows */
        if (covered) NtUserPostMessage( hwnd, WM_IOSDRV_FIT_MONITOR, 0, 0 );
    }
    else
    {
        /* the program gave a window focus itself meanwhile */
        if (focused_window()) return;
        /* WM_ACTIVATEAPP, WM_NCACTIVATE, WM_ACTIVATE and WM_SETFOCUS */
        NtUserSetForegroundWindowInternal( hwnd );
    }

    /* the layer went again after the test of the post, and the thread that took that change may
     * have found no window in the foreground then; if it posted too, the second deactivation finds
     * no window in the foreground and returns */
    if (!iosdrv_active_wanted()) NtUserPostMessage( hwnd, WM_IOSDRV_ACTIVATE, FALSE, 0 );
}


/***********************************************************************
 *           WindowMessage   (IOSDRV.@)
 */
LRESULT iosdrv_WindowMessage( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam )
{
    SIZE size;

    switch (msg)
    {
    case WM_IOSDRV_FIT_MONITOR:
        size = iosdrv_monitor_size();
        NtUserSetWindowPos( hwnd, 0, 0, 0, size.cx, size.cy, SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE );
        return 0;
    case WM_IOSDRV_ACTIVATE:
        /* a later change of the display undid this one */
        if (!wparam != !iosdrv_active_wanted()) return 0;
        if (wparam) activate_app( hwnd, lparam );
        else deactivate_app( hwnd );
        return 0;
    }
    FIXME( "unknown message %x of window %p, wparam %lx, lparam %lx\n", msg, hwnd, (long)wparam, lparam );
    return 0;
}


/***********************************************************************
 *           CreateWindow   (IOSDRV.@)
 */
BOOL iosdrv_CreateWindow( HWND hwnd )
{
    return iosdrv_init_thread();
}


/* Forgets a window that is destroyed or no longer top-level, on the window's thread. */
static void remove_window( HWND hwnd )
{
    struct window *window;

    iosdrv_lock();
    if ((window = find_window( hwnd )))
    {
        list_remove( &window->entry );
        if (window->visible) iosdrv_compose();
        free( window->pixels );
        free( window );
    }
    iosdrv_unlock();
}

/***********************************************************************
 *           DestroyWindow   (IOSDRV.@)
 */
void iosdrv_DestroyWindow( HWND hwnd )
{
    remove_window( hwnd );
}

/* Lock held */
void iosdrv_free_windows( struct iosdrv_process *process )
{
    struct window *window, *next;

    LIST_FOR_EACH_ENTRY_SAFE( window, next, &windows, struct window, entry )
    {
        if (window->process != process) continue;
        list_remove( &window->entry );
        free( window->pixels );
        free( window );
    }
}


/***********************************************************************
 *           WindowPosChanging   (IOSDRV.@)
 */
BOOL iosdrv_WindowPosChanging( HWND hwnd, UINT swp_flags, BOOL shaped, const struct window_rects *rects )
{
    BOOL toplevel = is_toplevel( hwnd );
    struct iosdrv_process *process;
    struct window *window;

    TRACE( "hwnd %p, swp_flags %04x, shaped %u, rects %s\n", hwnd, swp_flags, shaped, debugstr_window_rects( rects ) );

    if (!toplevel)
    {
        /* SetParent may have made a child of a window that the driver showed */
        remove_window( hwnd );
        return FALSE;
    }
    /* win32u places a window on a thread of the process that it belongs to */
    if (!(process = iosdrv_get_process())) return FALSE;

    iosdrv_lock();
    if (!(window = find_window( hwnd )) && !process->ended && (window = calloc( 1, sizeof(*window) )))
    {
        window->process = process;
        window->hwnd = hwnd;
        list_add_head( &windows, &window->entry );
    }
    iosdrv_unlock();
    return !!window;
}


/***********************************************************************
 *           WindowPosChanged   (IOSDRV.@)
 */
void iosdrv_WindowPosChanged( HWND hwnd, HWND insert_after, HWND owner_hint, UINT swp_flags,
                              const struct window_rects *new_rects, struct window_surface *surface )
{
    BOOL visible = !!(NtUserGetWindowLongW( hwnd, GWL_STYLE ) & WS_VISIBLE);
    struct window *window, *above = NULL;
    HWND above_hwnd = hwnd;

    TRACE( "hwnd %p, rects %s, flags %08x, surface %p\n", hwnd, debugstr_window_rects( new_rects ), swp_flags, surface );

    iosdrv_update_views( hwnd );  /* also for a child, which can be a swapchain's window */

    iosdrv_lock();
    window = find_window( hwnd );
    iosdrv_unlock();
    if (!window) return;  /* only this thread removes it, or the end of its process once it has left */

    /* the nearest window above it that the driver knows gives its place */
    while (!(swp_flags & SWP_NOZORDER) && !above &&
           (above_hwnd = NtUserGetWindowRelative( above_hwnd, GW_HWNDPREV )))
    {
        iosdrv_lock();
        above = find_window( above_hwnd );
        iosdrv_unlock();
    }

    iosdrv_lock();
    if (!(swp_flags & SWP_NOZORDER))
    {
        list_remove( &window->entry );
        above = above_hwnd ? find_window( above_hwnd ) : NULL;
        if (above) list_add_after( &above->entry, &window->entry );
        else list_add_head( &windows, &window->entry );
    }
    window->rect = new_rects->visible;
    if (visible || visible != window->visible)
    {
        window->visible = visible;
        iosdrv_compose();
    }
    iosdrv_unlock();
}
