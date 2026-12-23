/*
 * iOS driver for Paneport: the layer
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

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <dispatch/dispatch.h>

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include "picture.h"

/* iosdrv_mutex guards everything here. This file includes no Windows header, whose names clash
 * with Apple's, so the declarations are those of iosdrv.h.
 *
 * Only the process's main thread changes a layer and commits a transaction of Core Animation: a
 * commit lays out every view of the app's window that needs it, on the thread that commits, and
 * the app's code must not run on a thread of Wine. The threads that present note what they need of
 * the layer and post apply_job to the main dispatch queue, which the host's main thread serves
 * while a display is attached. They never wait for it: a presenter skips its image until the layer
 * has what it asked for. Drawables are taken and presented on the presenting threads as before,
 * outside any transaction, and presentsWithTransaction stays off. */

int iosdrv_trylock(void);
void iosdrv_lock(void);
void iosdrv_unlock(void);
void iosdrv_compose_later(void);
void iosdrv_layer_set( void *new_layer );
int iosdrv_layer_present( const void *bits, unsigned int width, unsigned int height, unsigned int stride );
void *iosdrv_layer_get(void);
void iosdrv_layer_device_name( char *name, size_t size );
void iosdrv_layer_wait(void);
void iosdrv_layer_post(void);
unsigned int iosdrv_layer_request( unsigned int request, void *view, void *device, unsigned long pixel_format,
                                   void *colorspace, double width, double height );
int iosdrv_layer_has( unsigned int request );
void iosdrv_wait_presents(void);
int iosdrv_presents_pending(void);
int iosdrv_view_has_layer(void);
int iosdrv_view_owns_layer( const void *view );
void iosdrv_cursor_set_layer( void *layer );
int iosdrv_cursor_take(void);
void iosdrv_cursor_apply(void);
void iosdrv_overlay_set_layer( void *layer );
int iosdrv_overlay_take(void);
void iosdrv_overlay_apply(void);
CGRect iosdrv_layer_place( void *parent, const struct iosdrv_picture *picture, double x, double y,
                           double width, double height );

/* What a presenter needs of the layer. A request names it, so that the presenter can tell later
 * whether the layer has it: the newest view that the swapchains have, or the image of the windows. */
struct properties
{
    unsigned int    request;       /* 0 for none */
    unsigned int    state;         /* the layer's when the presenter asked */
    const void     *view;          /* of metal_ios.m, which is never followed, or NULL for the windows */
    id<MTLDevice>   device;        /* nil keeps the layer's, or takes the system's */
    MTLPixelFormat  pixel_format;
    CGColorSpaceRef colorspace;    /* NULL for sRGB */
    CGSize          size;          /* of the drawables */
};

static CAMetalLayer *layer;
static id<MTLCommandQueue> queue;
static id<MTLCommandBuffer> last_present;
static unsigned int last_width, last_height;  /* of the image of the windows that asked last */
static unsigned int windows_request;          /* what that image asked of the layer */
static unsigned int state;  /* grows when the layer changes */

/* The layer's properties change in one place, apply_job. The last presenter that asked wins. */
static struct properties wanted;       /* asked for, and the main thread has not come to it */
static struct properties taken;        /* the main thread is setting it, without the lock */
static CAMetalLayer *taken_layer;      /* the layer that gets it, with a reference */
static unsigned int applied_request;   /* what applied_layer has, 0 while it is not known */
static CAMetalLayer *applied_layer;    /* compared only */

static int scheduled;    /* atomic: apply_job is on the main queue, or will be when its time has come */
static BOOL committing;  /* the main thread's alone: apply_job is inside its transaction */

static const int64_t retry_nsec = 4 * NSEC_PER_MSEC;


static void release_properties( struct properties *properties )
{
    [properties->device release];
    CGColorSpaceRelease( properties->colorspace );
    memset( properties, 0, sizeof(*properties) );
}

/* Whether the presenter that asked for the properties still is the one that presents. Lock held. */
static BOOL properties_current( const struct properties *properties )
{
    if (!layer || properties->state != state) return NO;
    if (properties->view) return iosdrv_view_owns_layer( properties->view ) != 0;
    return !iosdrv_view_has_layer();
}

/* On the main thread, without the lock, inside the job's transaction. */
static void set_properties( CAMetalLayer *target, const struct properties *properties )
{
    CGColorSpaceRef colorspace = properties->colorspace ? CGColorSpaceRetain( properties->colorspace )
                                                        : CGColorSpaceCreateWithName( kCGColorSpaceSRGB );

    if (properties->device) target.device = properties->device;
    else if (!target.device)
    {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        target.device = device;
        [device release];
    }
    target.pixelFormat = properties->pixel_format;
    target.colorspace = colorspace;
    target.framebufferOnly = NO;
    if (properties->view) target.opaque = YES;
    target.drawableSize = properties->size;
    CGColorSpaceRelease( colorspace );
}

