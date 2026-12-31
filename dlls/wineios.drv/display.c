/*
 * iOS driver for Paneport: the monitor and its modes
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
#include <stdlib.h>
#include <string.h>

#include "iosdrv.h"
#include "wine/unix_paneport.h"

WINE_DEFAULT_DEBUG_CHANNEL(iosdrv);

/* The display modes are one table, and a mode is known by its index there. First come fractions of
 * the screen's size in pixels, which have the screen's aspect ratio and fill the layer. */
static const struct { UINT num, den; } mode_ratios[] = { {1, 1}, {3, 4}, {2, 3}, {1, 2}, {1, 3} };

/* Then the usual sizes of PC monitors, which games ask for. The list has those that the screen holds.
 * One of another shape than the screen's shows with black beside it. */
static const SIZE mode_sizes[] =
{
    {320, 200}, {320, 240}, {400, 300}, {512, 384}, {640, 360}, {640, 400}, {640, 480}, {800, 600},
    {854, 480}, {960, 540}, {1024, 768}, {1152, 864}, {1280, 720}, {1280, 768}, {1280, 800},
    {1280, 960}, {1280, 1024}, {1360, 768}, {1366, 768}, {1400, 1050}, {1440, 900}, {1600, 900},
    {1600, 1200}, {1680, 1050}, {1920, 1080}, {1920, 1200}, {2560, 1080}, {2560, 1440}, {2560, 1600},
};

#define MODE_COUNT (ARRAY_SIZE(mode_ratios) + ARRAY_SIZE(mode_sizes))

/* The depths of each mode. The driver draws with 32 bits at any of them: it only remembers which one
 * a program set, for the programs that ask. */
static const UINT mode_depths[] = { 32, 16, 8 };

static const struct iosdrv_area whole_layer = { 0, 0, 1, 1 };

static const pp_wine_bridge_t *bridge;

/* lock held for all of these */
static pp_wine_display_t display = { sizeof(display) };  /* the size stays after a detach */
static BOOL display_changed;   /* no thread has handled the last change yet */
static SIZE unfinished_size;   /* a thread was ended before it had told all windows of a change from
                                * this size, or 0 */
static UINT current_mode;      /* the current mode's index in the table of modes */
static UINT current_depth = 32; /* the current mode's bits per pixel */
static UINT current_frequency; /* the current mode's refresh rate */
static struct list modes = LIST_INIT( modes );  /* the processes that set a mode, the last one first */
static BOOL active_wanted;     /* the program should have focus: the display is attached */
static BOOL activation_changed; /* no thread has posted the last change of active_wanted yet */
static BOOL depth_unchecked;    /* no thread has looked at win32u's depth since a process ended */

/* the lparam of the change of the settings that is for win32u's depth alone (iosdrv_restore_depth) */
static const char depth_only;

/* The part of the layer that a swapchain's picture may take, which is all of it: a layout that has
 * the controls beside the picture will set a smaller one. */
static struct iosdrv_area picture_frame = { 0, 0, 1, 1 };

/* What the layer shows of the monitor. It changes with both locks and is read with either: input must
 * not wait for a present that holds the driver's. picture_mutex is the last lock that a thread takes. */
static struct iosdrv_picture picture;
static pthread_mutex_t picture_mutex = PTHREAD_MUTEX_INITIALIZER;

/* the current mode's size, atomic: the width in the upper half. It changes under the lock and is
 * read without, since a present can hold the lock while a thread needs the size for an input */
static UINT64 mode_pixels;


static void mode_size( UINT mode, SIZE *size )
{
    if (mode >= ARRAY_SIZE(mode_ratios))
    {
        *size = mode_sizes[mode - ARRAY_SIZE(mode_ratios)];
        return;
    }
    size->cx = display.width * mode_ratios[mode].num / mode_ratios[mode].den;
    size->cy = display.height * mode_ratios[mode].num / mode_ratios[mode].den;
    /* even sizes, except for the screen's own */
    if (mode) size->cx = max( size->cx & ~1, 2 );
    if (mode) size->cy = max( size->cy & ~1, 2 );
}

/* Whether the list of modes has this one now: a usual size is there when the screen holds it and no
 * fraction of the screen has the same. A mode that a program has set stays when the screen changes,
 * listed or not. Lock held. */
