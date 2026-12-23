/*
 * nsiproxy.sys
 *
 * Copyright 2021 Huw Davies
 * Changed for Paneport on 2026-12-22 and 2026-12-23: answers nsi.dll inside the process in single-process mode, and leaves out change notifications in the iOS build.
 * Changed for Paneport on 2026-12-23: reads the caller's buffer before it blocks signals.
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
#if 0
#pragma makedep unix
#endif

#include "config.h"
#include <stdarg.h>
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/socket.h>
#include <limits.h>
#ifdef HAVE_LINUX_RTNETLINK_H
#include <linux/rtnetlink.h>
#endif
#ifdef __APPLE__
#include <TargetConditionals.h>
#if !TARGET_OS_IPHONE  /* the iPhoneOS SDK has no sys/kern_event.h */
#define USE_KERNEL_EVENTS
#include <sys/ioctl.h>
#include <sys/kern_event.h>
#endif
#endif

#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "winioctl.h"
#include "ddk/wdm.h"
#include "ifdef.h"
#define __WINE_INIT_NPI_MODULEID
#define USE_WS_PREFIX
#include "netiodef.h"
#include "wine/nsi.h"
#include "wine/debug.h"
#include "wine/unixlib.h"
#include "wine/unix_paneport.h"
#include "unix_private.h"
#include "nsiproxy_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(nsi);

static const struct module *modules[] =
{
    &ndis_module,
    &ipv4_module,
    &ipv6_module,
    &tcp_module,
    &udp_module,
};

static const struct module_table *get_module_table( const NPI_MODULEID *id, UINT table )
{
    const struct module_table *entry;
    int i;

    for (i = 0; i < ARRAY_SIZE(modules); i++)
        if (NmrIsEqualNpiModuleId( modules[i]->module, id ))
            for (entry = modules[i]->tables; entry->table != ~0u; entry++)
                if (entry->table == table) return entry;

    return NULL;
}

NTSTATUS nsi_enumerate_all_ex( struct nsi_enumerate_all_ex *params )
{
    const struct module_table *entry = get_module_table( params->module, params->table );
    UINT sizes[4] = { params->key_size, params->rw_size, params->dynamic_size, params->static_size };
    void *data[4] = { params->key_data, params->rw_data, params->dynamic_data, params->static_data };
    int i;

    if (!entry || !entry->enumerate_all)
    {
        WARN( "table not found\n" );
        return STATUS_INVALID_PARAMETER;
    }

    for (i = 0; i < ARRAY_SIZE(sizes); i++)
    {
        if (!sizes[i]) data[i] = NULL;
        else if (sizes[i] != entry->sizes[i]) return STATUS_INVALID_PARAMETER;
    }

    return entry->enumerate_all( data[0], sizes[0], data[1], sizes[1], data[2], sizes[2], data[3], sizes[3], &params->count );
}

NTSTATUS nsi_get_all_parameters_ex( struct nsi_get_all_parameters_ex *params )
{
    const struct module_table *entry = get_module_table( params->module, params->table );
    void *rw = params->rw_data;
    void *dyn = params->dynamic_data;
    void *stat = params->static_data;

    if (!entry || !entry->get_all_parameters)
    {
        WARN( "table not found\n" );
        return STATUS_INVALID_PARAMETER;
    }

    if (params->key_size != entry->sizes[0]) return STATUS_INVALID_PARAMETER;
    if (!params->rw_size) rw = NULL;
    else if (params->rw_size != entry->sizes[1]) return STATUS_INVALID_PARAMETER;
    if (!params->dynamic_size) dyn = NULL;
    else if (params->dynamic_size != entry->sizes[2]) return STATUS_INVALID_PARAMETER;
    if (!params->static_size) stat = NULL;
    else if (params->static_size != entry->sizes[3]) return STATUS_INVALID_PARAMETER;

    return entry->get_all_parameters( params->key, params->key_size, rw, params->rw_size,
                                      dyn, params->dynamic_size, stat, params->static_size );
}

NTSTATUS nsi_get_parameter_ex( struct nsi_get_parameter_ex *params )
{
    const struct module_table *entry = get_module_table( params->module, params->table );

    if (!entry || !entry->get_parameter)
    {
        WARN( "table not found\n" );
        return STATUS_INVALID_PARAMETER;
    }

    if (params->param_type > 2) return STATUS_INVALID_PARAMETER;
    if (params->key_size != entry->sizes[0]) return STATUS_INVALID_PARAMETER;
    if (params->data_offset + params->data_size > entry->sizes[params->param_type + 1])
        return STATUS_INVALID_PARAMETER;
    return entry->get_parameter( params->key, params->key_size, params->param_type,
                                 params->data, params->data_size, params->data_offset );
}

