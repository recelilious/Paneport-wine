/*
 * iOS driver for Paneport: keyboard and mouse input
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

#include <string.h>

#include "iosdrv.h"
#include "wine/unix_paneport.h"

WINE_DEFAULT_DEBUG_CHANNEL(iosdrv);
WINE_DECLARE_DEBUG_CHANNEL(key);

/* The host's queue of keys and mouse events (input.md section 3). Its handler wakes the threads
 * that have a window, and the first of them drains the queue and sends what it took to the server.
 *
 * Locks: input_mutex is taken first, and iosdrv_mutex (through the cursor), the picture's lock of
 * display.c and the pipes' lock of event.c under it. The input handler takes only the last one: it runs on
 * the app's thread that submits the input, mostly its main thread, which must not wait for a
 * present that holds iosdrv_mutex. */
static const pp_wine_bridge_t *bridge;
static pthread_mutex_t input_mutex = PTHREAD_MUTEX_INITIALIZER;
static int drain_wanted;     /* a thread wants the queue looked at again, atomic */

/* What the host gave last. A thread that is ended before it has sent all of it leaves the rest to the
 * next one. Guarded by input_mutex, as everything below. */
static pp_wine_input_event_t events[64];
static UINT events_pos, events_count;
static BOOL events_lost;     /* the host dropped events, and what is held down has yet to be released */
static BOOL cursor_late;     /* the cursor's layer has yet to follow the mouse */
static BOOL picture_late;    /* a button came up, and the picture has yet to follow the windows above; atomic,
                              * as it is set under input_mutex and cleared under the driver's lock */

/* held down now, as the server knows it: the driver releases them when events were lost */
static BYTE keys_down[256];  /* by usage on HID page 7 */
static BYTE buttons_down;    /* by button 1 to 5, in bits 0 to 4; also read without the mutex */

/* The picture keeps its scale meanwhile (display.c). */
BOOL iosdrv_button_held(void)
{
    return __atomic_load_n( &buttons_down, __ATOMIC_SEQ_CST ) != 0;
}


/* The keys of HID usage page 7 on a US keyboard. A scan code of Wine's form: the low byte is the
 * code, bit 8 stands for the 0xe0 prefix and bit 9 for 0xe1, as win32u's tables list them. As on
 * Windows, NumLock is 0x45 and Pause is the sequence 0xe1 0x1d, whose message carries 0x45 once
 * win32u mapped it; Print Screen is 0xe0 0x37, and the right shift key is 0x36, which win32u marks
 * as extended itself. The keypad's keys have the code of the navigation key that they share, and
 * the server makes numbers of them while NumLock is on. The virtual key is for the trace: the
 * server gets the scan code, and win32u resolves the virtual key with the thread's layout, as
 * for a keyboard. A usage that is not here sends nothing. */
struct key_info
{
    USHORT scan;
    BYTE   vkey;
};

#define K(usage, scan, vkey) [usage] = { scan, vkey }

