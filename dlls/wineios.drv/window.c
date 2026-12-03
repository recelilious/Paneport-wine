/*
 * iOS driver for Paneport: windows and their surfaces
 *
 * Copyright 2026 recelilious and the Paneport contributors
 * Copyright 2011, 2012, 2013 Ken Thomases for CodeWeavers Inc.
 *
 * iosdrv_set_desktop_size is adapted from macdrv_SetDesktopWindow of dlls/winemac.drv/window.c.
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
#include "wine/list.h"

WINE_DEFAULT_DEBUG_CHANNEL(iosdrv);

/* A top-level window. The driver keeps a copy of the pixels of its surface, and composes the
 * copies of the visible windows, from the bottom to the top, into the image of the whole monitor
 * that it presents. That is slow and enough: a game presents into the layer itself, through a
 * client surface, and what GDI draws is a launcher or a message box. */
struct window
{
    struct list entry;    /* in the list of windows, the topmost first */
    HWND        hwnd;
    RECT        rect;     /* where the surface lies on the monitor */
    BOOL        visible;
    BOOL        blend;    /* the pixels hold premultiplied alpha */
    SIZE        size;     /* of the pixels, which can be more than the window's: win32u rounds it up */
    POINT       origin;   /* of the pixels, relative to the window */
    DWORD      *pixels;
};

/* guarded by iosdrv_mutex */
static struct list windows = LIST_INIT( windows );
static DWORD *screen;
static SIZE screen_size;

struct client_surface *iosdrv_client;


static struct window *find_window( HWND hwnd )
{
    struct window *window;

    LIST_FOR_EACH_ENTRY( window, &windows, struct window, entry )
        if (window->hwnd == hwnd) return window;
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

    for (shift = 0; shift < 24; shift += 8)
    {
        DWORD value = ((src >> shift) & 0xff) + (((dst >> shift) & 0xff) * inverse + 127) / 255;
        ret |= min( value, 255 ) << shift;
    }
    return ret;
}


/***********************************************************************
 *           iosdrv_compose
 *
 * Presents the windows, unless a client surface presents into the layer.
 */
void iosdrv_compose(void)
{
    struct window *window;
    SIZE size;
    int x, y;

    if (!iosdrv_layer_get() || iosdrv_client) return;

    iosdrv_get_mode_size( &size );
    if (size.cx != screen_size.cx || size.cy != screen_size.cy)
    {
        free( screen );
        screen_size.cx = screen_size.cy = 0;
        if (!(screen = malloc( (size_t)size.cx * size.cy * sizeof(*screen) ))) return;
        screen_size = size;
    }
    for (x = 0; x < size.cx * size.cy; x++) screen[x] = 0xff000000;

    LIST_FOR_EACH_ENTRY_REV( window, &windows, struct window, entry )
    {
        int x0 = window->rect.left + window->origin.x, y0 = window->rect.top + window->origin.y;
        int left = max( max( window->rect.left, x0 ), 0 ), top = max( max( window->rect.top, y0 ), 0 );
        int right = min( min( window->rect.right, x0 + window->size.cx ), size.cx );
        int bottom = min( min( window->rect.bottom, y0 + window->size.cy ), size.cy );

        if (!window->visible || !window->pixels) continue;

        for (y = top; y < bottom; y++)
        {
            const DWORD *src = window->pixels + (size_t)(y - y0) * window->size.cx;
            DWORD *dst = screen + (size_t)y * size.cx;

            for (x = left; x < right; x++)
            {
                DWORD pixel = src[x - x0];
                dst[x] = 0xff000000 | (window->blend ? blend_pixel( dst[x], pixel ) : pixel);
            }
        }
    }

    if (!iosdrv_layer_present( screen, size.cx, size.cy, size.cx * sizeof(*screen) ))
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
    int y, width = color_info->bmiHeader.biWidth, height = abs( color_info->bmiHeader.biHeight );
    const DWORD *bits = color_bits;
    struct window *window;

    pthread_mutex_lock( &iosdrv_mutex );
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
            int left = max( dirty->left, 0 ), right = min( dirty->right, width );

            for (y = max( dirty->top, 0 ); y < min( dirty->bottom, height ) && left < right; y++)
                memcpy( window->pixels + (size_t)y * width + left, bits + (size_t)y * width + left,
                        (right - left) * sizeof(*bits) );
        }
        window->origin.x = surface->rect.left;
        window->origin.y = surface->rect.top;
        window->blend = !!surface->alpha_mask;
        if (window->visible) iosdrv_compose();
    }
    pthread_mutex_unlock( &iosdrv_mutex );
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


/***********************************************************************
 *           client surface
 *
 * A client surface presents into the layer itself, as a swapchain does. While one holds the
 * layer, the driver presents nothing.
 */