static NTSTATUS unix_nsi_enumerate_all_ex( void *args )
{
    struct nsi_enumerate_all_ex *params = (struct nsi_enumerate_all_ex *)args;
    return nsi_enumerate_all_ex( params );
}

static NTSTATUS unix_nsi_get_all_parameters_ex( void *args )
{
    struct nsi_get_all_parameters_ex *params = (struct nsi_get_all_parameters_ex *)args;
    return nsi_get_all_parameters_ex( params );
}

static NTSTATUS unix_nsi_get_parameter_ex( void *args )
{
    struct nsi_get_parameter_ex *params = (struct nsi_get_parameter_ex *)args;
    return nsi_get_parameter_ex( params );
}

#if defined(HAVE_LINUX_RTNETLINK_H) || defined(USE_KERNEL_EVENTS)
static struct
{
    const NPI_MODULEID *module;
    UINT32 table;
}
queued_notifications[256];
static unsigned int queued_notification_count;

static NTSTATUS add_notification( const NPI_MODULEID *module, UINT32 table )
{
    unsigned int i;

    for (i = 0; i < queued_notification_count; ++i)
        if (queued_notifications[i].module == module && queued_notifications[i].table == table) return STATUS_SUCCESS;
    if (queued_notification_count == ARRAY_SIZE(queued_notifications))
    {
        ERR( "Notification queue full.\n" );
        return STATUS_NO_MEMORY;
    }
    queued_notifications[i].module = module;
    queued_notifications[i].table = table;
    ++queued_notification_count;
    return STATUS_SUCCESS;
}

#if defined(HAVE_LINUX_RTNETLINK_H)
static NTSTATUS poll_events(void)
{
    static int netlink_fd = -1;
    char buffer[PIPE_BUF];
    struct nlmsghdr *nlh;
    NTSTATUS status;
    int len;

    if (netlink_fd == -1)
    {
        struct sockaddr_nl addr;

        if ((netlink_fd = socket( PF_NETLINK, SOCK_RAW, NETLINK_ROUTE )) == -1)
        {
            ERR( "netlink socket creation failed, errno %d.\n", errno );
            return STATUS_NOT_IMPLEMENTED;
        }

        memset( &addr, 0, sizeof(addr) );
        addr.nl_family = AF_NETLINK;
        addr.nl_groups = RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR;
        if (bind( netlink_fd, (struct sockaddr *)&addr, sizeof(addr) ) == -1)
        {
            close( netlink_fd );
            netlink_fd = -1;
            ERR( "bind failed, errno %d.\n", errno );
            return STATUS_NOT_IMPLEMENTED;
        }
    }

    while (1)
    {
        len = recv( netlink_fd, buffer, sizeof(buffer), 0 );
        if (len <= 0)
        {
            if (errno == EINTR) continue;
            ERR( "error receivng, len %d, errno %d.\n", len, errno );
            return STATUS_UNSUCCESSFUL;
        }
        for (nlh = (struct nlmsghdr *)buffer; NLMSG_OK(nlh, len); nlh = NLMSG_NEXT(nlh, len))
        {
            if (nlh->nlmsg_type == NLMSG_DONE) break;
            if (nlh->nlmsg_type == RTM_NEWADDR || nlh->nlmsg_type == RTM_DELADDR)
            {
                struct ifaddrmsg *addrmsg = (struct ifaddrmsg *)(nlh + 1);
                const NPI_MODULEID *module;

                if (addrmsg->ifa_family == AF_INET)       module = &NPI_MS_IPV4_MODULEID;
                else if (addrmsg->ifa_family == AF_INET6) module = &NPI_MS_IPV6_MODULEID;
                else
                {
                    WARN( "Unknown addrmsg->ifa_family %d.\n", addrmsg->ifa_family );
                    continue;
                }
                if ((status = add_notification( module, NSI_IP_UNICAST_TABLE))) return status;
            }
        }
        if (queued_notification_count) break;
    }
    return STATUS_SUCCESS;
}
#elif defined(USE_KERNEL_EVENTS)
static NTSTATUS poll_events(void)
{
    static int sock = -1;

    if (sock == -1)
    {
        static const struct kev_request req =
        {
            .vendor_code = KEV_VENDOR_APPLE,
            .kev_class = KEV_NETWORK_CLASS,
            .kev_subclass = KEV_ANY_SUBCLASS,
        };

        if ((sock = socket( PF_SYSTEM, SOCK_RAW, SYSPROTO_EVENT )) == -1)
        {
            ERR( "PF_SYSTEM socket creation failed, errno %d.\n", errno );
            return STATUS_NOT_IMPLEMENTED;
        }

        if (ioctl( sock, SIOCSKEVFILT, &req ) == -1)
        {
            close( sock );
            sock = -1;
            ERR( "SIOCSKEVFILT failed, errno %d.\n", errno );
            return STATUS_NOT_IMPLEMENTED;
        }
    }

    while (1)
    {
        struct kern_event_msg msg;
        NTSTATUS status;
        int len;

        len = recv( sock, &msg, sizeof(msg), 0 );
        if (len < sizeof(msg))
        {
            if (errno == EINTR) continue;
            ERR( "error receiving, len %d, errno %d.\n", len, errno );
            return STATUS_UNSUCCESSFUL;
        }

        if (msg.kev_subclass == KEV_INET_SUBCLASS)
        {
            switch (msg.event_code)
            {
                case KEV_INET_NEW_ADDR:
                case KEV_INET_CHANGED_ADDR:
                case KEV_INET_ADDR_DELETED:
                    if ((status = add_notification( &NPI_MS_IPV4_MODULEID, NSI_IP_UNICAST_TABLE))) return status;
                    break;
            }
        }
        else if (msg.kev_subclass == KEV_INET6_SUBCLASS)
        {
            switch (msg.event_code)
            {
                case KEV_INET6_NEW_USER_ADDR:
                case KEV_INET6_CHANGED_ADDR:
                case KEV_INET6_ADDR_DELETED:
                case KEV_INET6_NEW_LL_ADDR:
                case KEV_INET6_NEW_RTADV_ADDR:
                    if ((status = add_notification( &NPI_MS_IPV6_MODULEID, NSI_IP_UNICAST_TABLE))) return status;
                    break;
            }
        }
        if (queued_notification_count) break;
    }

    return STATUS_SUCCESS;
}
#endif