/* Notes what the layer has after the job's transaction. Lock held, on the main thread. */
static void finish_properties(void)
{
    /* not when the host took the layer back meanwhile */
    if (taken.state == state)
    {
        applied_request = taken.request;
        applied_layer = layer;
        /* the windows' image was skipped until now, and nothing else presents it again */
        if (!taken.view) iosdrv_compose_later();
    }
    [taken_layer release];
    taken_layer = nil;
    release_properties( &taken );
}


static void apply_job( void *context );

/* The job runs again in a few milliseconds. */
static void post_later(void)
{
    dispatch_after_f( dispatch_time( DISPATCH_TIME_NOW, retry_nsec ), dispatch_get_main_queue(), NULL, apply_job );
}

static void schedule_later(void)
{
    if (!__atomic_exchange_n( &scheduled, 1, __ATOMIC_SEQ_CST )) post_later();
}

/***********************************************************************
 *           iosdrv_layer_post
 *
 * Has the main thread run apply_job soon. It waits for nothing, and it posts nothing while a job
 * is on its way, so that a mouse cannot fill the queue. On any thread, which holds the lock: the
 * job then finds what the thread noted, and no signal ends the thread inside the queue's code.
 */
void iosdrv_layer_post(void)
{
    if (!__atomic_exchange_n( &scheduled, 1, __ATOMIC_SEQ_CST ))
        dispatch_async_f( dispatch_get_main_queue(), NULL, apply_job );
}

/***********************************************************************
 *           apply_job
 *
 * Brings the layers up to date with what the other threads noted, on the process's main thread: the
 * cursor's layer, that of the windows above a swapchain's, and the properties that a presenter asked
 * for. Its commit lays out the app's views, which may call the host's display functions and so the
 * display handler, or run the main queue. So the job holds no lock while it commits, never waits for
 * the lock, and comes back later when it finds itself inside its own transaction.
 *
 * The properties are set only once the GPU is done with the layer: the presenters wait for that
 * before they ask, so the job comes back later in the rare case that it is not. A request that is
 * no longer the presenter's goes away, and the presenter asks again with its next image.
 */
static void apply_job( void *context )
{
    BOOL again = NO;
    int cursor, overlay;

    if (committing || !iosdrv_trylock())
    {
        post_later();
        return;
    }
    __atomic_store_n( &scheduled, 0, __ATOMIC_SEQ_CST );

    @autoreleasepool
    {
        /* of a run that did not get the lock back */
        if (taken.request) finish_properties();

        cursor = iosdrv_cursor_take();
        overlay = iosdrv_overlay_take();
        if (wanted.request)
        {
            if (!properties_current( &wanted )) release_properties( &wanted );
            else if (iosdrv_presents_pending() ||
                     (last_present && last_present.status < MTLCommandBufferStatusCompleted)) again = YES;
            else
            {
                /* no present starts from here on until finish_properties */
                taken = wanted;
                memset( &wanted, 0, sizeof(wanted) );
                taken_layer = [layer retain];
                applied_request = 0;
            }
        }

        if (cursor || overlay || taken.request)
        {
            iosdrv_unlock();

            committing = YES;
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            if (cursor) iosdrv_cursor_apply();
            if (overlay) iosdrv_overlay_apply();
            if (taken.request) set_properties( taken_layer, &taken );
            [CATransaction commit];
            committing = NO;

            if (!iosdrv_trylock())
            {
                /* the next run notes what this one did */
                if (taken.request || again) schedule_later();
                return;
            }
            if (taken.request) finish_properties();
        }
        if (again) schedule_later();
    }
    iosdrv_unlock();
}

/***********************************************************************
 *           iosdrv_layer_request
 *
 * Asks the main thread to give the layer the properties, and returns the request, which
 * iosdrv_layer_has takes. The caller presents nothing until the layer has them, and has waited
 * until the GPU is done with the layer. It passes its last request, or 0 when what it needs
 * changed since, so that it does not ask twice for the same.
 */
unsigned int iosdrv_layer_request( unsigned int request, void *view, void *device, unsigned long pixel_format,
                                   void *colorspace, double width, double height )
{
    static unsigned int last_request;

    if (request && request == taken.request) return request;
    if (!request || request != wanted.request || wanted.state != state)
    {
        release_properties( &wanted );
        if (!++last_request) last_request = 1;
        wanted.request = last_request;
        wanted.state = state;
        wanted.view = view;
        wanted.device = [(id<MTLDevice>)device retain];
        wanted.pixel_format = (MTLPixelFormat)pixel_format;
        wanted.colorspace = CGColorSpaceRetain( (CGColorSpaceRef)colorspace );
        wanted.size = CGSizeMake( width, height );
    }
    iosdrv_layer_post();
    return wanted.request;
}

/* Whether the layer has the properties of the request, so that its presenter may present. */
int iosdrv_layer_has( unsigned int request )
{
    return request && request == applied_request && layer && layer == applied_layer;
}


