/*
 * Ntdll Unix interface
 *
 * Copyright (C) 2020 Alexandre Julliard
 * Changed for Paneport on 2026-11-15: carries Wine merge request 11638 by trcrsired, rebased onto Wine 11.20, and adds __wine_jit_write_protect.
 * Changed for Paneport on 2026-11-28: adds the Unix calls of __wine_jit_get_write_address and __wine_jit_get_code_limit.
 * Changed for Paneport on 2026-12-22: adds the Unix call of __wine_watch_code, __wine_unwatch_code and __wine_get_lost_code_watch.
 * Changed for Paneport on 2026-12-22: adds the Unix call of __wine_paneport_take_steam_token.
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
 */

#ifndef __NTDLL_UNIXLIB_H
#define __NTDLL_UNIXLIB_H

#include "wine/unixlib.h"

struct _DISPATCHER_CONTEXT;

struct wine_dbg_write_params
{
    const char  *str;
    unsigned int len;
};

struct wine_server_fd_to_handle_params
{
    int          fd;
    unsigned int access;
    unsigned int attributes;
    HANDLE      *handle;
};

struct wine_server_handle_to_fd_params
{
    HANDLE        handle;
    unsigned int  access;
    int          *unix_fd;
    unsigned int *options;
};

struct wine_spawnvp_params
{
    char       **argv;
    int          wait;
};

struct load_so_dll_params
{
    UNICODE_STRING              nt_name;
    void                      **module;
};

struct unwind_builtin_dll_params
{
    ULONG                       type;
    struct _DISPATCHER_CONTEXT *dispatch;
    CONTEXT                    *context;
};

struct get_shared_user_data_params
{
    struct _KUSER_SHARED_DATA **data;
};

struct register_teb_ptr_params
{
    struct _TEB **teb_ptr;
};

struct get_current_teb_params
{
    struct _TEB **teb;
};

struct jit_write_protect_params
{
    BOOL enable;
};

struct jit_get_write_address_params
{
    const void *addr;
    SIZE_T      size;
    void      **write;
};

struct jit_get_code_limit_params
{
    SIZE_T *limit;
};

enum code_watch_op
{
    CODE_WATCH_SET,
    CODE_WATCH_CLEAR,
    CODE_WATCH_GET_LOST,
};

struct code_watch_params
{
    enum code_watch_op op;
    void             **addr;
    SIZE_T            *size;
};

struct paneport_take_steam_token_params
{
    void  *buffer;
    ULONG  capacity;
    ULONG *size;
};

enum ntdll_unix_funcs
{
    unix_load_so_dll,
    unix_unwind_builtin_dll,
    unix_wine_dbg_write,
    unix_wine_server_call,
    unix_wine_server_fd_to_handle,
    unix_wine_server_handle_to_fd,
    unix_wine_spawnvp,
    unix_system_time_precise,
    unix_get_shared_user_data,
    unix_register_teb_ptr,
    unix_get_current_teb,
    unix_jit_write_protect,
    unix_jit_get_write_address,
    unix_jit_get_code_limit,
    unix_code_watch,
    unix_paneport_take_steam_token,
};

extern unixlib_handle_t __wine_unixlib_handle;

#endif /* __NTDLL_UNIXLIB_H */