static const struct key_info key_table[0xe8] =
{
    K( 0x04, 0x01e, 'A' ), K( 0x05, 0x030, 'B' ), K( 0x06, 0x02e, 'C' ), K( 0x07, 0x020, 'D' ),
    K( 0x08, 0x012, 'E' ), K( 0x09, 0x021, 'F' ), K( 0x0a, 0x022, 'G' ), K( 0x0b, 0x023, 'H' ),
    K( 0x0c, 0x017, 'I' ), K( 0x0d, 0x024, 'J' ), K( 0x0e, 0x025, 'K' ), K( 0x0f, 0x026, 'L' ),
    K( 0x10, 0x032, 'M' ), K( 0x11, 0x031, 'N' ), K( 0x12, 0x018, 'O' ), K( 0x13, 0x019, 'P' ),
    K( 0x14, 0x010, 'Q' ), K( 0x15, 0x013, 'R' ), K( 0x16, 0x01f, 'S' ), K( 0x17, 0x014, 'T' ),
    K( 0x18, 0x016, 'U' ), K( 0x19, 0x02f, 'V' ), K( 0x1a, 0x011, 'W' ), K( 0x1b, 0x02d, 'X' ),
    K( 0x1c, 0x015, 'Y' ), K( 0x1d, 0x02c, 'Z' ),

    K( 0x1e, 0x002, '1' ), K( 0x1f, 0x003, '2' ), K( 0x20, 0x004, '3' ), K( 0x21, 0x005, '4' ),
    K( 0x22, 0x006, '5' ), K( 0x23, 0x007, '6' ), K( 0x24, 0x008, '7' ), K( 0x25, 0x009, '8' ),
    K( 0x26, 0x00a, '9' ), K( 0x27, 0x00b, '0' ),

    K( 0x28, 0x01c, VK_RETURN ),     K( 0x29, 0x001, VK_ESCAPE ),     K( 0x2a, 0x00e, VK_BACK ),
    K( 0x2b, 0x00f, VK_TAB ),        K( 0x2c, 0x039, VK_SPACE ),      K( 0x2d, 0x00c, VK_OEM_MINUS ),
    K( 0x2e, 0x00d, VK_OEM_PLUS ),   K( 0x2f, 0x01a, VK_OEM_4 ),      K( 0x30, 0x01b, VK_OEM_6 ),
    K( 0x31, 0x02b, VK_OEM_5 ),      K( 0x32, 0x02b, VK_OEM_5 ),      K( 0x33, 0x027, VK_OEM_1 ),
    K( 0x34, 0x028, VK_OEM_7 ),      K( 0x35, 0x029, VK_OEM_3 ),      K( 0x36, 0x033, VK_OEM_COMMA ),
    K( 0x37, 0x034, VK_OEM_PERIOD ), K( 0x38, 0x035, VK_OEM_2 ),      K( 0x39, 0x03a, VK_CAPITAL ),

    K( 0x3a, 0x03b, VK_F1 ),  K( 0x3b, 0x03c, VK_F2 ),  K( 0x3c, 0x03d, VK_F3 ),  K( 0x3d, 0x03e, VK_F4 ),
    K( 0x3e, 0x03f, VK_F5 ),  K( 0x3f, 0x040, VK_F6 ),  K( 0x40, 0x041, VK_F7 ),  K( 0x41, 0x042, VK_F8 ),
    K( 0x42, 0x043, VK_F9 ),  K( 0x43, 0x044, VK_F10 ), K( 0x44, 0x057, VK_F11 ), K( 0x45, 0x058, VK_F12 ),

    K( 0x46, 0x137, VK_SNAPSHOT ), K( 0x47, 0x046, VK_SCROLL ),    K( 0x48, 0x21d, VK_PAUSE ),
    K( 0x49, 0x152, VK_INSERT ),   K( 0x4a, 0x147, VK_HOME ),      K( 0x4b, 0x149, VK_PRIOR ),
    K( 0x4c, 0x153, VK_DELETE ),   K( 0x4d, 0x14f, VK_END ),       K( 0x4e, 0x151, VK_NEXT ),
    K( 0x4f, 0x14d, VK_RIGHT ),    K( 0x50, 0x14b, VK_LEFT ),      K( 0x51, 0x150, VK_DOWN ),
    K( 0x52, 0x148, VK_UP ),

    K( 0x53, 0x045, VK_NUMLOCK ),  K( 0x54, 0x135, VK_DIVIDE ),    K( 0x55, 0x037, VK_MULTIPLY ),
    K( 0x56, 0x04a, VK_SUBTRACT ), K( 0x57, 0x04e, VK_ADD ),       K( 0x58, 0x11c, VK_RETURN ),
    K( 0x59, 0x04f, VK_END ),      K( 0x5a, 0x050, VK_DOWN ),      K( 0x5b, 0x051, VK_NEXT ),
    K( 0x5c, 0x04b, VK_LEFT ),     K( 0x5d, 0x04c, VK_CLEAR ),     K( 0x5e, 0x04d, VK_RIGHT ),
    K( 0x5f, 0x047, VK_HOME ),     K( 0x60, 0x048, VK_UP ),        K( 0x61, 0x049, VK_PRIOR ),
    K( 0x62, 0x052, VK_INSERT ),   K( 0x63, 0x053, VK_DELETE ),

    K( 0x64, 0x056, VK_OEM_102 ),  K( 0x65, 0x15d, VK_APPS ),

    K( 0x68, 0x064, VK_F13 ), K( 0x69, 0x065, VK_F14 ), K( 0x6a, 0x066, VK_F15 ), K( 0x6b, 0x067, VK_F16 ),
    K( 0x6c, 0x068, VK_F17 ), K( 0x6d, 0x069, VK_F18 ), K( 0x6e, 0x06a, VK_F19 ), K( 0x6f, 0x06b, VK_F20 ),
    K( 0x70, 0x06c, VK_F21 ), K( 0x71, 0x06d, VK_F22 ), K( 0x72, 0x06e, VK_F23 ), K( 0x73, 0x076, VK_F24 ),

    K( 0xe0, 0x01d, VK_LCONTROL ), K( 0xe1, 0x02a, VK_LSHIFT ),   K( 0xe2, 0x038, VK_LMENU ),
    K( 0xe3, 0x15b, VK_LWIN ),     K( 0xe4, 0x11d, VK_RCONTROL ), K( 0xe5, 0x036, VK_RSHIFT ),
    K( 0xe6, 0x138, VK_RMENU ),    K( 0xe7, 0x15c, VK_RWIN ),
};

