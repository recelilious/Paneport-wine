/*
 * What win32u keeps for one Windows process, for Paneport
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

#ifndef __WINE_WIN32U_PROCESS_H
#define __WINE_WIN32U_PROCESS_H

#include "wine/list.h"
#include "wine/rbtree.h"
#include "wine/unix_process.h"

#define MAX_WINPROCS  4096

typedef struct tagWINDOWPROC
{
    WNDPROC  procA;    /* ANSI window proc */
    WNDPROC  procW;    /* Unicode window proc */
} WINDOWPROC;

struct font_handle_entry
{
    struct gdi_font *font;
    WORD generation; /* generation count for reusing handle values */
};

/* In single-process mode several Windows processes share this library and its globals, so what
 * belongs to one of them lives here. Each file keeps its upstream names for its members, as macros
 * that go through the calling thread's process; the members have other names than the macros, so
 * that the code that works on a given process, such as the one that frees it, can name them.
 *
 * A thread that has been ended goes on while it holds a lock, and all its calls fail. What the
 * processes share must not keep the result of such a call, so the code that sets a value for all of
 * them asks __wine_unix_thread_killed() first and leaves the value to the next thread. */
struct win32u_process
{
    /* syscall.c */
    ULONG_PTR        addr_limit;    /* the highest address that a 32-bit program can use, or 0 */
    pthread_mutex_t  threads_lock;
    struct list      threads;       /* the user_thread_info of each thread, under threads_lock */

    /* sysparams.c: what user_lock() takes. It is recursive, and guards the windows, classes, menus,
     * cursors and DCEs. */
    pthread_mutex_t  user_lock;

    /* class.c */
    struct class_process
    {
        struct unix_once init_once;        /* of init_user */
        struct unix_once builtin_once;     /* of the builtin classes */
        ATOM             atoms[NTUSER_NB_PROCS];  /* of the builtin classes; 0 until one is registered */
        struct list      list;             /* the classes of the process, under the user lock */
        HINSTANCE        user32;           /* the module of the process's user32 */
        pthread_mutex_t  winprocs_lock;    /* taken to add a window procedure */
        UINT             winprocs_used;
        WINDOWPROC       winprocs[MAX_WINPROCS];  /* they point at the process's code */
    } classes;

    /* gdiobj.c: the table is memory of the process, which its PEB points at */
    struct gdi_process
    {
        pthread_mutex_t    lock;    /* recursive; guards the table and its objects */
        GDI_SHARED_MEMORY *table;
        GDI_HANDLE_ENTRY  *first_free;
        GDI_HANDLE_ENTRY  *first_unused;
    } gdi;

    /* dc.c */
    struct
    {
        pthread_mutex_t attr_lock;
        struct list     attr_buckets;  /* the pools of DC_ATTR, which are memory of the process */
    } dc;

    /* font.c, under its font_lock, which also guards the font backend that the processes share. Each
     * process has its own lists of the installed fonts: it can add fonts that no other one may use,
     * and such a font can take the place of an installed one. */
    struct font_process
    {
        HKEY                       user_key;       /* HKEY_CURRENT_USER */
        HKEY                       settings_key;
        HKEY                       cache_key;
        CPTABLEINFO                utf8, oem, ansi;  /* the last two are those of the PEB */
        CPTABLEINFO                cptables[100];  /* the others that were asked for; views */
        const NLS_LOCALE_HEADER   *locales;        /* a view */
        int                        charset_flags;  /* -1 until they are read */
        WCHAR                      roman[LF_FACESIZE];  /* the default families, which sort first */
        WCHAR                      modern[LF_FACESIZE];
        WCHAR                      swiss[LF_FACESIZE];
        struct wine_rb_tree        families;       /* by name, and by the other name */
        struct wine_rb_tree        families_second;
        struct wine_rb_tree        faces;          /* by full name */
        struct list                substitutes;
        struct list                links;
        struct list                memory_fonts;   /* the copies of the fonts added from memory */
        struct font_handle_entry   handles[5000];  /* of the realized fonts */
        struct font_handle_entry  *free_handle;
        struct font_handle_entry  *unused_handle;
        struct list                realized;       /* all realized fonts */
        struct list                unused;         /* those that no DC uses */
        unsigned int               unused_count;
        DWORD                      last_cache_num;
    } fonts;