static BOOL mode_listed( UINT mode )
{
    SIZE size, other;
    UINT i;

    if (mode < ARRAY_SIZE(mode_ratios)) return TRUE;
    mode_size( mode, &size );
    if (size.cx > (int)display.width || size.cy > (int)display.height) return FALSE;
    for (i = 0; i < ARRAY_SIZE(mode_ratios); i++)
    {
        mode_size( i, &other );
        if (other.cx == size.cx && other.cy == size.cy) return FALSE;
    }
    return TRUE;
}

void iosdrv_get_mode_size( SIZE *size )
{
    mode_size( current_mode, size );
}

UINT iosdrv_get_mode_depth(void)
{
    return current_depth;
}

/* Where the current mode's monitor lies in the layer. The fractions of the screen fill it, whatever
 * the rounding of their sizes made of their shape. Lock held. */
static struct iosdrv_area monitor_place(void)
{
    SIZE size;

    if (current_mode < ARRAY_SIZE(mode_ratios)) return whole_layer;
    iosdrv_get_mode_size( &size );
    return iosdrv_picture_monitor( size.cx, size.cy, display.width, display.height );
}

/* The image of the windows for the current mode. Lock held. */
void iosdrv_get_windows_canvas( struct iosdrv_canvas *canvas )
{
    struct iosdrv_area place = monitor_place();
    SIZE size;

    iosdrv_get_mode_size( &size );
    iosdrv_picture_image( canvas, size.cx, size.cy, &place );
}

SIZE iosdrv_monitor_size(void)
{
    UINT64 pixels = __atomic_load_n( &mode_pixels, __ATOMIC_SEQ_CST );
    SIZE size = { pixels >> 32, (UINT)pixels };

    return size;
}

/***********************************************************************
 *           iosdrv_update_picture
 *
 * Works out what the layer shows: the window of the swapchain that has it, or the whole monitor.
 * After every change of the mode, the views, or the windows. Lock held.
 */
void iosdrv_update_picture(void)
{
    struct iosdrv_area place = monitor_place();
    struct iosdrv_rect window, above;
    static SIZE last_mode, last_screen;
    struct iosdrv_picture new_picture;
    HWND toplevel = iosdrv_view_toplevel( &window );
    SIZE size;

    iosdrv_get_mode_size( &size );
    iosdrv_picture_fit( &new_picture, toplevel ? &window : NULL, size.cx, size.cy, display.width, display.height,
                        &place, toplevel ? &picture_frame : &whole_layer );
    if (toplevel && iosdrv_windows_above( toplevel, &above ))
        iosdrv_picture_extend( &new_picture, &above, size.cx, size.cy, &place, &picture_frame );
    if (iosdrv_button_held() && size.cx == last_mode.cx && size.cy == last_mode.cy &&
        display.width == last_screen.cx && display.height == last_screen.cy)
        iosdrv_picture_hold( &new_picture, &picture );
    last_mode = size;
    last_screen.cx = display.width;
    last_screen.cy = display.height;
    if (!memcmp( &new_picture, &picture, sizeof(picture) )) return;

    unix_mutex_lock( &picture_mutex );
    picture = new_picture;
    unix_mutex_unlock( &picture_mutex );
    iosdrv_cursor_set_picture( &picture );
    iosdrv_overlay_set_picture( &picture );
}

/* A signal that ended the thread here would leave the lock taken, so the caller blocks them. */
void iosdrv_get_picture( struct iosdrv_picture *ret )
{
    unix_mutex_lock( &picture_mutex );
    *ret = picture;
    unix_mutex_unlock( &picture_mutex );
}

/* The drawables for an image of the swapchain that has the layer. Lock held. */
void iosdrv_get_canvas( double width, double height, struct iosdrv_canvas *canvas )
{
    iosdrv_picture_canvas( &picture, width, height, display.width, display.height, canvas );
}

/* The mode or the screen's size changed. The cursor scales from the mode's pixels to the layer. Lock held. */
static void update_mode_size(void)
{
    SIZE size;

    iosdrv_get_mode_size( &size );
    __atomic_store_n( &mode_pixels, ((UINT64)size.cx << 32) | (UINT)size.cy, __ATOMIC_SEQ_CST );
    iosdrv_update_picture();
    /* the layer's size can change without the picture */
    iosdrv_cursor_set_picture( &picture );
    iosdrv_overlay_set_picture( &picture );
}


