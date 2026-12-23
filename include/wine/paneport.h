/*
 * The entry points of Wine's single-process mode for Paneport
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
 * In single-process mode, the wineserver runs as a thread of the host's process and each
 * Windows process as a group of threads of it; nothing forks or execs. The native host of
 * Paneport loads ntdll's Unix library, finds the entry points below with dlsym, and calls them,
 * passing the table of paneport/wine_bridge.h, through which Wine reaches the host. This header
 * holds declarations, constants and struct layouts only, and it is the only header of Wine that
 * the host includes.
 *
 * Every entry point returns PP_WINE_OK or a negative PP_WINE_E_ status of
 * paneport/wine_bridge.h, and copies what it keeps of its arguments.
 */

#ifndef __WINE_WINE_PANEPORT_H
#define __WINE_WINE_PANEPORT_H

#include <stddef.h>
#include <stdint.h>

#include <paneport/wine_bridge.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The version of these declarations: 2 added the query of a process, 3 the session's
 * addresses, 4 the folders of a session, 5 sessions of 32-bit programs, 6 the working folder of
 * a launch, 7 the programs that a program starts. */
#define WINE_PANEPORT_ENTRY_VERSION 7

/* The architecture of a session's programs. A session of 32-bit programs also runs 64-bit ones:
 * the image decides, and the session's first program names the architecture. */
#define WINE_PANEPORT_ARCH_X86_64 1
#define WINE_PANEPORT_ARCH_I386   2

/* A range of addresses that the host reserved for the session, with inaccessible memory,
 * before anything else could take it. */
struct wine_paneport_reservation
{
    uint64_t    address;        /* a multiple of 64 KiB, above the low 4 GiB */
    uint64_t    size;           /* in bytes, a multiple of 64 KiB; 0 ends the list */
};

/*
 * Where a session finds Wine's files. The install layout is that of a Wine install: the Unix
 * libraries in <dll folder>/aarch64-unix/<module>.so, the PE modules in
 * <dll folder>/aarch64-windows, the server's library and the NLS files in the install's bin and
 * share folders, all found from the path of ntdll's own library. The framework layout is that of
 * an iOS app, where each Unix library is a framework of its own: wine_<module>.framework in
 * unix_folder, with its binary inside, named wine_<module>. The PE modules lie in
 * <pe_folder>/aarch64-windows and the NLS files in nls_folder, and the session names all three.
 */
#define WINE_PANEPORT_LAYOUT_INSTALL    0
#define WINE_PANEPORT_LAYOUT_FRAMEWORKS 1

/* A session. */
struct wine_paneport_session
{
    uint32_t    struct_size;    /* sizeof(struct wine_paneport_session); a host of version 2
                                   passes WINE_PANEPORT_SESSION_SIZE_V2 and one of version 3
                                   WINE_PANEPORT_SESSION_SIZE_V3, and their sessions have
                                   the install layout; one of version 4, 5 or 6 passes
                                   WINE_PANEPORT_SESSION_SIZE_V4, and its sessions block no
                                   program and know no helper */
    uint32_t    architecture;   /* WINE_PANEPORT_ARCH_X86_64 or _I386 */
    const char *prefix_folder;  /* absolute Unix path of the prefix's folder */
    const char *environment;    /* "NAME=value" strings, each NUL-terminated, ending with an
                                   empty string; or NULL */
    uint64_t    address_limit;  /* where the host's address space ends, when the host knows a
                                   lower end than the system reports; or 0 */
    uint64_t    address_budget; /* how many bytes of addresses the session may reserve for
                                   Windows code, the reservations below included; or 0 for
                                   the default, 8 GiB in a space of up to 64 GiB and 24 GiB
                                   in a larger one */
    const struct wine_paneport_reservation *reservations;
                                /* the ranges that the host reserved for the session, ending
                                   with a size of 0, which hold the preferred base of an EXE:
                                   Wine keeps them for the main image, then uses them as its
                                   own; or NULL */
    uint32_t    layout;         /* WINE_PANEPORT_LAYOUT_INSTALL or _FRAMEWORKS */
    uint32_t    reserved;       /* 0 */
    const char *pe_folder;      /* framework layout: absolute path of the folder that holds
                                   aarch64-windows; else NULL */
    const char *unix_folder;    /* framework layout: absolute path of the folder that holds the
                                   wine_<module>.framework folders; else NULL */
    const char *nls_folder;     /* framework layout: absolute path of the folder of the NLS files,
                                   which must be named nls; else NULL */
    const char *install_folder; /* the folder of the title's files as an absolute Windows path in
                                   UTF-8: the root of drive D: on the Direct path; or NULL,
                                   and then the two lists are empty */
    const char *blocked_programs;
                                /* the programs that no program of the session may start: paths
                                   relative to install_folder, each NUL-terminated, ending with an
                                   empty string, compared without case; or NULL */
    const char *helper_programs;
                                /* the programs that run as helpers, which don't keep the session:
                                   the same form; or NULL */
    uint32_t    title_share;    /* which WINE_PANEPORT_SHARE_ of the JIT pool the title's program
                                   gets: the one that the host launches, or the first one that a
                                   Dock host starts and that is no helper; 0 for _LARGE */
    uint32_t    program_share;  /* any other program's share, the Dock host's too; 0 for _MEDIUM */
    uint32_t    helper_share;   /* a helper's share; 0 for _SMALL */
    uint32_t    reserved2;      /* 0 */
};

