/*
 * iOS driver for Paneport: the layer for swapchains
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

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <objc/runtime.h>

#include "iosdrv_metal.h"

/* iosdrv_mutex guards everything here. This file includes no Windows header, whose names clash
 * with Apple's, so the declarations are those of iosdrv.h. */

void iosdrv_lock(void);
void iosdrv_unlock(void);
void iosdrv_block_signals( sigset_t *old_set );
void iosdrv_report_present(void);
int iosdrv_wait( pthread_cond_t *cond, const struct timespec *deadline );
void iosdrv_compose(void);
void *iosdrv_layer_get(void);
unsigned int iosdrv_layer_state(void);
unsigned int iosdrv_layer_changed(void);
void iosdrv_layer_wait(void);
int iosdrv_window_visible( void *hwnd );
void *iosdrv_toplevel_window( void *hwnd );
int iosdrv_view_has_layer(void);
void iosdrv_wait_presents(void);

/* A swapchain's claim on the layer. It exists only once everything that it needs does, and lasts
 * until release_view. The newest view whose top-level window is visible has the layer, so that a
 * second swapchain takes it and gives it back. The driver presents no window while one has it. */
struct view
{
    struct view   *older;
    void          *hwnd;          /* its top-level window */
    id<MTLDevice>  device;
    MTLPixelFormat pixel_format;
    CGSize         size;
    CGColorSpaceRef colorspace;   /* NULL for sRGB */
    unsigned int   state;         /* the layer's when the view last set its properties */
};

static struct view *views;        /* the newest first */

/* The drawables that a swapchain has and whose command buffers are not complete yet. A thread can
 * end while it has one. The wait for them therefore has an end, after which the counter starts
 * anew in another generation, and the old drawables no longer count. */
static unsigned int pending_presents, generation;
static pthread_cond_t presents_done = PTHREAD_COND_INITIALIZER;
static const char generation_key;

static const unsigned int wait_seconds = 2;


static struct view *layer_owner(void)
{
    struct view *view;

    for (view = views; view; view = view->older) if (iosdrv_window_visible( view->hwnd )) return view;
    return NULL;
}

int iosdrv_view_has_layer(void)
{
    return layer_owner() != NULL;
}


static void finish_present( unsigned int present_generation )
{
    if (present_generation != generation || !pending_presents) return;
    if (!--pending_presents) pthread_cond_broadcast( &presents_done );
}

/***********************************************************************
 *           iosdrv_wait_presents
 *
 * Waits until the GPU is done with every drawable that a swapchain has. Gives the lock up while it
 * waits, so the caller reads the state afterwards. The host's main thread calls it in a detach.
 */
void iosdrv_wait_presents(void)
{
    struct timespec deadline;

    clock_gettime( CLOCK_REALTIME, &deadline );
    deadline.tv_sec += wait_seconds;
    while (pending_presents)
    {
        if (iosdrv_wait( &presents_done, &deadline ) != ETIMEDOUT) continue;
        pending_presents = 0;
        generation++;
    }
}


static void *create_view( void *hwnd )
{
    struct view *view;

    if (!(hwnd = iosdrv_toplevel_window( hwnd ))) return NULL;
    if (!(view = calloc( 1, sizeof(*view) ))) return NULL;
    view->hwnd = hwnd;
    view->pixel_format = MTLPixelFormatBGRA8Unorm;

    iosdrv_lock();
    view->state = iosdrv_layer_state() - 1;  /* sets the properties first */
    view->older = views;
    views = view;
    iosdrv_unlock();
    return view;
}

static void release_view( void *handle )
{
    struct view *view = handle, **link;

    iosdrv_lock();
    for (link = &views; *link; link = &(*link)->older)
    {
        if (*link != view) continue;
        *link = view->older;
        break;
    }
    iosdrv_compose();  /* the windows again, unless another view has the layer */
    iosdrv_unlock();

    [view->device release];
    CGColorSpaceRelease( view->colorspace );
    free( view );
}

static void set_properties( void *handle, void *device, unsigned long pixel_format, double width, double height )
{
    struct view *view = handle;
    id<MTLDevice> old;

    iosdrv_lock();
    old = view->device;
    view->device = [(id<MTLDevice>)device retain];
    view->pixel_format = (MTLPixelFormat)pixel_format;
    view->size = CGSizeMake( width, height );
    view->state = iosdrv_layer_state() - 1;
    iosdrv_unlock();
    [old release];
}

