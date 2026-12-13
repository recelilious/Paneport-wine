/*
 * iOS driver for Paneport: the cursor's layer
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

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>

/* The cursor is a CALayer in the layer that the host attached, above the game's image, so that it
 * does not depend on the game's frame rate and no present of a swapchain touches it. The program
 * never learns of it. Like layer_ios.m, this file includes no Windows header, and iosdrv_mutex
 * guards everything here except the creation of an image. It uses neither UIKit nor AppKit. */

void *iosdrv_cursor_image_create( const void *bgra, unsigned int width, unsigned int height );
void iosdrv_cursor_image_release( void *image );
void iosdrv_cursor_set_image( void *image, int hot_x, int hot_y, unsigned int width, unsigned int height );
void iosdrv_cursor_move( int x, int y );
void iosdrv_cursor_reveal(void);
void iosdrv_cursor_refresh(void);
void iosdrv_cursor_set_mode( unsigned int width, unsigned int height );
void iosdrv_cursor_set_layer( void *layer );

static CALayer *cursor_layer;  /* made with the first layer */
static CALayer *parent;        /* the layer that the host attached, or nil */
static CGImageRef image;       /* nil hides the cursor */
static int hot_x, hot_y;       /* in the image's pixels */
static unsigned int image_width, image_height;
static int pos_x, pos_y;       /* the cursor's place on the mode's pixels, where the server has it */
static unsigned int mode_width, mode_height;
static BOOL revealed;          /* a game that is played with a gamepad or keys shows no cursor */
static BOOL shown;             /* cursor_layer is not hidden */
static CGSize shown_size;      /* the size of parent that the layer's bounds were made for */


/* Puts the layer where the cursor is, without the implicit animations that a change of a layer's
 * position or contents would get. The transaction is explicit, so that it takes effect at once on
 * a thread that has no run loop. A cursor that stays hidden takes none: a game that turns its view
 * with the mouse moves a hidden cursor all the time. new_picture says that more than the place
 * changed. Lock held. */
static void update_layer( BOOL new_picture )
{
    BOOL show = image && revealed;

    if (!parent || !cursor_layer || (!show && !shown)) return;

    @autoreleasepool
    {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (show)
        {
            CGSize size = parent.bounds.size;
            /* the layer shows the mode's pixels scaled to its own size, and so does the cursor */
            CGFloat scale_x = (mode_width && size.width > 0) ? size.width / mode_width : 1;
            CGFloat scale_y = (mode_height && size.height > 0) ? size.height / mode_height : 1;
            CGFloat width = image_width * scale_x, height = image_height * scale_y;
            CGFloat left = (pos_x - hot_x) * scale_x, top = (pos_y - hot_y) * scale_y;
            /* UIKit's layers have their origin at the top left, AppKit's at the bottom left */
#if TARGET_OS_IPHONE
            BOOL y_down = !parent.geometryFlipped;
#else
            BOOL y_down = parent.geometryFlipped;
#endif

            if (new_picture || !shown || !CGSizeEqualToSize( size, shown_size ))
            {
                cursor_layer.contents = (id)image;
                cursor_layer.contentsScale = parent.contentsScale;
                cursor_layer.bounds = CGRectMake( 0, 0, width, height );
                cursor_layer.hidden = NO;
                shown_size = size;
            }
            cursor_layer.position = CGPointMake( left, y_down ? top : size.height - top - height );
        }
        else cursor_layer.hidden = YES;
        [CATransaction commit];
    }
    shown = show;
}


/***********************************************************************
 *           iosdrv_cursor_set_layer
 *
 * Takes the layer that the host attached, or nil: iosdrv_layer_set calls it with nil before it gives
 * the layer up, and with the new layer once it has it. It runs on the host's main thread inside the
 * display handler, and at the start on the thread of Wine that loads the driver, when the host has
 * attached its layer before. So it only changes layers, in explicit transactions, calls nothing of
 * UIKit and waits for no thread of a program.
 */
void iosdrv_cursor_set_layer( void *new_layer )
{
    if (new_layer == parent) return;

    @autoreleasepool
    {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [cursor_layer removeFromSuperlayer];
        [parent release];
        parent = [(CALayer *)new_layer retain];
        if (parent)
        {
            if (!cursor_layer)
            {
                cursor_layer = [[CALayer alloc] init];
                cursor_layer.anchorPoint = CGPointMake( 0, 0 );
                cursor_layer.contentsGravity = kCAGravityResize;
                cursor_layer.opaque = NO;
                cursor_layer.zPosition = 1000000;
                cursor_layer.hidden = YES;
            }
            [parent addSublayer:cursor_layer];
        }
        [CATransaction commit];
    }
    update_layer( YES );
}


/***********************************************************************
 *           iosdrv_cursor_image_create
 *
 * Makes an image of premultiplied BGRA pixels, from the top row down. It touches no state, so
 * it needs no lock.
 */
void *iosdrv_cursor_image_create( const void *bgra, unsigned int width, unsigned int height )
{
    CGImageRef ret = NULL;

    @autoreleasepool
    {
        CGColorSpaceRef colorspace = CGColorSpaceCreateWithName( kCGColorSpaceSRGB );
        CFDataRef data = CFDataCreate( NULL, bgra, (CFIndex)width * height * 4 );
        CGDataProviderRef provider = data ? CGDataProviderCreateWithCFData( data ) : NULL;

        if (colorspace && provider)
            ret = CGImageCreate( width, height, 8, 32, (size_t)width * 4, colorspace,
                                 kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little,
                                 provider, NULL, false, kCGRenderingIntentDefault );
        CGDataProviderRelease( provider );
        if (data) CFRelease( data );
        CGColorSpaceRelease( colorspace );
    }
    return ret;
}

void iosdrv_cursor_image_release( void *old_image )
{
    CGImageRelease( old_image );
}


/***********************************************************************
 *           iosdrv_cursor_set_image
 *
 * Shows the image with its hot spot, or hides the cursor with none. The layer keeps a reference
 * of its own.
 */
void iosdrv_cursor_set_image( void *new_image, int new_hot_x, int new_hot_y, unsigned int width, unsigned int height )
{
    CGImageRef old_image = image;

    image = CGImageRetain( new_image );
    CGImageRelease( old_image );
    hot_x = new_hot_x;
    hot_y = new_hot_y;
    image_width = width;
    image_height = height;
    update_layer( YES );
}


/* Moves the cursor to a place on the mode's pixels */
void iosdrv_cursor_move( int x, int y )
{
    pos_x = x;
    pos_y = y;
    update_layer( NO );
}


/* The user moved the mouse, so the cursor shows from now on. The move that follows puts it in place. */
void iosdrv_cursor_reveal(void)
{
    revealed = YES;
}


/* Brings the layer up to date with what the functions above noted */
void iosdrv_cursor_refresh(void)
{
    update_layer( NO );
}


/* The mode's size changed, and with it the scale from its pixels to the layer's */
void iosdrv_cursor_set_mode( unsigned int width, unsigned int height )
{
    mode_width = width;
    mode_height = height;
    update_layer( YES );
}