/* Takes the host's values. Lock held. */
static void set_display( const pp_wine_display_t *new_display )
{
    UINT old_frequency = lround( display.refresh_rate );

    if (new_display->serial < display.serial) return;

    if (new_display->attached)
    {
        display = *new_display;
        /* a game that chose 60 Hz keeps it */
        if (current_frequency == old_frequency || current_frequency != 60)
            current_frequency = lround( display.refresh_rate );
    }
    else
    {
        display.attached = 0;
        display.layer = NULL;
        display.serial = new_display->serial;
    }
    display.struct_size = sizeof(display);
    update_mode_size();
    iosdrv_layer_set( display.layer );
}


/***********************************************************************
 *           display_handler
 *
 * The bridge's display handler, on the host's main thread, which is no thread of Wine: it calls
 * nothing of win32u. When it returns, no present starts into the layer of a detached display,
 * because each present takes the layer under the lock. A drawable that a swapchain got before may
 * be out still: iosdrv_layer_set waits for those, for two seconds at most, and for half a second
 * once the threads that took them have ended (metal_ios.m).
 *
 * The host holds the lock of its handler meanwhile, and the driver its own, so the handler commits
 * no transaction of Core Animation, which would lay out the app's views under both. It notes the
 * change and leaves the layers to the main thread's job (layer_ios.m), except that a detach takes
 * the cursor out of the layer at once.
 *
 * It notes a change of focus too, when a layer comes or goes, and a thread that has a window posts
 * it (window.c). A snapshot older than the last one changes neither.
 */
static void display_handler( const pp_wine_display_t *new_display, void *user_data )
{
    BOOL was_attached;

    iosdrv_lock();
    was_attached = !!display.attached;
    set_display( new_display );
    if (!!display.attached != was_attached)
    {
        active_wanted = !!display.attached;
        activation_changed = TRUE;
    }
    display_changed = TRUE;
    iosdrv_wake_threads();
    iosdrv_unlock();
}


BOOL iosdrv_init_display(void)
{
    pp_wine_display_t now = { sizeof(now) };
    sigset_t old_set;
    BOOL ret = FALSE;

    if (!(bridge = __wine_paneport_get_bridge()))
    {
        ERR( "the driver needs the single-process mode of Paneport\n" );
        return FALSE;
    }

    /* no thread ends or is suspended inside the host, whose locks its main thread takes too */
    iosdrv_block_signals( &old_set );
    if (bridge->set_display_handler( display_handler, NULL ) || bridge->get_display( &now )) goto done;

    iosdrv_lock();
    set_display( &now );
    /* also over a change that the handler noted before: no window had focus to lose */
    active_wanted = !!display.attached;
    activation_changed = FALSE;
    ret = display.width && display.height;
    iosdrv_unlock();

    if (ret) bridge->log( PP_WINE_LOG_INFO, "display driver: wineios.drv" );
    else bridge->set_display_handler( NULL, NULL );

done:
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );
    return ret;
}


/***********************************************************************
 *           iosdrv_wait_for_present
 *
 * Waits until the host lets the next present of a swapchain go, under a frame rate cap. The host
 * takes no lock for it, so unlike in every other call of the host the thread may end inside it:
 * the caller holds no lock and leaves the signals open.
 */
void iosdrv_wait_for_present(void)
{
    if (!bridge || !__wine_unix_begin_wait()) return;
    bridge->wait_for_present();
    __wine_unix_end_wait();
}

/***********************************************************************
 *           iosdrv_report_present
 *
 * Tells the host of one present of a swapchain, for its frame times. The host takes the time and
 * neither waits nor allocates. The caller blocks the signals, as for every call of the host.
 */
void iosdrv_report_present(void)
{
    if (bridge) bridge->report_present();
}


/* Has one thread that has a window present the windows again, as after a change of the display. The
 * main thread's job calls it when the layer has taken the properties of their image. Lock held. */
void iosdrv_compose_later(void)
{
    display_changed = TRUE;
    iosdrv_wake_threads();
}


/***********************************************************************
 *           iosdrv_end_display
 *
 * Ends the mode that a process set, as Windows ends a program's full-screen mode with the program.
 * The last mode that a process which still runs has set takes its place, or the screen's own mode.
 *
 * The next thread that has a window handles that like a change of the display, and presents the
 * windows without those of the process. It also posts the focus that the program should have once
 * more: a thread of the process may have taken that change and ended before it posted it, and a post
 * too many changes nothing. A change of the size that a thread of the process left unfinished goes to
 * the same thread. So does the depth, which win32u may still have from the process's mode
 * (iosdrv_restore_depth). The caller wakes the threads. Lock held.
 */