static NTSTATUS unix_nsi_get_notification( void *args )
{
    struct nsi_get_notification_params *params = (struct nsi_get_notification_params *)args;
    NTSTATUS status;

    if (!queued_notification_count && (status = poll_events())) return status;
    assert( queued_notification_count );
    params->module = *queued_notifications[0].module;
    params->table = queued_notifications[0].table;
    --queued_notification_count;
    memmove( queued_notifications, queued_notifications + 1, sizeof(*queued_notifications) * queued_notification_count );
    return STATUS_SUCCESS;
}
#else
static NTSTATUS unix_nsi_get_notification( void *args )
{
    return STATUS_NOT_IMPLEMENTED;
}
#endif

/* Paneport's single-process mode has no driver host. There nsi.dll makes the ioctls that have no
 * asynchronous part as a Unix call, with the same buffers as in device.c. */

static NTSTATUS in_process_enumerate_all( const struct nsiproxy_enumerate_all *in, UINT in_size,
                                          BYTE *out, UINT out_size )
{
    struct nsi_enumerate_all_ex params = { 0 };
    ULONGLONG size;
    NTSTATUS status;

    if (in_size != sizeof(*in)) return STATUS_INVALID_PARAMETER;

    size = (ULONGLONG)in->key_size + in->rw_size + in->dynamic_size + in->static_size;
    if (out_size < sizeof(UINT) || (in->count && size > (out_size - sizeof(UINT)) / in->count))
        return STATUS_INVALID_PARAMETER;

    params.module = &in->module;
    params.table = in->table;
    params.first_arg = in->first_arg;
    params.second_arg = in->second_arg;
    params.key_data = out + sizeof(UINT);
    params.key_size = in->key_size;
    params.rw_data = (BYTE *)params.key_data + in->key_size * in->count;
    params.rw_size = in->rw_size;
    params.dynamic_data = (BYTE *)params.rw_data + in->rw_size * in->count;
    params.dynamic_size = in->dynamic_size;
    params.static_data = (BYTE *)params.dynamic_data + in->dynamic_size * in->count;
    params.static_size = in->static_size;
    params.count = in->count;

    status = nsi_enumerate_all_ex( &params );
    if (status == STATUS_SUCCESS || status == STATUS_BUFFER_OVERFLOW) *(UINT *)out = params.count;
    return status;
}

static NTSTATUS in_process_get_all_parameters( const struct nsiproxy_get_all_parameters *in, UINT in_size,
                                               BYTE *out, UINT out_size )
{
    struct nsi_get_all_parameters_ex params = { 0 };

    if (in_size < offsetof( struct nsiproxy_get_all_parameters, key[0] ) ||
        in_size - offsetof( struct nsiproxy_get_all_parameters, key[0] ) < in->key_size)
        return STATUS_INVALID_PARAMETER;
    if (out_size < (ULONGLONG)in->rw_size + in->dynamic_size + in->static_size) return STATUS_INVALID_PARAMETER;

    params.module = &in->module;
    params.table = in->table;
    params.first_arg = in->first_arg;
    params.key = in->key;
    params.key_size = in->key_size;
    params.rw_data = out;
    params.rw_size = in->rw_size;
    params.dynamic_data = out + in->rw_size;
    params.dynamic_size = in->dynamic_size;
    params.static_data = out + in->rw_size + in->dynamic_size;
    params.static_size = in->static_size;

    return nsi_get_all_parameters_ex( &params );
}

