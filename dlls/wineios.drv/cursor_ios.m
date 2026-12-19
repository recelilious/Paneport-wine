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

#include <pthread.h>

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>

/* The cursor is a CALayer in the layer that the host attached, above the game's image, so that it
 * does not depend on the game's frame rate and no present of a swapchain touches it. The program
 * never learns of it. Like layer_ios.m, this file includes no Windows header, and iosdrv_mutex
 * guards everything here except the creation of an image and what is the main thread's alone. It
 * uses neither UIKit nor AppKit.
 *
 * The threads of a program only note what the cursor shall look like. The layers change on the
 * process's main thread alone, in the job of layer_ios.m: a transaction that a thread of Wine
 * commits lays out the views of the app on that thread, and so runs the app's code there. */

void *iosdrv_cursor_image_create( const void *bgra, unsigned int width, unsigned int height );
void iosdrv_cursor_image_release( void *image );
void iosdrv_cursor_set_image( void *image, int hot_x, int hot_y, unsigned int width, unsigned int height );
void iosdrv_cursor_move( int x, int y );
void iosdrv_cursor_reveal(void);
void iosdrv_cursor_refresh(void);
void iosdrv_cursor_set_mode( unsigned int width, unsigned int height );
void iosdrv_cursor_set_layer( void *layer );
int iosdrv_cursor_take(void);
void iosdrv_cursor_apply(void);
void iosdrv_layer_post(void);

static CALayer *parent;        /* the layer that the host attached, or nil; the host keeps it */
static CGImageRef image;       /* nil hides the cursor */
static int hot_x, hot_y;       /* in the image's pixels */
static unsigned int image_width, image_height;
static int pos_x, pos_y;       /* the cursor's place on the mode's pixels, where the server has it */
static unsigned int mode_width, mode_height;
static BOOL revealed;          /* a game that is played with a gamepad or keys shows no cursor */
static BOOL shown;             /* cursor_layer is not hidden, once the main thread did what it took */
static BOOL dirty;             /* the main thread has not taken the newest of the above yet */
static BOOL new_picture;       /* more than the place changed since it last took them */

/* The main thread's alone, without the lock. */
static CALayer *cursor_layer;  /* made when the cursor first shows */
static CALayer *cursor_parent; /* the layer that cursor_layer is in, with a reference, or nil */
static CGSize shown_size;      /* the size of the parent that the layer's bounds were made for */

/* What iosdrv_cursor_take copied for iosdrv_cursor_apply, with references. */
static struct
{
    CALayer     *parent;
    CGImageRef   image;
    int          hot_x, hot_y;
    unsigned int image_width, image_height;
    int          pos_x, pos_y;
    unsigned int mode_width, mode_height;
    BOOL         show;
    BOOL         new_picture;
} taken;


/* Has the main thread put the layer where the cursor is. A cursor that stays hidden asks for
 * nothing: a game that turns its view with the mouse moves a hidden cursor all the time. picture
 * says that more than the place changed. Lock held, on any thread. */
static void update_layer( BOOL picture )
{
    BOOL show = image && revealed;

    if (!parent || (!show && !shown)) return;
    if (picture) new_picture = YES;
    dirty = YES;
    iosdrv_layer_post();
}


/* Takes the cursor out of the layer that it is in. On the main thread, inside the transaction that
 * the thread has: none is committed here, since the display handler calls this with the lock held,
 * and a commit would lay out the app's views there. */
static void leave_parent(void)
{
    BOOL disabled;

    if (!cursor_parent) return;
    disabled = [CATransaction disableActions];
    [CATransaction setDisableActions:YES];
    [cursor_layer removeFromSuperlayer];
    [CATransaction setDisableActions:disabled];
    [cursor_parent release];
    cursor_parent = nil;
}


/***********************************************************************
 *           iosdrv_cursor_set_layer
 *
 * Takes the layer that the host attached, or nil: iosdrv_layer_set calls it with nil before it gives
 * the layer up, and with the new layer once it has it. It runs on the host's main thread inside the
 * display handler, and at the start on the thread of Wine that loads the driver, when the host has
 * attached its layer before. So it changes no layer but one: the host has the layer back when a
 * detach returns, so the cursor leaves it here, on the main thread. The driver has no reference to
 * the layer in parent, which the host keeps until then.
 */
