/*
 * iOS driver for Paneport: the functions for swapchains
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
 * The driver exports the table iosdrv_metal_functions to DXMT, which finds it with dlsym and
 * declares it the same way in src/winemetal/unix/iosdrv_metal.h of Paneport's DXMT fork. A change
 * of either raises the version.
 */

#ifndef __WINE_IOSDRV_METAL_H
#define __WINE_IOSDRV_METAL_H

#define IOSDRV_METAL_VERSION 2

/* The part of a drawable that the swapchain's image goes to, in pixels from the top left. The rest
 * is black, and there is none if the picture is the whole drawable. */
struct iosdrv_metal_picture
{
    unsigned int x, y, width, height;
    int whole;
};

struct iosdrv_metal_functions
{
    unsigned int version;
    /* Returns NULL when the window is gone or memory is short. */
    void *(*create_view)( void *hwnd );
    void (*release_view)( void *view );
    /* An id<MTLDevice> and an MTLPixelFormat, and the size of the image in pixels. */
    void (*set_properties)( void *view, void *device, unsigned long pixel_format, double width, double height );
    /* A CGColorSpaceRef. */
    void (*set_colorspace)( void *view, void *colorspace );
    /* Returns an autoreleased id<CAMetalDrawable>, or NULL when the view must not present, and then
     * leaves the picture alone. */
    void *(*next_drawable)( void *view, struct iosdrv_metal_picture *picture );
    /* Every drawable of next_drawable goes here, with the id<MTLCommandBuffer> that draws into it,
     * before that is committed. A duration of 0 sets no minimum. */
    void (*present_drawable)( void *command_buffer, void *drawable, double minimum_duration );
};

#endif /* __WINE_IOSDRV_METAL_H */