#undef K


/* No window: the server sends the input to the foreground one. A hardware message does not wait for
 * a low-level hook, so nothing here waits for a thread of the program.
 *
 * Returns FALSE when the server did not get the input because the thread has been ended. The thread
 * goes on then until it gives input_mutex back, and this is what all functions below return too. */
static BOOL send_input( UINT flags, const INPUT *input, const struct raw_mouse *raw )
{
    return !NtUserSendHardwareInput( NULL, flags, input, (LPARAM)raw ) || !__wine_unix_thread_killed();
}


static BOOL send_key( UINT usage, BOOL down )
{
    const struct key_info *info;
    INPUT input = { .type = INPUT_KEYBOARD };

    if (usage >= ARRAY_SIZE(key_table)) return TRUE;
    info = &key_table[usage];
    if (!info->vkey) return TRUE;

    TRACE_(key)( "usage %#x vkey %#x scan %#x %s\n", usage, info->vkey, info->scan, down ? "down" : "up" );

    /* the form that winewayland.drv sends: with the prefix in the high byte, and the extended flag */
    input.ki.wVk = info->vkey;
    input.ki.wScan = (info->scan & 0x300) ? info->scan + 0xdf00 : info->scan;
    input.ki.dwFlags = KEYEVENTF_SCANCODE;
    if (info->scan & ~0xff) input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (!down) input.ki.dwFlags |= KEYEVENTF_KEYUP;
    return send_input( 0, &input, NULL );
}

static BOOL handle_key( const pp_wine_input_event_t *event )
{
    UINT usage = event->code;
    BOOL down = event->state != 0;

    if (usage >= ARRAY_SIZE(keys_down)) return TRUE;
    if (!send_key( usage, down )) return FALSE;
    keys_down[usage] = down;
    return TRUE;
}


/* Raw input wants the device's own counts, which the server only has when the sender gives them.
 * The motion is kept by win32u until something else is sent, and sent as one message. It goes with
 * the thread when that is ended before. */
static BOOL send_mouse( DWORD flags, int x, int y, DWORD data, const struct raw_mouse *raw )
{
    INPUT input = { .type = INPUT_MOUSE };

    input.mi.dx = x;
    input.mi.dy = y;
    input.mi.mouseData = data;
    input.mi.dwFlags = flags;
    return send_input( SEND_HWMSG_RAWINPUT, &input, raw );
}