void iosdrv_end_display( struct iosdrv_process *process )
{
    BOOL current = list_head( &modes ) == &process->mode_entry;
    struct iosdrv_process *last;
    struct list *entry;

    list_remove( &process->mode_entry );
    list_init( &process->mode_entry );
    if (current)
    {
        last = (entry = list_head( &modes )) ? LIST_ENTRY( entry, struct iosdrv_process, mode_entry ) : NULL;
        current_mode = last ? last->mode_index : 0;
        current_depth = last ? last->mode_depth : 32;
        current_frequency = (last && last->mode_frequency == 60) ? 60 : lround( display.refresh_rate );
        update_mode_size();
    }
    if (process->old_size.cx) unfinished_size = process->old_size;
    process->old_size.cx = 0;
    display_changed = TRUE;
    activation_changed = TRUE;
    depth_unchecked = TRUE;
}

/* Has the next thread that has a window post the focus that the program should have. Lock held. */
void iosdrv_activate_later(void)
{
    activation_changed = TRUE;
}


/* Whether the display changed since the last call, for the one thread that handles the change. The
 * activation is the change of focus that no thread has posted yet: 1 to give it, 0 to take it and -1
 * for none. The unfinished size is the monitor's old one when a thread that was ended had not told
 * all windows of its change, or 0. The process has it from here on, to hand it on if this thread is
 * ended too. check_depth asks for iosdrv_restore_depth, after the end of a process. If the end of this
 * thread's process stops that call, the end asks for it again. A thread whose process has ended leaves
 * all of it to the threads of the others. */
BOOL iosdrv_take_display_change( struct iosdrv_process *process, int *activation, SIZE *unfinished,
                                 BOOL *check_depth )
{
    BOOL ret = FALSE;

    *activation = -1;
    *check_depth = FALSE;
    iosdrv_lock();
    if (!process->ended)
    {
        ret = display_changed;
        display_changed = FALSE;
        *unfinished = unfinished_size;
        if (unfinished_size.cx) process->old_size = unfinished_size;
        unfinished_size.cx = 0;
        if (activation_changed) *activation = active_wanted;
        activation_changed = FALSE;
        *check_depth = depth_unchecked;
        depth_unchecked = FALSE;
    }
    iosdrv_unlock();
    return ret;
}


/* Whether the program should have focus now, for a window's thread that tells it. */
BOOL iosdrv_active_wanted(void)
{
    BOOL ret;

    iosdrv_lock();
    ret = active_wanted;
    iosdrv_unlock();
    return ret;
}


static void fill_mode( DEVMODEW *mode, UINT index, UINT depth, UINT frequency )
{
    SIZE size;

    mode_size( index, &size );
    memset( mode, 0, sizeof(*mode) );
    mode->dmSize = sizeof(*mode);
    mode->dmFields = DM_DISPLAYORIENTATION | DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT |
                     DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY;
    mode->dmBitsPerPel = depth;
    mode->dmPelsWidth = size.cx;
    mode->dmPelsHeight = size.cy;
    mode->dmDisplayFrequency = frequency;
}


/***********************************************************************
 *           iosdrv_restore_depth
 *
 * win32u keeps the depth of the last change of the settings that it made and reports it over the
 * driver's (source_get_current_settings in win32u/sysparams.c). The end of a process changes the
 * driver's mode without win32u, so a game that set 8 bits and ended would leave every later program
 * with 8 bits. Only another change through win32u writes the depth again. Without a lock.
 */
void iosdrv_restore_depth(void)
{
    DEVMODEW reported = { .dmSize = sizeof(reported) }, mode;
    UINT depth;

    if (!NtUserEnumDisplaySettings( NULL, ENUM_CURRENT_SETTINGS, &reported, 0 )) return;

    iosdrv_lock();
    depth = current_depth;
    /* win32u keeps nothing but the depth of this call, since it reads the mode from the driver again
     * right after. So the call names the screen's own size, which every list of modes has, unlike a
     * size that was set before the screen changed. */
    fill_mode( &mode, 0, depth, 0 );
    iosdrv_unlock();
    if (reported.dmBitsPerPel == depth) return;

    mode.dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT;
    /* win32u's list of modes can be older than the screen's size */
    NtUserCallNoParam( NtUserCallNoParam_DisplayModeChanged );
    NtUserChangeDisplaySettings( NULL, &mode, NULL, 0, (void *)&depth_only );
}


