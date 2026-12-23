/*
 * iOS driver for Paneport: the windows above a swapchain's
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

#include "picture.h"

/* While a swapchain has the layer, a message box or a menu above its window is one image in a CALayer
 * between the picture and the cursor. Without it the player would see a game that stands still and
 * takes no input. It adds nothing to a frame of the game, and is made anew only when one of those
 * windows changes, which holds the lock that the game's next drawable needs too. Like cursor_ios.m, this file includes no Windows header, iosdrv_mutex guards
 * what is not the main thread's, and only the main thread's job of layer_ios.m changes the layers. */

void iosdrv_overlay_set( void *new_image, const struct iosdrv_rect *new_rect );
void iosdrv_overlay_set_picture( const struct iosdrv_picture *mapping );
void iosdrv_overlay_set_layer( void *layer );
int iosdrv_overlay_take(void);
void iosdrv_overlay_apply(void);
void iosdrv_layer_post(void);
CGRect iosdrv_layer_place( void *parent, const struct iosdrv_picture *picture, double x, double y,
                           double width, double height );

static CALayer *parent;            /* the layer that the host attached, or nil; the host keeps it */
static CGImageRef image;           /* NULL for no window */
static struct iosdrv_rect rect;    /* where the image lies on the monitor */
static struct iosdrv_picture picture;
static BOOL dirty;                 /* the main thread has not taken the newest of the above yet */

/* The main thread's alone, without the lock. */
static CALayer *overlay_layer;     /* made when a window first shows */
static CALayer *overlay_parent;    /* the layer that overlay_layer is in, with a reference, or nil */

/* What iosdrv_overlay_take copied for iosdrv_overlay_apply, with references. */
static struct
{
    CALayer              *parent;
    CGImageRef            image;
    struct iosdrv_rect    rect;
    struct iosdrv_picture picture;
} taken;


/***********************************************************************
 *           iosdrv_overlay_set
 *
 * Shows the image, whose reference it takes, at a place on the monitor, or nothing with NULL. Lock
 * held, on any thread.
 */
void iosdrv_overlay_set( void *new_image, const struct iosdrv_rect *new_rect )
{
    if (!image && !new_image) return;
    CGImageRelease( image );
    image = new_image;
    if (image) rect = *new_rect;
    dirty = YES;
    if (parent) iosdrv_layer_post();
}

/* What the layer shows of the monitor changed, and with it the image's place. Lock held, on any thread. */
void iosdrv_overlay_set_picture( const struct iosdrv_picture *mapping )
{
    picture = *mapping;
    if (!image) return;
    dirty = YES;
    if (parent) iosdrv_layer_post();
}


/* On the main thread, without a transaction of its own, as leave_parent of cursor_ios.m. */
static void leave_parent(void)
{
    BOOL disabled;

    if (!overlay_parent) return;
    disabled = [CATransaction disableActions];
    [CATransaction setDisableActions:YES];
    [overlay_layer removeFromSuperlayer];
    [CATransaction setDisableActions:disabled];
    [overlay_parent release];
    overlay_parent = nil;
}

/* The layer that the host attached, or nil, by the rules of iosdrv_cursor_set_layer. */
void iosdrv_overlay_set_layer( void *new_layer )
{
    if (new_layer == parent) return;

    parent = new_layer;
    dirty = YES;
    if (!parent && pthread_main_np()) leave_parent();
    else iosdrv_layer_post();
}


/* Copies what shall show for iosdrv_overlay_apply. Returns 0 when nothing changed. Lock held, on
 * the main thread. */
int iosdrv_overlay_take(void)
{
    if (!dirty) return 0;
    dirty = NO;
    taken.parent = [parent retain];
    taken.image = CGImageRetain( image );
    taken.rect = rect;
    taken.picture = picture;
    return 1;
}


/* On the main thread, without the lock, inside the job's transaction. */
void iosdrv_overlay_apply(void)
{
    if (overlay_parent != taken.parent || !taken.image) leave_parent();

    if (taken.parent && taken.image)
    {
        if (!overlay_layer)
        {
            overlay_layer = [[CALayer alloc] init];
            overlay_layer.anchorPoint = CGPointMake( 0, 0 );
            overlay_layer.contentsGravity = kCAGravityResize;
            overlay_layer.opaque = NO;
            overlay_layer.zPosition = 999999;  /* below the cursor */
        }
        overlay_layer.contents = (id)taken.image;
        overlay_layer.contentsScale = taken.parent.contentsScale;
        overlay_layer.frame = iosdrv_layer_place( taken.parent, &taken.picture, taken.rect.left, taken.rect.top,
                                                  taken.rect.right - taken.rect.left,
                                                  taken.rect.bottom - taken.rect.top );
        if (!overlay_parent)
        {
            [taken.parent addSublayer:overlay_layer];
            overlay_parent = [taken.parent retain];
        }
    }
    else overlay_layer.contents = nil;

    [taken.parent release];
    taken.parent = nil;
    CGImageRelease( taken.image );
    taken.image = NULL;
}