static BOOL handle_mouse_button( const pp_wine_input_event_t *event )
{
    static const DWORD down_flags[] = { MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN,
                                        MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN };
    BOOL down = event->state != 0;
    DWORD flags, data = 0;
    UINT button = event->code;

    if (!button || button > ARRAY_SIZE(down_flags)) return TRUE;
    flags = down_flags[button - 1];
    /* every up flag is the down flag shifted by one bit */
    if (!down) flags <<= 1;
    if (button >= 4) data = button == 4 ? XBUTTON1 : XBUTTON2;

    /* before the program learns of it, and can move a window */
    if (down) __atomic_or_fetch( &buttons_down, 1 << (button - 1), __ATOMIC_SEQ_CST );
    if (!send_mouse( flags, 0, 0, data, NULL )) return FALSE;
    if (!down)
    {
        __atomic_and_fetch( &buttons_down, ~(1 << (button - 1)), __ATOMIC_SEQ_CST );
        __atomic_store_n( &picture_late, TRUE, __ATOMIC_SEQ_CST );
    }
    return TRUE;
}

/* A motion sets *moved, which has the drain end with a flush */
static BOOL handle_mouse( const pp_wine_input_event_t *event, BOOL *moved )
{
    switch (event->kind)
    {
    case PP_WINE_INPUT_MOUSE_MOVE:
    {
        struct raw_mouse raw;

        if (!event->x && !event->y) return TRUE;
        raw.count = 1;
        raw.data[0].x = event->x;
        raw.data[0].y = event->y;
        *moved = TRUE;
        return send_mouse( MOUSEEVENTF_MOVE, event->x, event->y, 0, &raw );
    }

    case PP_WINE_INPUT_MOUSE_POSITION:
    {
        /* the server takes pixels of the monitor, and the 16-bit range of the events spans the
         * layer, as NtUserSendInput maps it for MOUSEEVENTF_ABSOLUTE. A touch beside the picture
         * goes to its edge: at the place itself is another window or the desktop, which would take
         * the click, and a drag that leaves the picture still needs its moves and its release */
        int x = min( max( event->x, 0 ), PP_WINE_INPUT_POSITION_MAX );
        int y = min( max( event->y, 0 ), PP_WINE_INPUT_POSITION_MAX );
        struct iosdrv_picture picture;

        *moved = TRUE;
        iosdrv_get_picture( &picture );
        iosdrv_picture_to_monitor( &picture, x / 65536.0, y / 65536.0, &x, &y );
        return send_mouse( MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE, x, y, 0, NULL );
    }

    case PP_WINE_INPUT_MOUSE_BUTTON:
        return handle_mouse_button( event );

    case PP_WINE_INPUT_MOUSE_WHEEL:
        /* 120 per notch, as the program's messages count */
        if (event->y && !send_mouse( MOUSEEVENTF_WHEEL, 0, 0, event->y, NULL )) return FALSE;
        return !event->x || send_mouse( MOUSEEVENTF_HWHEEL, 0, 0, event->x, NULL );
    }
    return TRUE;
}


/* The host dropped events, so a release may be among them: nothing may stay held down */
static BOOL release_all(void)
{
    UINT i;

    for (i = 0; i < ARRAY_SIZE(keys_down); i++)
    {
        if (!keys_down[i]) continue;
        if (!send_key( i, FALSE )) return FALSE;
        keys_down[i] = 0;
    }
    for (i = 1; i <= 5; i++)
    {
        pp_wine_input_event_t event = { .struct_size = sizeof(event), .kind = PP_WINE_INPUT_MOUSE_BUTTON, .code = i };

        if (buttons_down & (1 << (i - 1)) && !handle_mouse_button( &event )) return FALSE;
    }
    return TRUE;
}