static NTSTATUS in_process_get_parameter( const struct nsiproxy_get_parameter *in, UINT in_size,
                                          BYTE *out, UINT out_size )
{
    struct nsi_get_parameter_ex params = { 0 };

    if (in_size < offsetof( struct nsiproxy_get_parameter, key[0] ) ||
        in_size - offsetof( struct nsiproxy_get_parameter, key[0] ) < in->key_size)
        return STATUS_INVALID_PARAMETER;

    params.module = &in->module;
    params.table = in->table;
    params.first_arg = in->first_arg;
    params.key = in->key;
    params.key_size = in->key_size;
    params.param_type = in->param_type;
    params.data = out;
    params.data_size = out_size;
    params.data_offset = in->data_offset;

    return nsi_get_parameter_ex( &params );
}

static NTSTATUS unix_nsi_in_process_init( void *args )
{
    return __wine_paneport_get_bridge() ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

static NTSTATUS in_process_ioctl( const struct nsiproxy_in_process_ioctl_params *params, const void *user_in,
                                  void *user_out )
{
    void *in, *out;
    sigset_t blocked, old;
    NTSTATUS status;

    if (!__wine_paneport_get_bridge()) return STATUS_NOT_SUPPORTED;

    /* The caller's buffers may be bad, and a fault leaves this call at once, so the one is read first and
     * the other is written last, while no signal is blocked and no lock is held. */
    if (!(in = malloc( max( params->in_size, 1 )))) return STATUS_NO_MEMORY;
    memcpy( in, user_in, params->in_size );
    if (!(out = calloc( 1, max( params->out_size, 1 ))))
    {
        free( in );
        return STATUS_NO_MEMORY;
    }

    /* All processes of the app share the list of interfaces and its lock, so no thread may be
     * suspended or ended while it holds that lock: the signals that do so wait. */
    sigemptyset( &blocked );
    sigaddset( &blocked, SIGQUIT );
    sigaddset( &blocked, SIGUSR1 );
    sigaddset( &blocked, SIGUSR2 );
    pthread_sigmask( SIG_BLOCK, &blocked, &old );

    switch (params->code)
    {
    case IOCTL_NSIPROXY_WINE_ENUMERATE_ALL:
        status = in_process_enumerate_all( in, params->in_size, out, params->out_size );
        break;
    case IOCTL_NSIPROXY_WINE_GET_ALL_PARAMETERS:
        status = in_process_get_all_parameters( in, params->in_size, out, params->out_size );
        break;
    case IOCTL_NSIPROXY_WINE_GET_PARAMETER:
        status = in_process_get_parameter( in, params->in_size, out, params->out_size );
        break;
    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    pthread_sigmask( SIG_SETMASK, &old, NULL );

    if (status == STATUS_SUCCESS || status == STATUS_BUFFER_OVERFLOW)
        memcpy( user_out, out, params->out_size );
    free( out );
    free( in );
    return status;
}

static NTSTATUS unix_nsi_in_process_ioctl( void *args )
{
    const struct nsiproxy_in_process_ioctl_params *params = args;

    return in_process_ioctl( params, (const void *)(UINT_PTR)params->in, (void *)(UINT_PTR)params->out );
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    icmp_get_reply,
    icmp_send_echo,
    unix_nsi_enumerate_all_ex,
    unix_nsi_get_all_parameters_ex,
    unix_nsi_get_parameter_ex,
    unix_nsi_get_notification,
    unix_nsi_in_process_init,
    unix_nsi_in_process_ioctl,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == NSIPROXY_UNIX_IN_PROCESS_IOCTL + 1 );

#ifdef _WIN64

static NTSTATUS not_supported( void *args )
{
    return STATUS_NOT_SUPPORTED;
}

/* wow64.dll does not see the two pointers in the arguments of a 32-bit nsi.dll */
static NTSTATUS wow64_nsi_in_process_ioctl( void *args )
{
    const struct nsiproxy_in_process_ioctl_params *params = args;

    return in_process_ioctl( params, ULongToPtr( params->in ), ULongToPtr( params->out ) );
}

/* The driver has no 32-bit code; the last two calls are those of a 32-bit nsi.dll. */
const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    not_supported,
    not_supported,
    not_supported,
    not_supported,
    not_supported,
    not_supported,
    unix_nsi_in_process_init,
    wow64_nsi_in_process_ioctl,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_wow64_funcs) == ARRAYSIZE(__wine_unix_call_funcs) );

#endif  /* _WIN64 */