/***********************************************************************
 *           iosdrv_layer_set
 *
 * Takes the layer that the host attached, or NULL. The GPU is done with the old one afterwards. On
 * the host's main thread, or at the start on the thread that loads the driver: nothing here changes
 * a layer, and the reference that the thread of a program takes is given back in a detach, on the
 * main thread.
 */
void iosdrv_layer_set( void *new_layer )
{
    CAMetalLayer *old_layer = layer;

    if (new_layer == layer) return;
    @autoreleasepool
    {
        /* the cursor and the windows above a swapchain's are sublayers of the layer that the host
         * takes back, so they leave first */
        iosdrv_cursor_set_layer( NULL );
        iosdrv_overlay_set_layer( NULL );
        /* no thread takes the old layer while the wait for the swapchain gives the lock up */
        layer = nil;
        state++;
        /* another layer has the properties of another owner */
        applied_request = 0;
        applied_layer = nil;
        iosdrv_wait_presents();
        [last_present waitUntilCompleted];
        [last_present release];
        last_present = nil;
        [old_layer release];
        layer = [(CAMetalLayer *)new_layer retain];
        iosdrv_cursor_set_layer( layer );
        iosdrv_overlay_set_layer( layer );
    }
}

/***********************************************************************
 *           iosdrv_layer_place
 *
 * Where a rectangle of the monitor lies in the coordinates of the layer's sublayers. On the main
 * thread, without the lock.
 */
CGRect iosdrv_layer_place( void *parent, const struct iosdrv_picture *picture, double x, double y,
                           double width, double height )
{
    CALayer *target = parent;
    CGSize size = target.bounds.size;
    struct iosdrv_area area = iosdrv_picture_to_layer( picture, x, y, width, height );
    /* UIKit's layers have their origin at the top left, AppKit's at the bottom left */
#if TARGET_OS_IPHONE
    BOOL y_down = !target.geometryFlipped;
#else
    BOOL y_down = target.geometryFlipped;
#endif

    if (!y_down) area.y = 1 - area.y - area.height;
    return CGRectMake( area.x * size.width, area.y * size.height, area.width * size.width,
                       area.height * size.height );
}

/* Waits until the GPU is done with the last image of the windows. */
void iosdrv_layer_wait(void)
{
    [last_present waitUntilCompleted];
}

void *iosdrv_layer_get(void)
{
    return layer;
}

void iosdrv_layer_device_name( char *name, size_t size )
{
    @autoreleasepool
    {
        /* the main thread may be setting the layer's device */
        id<MTLDevice> device = (!taken.request && layer.device) ? [layer.device retain]
                                                                : MTLCreateSystemDefaultDevice();

        snprintf( name, size, "%s", device ? device.name.UTF8String : "Metal" );
        [device release];
    }
}


/***********************************************************************
 *           iosdrv_layer_present
 *
 * Presents an image of 32-bit BGRA pixels, which the layer scales to its own size. The driver has
 * every property set that it relies on, because the layer may have had another owner before: the
 * device, the format, the sRGB color space and the size. The main thread sets them, so an image
 * that finds others is skipped, and one thread composes the windows again once the layer has them.
 * Returns 0 when the layer gave no drawable.
 */
int iosdrv_layer_present( const void *bits, unsigned int width, unsigned int height, unsigned int stride )
{
    @autoreleasepool
    {
        id<MTLCommandBuffer> commands;
        id<MTLBlitCommandEncoder> blit;
        id<CAMetalDrawable> drawable;
        id<MTLBuffer> buffer;

        if (width != last_width || height != last_height) windows_request = 0;
        last_width = width;
        last_height = height;

        if (!iosdrv_layer_has( windows_request ))
        {
            /* the GPU is done with the drawables of the old size before the layer gets another */
            [last_present waitUntilCompleted];
            windows_request = iosdrv_layer_request( windows_request, NULL, nil, MTLPixelFormatBGRA8Unorm,
                                                    NULL, width, height );
            return 1;
        }

        if (queue.device != layer.device)
        {
            [queue release];
            queue = [layer.device newCommandQueue];
        }
        if (!(drawable = [layer nextDrawable])) return 0;
        buffer = [layer.device newBufferWithBytes:bits length:(NSUInteger)stride * height
                                          options:MTLResourceStorageModeShared];
        if (!buffer) return 0;

        commands = [queue commandBuffer];
        if (!(blit = [commands blitCommandEncoder]))
        {
            [buffer release];
            return 0;
        }
        [blit copyFromBuffer:buffer
                sourceOffset:0
           sourceBytesPerRow:stride
         sourceBytesPerImage:(NSUInteger)stride * height
                  sourceSize:MTLSizeMake( width, height, 1 )
                   toTexture:drawable.texture
            destinationSlice:0
            destinationLevel:0
           destinationOrigin:MTLOriginMake( 0, 0, 0 )];
        [blit endEncoding];
        [commands presentDrawable:drawable];
        [commands commit];

        [last_present release];
        last_present = [commands retain];
        [buffer release];
        return 1;
    }
}