/* Whether the swapchain's window is less than the monitor, where the server keeps the pointer anyway */
static BOOL picture_is_part( struct iosdrv_picture *picture )
{
    SIZE size = iosdrv_monitor_size();

    iosdrv_get_picture( picture );
    return picture->window.left > 0 || picture->window.top > 0 ||
           picture->window.right < size.cx || picture->window.bottom < size.cy;
}

/* A motion can take the pointer out of a picture that is smaller than the monitor, where the player
 * does not see it. It goes back to the edge, which is no motion of the device: raw input learns
 * nothing of it. Between the window and one above it the pointer can stay, on its way from one to the
 * other, but a click there would go to another window, so it takes the pointer to the nearer one. */
static void keep_in_picture( BOOL click )
{
    struct iosdrv_picture picture;
    POINT pt;
    int x, y;

    if (!picture_is_part( &picture ) || !NtUserGetCursorPos( &pt )) return;
    x = pt.x;
    y = pt.y;
    if (click) iosdrv_picture_clamp( &picture, &x, &y );
    else iosdrv_picture_clamp_motion( &picture, &x, &y );
    if (x != pt.x || y != pt.y)
        send_mouse( MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_MOVE_NOCOALESCE, x, y, 0, NULL );
}

/* win32u keeps a motion until something else of the mouse follows. It goes out before a key, so
 * that the program gets both in their order, and at the end of a drain, before another thread's
 * drain could add to it. */
static void flush_motion( BOOL *moved )
{
    if (!*moved) return;
    send_mouse( MOUSEEVENTF_MOVE_NOCOALESCE, 0, 0, 0, NULL );
    keep_in_picture( FALSE );
    *moved = FALSE;
}

/* Whether the event takes the pointer to the nearer window. While a button is down it does not: a
 * window that is dragged follows the pointer, and would end elsewhere than the player let it go. */
static BOOL counts_in_picture( const pp_wine_input_event_t *event )
{
    if (event->kind == PP_WINE_INPUT_MOUSE_WHEEL) return !buttons_down;
    if (!event->state || !event->code || event->code > 5) return FALSE;
    /* its own bit is there already when the thread that sent it before was ended */
    return !(buttons_down & ~(1 << (event->code - 1)));
}

static BOOL handle_event( const pp_wine_input_event_t *event, BOOL *moved )
{
    struct iosdrv_picture picture;

    switch (event->kind)
    {
    case PP_WINE_INPUT_KEY:
        flush_motion( moved );
        return handle_key( event );
    case PP_WINE_INPUT_MOUSE_BUTTON:
    case PP_WINE_INPUT_MOUSE_WHEEL:
        /* a click counts where the pointer is once it is back in the picture */
        if (picture_is_part( &picture ))
        {
            flush_motion( moved );
            if (counts_in_picture( event )) keep_in_picture( TRUE );
        }
        /* fall through */
    case PP_WINE_INPUT_MOUSE_MOVE:
    case PP_WINE_INPUT_MOUSE_POSITION:
        cursor_late = TRUE;
        return handle_mouse( event, moved );
    }
    return TRUE;
}

/* Takes what the host has until it has nothing, with input_mutex and the signals blocked. The host
 * reports lost events once everything that was queued before them is out, so letting go of all keys
 * after this call's events is right. A loss can come without events and with more behind it.
 *
 * A thread that has been ended stops, and leaves the event that the server did not get and the rest
 * where the next thread finds them. It takes nothing more from the host either. */
static BOOL drain_input(void)
{
    uint32_t count, lost;
    BOOL moved = FALSE;

    for (;;)
    {
        while (events_pos < events_count)
        {
            /* the position goes first: an event that crashed its thread would crash the next one too */
            if (handle_event( &events[events_pos++], &moved )) continue;
            events_pos--;
            return FALSE;
        }
        if (events_lost && !release_all()) return FALSE;
        events_lost = FALSE;
        if (__wine_unix_thread_killed()) return FALSE;

        events_pos = events_count = count = lost = 0;
        if (bridge->drain_input( events, ARRAY_SIZE(events), &count, &lost )) break;
        if (!count && !lost) break;
        events_count = min( count, ARRAY_SIZE(events) );
        if (lost)
        {
            WARN( "the host dropped %u events\n", (unsigned int)lost );
            events_lost = TRUE;
        }
    }

    flush_motion( &moved );
    return TRUE;
}


