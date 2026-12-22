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
#include "wine/unix_process.h"

/* iosdrv_mutex guards everything here. This file includes no Windows header, whose names clash
 * with Apple's, so the declarations are those of iosdrv.h. */

void iosdrv_lock(void);
void iosdrv_unlock(void);
void iosdrv_block_signals( sigset_t *old_set );
void iosdrv_wait_for_present(void);
void iosdrv_report_present(void);
int iosdrv_wait( pthread_cond_t *cond, const struct timespec *deadline );
struct iosdrv_process *iosdrv_get_process(void);
int iosdrv_process_ended( const struct iosdrv_process *process );
void iosdrv_compose(void);
void *iosdrv_layer_get(void);
void iosdrv_layer_wait(void);
unsigned int iosdrv_layer_request( unsigned int request, void *view, void *device, unsigned long pixel_format,
                                   void *colorspace, double width, double height );
int iosdrv_layer_has( unsigned int request );
int iosdrv_window_visible( void *hwnd );
void *iosdrv_toplevel_window( void *hwnd );
int iosdrv_view_has_layer(void);
int iosdrv_view_owns_layer( const void *view );
void iosdrv_wait_presents(void);
int iosdrv_presents_pending(void);
void iosdrv_free_views( struct iosdrv_process *process );

/* A swapchain's claim on the layer. It exists only once everything that it needs does, and lasts
 * until release_view or the end of its process. The newest view whose top-level window is visible
 * has the layer, so that a second swapchain takes it and gives it back. The driver presents no
 * window while one has it. */
struct view
{
    struct view   *older;
    struct iosdrv_process *process;  /* the swapchain's, which need not be the window's */
    void          *hwnd;          /* its top-level window */
    id<MTLDevice>  device;
    MTLPixelFormat pixel_format;
    CGSize         size;
    CGColorSpaceRef colorspace;   /* NULL for sRGB */
    unsigned int   request;       /* what it last asked of the layer, 0 when its properties changed since */
};

static struct view *views;        /* the newest first */

/* The drawables that a swapchain has and whose command buffers are not complete yet. A thread can
 * end while it has one, which nobody presents then. The end of its process takes it off the list,
 * and the wait for the list has an end, for a thread that ended alone. So the drawable and the
 * handler of its command buffer know it by its number, and one that is gone no longer counts. */
struct present
{
    struct present *next;
    struct iosdrv_process *process;
    unsigned int    number;
    id<MTLCommandBuffer> commands;  /* the one that presents it, or nil until a thread has asked for that */
};

static struct present *pending_presents;
static pthread_cond_t presents_done = PTHREAD_COND_INITIALIZER;
static const char number_key;

static const unsigned int wait_seconds = 2;


static struct view *layer_owner(void)
{
    struct view *view;

    for (view = views; view; view = view->older)
        if (!iosdrv_process_ended( view->process ) && iosdrv_window_visible( view->hwnd )) return view;
    return NULL;
}

int iosdrv_view_has_layer(void)
{
    return layer_owner() != NULL;
}

/* The view may be gone, so it is only compared. */
int iosdrv_view_owns_layer( const void *view )
{
    return view && layer_owner() == view;
}


/* returns the number of the new present, or 0 without memory */
static unsigned int start_present( struct iosdrv_process *process )
{
    static unsigned int last_number;
    struct present *present;

    if (!(present = malloc( sizeof(*present) ))) return 0;
    if (!++last_number) last_number = 1;
    present->process = process;
    present->number = last_number;
    present->commands = nil;
    present->next = pending_presents;
    pending_presents = present;
    return last_number;
}

static void finish_present( unsigned int number )
{
    struct present *present, **link;

    for (link = &pending_presents; (present = *link); link = &present->next)
    {
        if (present->number != number) continue;
        *link = present->next;
        [present->commands release];
        free( present );
        if (!pending_presents) pthread_cond_broadcast( &presents_done );
        break;
    }
}

/* Gives up the drawables that the threads of an ended process left, or all without a process. A
 * command buffer that a thread has committed completes without the thread, and stays. */
static void forget_presents( const struct iosdrv_process *process )
{
    struct present *present, **link = &pending_presents;

    while ((present = *link))
    {
        if (process && (present->process != process || present->commands.status >= MTLCommandBufferStatusCommitted))
        {
            link = &present->next;
            continue;
        }
        *link = present->next;
        [present->commands release];
        free( present );
    }
    if (!pending_presents) pthread_cond_broadcast( &presents_done );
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
        if (iosdrv_wait( &presents_done, &deadline ) == ETIMEDOUT) forget_presents( NULL );
}

/* For the main thread, which sets the layer's properties only while no swapchain has a drawable. */
int iosdrv_presents_pending(void)
{
    return pending_presents != NULL;
}