static void release_client( struct client_surface *client )
{
    pthread_mutex_lock( &iosdrv_mutex );
    if (iosdrv_client == client)
    {
        iosdrv_client = NULL;
        iosdrv_compose();
    }
    pthread_mutex_unlock( &iosdrv_mutex );
}

static void iosdrv_client_surface_destroy( struct client_surface *client )
{
    release_client( client );
}

static void iosdrv_client_surface_detach( struct client_surface *client )
{
    release_client( client );
}

static void iosdrv_client_surface_update( struct client_surface *client )
{
}

static void iosdrv_client_surface_present( struct client_surface *client, HDC hdc )
{
}

static const struct client_surface_funcs iosdrv_client_surface_funcs =
{
    .size = sizeof(struct client_surface),
    .destroy = iosdrv_client_surface_destroy,
    .detach = iosdrv_client_surface_detach,
    .update = iosdrv_client_surface_update,
    .present = iosdrv_client_surface_present,
};


/***********************************************************************
 *           iosdrv_client_surface_acquire_layer
 *
 * Gives the CAMetalLayer to a client surface until it is detached or destroyed; the last surface
 * that asks has it. Returns NULL when no layer is attached.
 */
void *iosdrv_client_surface_acquire_layer( struct client_surface *client )
{
    void *layer;

    if (client->funcs != &iosdrv_client_surface_funcs) return NULL;
    pthread_mutex_lock( &iosdrv_mutex );
    if ((layer = iosdrv_layer_get())) iosdrv_client = client;
    pthread_mutex_unlock( &iosdrv_mutex );
    return layer;
}


/***********************************************************************
 *           CreateClientSurface   (IOSDRV.@)
 */
struct client_surface *iosdrv_CreateClientSurface( HWND hwnd, int pixel_format, BOOL raw )
{
    TRACE( "hwnd %p, pixel_format %d, raw %u\n", hwnd, pixel_format, raw );
    return client_surface_create( &iosdrv_client_surface_funcs, hwnd, pixel_format, raw );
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

    pthread_mutex_lock( &iosdrv_mutex );
    LIST_FOR_EACH_ENTRY( window, &windows, struct window, entry )
    {
        if (!window->visible || count == ARRAY_SIZE(hwnds)) continue;
        if (window->rect.left > 0 || window->rect.top > 0) continue;
        if (window->rect.right < old_size.cx || window->rect.bottom < old_size.cy) continue;
        hwnds[count++] = window->hwnd;
    }
    pthread_mutex_unlock( &iosdrv_mutex );

    for (i = 0; i < count; i++) NtUserPostMessage( hwnds[i], WM_IOSDRV_FIT_MONITOR, 0, 0 );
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


/***********************************************************************
 *           DestroyWindow   (IOSDRV.@)
 */
void iosdrv_DestroyWindow( HWND hwnd )
{
    struct window *window;

    pthread_mutex_lock( &iosdrv_mutex );
    if ((window = find_window( hwnd )))
    {
        list_remove( &window->entry );
        if (window->visible) iosdrv_compose();
        free( window->pixels );
        free( window );
    }
    pthread_mutex_unlock( &iosdrv_mutex );
}


/***********************************************************************
 *           WindowPosChanging   (IOSDRV.@)
 */
BOOL iosdrv_WindowPosChanging( HWND hwnd, UINT swp_flags, BOOL shaped, const struct window_rects *rects )
{
    BOOL toplevel = is_toplevel( hwnd );
    struct window *window;

    TRACE( "hwnd %p, swp_flags %04x, shaped %u, rects %s\n", hwnd, swp_flags, shaped, debugstr_window_rects( rects ) );

    if (!toplevel) return FALSE;

    pthread_mutex_lock( &iosdrv_mutex );
    if (!(window = find_window( hwnd )) && (window = calloc( 1, sizeof(*window) )))
    {
        window->hwnd = hwnd;
        list_add_head( &windows, &window->entry );
    }
    pthread_mutex_unlock( &iosdrv_mutex );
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

    pthread_mutex_lock( &iosdrv_mutex );
    window = find_window( hwnd );
    pthread_mutex_unlock( &iosdrv_mutex );
    if (!window) return;  /* only this thread removes it */

    /* the nearest window above it that the driver knows gives its place */
    while (!(swp_flags & SWP_NOZORDER) && !above &&
           (above_hwnd = NtUserGetWindowRelative( above_hwnd, GW_HWNDPREV )))
    {
        pthread_mutex_lock( &iosdrv_mutex );
        above = find_window( above_hwnd );
        pthread_mutex_unlock( &iosdrv_mutex );
    }

    pthread_mutex_lock( &iosdrv_mutex );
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
    pthread_mutex_unlock( &iosdrv_mutex );
}