/***********************************************************************
 *           iosdrv_process_input
 *
 * Runs in iosdrv_ProcessEvents, after the thread's pipe was emptied, so that a wake that comes
 * during the drain is seen by the next call. Only one thread drains; the others leave a note and
 * go on, since a thread that waited for the mutex could be the one that must run a hook for the
 * drain's own thread, or the same thread again. The owner looks at the note after it unlocked, so
 * that a note left while it ended is never lost. It still has the signals blocked then, and counts
 * one lock more: thread control ends a thread with a signal, a killed thread also leaves where it
 * gives its last lock back, and one that ended before the look would leave the note to nobody.
 *
 * An owner that has been ended can send nothing any more. It wakes the other threads instead, and
 * the first of them goes on where it stopped. Without another thread the events wait for the first
 * window of the next process, as they do in the host's queue.
 *
 * The cursor's layer follows last and without input_mutex, since a present can hold iosdrv_mutex
 * for long, and the keys must not wait for that.
 *
 * A thread that runs on after the end of its process takes nothing: the server no longer listens to
 * it, and the events are for the others.
 */
void iosdrv_process_input( struct iosdrv_process *process )
{
    BOOL mouse = FALSE, released = FALSE, killed = FALSE;
    sigset_t old_set;

    if (!bridge || iosdrv_process_ended( process )) return;

    __atomic_store_n( &drain_wanted, 1, __ATOMIC_SEQ_CST );
    iosdrv_block_signals( &old_set );
    __wine_unix_lock_enter();
    do
    {
        if (!unix_mutex_trylock( &input_mutex )) break;
        while (!killed && __atomic_exchange_n( &drain_wanted, 0, __ATOMIC_SEQ_CST )) killed = !drain_input();
        if (!killed)
        {
            mouse |= cursor_late;
            released |= __atomic_load_n( &picture_late, __ATOMIC_SEQ_CST );
            cursor_late = FALSE;
        }
        unix_mutex_unlock( &input_mutex );
    } while (!killed && __atomic_load_n( &drain_wanted, __ATOMIC_SEQ_CST ));
    if (killed) iosdrv_wake_threads();
    __wine_unix_lock_leave();
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );

    if (released)
    {
        /* a thread that is ended before it has the lock leaves the note to the next one, and with the
         * lock it is not ended. The note goes first, since a button can come up meanwhile */
        iosdrv_lock();
        if (__atomic_exchange_n( &picture_late, FALSE, __ATOMIC_SEQ_CST )) iosdrv_update_picture();
        iosdrv_unlock();
    }
    if (mouse) iosdrv_update_cursor_position( TRUE );
}


/* The bridge's input handler, on whichever thread of the app submits input, which is no thread of
 * Wine. It writes to the pipes and nothing else. */
static void input_handler( void *user_data )
{
    iosdrv_wake_threads();
}

BOOL iosdrv_init_input(void)
{
    sigset_t old_set;
    int ret;

    if (!(bridge = __wine_paneport_get_bridge())) return FALSE;

    /* The host takes a lock that its main thread takes too, so no thread ends inside the call. The
     * host holds that lock while the handler takes the lock of the pipe list, so this thread must
     * not hold the list's lock here. */
    iosdrv_block_signals( &old_set );
    ret = bridge->set_input_handler( input_handler, NULL );
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );

    if (ret)
    {
        ERR( "could not set the input handler, %d\n", ret );
        bridge = NULL;
        return FALSE;
    }
    return TRUE;
}