    /* dibdrv/graphics.c: the glyphs that were drawn, by the name and size of their font. Another
     * process may have another font of the same name. */
    struct
    {
        pthread_mutex_t lock;
        struct list     fonts;
    } glyphs;

    /* sysparams.c. The values of the system parameters are the session's, but the registry keys that
     * they are read through and the GDI objects that are made for them are the process's. */
    struct sysparams_process
    {
        LONG            dpi_awareness;     /* the DPI awareness context of the process */
        DWORD           layout;
        HKEY            video, device_enum, control, config, volatile_base;
        HKEY            param_keys[11];    /* one for each enum parameter_key */
        HKEY            volatile_keys[11];
        BOOL            modeset;           /* the options that a program can have of its own */
        BOOL            decorated;
        BOOL            grab;              /* whether it may clip the cursor, and does in full screen */
        BOOL            grab_screen;
        UINT64          thunk_callback;    /* a function of the process's user32 */
        RECT            work_rect;         /* in the DPI of the thread that asked first */
        char            loaded_params[1];  /* one for each enum spi_index */
        pthread_mutex_t dc_lock;           /* guards the next three */
        HDC             screen_dc;
        HBITMAP         screen_bitmap;
        RECT            screen_rect;       /* the size of screen_bitmap */
        LONG64          color_brushes[31]; /* one for each system color: the handle in the low half, */
        LONG64          color_pens[31];    /* the color that it was made for in the high half */
        HBRUSH          pattern_brush;
        int             base_unit_x, base_unit_y;
        DWORD           exiting_tid;
    } sysparams;

    /* sysparams.c: the display devices, as the process last read them from the registry. There all
     * processes share them: the one that changes the devices or a mode writes them and raises the
     * serial of the window station, and the others then read them again. */
    struct display_process
    {
        pthread_mutex_t lock;              /* guards the others */
        struct list     gpu_list;
        struct list     source_list;
        struct list     monitor_list;
        INT64           query_time;        /* of the last change that the process has read */
        UINT64          update_serial;     /* the window station's serial at that time */
    } display;

    /* driver.c */
    BOOL                driver_checked;    /* the process has looked for a display that came late */

    /* d3dkmt.c */
    struct
    {
        pthread_mutex_t        lock;       /* guards the others */
        struct list            sources;    /* the outputs that devices of the process own */
        struct d3dkmt_object **table;      /* the objects by local handle, a number of the process */
        struct d3dkmt_object **table_end;
        struct d3dkmt_object **table_next; /* where to look for a free entry */
    } d3dkmt;

    /* dce.c */
    struct dce_process
    {
        struct list     dces;           /* they own DCs of the process; under the user lock */
        pthread_mutex_t surfaces_mutex; /* guards the next two */
        struct list     surfaces;       /* of the top-level windows; their bitmaps are GDI objects */
        DWORD           idle_time;      /* when a thread of the process last found no message */
        HWND            locked;         /* the window of LockWindowUpdate */
    } dce;

    /* window.c */
    struct
    {
        volatile unsigned int startup_flags;  /* from STARTUPINFO; the first ShowWindow clears one */
        unsigned int          startup_show;
        pthread_mutex_t       clients_lock;      /* guards the client surfaces */
        struct list           used_clients;      /* non-owning used client surfaces */
        struct list           unused_clients;    /* owning unused client surfaces */
        /* What a user handle of the process stands for, and its type. A handle is unique in the
         * session, but its slot is used again, so each process has a table of its own. */
        void                 *objects[MAX_USER_HANDLES];
        BYTE                  object_types[MAX_USER_HANDLES];
    } windows;

    /* clipboard.c */
    struct
    {
        pthread_mutex_t lock;              /* guards the lists, also over the requests they follow */
        struct list     formats;           /* the data that the process has a handle of its own for */
        struct list     stale_formats;     /* replaced since; freed when the clipboard is emptied */
    } clipboard;

    /* cursoricon.c */
    struct
    {
        struct list icons;                 /* the shared ones of its modules; under the user lock */
        LONG        was_set;               /* whether the process has set a cursor */
    } cursors;

    /* defwnd.c: whether the release of F10 or Alt opens the menu */
    struct
    {
        short f10;
        short alt;
    } menu_keys;

    /* imm.c */
    struct
    {
        pthread_mutex_t lock;              /* guards the lists */
        struct list     threads;           /* the imm_thread_data of each thread */
        struct list     updates;           /* those that the driver has sent to its windows */
        UINT            last_update;       /* the number of the last one */
        BOOL            disabled;          /* for all threads */
    } imm;

