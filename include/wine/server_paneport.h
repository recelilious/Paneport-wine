/*
 * The wineserver as a library, for Wine's single-process mode for Paneport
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

/*
 * In single-process mode the wineserver runs as a thread of the host's process. The build
 * makes it a shared library, wineserver.so, beside the wineserver program; ntdll's Unix side
 * loads it from Wine's bin folder and finds the entry points below with dlsym. This header is
 * internal to Wine: the host never includes it.
 *
 * In this mode the server never forks, execs, changes the process's current directory or
 * signal dispositions, never sends a signal, and never calls exit or _exit: when its last
 * process ends, or when it is told to stop, it saves the registry and returns from its thread's
 * body.
 *
 * The last process is the last one with the role _TITLE, or a launched Dock host that ends before
 * any such process ran. The processes that are left then are terminated, a Dock host that has made
 * itself a system process (ProcessWineMakeProcessSystem) at last: the event that it got for that is
 * set, and it has the time to end by itself that the initialization names. A stop treats it in the
 * same way.
 */

#ifndef __WINE_WINE_SERVER_PANEPORT_H
#define __WINE_WINE_SERVER_PANEPORT_H

struct context_data;

/* What a process is to the session, as the PP_WINE_ROLE_ values of paneport/wine_bridge.h say. */
#define WINE_PANEPORT_ROLE_TITLE     0  /* the server runs on for it */
#define WINE_PANEPORT_ROLE_DOCK_HOST 1  /* it starts the title */
#define WINE_PANEPORT_ROLE_HELPER    2  /* the title does not need it */

/* What ntdll passes to the server's initialization. */
struct wine_paneport_server_args
{
    unsigned int size;          /* sizeof(struct wine_paneport_server_args) */
    int          config_dir_fd; /* the prefix's folder, opened with O_DIRECTORY; the server keeps it */
    int          server_dir_fd; /* a folder of the server's own for temporary files, opened with
                                   O_DIRECTORY; the server keeps it */
    const char  *nls_dir;       /* the folder that holds the NLS files */
    int          debug_level;   /* the server's debug level, as its -d option sets it */
    unsigned int sign_off_ms;   /* how long a Dock host may run on when the session ends */

    /* Interrupts a thread of a client process as the server's SIGUSR1 (suspension, context,
     * system APCs) or SIGQUIT (termination) would, without sending a signal. tid is the thread's
     * Unix thread id as the client sent it: its Mach port name on macOS. Runs on the server's
     * thread. Returns one of the WINE_PANEPORT_THREAD_ values below. contexts has room for two
     * contexts, which WINE_PANEPORT_THREAD_IN_CALL fills with the native registers and those of a
     * 32-bit program, or is NULL when the server wants no registers. */
    int  (*interrupt_thread)( unsigned int tid, int sig, struct context_data *contexts );

    /* Hands a line of the server's diagnostics, such as a fatal error, to the host's log;
     * level is 0 debug, 1 info, 2 warning or 3 error. Any thread. */
    void (*log)( int level, const char *text );

    /* Reports that a client process ended, with the exit code that GetExitCodeProcess gives,
     * once its last thread is gone. client is the number that connect or the new_process request
     * gave the process, and process_id its Windows process id, or 0 when the server could not make
     * the process. Runs on the server's thread, once for each process that connect handed over and
     * for each that the new_process request made and that got a thread. */
    void (*process_ended)( unsigned int client, unsigned int process_id, unsigned int exit_code );
};

/* The importance, the distance of a Mach thread's base priority from the system's default, that a
 * guest thread has at a base priority of Windows. Each is that of a class of service: user
 * interactive, user initiated, default and utility. ntdll gives a thread that changes its own
 * priority the class. The server cannot give a class to a thread of its clients, so it sets the
 * importance when another thread changes the priority. In an app in the foreground no guest thread
 * gets above the server's own thread, which has the first class. The system gives other processes
 * less for a class, but not for an importance. */
#define WINE_PANEPORT_IMPORTANCE_INTERACTIVE  15
#define WINE_PANEPORT_IMPORTANCE_INITIATED    6
#define WINE_PANEPORT_IMPORTANCE_DEFAULT      0
#define WINE_PANEPORT_IMPORTANCE_UTILITY      (-11)

static inline int wine_paneport_importance( int base_priority )
{
    if (base_priority >= 2) return WINE_PANEPORT_IMPORTANCE_INTERACTIVE;  /* HIGHEST, TIME_CRITICAL */
    if (base_priority >= 0) return WINE_PANEPORT_IMPORTANCE_INITIATED;    /* NORMAL, ABOVE_NORMAL */
    if (base_priority == -1) return WINE_PANEPORT_IMPORTANCE_DEFAULT;     /* BELOW_NORMAL */
    return WINE_PANEPORT_IMPORTANCE_UTILITY;                              /* LOWEST, IDLE */
}

/* The names under which wineserver.so exports its entry points. */
#define WINE_PANEPORT_SERVER_INIT    "__wine_paneport_server_init"
#define WINE_PANEPORT_SERVER_RUN     "__wine_paneport_server_run"
#define WINE_PANEPORT_SERVER_CONNECT "__wine_paneport_server_connect"
#define WINE_PANEPORT_SERVER_STOP    "__wine_paneport_server_stop"
#define WINE_PANEPORT_SERVER_TERMINATE "__wine_paneport_server_terminate"

/* What interrupt_thread returns. */
#define WINE_PANEPORT_THREAD_GONE        0
/* The thread will take the interruption and answer with a request, as after a signal. */
#define WINE_PANEPORT_THREAD_INTERRUPTED 1
/* The same, but the thread does not take any interruption now: ask again soon. */
#define WINE_PANEPORT_THREAD_BUSY        2
/* The thread runs a system call and goes on with it, since it may hold a lock that the server needs,
 * such as the allocator's. It makes a select with its registers before it goes back to its program. */
#define WINE_PANEPORT_THREAD_IN_CALL     3

/* Sets the server up on the calling thread, before the server's thread exists: what the
 * wineserver program's main() does, without its master socket, signal handlers and limits.
 * It copies what it keeps of args. Returns 0, or -1 when the setup failed. */
typedef int (*wine_paneport_server_init_t)( const struct wine_paneport_server_args *args );

/* The body of the server's thread: runs the main loop until the server ends, then saves the
 * registry and returns. */
typedef void (*wine_paneport_server_run_t)( void *unused );

/* Gives the server one end of a connected socket pair, for a new client process whose ntdll
 * takes the other end as its server socket. client is a number other than 0 that the caller gives
 * no other process: a process may end before it has learned its Windows process id, so the server
 * reports its end under this number. role is what the process is to the session. Any thread. The
 * server takes the descriptor when it returns 0; it returns -1 when the server has ended, and
 * process_ended then reports nothing. */
typedef int (*wine_paneport_server_connect_t)( int fd, unsigned int client, unsigned int role );

/* Tells the server to terminate its processes, save the registry and end. Any thread; it
 * returns at once. */
typedef void (*wine_paneport_server_stop_t)( void );

/* Terminates the client process to which connect gave the number client, with exit_code, as
 * TerminateProcess does. Any thread, such as one of the host's; it returns at once, and
 * process_ended reports the end. A process that has ended already stays as it is. Returns 0, or -1
 * when the server has ended. */
typedef int (*wine_paneport_server_terminate_t)( unsigned int client, unsigned int exit_code );

#endif /* __WINE_WINE_SERVER_PANEPORT_H */
