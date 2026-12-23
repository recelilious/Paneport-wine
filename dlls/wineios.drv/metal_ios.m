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
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <objc/runtime.h>

#include "iosdrv_metal.h"
#include "picture.h"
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
void iosdrv_update_overlay(void);
void *iosdrv_layer_get(void);
void iosdrv_layer_wait(void);
unsigned int iosdrv_layer_request( unsigned int request, void *view, void *device, unsigned long pixel_format,
                                   void *colorspace, double width, double height );
int iosdrv_layer_has( unsigned int request );
int iosdrv_window_visible( void *hwnd );
void *iosdrv_toplevel_window( void *hwnd );
int iosdrv_client_rect( void *hwnd, struct iosdrv_rect *rect );
void iosdrv_update_picture(void);
void iosdrv_get_canvas( double width, double height, struct iosdrv_canvas *canvas );
void *iosdrv_view_toplevel( struct iosdrv_rect *window );
void iosdrv_update_views( void *hwnd );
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
    void          *window;        /* the swapchain's own, which can be a child of that */
    struct iosdrv_rect rect;      /* the client area of window on the monitor, empty while not known */
    unsigned int   rect_serial;   /* of the look at the window that gave rect */
    id<MTLDevice>  device;
    MTLPixelFormat pixel_format;
    CGSize         size;          /* of the image */
    struct iosdrv_canvas canvas;  /* the drawables for it */
    CGColorSpaceRef colorspace;   /* NULL for sRGB */
    unsigned int   request;       /* what it last asked of the layer, 0 when its properties changed since */
};

static struct view *views;        /* the newest first */

/* A drawable that a swapchain has and whose command buffer is not complete yet. The thread that
 * took it can end before it presents it, or between the present and the commit, and then nobody
 * brings it back. The driver therefore knows whose it is, the end of the thread or of its process
 * takes such a drawable off the list, and a wait has an end, after which the drawables of that time
 * no longer count: a completion that comes later finds no entry with its number. */
struct present
{
    struct present *next;
    struct iosdrv_process *process;
    unsigned int    number;       /* never given twice, unlike the entry's address */
    pthread_t       thread;       /* the one that took the drawable, while thread_ended is not set */
    id<MTLCommandBuffer> commands;  /* the one that presents it, or nil until a thread has asked for that */
    int             thread_ended;
};

static struct present *presents;
static unsigned int last_number;
static pthread_cond_t presents_done = PTHREAD_COND_INITIALIZER;
static const char number_key;

/* Set to anything but NULL in a thread that took a drawable, for the key's destructor. */
static pthread_key_t presenter_key;
static struct unix_once presenter_once = UNIX_ONCE_INIT;

/* how long a wait lasts at most, and from when only the GPU can end it */
static const unsigned int wait_ms = 2000, ended_wait_ms = 500;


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

/* The top-level window of the swapchain that has the layer, or NULL, and where the swapchain's own
 * window lies. */
void *iosdrv_view_toplevel( struct iosdrv_rect *window )
{
    struct view *view = layer_owner();

    if (!view) return NULL;
    *window = view->rect;
    return view->hwnd;
}

/* The view may be gone, so it is only compared. */
int iosdrv_view_owns_layer( const void *view )
{
    return view && layer_owner() == view;
}


static void free_present( struct present *present )
{
    [present->commands release];
    free( present );
}

/* With the lock held, as everything on presents. */
static void finish_present( unsigned int number )
{
    struct present **link, *present;

    for (link = &presents; (present = *link); link = &present->next)
    {
        if (present->number != number) continue;
        *link = present->next;
        free_present( present );
        pthread_cond_broadcast( &presents_done );  /* only drawables of ended threads may be left */
        return;
    }
}

/* The destructor of presenter_key: a thread that took drawables ends, by itself or because it was
 * ended, with pthread_exit in both cases. What it did not present never comes back, and what it
 * presented comes back only if it committed the command buffer. ntdll still has the thread's data,
 * which counts the lock here, but the thread has left its process. */
static void presenter_ended( void *arg )
{
    struct present **link, *present;

    iosdrv_lock();
    for (link = &presents; (present = *link); )
    {
        if (!present->thread_ended && pthread_equal( present->thread, pthread_self() ))
        {
            if (!present->commands)
            {
                *link = present->next;
                free_present( present );
                continue;
            }
            present->thread_ended = 1;
        }
        link = &present->next;
    }
    pthread_cond_broadcast( &presents_done );  /* a wait may be over, or shorter now */
    iosdrv_unlock();
}

