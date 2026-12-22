/*
 * iOS driver for Paneport: the cursor's entries
 *
 * Copyright 2026 recelilious and the Paneport contributors
 * Copyright 2011, 2012, 2013 Ken Thomases for CodeWeavers Inc.
 *
 * The pictures of the cursors are made as in create_color_cursor, create_monochrome_cursor and
 * create_cgimage_from_icon_bitmaps of dlls/winemac.drv/mouse.c and image.c, but into premultiplied
 * pixels that cursor_ios.m turns into an image, since a file with Windows headers can include
 * none of Apple's.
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

#include <string.h>

#include "iosdrv.h"

WINE_DEFAULT_DEBUG_CHANNEL(iosdrv);

/* The picture of a cursor, made when the program first selects it. Only its first frame, since
 * the layer shows one image: a program's animated cursors stand still. */
struct cursor
{
    struct list entry;
    struct iosdrv_process *process;
    HCURSOR     handle;
    void       *image;    /* a CGImage of premultiplied BGRA pixels */
    int         hot_x, hot_y;
    UINT        width, height;
};

/* guarded by iosdrv_mutex */
static struct list cursors = LIST_INIT( cursors );
static struct iosdrv_process *shown_process;  /* whose cursor the layer shows, or NULL */

/* A thread reads the cursor's place from the server and then waits for the lock, where a newer place
 * can overtake it. Each takes a number before it reads, and an older one than the last is dropped. */
static UINT position_serial;  /* atomic */
static UINT applied_serial;   /* guarded by iosdrv_mutex */

/* the sizes that Windows has for cursors are far below this */
#define MAX_CURSOR_SIZE 512


static struct cursor *find_cursor( HCURSOR handle )
{
    struct cursor *cursor;

    LIST_FOR_EACH_ENTRY( cursor, &cursors, struct cursor, entry )
        if (cursor->handle == handle) return cursor;
    return NULL;
}

static void free_cursor( struct cursor *cursor )
{
    list_remove( &cursor->entry );
    iosdrv_cursor_image_release( cursor->image );
    free( cursor );
}

/* The layer has the picture until another cursor takes its place, which the next window under the
 * mouse brings when the mouse moves. Lock held. */
void iosdrv_end_cursor( struct iosdrv_process *process )
{
    if (shown_process != process) return;
    iosdrv_cursor_set_image( NULL, 0, 0, 0, 0 );
    shown_process = NULL;
}

/* Lock held */
void iosdrv_free_cursors( struct iosdrv_process *process )
{
    struct cursor *cursor, *next;

    iosdrv_end_cursor( process );
    LIST_FOR_EACH_ENTRY_SAFE( cursor, next, &cursors, struct cursor, entry )
        if (cursor->process == process) free_cursor( cursor );
}

static BITMAPINFO *create_info( int width, int height, int bit_count )
{
    BITMAPINFO *info = calloc( 1, FIELD_OFFSET( BITMAPINFO, bmiColors[256] ));

    if (!info) return NULL;
    info->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info->bmiHeader.biWidth = width;
    info->bmiHeader.biHeight = -height;  /* from the top */
    info->bmiHeader.biPlanes = 1;
    info->bmiHeader.biBitCount = bit_count;
    info->bmiHeader.biCompression = BI_RGB;
    if (bit_count == 1)
    {
        info->bmiColors[1].rgbRed = info->bmiColors[1].rgbGreen = info->bmiColors[1].rgbBlue = 0xff;
        info->bmiHeader.biSizeImage = ((width + 31) / 32 * 4) * height;
    }
    else info->bmiHeader.biSizeImage = width * height * 4;
    return info;
}

static BOOL mask_bit( const BYTE *bits, UINT stride, UINT x, UINT y )
{
    return (bits[y * stride + x / 8] >> (7 - x % 8)) & 1;
}

/* A cursor of a color bitmap: the program's icon drawn into a 32-bit bitmap, where the alpha that
 * the icon has is kept, and the mask makes it otherwise. */
