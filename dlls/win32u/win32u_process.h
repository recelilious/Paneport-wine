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
#include "wine/unix_process.h"

#define MAX_WINPROCS  4096

typedef struct tagWINDOWPROC
{
    WNDPROC  procA;    /* ANSI window proc */
    WNDPROC  procW;    /* Unicode window proc */
} WINDOWPROC;

/* In single-process mode several Windows processes share this library and its globals, so what
 * belongs to one of them lives here. Each file keeps its upstream names for its members, as macros
 * that go through the calling thread's process; the members have other names than the macros, so
 * that the code that works on a given process, such as the one that frees it, can name them. */
struct win32u_process
{
    /* syscall.c */
    ULONG_PTR        addr_limit;    /* the highest address that a 32-bit program can use, or 0 */
    pthread_mutex_t  threads_lock;
    struct list      threads;       /* the user_thread_info of each thread, under threads_lock */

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

    /* winstation.c: views of the wineserver's shared objects, which are memory of the process */
    struct
    {
        struct list           blocks;            /* under session_lock */
        const session_shm_t  *header;            /* the first object of the section */
    } session;
};

/* the state of the calling thread's process; a thread that is no Windows thread must not ask */
static inline struct win32u_process *get_win32u_process(void)
{
    return get_unix_process()->libs[UNIX_PROCESS_WIN32U];
}

#define zero_bits      (get_win32u_process()->addr_limit)
#define user32_module  (get_win32u_process()->classes.user32)
#define shared_session (get_win32u_process()->session.header)

#endif /* __WINE_WIN32U_PROCESS_H */