/***********************************************************************
 *           ChangeDisplaySettings   (IOSDRV.@)
 */
LONG iosdrv_ChangeDisplaySettings( LPDEVMODEW displays, LPCWSTR primary_name, HWND hwnd,
                                   DWORD flags, LPVOID lparam )
{
    struct iosdrv_process *process = iosdrv_get_process();
    LONG ret = DISP_CHANGE_BADMODE;
    SIZE size;
    UINT i;

    if (!process) return DISP_CHANGE_FAILED;

    if (lparam == &depth_only)
    {
        /* The driver changes nothing and the process gets no mode to undo. A program that set another
         * depth meanwhile has its own call write it, so this one fails then and writes nothing. */
        iosdrv_lock();
        if (displays->dmBitsPerPel == current_depth) ret = DISP_CHANGE_SUCCESSFUL;
        else ret = DISP_CHANGE_FAILED;
        iosdrv_unlock();
        return ret;
    }

    iosdrv_lock();
    for (i = 0; i < MODE_COUNT && !process->ended; i++)
    {
        if (!mode_listed( i )) continue;
        mode_size( i, &size );
        if (size.cx != displays->dmPelsWidth || size.cy != displays->dmPelsHeight) continue;
        current_mode = i;
        current_depth = 32;
        if (displays->dmFields & DM_BITSPERPEL && displays->dmBitsPerPel) current_depth = displays->dmBitsPerPel;
        update_mode_size();
        if (displays->dmFields & DM_DISPLAYFREQUENCY && displays->dmDisplayFrequency > 1)
            current_frequency = displays->dmDisplayFrequency;
        process->mode_index = current_mode;
        process->mode_depth = current_depth;
        process->mode_frequency = current_frequency;
        list_remove( &process->mode_entry );
        list_add_head( &modes, &process->mode_entry );
        ret = DISP_CHANGE_SUCCESSFUL;
        break;
    }
    iosdrv_unlock();

    /* in single-process mode, the desktop window has no procedure that would do it */
    if (ret == DISP_CHANGE_SUCCESSFUL)
    {
        iosdrv_set_desktop_size( size );
        iosdrv_look_for_cursor();
    }

    TRACE( "%ux%u -> %d\n", (int)displays->dmPelsWidth, (int)displays->dmPelsHeight, (int)ret );
    return ret;
}


/***********************************************************************
 *           UpdateDisplayDevices   (IOSDRV.@)
 */
UINT iosdrv_UpdateDisplayDevices( const struct gdi_device_manager *device_manager, void *param )
{
    static const DWORD source_flags = DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | DISPLAY_DEVICE_PRIMARY_DEVICE |
                                      DISPLAY_DEVICE_VGA_COMPATIBLE;
    static const struct pci_id pci_id = { .vendor = 0x106b };
    DEVMODEW *modes, current;
    struct gdi_monitor monitor = {0};
    UINT i, j, frequency, count = 0;
    char name[128];

    /* too many for the stack: each size at each depth, at the screen's rate and at 60 Hz */
    if (!(modes = malloc( 2 * MODE_COUNT * ARRAY_SIZE(mode_depths) * sizeof(*modes) ))) return STATUS_NO_MEMORY;

    iosdrv_lock();
    frequency = lround( display.refresh_rate );
    for (i = 0; i < MODE_COUNT; i++)
    {
        if (!mode_listed( i )) continue;
        for (j = 0; j < ARRAY_SIZE(mode_depths); j++)
        {
            fill_mode( &modes[count++], i, mode_depths[j], frequency );
            if (frequency > 60) fill_mode( &modes[count++], i, mode_depths[j], 60 );
        }
    }
    fill_mode( &current, current_mode, current_depth, current_frequency );
    iosdrv_layer_device_name( name, sizeof(name) );
    iosdrv_unlock();

    current.dmFields |= DM_POSITION;
    SetRect( &monitor.rc_monitor, 0, 0, current.dmPelsWidth, current.dmPelsHeight );
    monitor.rc_work = monitor.rc_monitor;

    device_manager->add_gpu( name, &pci_id, NULL, param );
    device_manager->add_source( "screen", source_flags, NtUserGetSystemDpiForProcess( NULL ), param );
    device_manager->add_monitor( &monitor, param );
    device_manager->add_modes( &current, count, modes, param );
    free( modes );
    return STATUS_SUCCESS;
}