static DWORD *color_pixels( HDC hdc, HCURSOR handle, int width, int height )
{
    BITMAPINFO *info = create_info( width, height, 32 );
    HBITMAP color = 0, mask = 0;
    DWORD *pixels = NULL, *bits;
    BOOL has_alpha = FALSE;
    BYTE *mask_bits;
    UINT i, x, y, stride = (width + 31) / 32 * 4;

    if (!info) return NULL;
    if (!(color = NtGdiCreateDIBSection( hdc, NULL, 0, info, DIB_RGB_COLORS, 0, 0, 0, (void **)&bits ))) goto done;
    memset( bits, 0, width * height * 4 );
    NtGdiSelectBitmap( hdc, color );
    if (!NtUserDrawIconEx( hdc, 0, 0, handle, width, height, 0, NULL, DI_NORMAL )) goto done;

    for (i = 0; i < width * height && !has_alpha; i++) has_alpha = (bits[i] & 0xff000000) != 0;

    if (!(pixels = malloc( width * height * 4 ))) goto done;
    memcpy( pixels, bits, width * height * 4 );
    if (has_alpha) goto done;

    /* no alpha channel was drawn: the AND mask says which pixels the cursor covers */
    info->bmiHeader.biBitCount = 1;
    info->bmiHeader.biSizeImage = stride * height;
    info->bmiColors[0] = (RGBQUAD){ 0 };
    info->bmiColors[1] = (RGBQUAD){ 0xff, 0xff, 0xff, 0 };
    if (!(mask = NtGdiCreateDIBSection( hdc, NULL, 0, info, DIB_RGB_COLORS, 0, 0, 0, (void **)&mask_bits )))
    {
        free( pixels );
        pixels = NULL;
        goto done;
    }
    memset( mask_bits, 0xff, stride * height );
    NtGdiSelectBitmap( hdc, mask );
    if (!NtUserDrawIconEx( hdc, 0, 0, handle, width, height, 0, NULL, DI_MASK ))
    {
        free( pixels );
        pixels = NULL;
        goto done;
    }
    for (y = 0; y < height; y++)
        for (x = 0; x < width; x++)
            pixels[y * width + x] = mask_bit( mask_bits, stride, x, y ) ? 0 : (pixels[y * width + x] | 0xff000000);

done:
    if (color) NtGdiDeleteObjectApp( color );
    if (mask) NtGdiDeleteObjectApp( mask );
    free( info );
    return pixels;
}

/* A cursor of a monochrome bitmap, which holds the AND mask above the XOR mask. A pixel is black,
 * white, transparent, or inverted, and inversion has no meaning on a layer, so it is black:
 *
 *      AND | XOR | pixel
 *       0  |  0  | black
 *       0  |  1  | white
 *       1  |  0  | transparent
 *       1  |  1  | black (inverted)
 */
static DWORD *monochrome_pixels( HDC hdc, HBITMAP hbm_mask, int width, int height )
{
    BITMAPINFO *info = create_info( width, height * 2, 1 );
    UINT stride = (width + 31) / 32 * 4, x, y;
    DWORD *pixels = NULL;
    BYTE *bits = NULL;

    if (!info) return NULL;
    if (!(bits = malloc( stride * height * 2 )) || !(pixels = malloc( width * height * 4 ))) goto failed;
    if (!NtGdiGetDIBitsInternal( hdc, hbm_mask, 0, height * 2, bits, info, DIB_RGB_COLORS, 0, 0 )) goto failed;

    for (y = 0; y < height; y++)
    {
        for (x = 0; x < width; x++)
        {
            BOOL and_bit = mask_bit( bits, stride, x, y ), xor_bit = mask_bit( bits, stride, x, y + height );

            if (and_bit && !xor_bit) pixels[y * width + x] = 0;
            else pixels[y * width + x] = (!and_bit && xor_bit) ? 0xffffffff : 0xff000000;
        }
    }
    free( bits );
    free( info );
    return pixels;

failed:
    free( pixels );
    free( bits );
    free( info );
    return NULL;
}

/* On the thread that selects the cursor, with no lock held: it calls win32u, which knows only the
 * cursors of the thread's own process */
static struct cursor *create_cursor( struct iosdrv_process *process, HCURSOR handle )
{
    struct cursor *cursor;
    ICONINFO info;
    DWORD *pixels = NULL;
    BITMAP bm = { 0 };
    HDC hdc;

    if (!NtUserGetIconInfo( handle, &info, NULL, NULL, NULL, 0 )) return NULL;

    if (!NtGdiExtGetObjectW( info.hbmMask, sizeof(bm), &bm )) bm.bmWidth = bm.bmHeight = 0;
    if (!info.hbmColor && bm.bmHeight) bm.bmHeight = max( 1, bm.bmHeight / 2 );
    if (bm.bmWidth <= 0 || bm.bmHeight <= 0 || bm.bmWidth > MAX_CURSOR_SIZE || bm.bmHeight > MAX_CURSOR_SIZE)
    {
        WARN( "cursor %p has an odd size %dx%d\n", handle, (int)bm.bmWidth, (int)bm.bmHeight );
    }
    else if ((hdc = NtGdiCreateCompatibleDC( 0 )))
    {
        if (info.hbmColor) pixels = color_pixels( hdc, handle, bm.bmWidth, bm.bmHeight );
        else pixels = monochrome_pixels( hdc, info.hbmMask, bm.bmWidth, bm.bmHeight );
        NtGdiDeleteObjectApp( hdc );
    }
    if (info.hbmColor) NtGdiDeleteObjectApp( info.hbmColor );
    NtGdiDeleteObjectApp( info.hbmMask );
    if (!pixels) return NULL;

