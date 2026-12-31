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
#include <string.h>

#include "picture.h"


static int is_whole( const struct iosdrv_area *area )
{
    return area->x == 0 && area->y == 0 && area->width == 1 && area->height == 1;
}


/***********************************************************************
 *           iosdrv_picture_monitor
 *
 * Where the whole monitor lies in the layer: in its own shape, with square pixels, as large as
 * fits, and centered. A mode whose shape differs from the screen's by less than half a percent
 * fills the layer, since black borders of a few pixels would be worse than that.
 */
struct iosdrv_area iosdrv_picture_monitor( int mode_width, int mode_height, int screen_width, int screen_height )
{
    struct iosdrv_area area = { 0, 0, 1, 1 };
    double shape;

    if (mode_width <= 0 || mode_height <= 0 || screen_width <= 0 || screen_height <= 0) return area;
    shape = (double)mode_width * screen_height / ((double)mode_height * screen_width);
    if (fabs( shape - 1 ) < 0.005) return area;
    if (shape < 1) area.width = shape;
    else area.height = 1 / shape;
    area.x = (1 - area.width) / 2;
    area.y = (1 - area.height) / 2;
    return area;
}


/* The image of the windows: the mode's pixels in the middle, and as many beside them as give it the
 * layer's shape, so that the layer can stretch it over all of itself as it does any image. */
void iosdrv_picture_image( struct iosdrv_canvas *canvas, int mode_width, int mode_height,
                           const struct iosdrv_area *place )
{
    canvas->picture_width = mode_width;
    canvas->picture_height = mode_height;
    canvas->width = lround( mode_width / place->width );
    canvas->height = lround( mode_height / place->height );
    /* rounded as for a swapchain's image (iosdrv_picture_canvas), so that both lie at one place */
    canvas->x = lround( place->x * canvas->width );
    canvas->y = lround( place->y * canvas->height );
}


/* Places the source in its own shape, as large as fits into the frame, and centered there. */
static void place_source( struct iosdrv_picture *picture, int mode_width, int mode_height,
                          const struct iosdrv_area *place, const struct iosdrv_area *frame )
{
    /* in fractions of the layer, at the size that the monitor has there without a frame */
    double width = (double)(picture->source.right - picture->source.left) / mode_width * place->width;
    double height = (double)(picture->source.bottom - picture->source.top) / mode_height * place->height;
    double scale = fmin( frame->width / width, frame->height / height );

    picture->area.width = width * scale;
    picture->area.height = height * scale;
    picture->area.x = frame->x + (frame->width - picture->area.width) / 2;
    picture->area.y = frame->y + (frame->height - picture->area.height) / 2;
}

static struct iosdrv_area rect_to_layer( const struct iosdrv_picture *picture, const struct iosdrv_rect *rect )
{
    return iosdrv_picture_to_layer( picture, rect->left, rect->top, rect->right - rect->left,
                                    rect->bottom - rect->top );
}


/***********************************************************************
 *           iosdrv_picture_fit
 *
 * Shows the window in its own shape, as large as fits into the frame, and centered there. A window
 * that covers the monitor, or none, shows the monitor, which fills a frame that is the whole layer
 * exactly if its place is the whole layer too. The place gives the scale of the mode's pixels.
 */
void iosdrv_picture_fit( struct iosdrv_picture *picture, const struct iosdrv_rect *window, int mode_width,
                         int mode_height, int screen_width, int screen_height,
                         const struct iosdrv_area *place, const struct iosdrv_area *frame )
{
    const struct iosdrv_rect monitor = { 0, 0, mode_width, mode_height }, none = { 0, 0, 0, 0 };
    int covers = !window || window->left >= window->right || window->top >= window->bottom ||
                 (window->left <= 0 && window->top <= 0 &&
                  window->right >= mode_width && window->bottom >= mode_height);

    picture->source = covers ? monitor : *window;
    picture->window = picture->source;
    picture->above = none;
    picture->area = picture->image = *frame;
    if (mode_width <= 0 || mode_height <= 0 || screen_width <= 0 || screen_height <= 0) return;
    if (covers && is_whole( frame ) && is_whole( place )) return;

    place_source( picture, mode_width, mode_height, place, frame );
    picture->image = picture->area;
}


/***********************************************************************
 *           iosdrv_picture_extend
 *
 * Adds the rectangle around the windows above the swapchain's. One that would lie partly outside
 * the frame, as a message box does that Wine centers on the monitor and not on the game's window,
 * makes the source larger, and everything in it smaller, until the frame holds both: the player
 * must see such a window and touch it, or the game seems to hang.
 */
