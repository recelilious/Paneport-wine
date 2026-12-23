/*
 * iOS driver for Paneport: what the layer shows of the monitor, and where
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

#include <math.h>

#include "picture.h"


static int is_whole( const struct iosdrv_area *area )
{
    return area->x == 0 && area->y == 0 && area->width == 1 && area->height == 1;
}


/***********************************************************************
 *           iosdrv_picture_fit
 *
 * Shows the window in its own shape, as large as fits into the frame, and centered there. A window
 * that covers the monitor, or none, shows the monitor, which fills a frame that is the whole layer
 * exactly. The mode's pixels are the screen's, scaled.
 */
void iosdrv_picture_fit( struct iosdrv_picture *picture, const struct iosdrv_rect *window, int mode_width,
                         int mode_height, int screen_width, int screen_height, const struct iosdrv_area *frame )
{
    const struct iosdrv_rect monitor = { 0, 0, mode_width, mode_height };
    double width, height, scale;
    int covers = !window || window->left >= window->right || window->top >= window->bottom ||
                 (window->left <= 0 && window->top <= 0 &&
                  window->right >= mode_width && window->bottom >= mode_height);

    picture->source = covers ? monitor : *window;
    picture->reach = picture->source;
    picture->area = *frame;
    if (mode_width <= 0 || mode_height <= 0 || screen_width <= 0 || screen_height <= 0) return;
    if (covers && is_whole( frame )) return;

    /* in fractions of the layer, at the size that the monitor has there without a frame */
    width = (double)(picture->source.right - picture->source.left) / mode_width;
    height = (double)(picture->source.bottom - picture->source.top) / mode_height;
    scale = fmin( frame->width / width, frame->height / height );
    picture->area.width = width * scale;
    picture->area.height = height * scale;
    picture->area.x = frame->x + (frame->width - picture->area.width) / 2;
    picture->area.y = frame->y + (frame->height - picture->area.height) / 2;
}


/* Lets the pointer get to the rectangle too. */
void iosdrv_picture_extend( struct iosdrv_picture *picture, const struct iosdrv_rect *rect )
{
    if (rect->left < picture->reach.left) picture->reach.left = rect->left;
    if (rect->top < picture->reach.top) picture->reach.top = rect->top;
    if (rect->right > picture->reach.right) picture->reach.right = rect->right;
    if (rect->bottom > picture->reach.bottom) picture->reach.bottom = rect->bottom;
}


/***********************************************************************
 *           iosdrv_picture_canvas
 *
 * The drawables for a swapchain's image of the size. The layer stretches a drawable to its own
 * size, so a drawable has the image's size when the picture fills the layer. Else it is the
 * smallest one that has the layer's shape and shows every pixel of the image, and the picture is a
 * part of it. An image of another shape than its window is stretched to the window's, as on Windows.
 */
void iosdrv_picture_canvas( const struct iosdrv_picture *picture, double width, double height,
                            int screen_width, int screen_height, struct iosdrv_canvas *canvas )
{
    const struct iosdrv_area *area = &picture->area;
    double shape, limit, max_width = fmax( screen_width, width ), max_height = fmax( screen_height, height );

    canvas->width = canvas->picture_width = width;
    canvas->height = canvas->picture_height = height;
    canvas->x = canvas->y = 0;
    if (is_whole( area ) || width < 1 || height < 1 || screen_width <= 0 || screen_height <= 0) return;

    shape = (area->width * screen_width) / (area->height * screen_height);
    if (width < height * shape) width = height * shape;
    else height = width / shape;
    width /= area->width;
    height /= area->height;

    /* no more pixels than the screen has, or than the image if that has more */
    limit = fmin( max_width / width, max_height / height );
    if (limit < 1)
    {
        width *= limit;
        height *= limit;
    }
    canvas->width = fmax( 1, round( width ));
    canvas->height = fmax( 1, round( height ));
    canvas->x = fmin( round( area->x * canvas->width ), canvas->width - 1 );
    canvas->y = fmin( round( area->y * canvas->height ), canvas->height - 1 );
    canvas->picture_width = fmin( fmax( 1, round( area->width * canvas->width )), canvas->width - canvas->x );
    canvas->picture_height = fmin( fmax( 1, round( area->height * canvas->height )), canvas->height - canvas->y );
}


/* Keeps a place on the monitor inside what the pointer can get to. */
void iosdrv_picture_clamp( const struct iosdrv_picture *picture, int *x, int *y )
{
    if (*x > picture->reach.right - 1) *x = picture->reach.right - 1;
    if (*x < picture->reach.left) *x = picture->reach.left;
    if (*y > picture->reach.bottom - 1) *y = picture->reach.bottom - 1;
    if (*y < picture->reach.top) *y = picture->reach.top;
}


/***********************************************************************
 *           iosdrv_picture_to_monitor
 *
 * The pixel of the monitor that the layer shows at a place, which is given in fractions of the
 * layer. A place beside the picture is the nearest one on its edge. The arithmetic can end a little
 * below the whole number that a place between two pixels gives, so a millionth of a pixel is added.
 */
void iosdrv_picture_to_monitor( const struct iosdrv_picture *picture, double x, double y,
                                int *monitor_x, int *monitor_y )
{
    const struct iosdrv_rect *source = &picture->source;

    *monitor_x = source->left + (int)floor( (x - picture->area.x) / picture->area.width *
                                            (source->right - source->left) + 1e-6 );
    *monitor_y = source->top + (int)floor( (y - picture->area.y) / picture->area.height *
                                           (source->bottom - source->top) + 1e-6 );
    iosdrv_picture_clamp( picture, monitor_x, monitor_y );
}


/* Where the layer shows a rectangle of the monitor, which may lie outside the source. */
struct iosdrv_area iosdrv_picture_to_layer( const struct iosdrv_picture *picture, double x, double y,
                                            double width, double height )
{
    const struct iosdrv_rect *source = &picture->source;
    struct iosdrv_area area = { 0, 0, 1, 1 };

    if (source->right <= source->left || source->bottom <= source->top) return area;
    area.width = picture->area.width / (source->right - source->left);
    area.height = picture->area.height / (source->bottom - source->top);
    area.x = picture->area.x + (x - source->left) * area.width;
    area.y = picture->area.y + (y - source->top) * area.height;
    area.width *= width;
    area.height *= height;
    return area;
}
