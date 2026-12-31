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

#ifndef __WINE_IOSDRV_PICTURE_H
#define __WINE_IOSDRV_PICTURE_H

/* The picture is one mapping, which the image of a swapchain, the windows above it, the cursor and
 * the positions of the input all use, so that a touch lands where the player sees it. This header
 * and picture.c are arithmetic alone and include no Windows header, since the Objective-C files of
 * the driver use them too. */

struct iosdrv_rect
{
    int left, top, right, bottom;
};

/* a part of the layer, in fractions of its size from its top left corner */
struct iosdrv_area
{
    double x, y, width, height;
};

struct iosdrv_picture
{
    struct iosdrv_rect source;  /* the pixels of the monitor that it shows */
    struct iosdrv_area area;    /* where the source lies in the layer */
    struct iosdrv_rect window;  /* the part of the source that the swapchain's image is for */
    struct iosdrv_area image;   /* where that lies in the layer */
    struct iosdrv_rect above;   /* around the windows above it, which the pointer gets to too, or empty */
};

/* the size of a swapchain's drawables, and the part of them that its image takes */
struct iosdrv_canvas
{
    unsigned int width, height;
    unsigned int x, y, picture_width, picture_height;
};

extern struct iosdrv_area iosdrv_picture_monitor( int mode_width, int mode_height, int screen_width,
                                                  int screen_height );
extern void iosdrv_picture_image( struct iosdrv_canvas *canvas, int mode_width, int mode_height,
                                  const struct iosdrv_area *place );
extern void iosdrv_picture_fit( struct iosdrv_picture *picture, const struct iosdrv_rect *window, int mode_width,
                                int mode_height, int screen_width, int screen_height,
                                const struct iosdrv_area *place, const struct iosdrv_area *frame );
extern void iosdrv_picture_extend( struct iosdrv_picture *picture, const struct iosdrv_rect *above, int mode_width,
                                   int mode_height, const struct iosdrv_area *place,
                                   const struct iosdrv_area *frame );
extern void iosdrv_picture_canvas( const struct iosdrv_picture *picture, double width, double height,
                                   int screen_width, int screen_height, struct iosdrv_canvas *canvas );
extern void iosdrv_picture_to_monitor( const struct iosdrv_picture *picture, double x, double y,
                                       int *monitor_x, int *monitor_y );
extern void iosdrv_picture_hold( struct iosdrv_picture *picture, const struct iosdrv_picture *old );
extern void iosdrv_picture_clamp_motion( const struct iosdrv_picture *picture, int *x, int *y );
extern void iosdrv_picture_clamp( const struct iosdrv_picture *picture, int *x, int *y );
extern struct iosdrv_area iosdrv_picture_to_layer( const struct iosdrv_picture *picture, double x, double y,
                                                   double width, double height );

#endif /* __WINE_IOSDRV_PICTURE_H */