/* The shares of the JIT pool that a process can get for the code that it generates. The room of a
 * share is kept free for the process, which may take more as long as there is room that is kept
 * for no other. When a share does not fit, the process gets a smaller one, and when the smallest
 * does not fit, it does not start. */
#define WINE_PANEPORT_SHARE_TINY   1  /*   4 MiB */
#define WINE_PANEPORT_SHARE_SMALL  2  /*  16 MiB */
#define WINE_PANEPORT_SHARE_MEDIUM 3  /*  52 MiB */
#define WINE_PANEPORT_SHARE_LARGE  4  /* 100 MiB */

/* The sizes of a session without the members of versions 3, 4 and 7. */
#define WINE_PANEPORT_SESSION_SIZE_V2 offsetof(struct wine_paneport_session, address_limit)
#define WINE_PANEPORT_SESSION_SIZE_V3 offsetof(struct wine_paneport_session, layout)
#define WINE_PANEPORT_SESSION_SIZE_V4 offsetof(struct wine_paneport_session, install_folder)

/*
 * What a launched program is to the session, which ends when the last process that keeps it has
 * ended. A title's program keeps it, and so does every process that one of the session's processes
 * starts, unless it is a helper. The Dock host starts the title and does not keep the session; as
 * long as no process that keeps it has run, the session ends with the launched program.
 */
#define WINE_PANEPORT_PROGRAM_TITLE     0
#define WINE_PANEPORT_PROGRAM_DOCK_HOST 1

/*
 * How long a Dock host may run on once the session begins to end, in milliseconds. A Dock host that
 * asked for it, with ProcessWineMakeProcessSystem, gets an event that is set then, and signs off
 * in that time. It is terminated when the time is over.
 */
#define WINE_PANEPORT_SIGN_OFF_MS 5000

/* A launch of a Windows program as a process of the session. */
struct wine_paneport_launch
{
    uint32_t    struct_size;    /* sizeof(struct wine_paneport_launch); a host of version 5 or
                                   older passes WINE_PANEPORT_LAUNCH_SIZE_V5, and its programs
                                   start in their own folders; one of version 6 passes
                                   WINE_PANEPORT_LAUNCH_SIZE_V6. Both launch titles' programs */
    int32_t     stdin_fd;       /* the program's standard input, or -1 for /dev/null */
    int32_t     stdout_fd;      /* its standard output, or -1 for /dev/null */
    int32_t     stderr_fd;      /* its standard error, or -1 for /dev/null */
    uint64_t    process;        /* the host's handle of the process, for the bridge's reports */
    const char *program_folder; /* absolute Unix path of the folder that a drive letter of its
                                   own maps for this process; or NULL */
    const char *program;        /* relative to program_folder, or a Windows path */
    const char *arguments;      /* strings, each NUL-terminated, ending with an empty string;
                                   or NULL */
    const char *working_folder; /* the folder that the program starts in: relative to
                                   program_folder, "." for program_folder itself, no name that
                                   Windows changes or refuses in a longer path, and at most 255
                                   WCHARs; or NULL for the folder that holds the program, which
                                   has the same limit then. NULL without a program_folder */
    uint32_t    kind;           /* WINE_PANEPORT_PROGRAM_TITLE or _DOCK_HOST */
    uint32_t    reserved;       /* 0 */
};