static int create_presenter_key(void)
{
    return !pthread_key_create( &presenter_key, presenter_ended );
}

/* Gives up the drawables that the threads of an ended process presented without a commit. A command
 * buffer that a thread has committed completes without the thread, and stays. */
static void forget_presents( const struct iosdrv_process *process )
{
    struct present *present, **link = &presents;

    while ((present = *link))
    {
        if (present->process != process || present->commands.status >= MTLCommandBufferStatusCommitted)
        {
            link = &present->next;
            continue;
        }
        *link = present->next;
        free_present( present );
    }
    pthread_cond_broadcast( &presents_done );
}

/* Whether the threads of all drawables that are out have ended, so that only the GPU is left. */
static int presenters_ended(void)
{
    const struct present *present;

    for (present = presents; present; present = present->next) if (!present->thread_ended) return 0;
    return 1;
}

static struct timespec time_in( unsigned int milliseconds )
{
    struct timespec time;

    clock_gettime( CLOCK_REALTIME, &time );
    time.tv_sec += milliseconds / 1000;
    time.tv_nsec += (milliseconds % 1000) * 1000000;
    if (time.tv_nsec >= 1000000000)
    {
        time.tv_sec++;
        time.tv_nsec -= 1000000000;
    }
    return time;
}

/***********************************************************************
 *           iosdrv_wait_presents
 *
 * Waits until the GPU is done with every drawable that a swapchain has. Gives the lock up while it
 * waits, so the caller reads the state afterwards. The host's main thread calls it in a detach,
 * and the player sees a wait there as an app that hangs at the end of a game. Once the threads
 * that took the drawables have ended, the wait lasts only as long as the GPU may still need for
 * frames that were committed.
 */
void iosdrv_wait_presents(void)
{
    struct timespec deadline = time_in( wait_ms );
    int ended = 0;

    while (presents)
    {
        if (!ended && presenters_ended())
        {
            struct timespec sooner = time_in( ended_wait_ms );

            if (sooner.tv_sec < deadline.tv_sec ||
                (sooner.tv_sec == deadline.tv_sec && sooner.tv_nsec < deadline.tv_nsec)) deadline = sooner;
            ended = 1;
        }
        if (iosdrv_wait( &presents_done, &deadline ) != ETIMEDOUT) continue;
        while (presents)
        {
            struct present *present = presents;

            fprintf( stderr, "[wineios] gave up a drawable that was %s and whose thread %s\n",
                     present->commands ? "presented" : "not presented",
                     present->thread_ended ? "has ended" : "still runs" );
            presents = present->next;
            free_present( present );
        }
        pthread_cond_broadcast( &presents_done );  /* another thread may wait as well */
    }
}

/* For the main thread, which sets the layer's properties only while no swapchain has a drawable. */
int iosdrv_presents_pending(void)
{
    return presents != NULL;
}


/***********************************************************************
 *           iosdrv_update_views
 *
 * A window moved or changed its size, and with it the windows inside it: looks where those of the
 * swapchains lie now. The places come from win32u, so the lock is not held meanwhile, and a thread
 * that looked earlier must not overwrite what a later one found. A window that is minimized keeps
 * the place that it had. Without the lock, on a thread of Wine.
 */
void iosdrv_update_views( void *hwnd )
{
    static unsigned int last_serial;
    void *windows[16], *toplevel = NULL;
    unsigned int i, serial, count = 0;
    struct iosdrv_rect rect;
    struct view *view;
    int any;

    iosdrv_lock();
    any = views != NULL;
    iosdrv_unlock();
    if (!any || !(toplevel = iosdrv_toplevel_window( hwnd ))) return;

    iosdrv_lock();
    serial = ++last_serial;
    for (view = views; view && count < sizeof(windows) / sizeof(windows[0]); view = view->older)
        if (view->hwnd == toplevel) windows[count++] = view->window;
    iosdrv_unlock();

    for (i = 0; i < count; i++)
    {
        if (!iosdrv_client_rect( windows[i], &rect )) continue;
        iosdrv_lock();
        for (view = views; view; view = view->older)
        {
            if (view->window != windows[i] || (int)(serial - view->rect_serial) <= 0) continue;
            view->rect = rect;
            view->rect_serial = serial;
        }
        iosdrv_update_picture();
        iosdrv_unlock();
    }
}