static void set_colorspace( void *handle, void *colorspace )
{
    struct view *view = handle;
    CGColorSpaceRef old;

    iosdrv_lock();
    old = view->colorspace;
    view->colorspace = CGColorSpaceRetain( (CGColorSpaceRef)colorspace );
    view->state = iosdrv_layer_state() - 1;
    iosdrv_unlock();
    CGColorSpaceRelease( old );
}


/* Sets the layer's properties for the view. Lock held, and the GPU is done with the layer. */
static void set_layer_properties( CAMetalLayer *layer, struct view *view )
{
    CGColorSpaceRef colorspace = view->colorspace ? CGColorSpaceRetain( view->colorspace )
                                                  : CGColorSpaceCreateWithName( kCGColorSpaceSRGB );

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.device = view->device;
    layer.pixelFormat = view->pixel_format;
    layer.colorspace = colorspace;
    layer.framebufferOnly = NO;
    layer.opaque = YES;
    layer.drawableSize = view->size;
    [CATransaction commit];
    CGColorSpaceRelease( colorspace );
    view->state = iosdrv_layer_changed();
}

/***********************************************************************
 *           next_drawable
 *
 * The layer is retained under the lock and stays until its drawable exists, and the drawable keeps
 * what it needs of it. The lock is not held while the layer makes the thread wait for a drawable.
 */
static void *next_drawable( void *handle )
{
    struct view *view = handle;
    id<CAMetalDrawable> drawable = nil;
    CAMetalLayer *layer;
    unsigned int present_generation;
    sigset_t old_set;

    /* no thread ends inside QuartzCore, which the host's main thread uses too */
    iosdrv_block_signals( &old_set );
    iosdrv_lock();
    layer = iosdrv_layer_get();
    /* the wait gives the lock up, and another thread of the view may get a drawable meanwhile */
    while (layer && view->device && layer_owner() == view && view->state != iosdrv_layer_state())
    {
        if (pending_presents)
        {
            iosdrv_wait_presents();
            layer = iosdrv_layer_get();
            continue;
        }
        iosdrv_layer_wait();
        set_layer_properties( layer, view );
    }
    if (!layer || !view->device || layer_owner() != view || view->state != iosdrv_layer_state()) layer = nil;
    [layer retain];
    if (layer) pending_presents++;
    present_generation = generation;
    iosdrv_unlock();

    if (layer)
    {
        if ((drawable = [layer nextDrawable]))
        {
            /* a Wine thread may have no autorelease pool, so nothing here is autoreleased */
            NSNumber *number = [[NSNumber alloc] initWithUnsignedInt:present_generation];

            objc_setAssociatedObject( drawable, &generation_key, number, OBJC_ASSOCIATION_RETAIN_NONATOMIC );
            [number release];
        }
        else
        {
            iosdrv_lock();
            finish_present( present_generation );
            iosdrv_unlock();
        }
        [layer release];
    }
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );

    /* nothing else paces a program whose images go nowhere */
    if (!layer) usleep( 16000 );
    return drawable;
}

static void present_drawable( void *command_buffer, void *handle, double minimum_duration )
{
    id<MTLCommandBuffer> commands = command_buffer;
    id<CAMetalDrawable> drawable = handle;
    unsigned int present_generation = [objc_getAssociatedObject( drawable, &generation_key ) unsignedIntValue];
    sigset_t old_set;

    /* no thread ends inside Metal or QuartzCore, as in next_drawable */
    iosdrv_block_signals( &old_set );
    [commands addCompletedHandler:^(id<MTLCommandBuffer> completed)
    {
        iosdrv_lock();
        finish_present( present_generation );
        iosdrv_unlock();
    }];
    if (minimum_duration > 0.0) [commands presentDrawable:drawable afterMinimumDuration:minimum_duration];
    else [commands presentDrawable:drawable];
    /* the swapchain's presents only: the images that the driver composes of windows are no frames */
    iosdrv_report_present();
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );
}


__attribute__((visibility("default"))) const struct iosdrv_metal_functions iosdrv_metal_functions =
{
    IOSDRV_METAL_VERSION,
    create_view,
    release_view,
    set_properties,
    set_colorspace,
    next_drawable,
    present_drawable,
};