    cursor = calloc( 1, sizeof(*cursor) );
    if (cursor)
    {
        cursor->process = process;
        cursor->handle = handle;
        cursor->width = bm.bmWidth;
        cursor->height = bm.bmHeight;
        /* a hot spot outside the image is the middle of it, as winemac.drv has it */
        cursor->hot_x = info.xHotspot < bm.bmWidth ? info.xHotspot : bm.bmWidth / 2;
        cursor->hot_y = info.yHotspot < bm.bmHeight ? info.yHotspot : bm.bmHeight / 2;
        cursor->image = iosdrv_cursor_image_create( pixels, cursor->width, cursor->height );
        if (!cursor->image)
        {
            free( cursor );
            cursor = NULL;
        }
    }
    free( pixels );
    return cursor;
}


/***********************************************************************
 *           DestroyCursorIcon   (IOSDRV.@)
 */
void iosdrv_DestroyCursorIcon( HCURSOR handle )
{
    struct cursor *cursor;

    TRACE( "%p\n", handle );
    iosdrv_lock();
    if ((cursor = find_cursor( handle ))) free_cursor( cursor );
    iosdrv_unlock();
}


/***********************************************************************
 *           SetCursor   (IOSDRV.@)
 *
 * The cursor of the program, or none when it hides it. The layer takes its own reference to the
 * image, so that a DestroyCursorIcon that follows does not free it under the layer.
 *
 * The server sends a change to the thread of the window under the cursor, so a program in the
 * background changes nothing. While the foreground window clips the cursor, its thread gets the
 * change too: when it is of another process it knows the picture only once the window's own process
 * has made it, and that process shows it then.
 */
void iosdrv_SetCursor( HWND hwnd, HCURSOR handle )
{
    struct iosdrv_process *process = iosdrv_get_process();
    struct cursor *cursor = NULL, *new_cursor = NULL;
    BOOL known = FALSE;

    TRACE( "%p %p\n", hwnd, handle );

    if (!process) return;
    if (handle)
    {
        iosdrv_lock();
        known = find_cursor( handle ) != NULL;
        iosdrv_unlock();

        if (!known && !(new_cursor = create_cursor( process, handle ))) WARN( "no picture for cursor %p\n", handle );
    }

    /* the entry is looked up again: a DestroyCursorIcon may have taken it out meanwhile */
    iosdrv_lock();
    if (handle) cursor = find_cursor( handle );
    if (new_cursor)
    {
        /* another thread may have made the same one meanwhile */
        if (cursor)
        {
            iosdrv_cursor_image_release( new_cursor->image );
            free( new_cursor );
        }
        else
        {
            cursor = new_cursor;
            list_add_head( &cursors, &cursor->entry );
        }
    }
    if (!process->ended)
    {
        if (cursor) iosdrv_cursor_set_image( cursor->image, cursor->hot_x, cursor->hot_y, cursor->width, cursor->height );
        else iosdrv_cursor_set_image( NULL, 0, 0, 0, 0 );
        shown_process = cursor ? cursor->process : NULL;
    }
    iosdrv_unlock();
}


/* Lock held */
static void move_cursor( UINT serial, int x, int y )
{
    if ((int)(serial - applied_serial) > 0)
    {
        applied_serial = serial;
        iosdrv_cursor_move( x, y );
    }
    else iosdrv_cursor_refresh();
}


/***********************************************************************
 *           SetCursorPos   (IOSDRV.@)
 *
 * The server has the new position already; the layer follows it.
 */
BOOL iosdrv_SetCursorPos( INT x, INT y )
{
    UINT serial = __atomic_add_fetch( &position_serial, 1, __ATOMIC_SEQ_CST );

    iosdrv_lock();
    move_cursor( serial, x, y );
    iosdrv_unlock();
    return TRUE;
}


/* The layer goes where the server has put the cursor: after the user moved the mouse, when it also
 * shows from now on, and after a change of the mode */
void iosdrv_update_cursor_position( BOOL reveal )
{
    UINT serial = __atomic_add_fetch( &position_serial, 1, __ATOMIC_SEQ_CST );
    POINT pt;

    if (!NtUserGetCursorPos( &pt )) return;
    iosdrv_lock();
    if (reveal) iosdrv_cursor_reveal();
    move_cursor( serial, pt.x, pt.y );
    iosdrv_unlock();
}