void iosdrv_picture_extend( struct iosdrv_picture *picture, const struct iosdrv_rect *above, int mode_width,
                            int mode_height, const struct iosdrv_area *place, const struct iosdrv_area *frame )
{
    static const double tolerance = 1e-9;
    struct iosdrv_area area;

    if (above->left >= above->right || above->top >= above->bottom || mode_width <= 0 || mode_height <= 0) return;
    picture->above = *above;

    area = rect_to_layer( picture, above );
    if (area.x >= frame->x - tolerance && area.y >= frame->y - tolerance &&
        area.x + area.width <= frame->x + frame->width + tolerance &&
        area.y + area.height <= frame->y + frame->height + tolerance) return;

    if (above->left < picture->source.left) picture->source.left = above->left;
    if (above->top < picture->source.top) picture->source.top = above->top;
    if (above->right > picture->source.right) picture->source.right = above->right;
    if (above->bottom > picture->source.bottom) picture->source.bottom = above->bottom;
    place_source( picture, mode_width, mode_height, place, frame );
    picture->image = rect_to_layer( picture, &picture->window );
}


/* While a button is down, a window above that moves changes nothing about the scale: the finger that
 * drags a message box over the edge would else be at another place of the monitor at once, which
 * moves the box again. Takes the scale of the old picture if both are for the same window. */
void iosdrv_picture_hold( struct iosdrv_picture *picture, const struct iosdrv_picture *old )
{
    if (memcmp( &picture->window, &old->window, sizeof(picture->window) )) return;
    picture->source = old->source;
    picture->area = old->area;
    picture->image = old->image;
}


/***********************************************************************
 *           iosdrv_picture_canvas
 *
 * The drawables for a swapchain's image of the size. The layer stretches a drawable to its own
 * size, so a drawable has the image's size when the image fills the layer. Else it is the smallest
 * one that has the layer's shape and shows every pixel of the image, which takes a part of it. While
 * a window above makes the image smaller it has the screen's size, since its size must not change
 * with every step of a window that moves. An image of another shape than its window is stretched to
 * the window's, as on Windows.
 */
void iosdrv_picture_canvas( const struct iosdrv_picture *picture, double width, double height,
                            int screen_width, int screen_height, struct iosdrv_canvas *canvas )
{
    const struct iosdrv_area *area = &picture->image;
    int extended = memcmp( &picture->source, &picture->window, sizeof(picture->source) ) != 0;
    double shape, limit, max_width = fmax( screen_width, width ), max_height = fmax( screen_height, height );

    canvas->width = canvas->picture_width = width;
    canvas->height = canvas->picture_height = height;
    canvas->x = canvas->y = 0;
    if (is_whole( area ) || width < 1 || height < 1 || screen_width <= 0 || screen_height <= 0) return;

    if (extended)
    {
        width = screen_width;
        height = screen_height;
    }
    else
    {
        shape = (area->width * screen_width) / (area->height * screen_height);
        if (width < height * shape) width = height * shape;
        else height = width / shape;
        width /= area->width;
        height /= area->height;
    }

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


/* Moves a place to the nearest pixel of the rectangle, and returns the square of the way there. */
static double move_into( const struct iosdrv_rect *rect, int *x, int *y )
{
    double way_x = *x, way_y = *y;

    if (*x > rect->right - 1) *x = rect->right - 1;
    if (*x < rect->left) *x = rect->left;
    if (*y > rect->bottom - 1) *y = rect->bottom - 1;
    if (*y < rect->top) *y = rect->top;
    way_x -= *x;
    way_y -= *y;
    return way_x * way_x + way_y * way_y;
}

/* Keeps the pointer of a mouse in the rectangle around the swapchain's window and the windows above
 * it, so that it can go from one to the other in small steps. */
void iosdrv_picture_clamp_motion( const struct iosdrv_picture *picture, int *x, int *y )
{
    const struct iosdrv_rect *above = &picture->above;
    struct iosdrv_rect both = picture->window;

    if (above->left < above->right)
    {
        if (above->left < both.left) both.left = above->left;
        if (above->top < both.top) both.top = above->top;
        if (above->right > both.right) both.right = above->right;
        if (above->bottom > both.bottom) both.bottom = above->bottom;
    }
    move_into( &both, x, y );
}

/* Keeps a place on the monitor inside the swapchain's window or the windows above it, whichever is
 * nearer. Between them lies what the player does not see. */
void iosdrv_picture_clamp( const struct iosdrv_picture *picture, int *x, int *y )
{
    int above_x = *x, above_y = *y;
    double way = move_into( &picture->window, x, y );

    if (picture->above.left >= picture->above.right) return;
    if (move_into( &picture->above, &above_x, &above_y ) >= way) return;
    *x = above_x;
    *y = above_y;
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