static void *create_view( void *hwnd )
{
    struct iosdrv_process *process = iosdrv_get_process();
    struct view *view;

    if (!process || !(hwnd = iosdrv_toplevel_window( hwnd ))) return NULL;
    if (!(view = calloc( 1, sizeof(*view) ))) return NULL;
    view->process = process;
    view->hwnd = hwnd;
    view->pixel_format = MTLPixelFormatBGRA8Unorm;

    iosdrv_lock();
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

/* Frees the views that a process left, once its last thread has left, and gives up its drawables, so
 * that the next image of another process does not wait for them. Lock held, on a thread that has no
 * autorelease pool. */
void iosdrv_free_views( struct iosdrv_process *process )
{
    struct view *view, **link = &views;

    @autoreleasepool
    {
        forget_presents( process );
        while ((view = *link))
        {
            if (view->process != process)
            {
                link = &view->older;
                continue;
            }
            *link = view->older;
            [view->device release];
            CGColorSpaceRelease( view->colorspace );
            free( view );
        }
    }
}

static void set_properties( void *handle, void *device, unsigned long pixel_format, double width, double height )
{
    struct view *view = handle;
    id<MTLDevice> old;

    iosdrv_lock();
    old = view->device;
    /* a program may set at every frame what the view has: only a change makes the view ask again,
     * which costs it an image */
    if (old != (id<MTLDevice>)device || view->pixel_format != (MTLPixelFormat)pixel_format ||
        view->size.width != width || view->size.height != height)
        view->request = 0;
    view->device = [(id<MTLDevice>)device retain];
    view->pixel_format = (MTLPixelFormat)pixel_format;
    view->size = CGSizeMake( width, height );
    iosdrv_unlock();
    [old release];
}

static void set_colorspace( void *handle, void *colorspace )
{
    struct view *view = handle;
    CGColorSpaceRef old;

    iosdrv_lock();
    old = view->colorspace;
    /* as in set_properties: an equal color space is no change */
    if (old != (CGColorSpaceRef)colorspace && (!old || !colorspace || !CFEqual( old, colorspace )))
        view->request = 0;
    view->colorspace = CGColorSpaceRetain( (CGColorSpaceRef)colorspace );
    iosdrv_unlock();
    CGColorSpaceRelease( old );
}


/***********************************************************************
 *           next_drawable
 *
 * The layer is retained under the lock and stays until its drawable exists, and the drawable keeps
 * what it needs of it. The lock is not held while the layer makes the thread wait for a drawable,
 * but it counts as held, so that a thread whose process ends still gives the layer back.
 *
 * Only the main thread sets the layer's properties (layer_ios.m). A view whose properties the
 * layer does not have waits here until the GPU is done with the layer, as the main thread never
 * waits, asks for them and gets no drawable until the layer has them.
 *
 * Under a frame rate cap the thread waits for its turn before it has a drawable, and with its
 * signals open: a program that ends in that wait, where it spends most of its time, then leaves no
 * drawable behind for which a detach would wait. Only a view that would get a drawable takes a
 * turn, so that a hidden swapchain takes none from the one that is shown.
 *
 * The layer can make the thread wait as well, with its signals blocked. Thread control's SIGUSR2
 * is then pending, and would end the thread as soon as the signals open, with the drawable counted.
 * The thread gives the drawable back in that case, which costs a thread that is only suspended one
 * frame.
 */
static void *next_drawable( void *handle )
{
    struct view *view = handle;
    id<CAMetalDrawable> drawable = nil;
    CAMetalLayer *layer;
    unsigned int number = 0;
    sigset_t old_set, pending_set;
    int presents;

    iosdrv_lock();
    presents = iosdrv_layer_get() && view->device && layer_owner() == view && iosdrv_layer_has( view->request );
    iosdrv_unlock();
    if (presents) iosdrv_wait_for_present();

    /* no thread ends inside QuartzCore, which the host's main thread uses too */
    iosdrv_block_signals( &old_set );
    __wine_unix_lock_enter();
    iosdrv_lock();
    layer = iosdrv_layer_get();
    if (!layer || !view->device || layer_owner() != view) layer = nil;
    else if (!iosdrv_layer_has( view->request ))
    {
        /* the wait gives the lock up, and another thread of the view may ask meanwhile */
        iosdrv_wait_presents();
        iosdrv_layer_wait();
        if (iosdrv_layer_get() && view->device && layer_owner() == view && !iosdrv_layer_has( view->request ))
            view->request = iosdrv_layer_request( view->request, view, view->device, view->pixel_format,
                                                  view->colorspace, view->size.width, view->size.height );
        layer = nil;
    }
    if (layer && !(number = start_present( view->process ))) layer = nil;
    [layer retain];
    iosdrv_unlock();

    if (layer)
    {
        drawable = [layer nextDrawable];
        /* before the present is counted down: a detach waits for that, on the main thread, and the
         * host may free the layer afterwards, which a thread of a program must not do */
        [layer release];
        if (!sigpending( &pending_set ) && sigismember( &pending_set, SIGUSR2 ) == 1) drawable = nil;
        if (drawable)
        {
            /* a Wine thread may have no autorelease pool, so nothing here is autoreleased */
            NSNumber *object = [[NSNumber alloc] initWithUnsignedInt:number];

            objc_setAssociatedObject( drawable, &number_key, object, OBJC_ASSOCIATION_RETAIN_NONATOMIC );
            [object release];
        }
        else
        {
            iosdrv_lock();
            finish_present( number );
            iosdrv_unlock();
        }
    }
    __wine_unix_lock_leave();
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );

    /* nothing else paces a program whose images go nowhere: without a layer, without the layer's
     * properties, or when the layer gives no drawable, as it does while the phone turns */
    if (!drawable) usleep( 16000 );
    return drawable;
}

static void present_drawable( void *command_buffer, void *handle, double minimum_duration )
{
    id<MTLCommandBuffer> commands = command_buffer;
    id<CAMetalDrawable> drawable = handle;
    unsigned int number = [objc_getAssociatedObject( drawable, &number_key ) unsignedIntValue];
    struct present *present;
    sigset_t old_set;

    /* no thread ends inside Metal or QuartzCore, as in next_drawable */
    iosdrv_block_signals( &old_set );
    [commands addCompletedHandler:^(id<MTLCommandBuffer> completed)
    {
        iosdrv_lock();
        finish_present( number );
        iosdrv_unlock();
    }];
    iosdrv_lock();
    for (present = pending_presents; present; present = present->next)
        if (present->number == number && !present->commands) present->commands = [commands retain];
    iosdrv_unlock();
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