static void *create_view( void *window )
{
    struct iosdrv_process *process = iosdrv_get_process();
    struct view *view;
    void *hwnd;

    if (!process || !(hwnd = iosdrv_toplevel_window( window ))) return NULL;
    if (!(view = calloc( 1, sizeof(*view) ))) return NULL;
    view->process = process;
    view->hwnd = hwnd;
    view->window = window;
    view->pixel_format = MTLPixelFormatBGRA8Unorm;

    iosdrv_lock();
    view->older = views;
    views = view;
    iosdrv_update_picture();
    iosdrv_unlock();
    iosdrv_update_views( window );
    iosdrv_lock();
    if (iosdrv_view_has_layer()) iosdrv_update_overlay();  /* a window can lie above it already */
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


/* Whether the view is the one that presents now. If so, view->canvas is what its drawables must be,
 * and a change of their size makes the view ask the layer again. Where the picture lies in them can
 * change without that. */
static int view_presents( struct view *view )
{
    struct iosdrv_canvas canvas;

    if (!iosdrv_layer_get() || !view->device || layer_owner() != view) return 0;
    iosdrv_get_canvas( view->size.width, view->size.height, &canvas );
    if (canvas.width != view->canvas.width || canvas.height != view->canvas.height) view->request = 0;
    view->canvas = canvas;
    return 1;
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
 * The size of the drawables follows the window too: a window that covers only a part of the monitor
 * gets drawables with room beside its image (picture.c), and picture says where the image goes.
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
static void *next_drawable( void *handle, struct iosdrv_metal_picture *picture )
{
    struct view *view = handle;
    id<CAMetalDrawable> drawable = nil;
    struct present *present = NULL;
    CAMetalLayer *layer;
    unsigned int number = 0;
    sigset_t old_set, pending_set;
    int turn;

    iosdrv_lock();
    turn = view_presents( view ) && iosdrv_layer_has( view->request );
    iosdrv_unlock();
    if (turn) iosdrv_wait_for_present();

    /* no thread ends inside QuartzCore, which the host's main thread uses too */
    iosdrv_block_signals( &old_set );
    __wine_unix_lock_enter();
    /* without the key the driver would not learn of the thread's end, and waits as for one that runs */
    if (unix_once( &presenter_once, create_presenter_key )) pthread_setspecific( presenter_key, &presenter_key );
    iosdrv_lock();
    layer = iosdrv_layer_get();
    if (!view_presents( view )) layer = nil;
    else if (!iosdrv_layer_has( view->request ))
    {
        /* the wait gives the lock up, and another thread of the view may ask meanwhile */
        iosdrv_wait_presents();
        iosdrv_layer_wait();
        if (view_presents( view ) && !iosdrv_layer_has( view->request ))
            view->request = iosdrv_layer_request( view->request, view, view->device, view->pixel_format,
                                                  view->colorspace, view->canvas.width, view->canvas.height );
        layer = nil;
    }
    if (layer && !(present = calloc( 1, sizeof(*present) ))) layer = nil;
    [layer retain];
    if (layer)
    {
        number = present->number = ++last_number;
        present->process = view->process;
        present->thread = pthread_self();
        present->next = presents;
        presents = present;
        picture->x = view->canvas.x;
        picture->y = view->canvas.y;
        picture->width = view->canvas.picture_width;
        picture->height = view->canvas.picture_height;
        /* only an image that the drawable has pixel for pixel: a window that nearly has the screen's
         * shape can fill a drawable of another size than its image */
        picture->whole = picture->width == view->canvas.width && picture->height == view->canvas.height &&
                         view->canvas.width == view->size.width && view->canvas.height == view->size.height;
    }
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
    iosdrv_lock();
    for (present = presents; present; present = present->next)
        if (present->number == number && !present->commands) present->commands = [commands retain];
    iosdrv_unlock();
    [commands addCompletedHandler:^(id<MTLCommandBuffer> completed)
    {
        iosdrv_lock();
        finish_present( number );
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