void iosdrv_cursor_set_layer( void *new_layer )
{
    if (new_layer == parent) return;

    parent = new_layer;
    if (parent) update_layer( YES );
    else if (pthread_main_np()) leave_parent();
    else
    {
        /* a host of a test whose main thread is not the process's: the job takes the cursor out */
        dirty = YES;
        iosdrv_layer_post();
    }
}


/***********************************************************************
 *           iosdrv_cursor_take
 *
 * Copies what the cursor shall look like for iosdrv_cursor_apply, which follows without the lock.
 * Returns 0 when nothing changed. Lock held, on the main thread.
 */
int iosdrv_cursor_take(void)
{
    if (!dirty) return 0;
    dirty = NO;

    taken.parent = [parent retain];
    taken.image = CGImageRetain( image );
    taken.hot_x = hot_x;
    taken.hot_y = hot_y;
    taken.image_width = image_width;
    taken.image_height = image_height;
    taken.pos_x = pos_x;
    taken.pos_y = pos_y;
    taken.mode_width = mode_width;
    taken.mode_height = mode_height;
    taken.show = parent && image && revealed;
    taken.new_picture = new_picture || !shown;
    new_picture = NO;
    /* a change that comes from now on finds the cursor as this one leaves it */
    if (parent) shown = taken.show;
    return 1;
}


/***********************************************************************
 *           iosdrv_cursor_apply
 *
 * Puts the layer where the cursor is. On the main thread, without the lock, inside the job's
 * transaction, which has the implicit animations off that a change of a layer's position or
 * contents would get.
 */
void iosdrv_cursor_apply(void)
{
    if (cursor_parent != taken.parent) leave_parent();

    if (taken.show)
    {
        CGSize size = taken.parent.bounds.size;
        /* the layer shows the mode's pixels scaled to its own size, and so does the cursor */
        CGFloat scale_x = (taken.mode_width && size.width > 0) ? size.width / taken.mode_width : 1;
        CGFloat scale_y = (taken.mode_height && size.height > 0) ? size.height / taken.mode_height : 1;
        CGFloat width = taken.image_width * scale_x, height = taken.image_height * scale_y;
        CGFloat left = (taken.pos_x - taken.hot_x) * scale_x, top = (taken.pos_y - taken.hot_y) * scale_y;
        /* UIKit's layers have their origin at the top left, AppKit's at the bottom left */
#if TARGET_OS_IPHONE
        BOOL y_down = !taken.parent.geometryFlipped;
#else
        BOOL y_down = taken.parent.geometryFlipped;
#endif

        if (!cursor_layer)
        {
            cursor_layer = [[CALayer alloc] init];
            cursor_layer.anchorPoint = CGPointMake( 0, 0 );
            cursor_layer.contentsGravity = kCAGravityResize;
            cursor_layer.opaque = NO;
            cursor_layer.zPosition = 1000000;
            cursor_layer.hidden = YES;
        }
        if (!cursor_parent)
        {
            [taken.parent addSublayer:cursor_layer];
            cursor_parent = [taken.parent retain];
            taken.new_picture = YES;
        }
        if (taken.new_picture || !CGSizeEqualToSize( size, shown_size ))
        {
            cursor_layer.contents = (id)taken.image;
            cursor_layer.contentsScale = taken.parent.contentsScale;
            cursor_layer.bounds = CGRectMake( 0, 0, width, height );
            cursor_layer.hidden = NO;
            shown_size = size;
        }
        cursor_layer.position = CGPointMake( left, y_down ? top : size.height - top - height );
    }
    else cursor_layer.hidden = YES;

    [taken.parent release];
    taken.parent = nil;
    CGImageRelease( taken.image );
    taken.image = NULL;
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


/* Has the main thread bring the layer up to date with what the functions above noted */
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