    /* input.c */
    struct
    {
        LONG mouse_in_pointer;             /* -1 until the process chooses, which it does once */
        struct
        {
            HBITMAP      bitmap;
            unsigned int timeout;
        } text_cursor;
    } input;

    /* menu.c: what the process tracks, which is one menu at a time, and what it draws menus with */
    struct menu_process
    {
        HWND    popup;                     /* the window and the menu that the tracking began with */
        HMENU   popup_menu;
        BOOL    exit;                      /* ends the tracking */
        SIZE    char_size;
        UINT    item_height;               /* the default for an item that the owner draws */
        HFONT   font, font_bold;
        HBITMAP arrow, close;
    } menus;

    /* message.c: the last press of a mouse button, to find double clicks */
    MSG last_click;

    /* palette.c */
    struct
    {
        HPALETTE primary;
        HPALETTE realized;                 /* the last one that was realized */
    } palettes;

    /* rawinput.c */
    struct
    {
        pthread_mutex_t lock;              /* guards the others */
        RAWINPUTDEVICE *registered;        /* what the process wants to get, sorted by usage */
        unsigned int    registered_count;
        struct list     devices;           /* each has a file handle of the process */
        unsigned int    last_check;        /* when the list was made */
    } rawinput;

    /* scroll.c: the scroll bar that the mouse drags or holds */
    struct scroll_process
    {
        struct SCROLL_TRACKING_INFO info;
        BOOL  moving;                      /* whether the moving thumb is shown */
        BOOL  timer;                       /* whether the timer of the repetition runs */
        POINT point;                       /* where the last event was, for the timer's */
        UINT  thumb_pos;                   /* where the thumb was when the tracking began */
        int   click_pos;                   /* where in the bar the button was pressed, */
        int   mouse_pos;                   /* and where the last event was */
    } scroll;

    /* winstation.c: views of the wineserver's shared objects, which are memory of the process */
    struct
    {
        pthread_mutex_t       lock;
        struct list           blocks;            /* under the lock */
        const session_shm_t  *header;            /* the first object of the section */
    } session;
};

/* the state of the calling thread's process; a thread that is no Windows thread must not ask */
static inline struct win32u_process *get_win32u_process(void)
{
    return get_unix_process()->libs[UNIX_PROCESS_WIN32U];
}

#define zero_bits           (get_win32u_process()->addr_limit)
#define user32_module       (get_win32u_process()->classes.user32)
#define shared_session      (get_win32u_process()->session.header)
#define hkcu_key            (get_win32u_process()->fonts.user_key)
#define ansi_cp             (get_win32u_process()->fonts.ansi)
#define emulate_modeset     (get_win32u_process()->sysparams.modeset)
#define decorated_mode      (get_win32u_process()->sysparams.decorated)
#define grab_pointer        (get_win32u_process()->sysparams.grab)
#define grab_fullscreen     (get_win32u_process()->sysparams.grab_screen)
#define thunk_lock_callback (get_win32u_process()->sysparams.thunk_callback)

/* font.c */
extern void init_font_process( struct font_process *fonts );

/* The parts of __wine_unix_process_reap. The last thread of the given process has left, and the
 * calling thread belongs to no process. So they name the members of the given state, never the
 * macros above, take no lock that belongs to it, and neither call the server nor touch a TEB. The
 * memory that the process had for itself is still there, and is freed after them. */
struct window_surface;

extern BOOL free_process_fonts( struct win32u_process *process );
extern void free_process_threads( struct win32u_process *process );
extern void free_process_user_objects( struct win32u_process *process );
extern void free_process_dces( struct win32u_process *process );
extern void free_process_surface( struct window_surface *surface );
extern void free_process_classes( struct win32u_process *process );
extern void free_process_gdi_objects( struct win32u_process *process );
extern void free_process_dc_attrs( struct win32u_process *process );
extern void free_process_glyphs( struct win32u_process *process );
extern void free_process_session_blocks( struct win32u_process *process );
extern void free_process_clipboard( struct win32u_process *process );
extern void free_process_imm( struct win32u_process *process );
extern void free_process_rawinput( struct win32u_process *process );
extern void free_process_d3dkmt( struct win32u_process *process );
extern void free_process_display( struct win32u_process *process );

#endif /* __WINE_WIN32U_PROCESS_H */