/* The sizes of a launch without the members of versions 6 and 7. */
#define WINE_PANEPORT_LAUNCH_SIZE_V5 offsetof(struct wine_paneport_launch, working_folder)
#define WINE_PANEPORT_LAUNCH_SIZE_V6 offsetof(struct wine_paneport_launch, kind)

/* The names under which ntdll's Unix library exports the entry points. */
#define WINE_PANEPORT_SESSION_START     "__wine_paneport_session_start"
#define WINE_PANEPORT_SESSION_STOP      "__wine_paneport_session_stop"
#define WINE_PANEPORT_PROCESS_LAUNCH    "__wine_paneport_process_launch"
#define WINE_PANEPORT_PROCESS_TERMINATE "__wine_paneport_process_terminate"
#define WINE_PANEPORT_PROCESS_QUERY     "__wine_paneport_process_query"

/* The states of a process that a query reports. */
#define WINE_PANEPORT_PROCESS_STARTING 1  /* the server knows it; its start is not reported yet */
#define WINE_PANEPORT_PROCESS_RUNNING  2  /* the bridge's process_started reported its start */
#define WINE_PANEPORT_PROCESS_EXITED   3  /* the bridge's process_exited reported its end */

/* What a query reports of a process. */
struct wine_paneport_process_state
{
    uint32_t    struct_size;    /* sizeof(struct wine_paneport_process_state) */
    uint32_t    state;          /* WINE_PANEPORT_PROCESS_STARTING, _RUNNING or _EXITED */
    uint32_t    exit_code;      /* its exit code once the state is _EXITED, else 0 */
};

/*
 * Starts the session on the host's main thread: keeps the bridge, prepares the prefix, sets the
 * wineserver up, and returns once the host created the server's thread through the bridge. The
 * server takes its first client when a launch connects. It runs once per process.
 */
typedef int32_t (*wine_paneport_session_start_t)( const pp_wine_bridge_t *bridge,
                                                  const struct wine_paneport_session *session );

/*
 * Begins the end of a session that has started, on any thread of the host, and returns at once.
 * From then on no program starts, and every process is terminated but a Dock host that asked for
 * the time to sign off, WINE_PANEPORT_SIGN_OFF_MS. After the last one the wineserver saves the
 * registry and ends its loop. The host then joins the threads that it created for the session.
 * A second call changes nothing, nor does it shorten that time.
 */
typedef int32_t (*wine_paneport_session_stop_t)( void );

/*
 * Launches a program as the session's process on a thread of its own, on any thread of the
 * host. It duplicates the descriptors that it keeps, and returns once the process's thread is
 * created; the bridge's process_started or process_exited follows.
 */
typedef int32_t (*wine_paneport_process_launch_t)( const struct wine_paneport_launch *launch );

/*
 * Terminates a process of the session with an exit code, on any thread of the host, as
 * TerminateProcess does, and returns once the termination is under way. It may wait for a lock, so
 * the host calls it without one of its own. It returns PP_WINE_E_INVALID_ARGUMENT for a process that
 * the runtime does not know: one of which nothing is left, or one that another process starts while
 * the bridge's register_process has not returned its handle yet, for which the host calls again.
 */
typedef int32_t (*wine_paneport_process_terminate_t)( uint64_t process, uint32_t exit_code );

/*
 * Queries a process of the session, on any thread of the host: whether the bridge has reported
 * its start and its end, and its exit code once it ended. It takes no lock, so the host may call
 * it while it holds one of its own. It returns PP_WINE_E_INVALID_ARGUMENT for a process that the
 * server does not know, such as one whose launch failed before it reached the server.
 */
typedef int32_t (*wine_paneport_process_query_t)( uint64_t process,
                                                  struct wine_paneport_process_state *state );

#ifdef __cplusplus
}
#endif

#endif /* __WINE_WINE_PANEPORT_H */
