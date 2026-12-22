/*
 * What the iPhoneOS SDK lacks of the routing socket's interface for Paneport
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

/* sysctl returns the routing table and the interfaces on iOS as it does on macOS, but the iPhoneOS
 * SDK has neither <net/route.h> nor <netinet/if_ether.h>. The names that this driver uses are
 * defined here after the manual pages route(4) and arp(4). The assertions hold for the headers of
 * the macOS SDK as well, so the macOS build proves that both describe the same bytes.
 *
 * Include this file after the two headers that it stands for, <netinet/in.h> and winbase.h. */

#ifndef __WINE_NSIPROXY_ROUTE_IOS_H
#define __WINE_NSIPROXY_ROUTE_IOS_H

#ifdef __APPLE__

#include <stddef.h>

#ifndef HAVE_NET_ROUTE_H

struct rt_msghdr
{
    unsigned short rtm_msglen;
    unsigned char rtm_version;
    unsigned char rtm_type;
    unsigned short rtm_index;
    int rtm_flags;
    int rtm_addrs;
    int unused[5];
    struct
    {
        unsigned int unused[2];
        unsigned int rmx_hopcount;
        int rmx_expire;
        unsigned int unused2[10];
    } rtm_rmx;
};

#define RTM_GET        0x4
#define RTM_IFINFO     0xe

#define RTF_GATEWAY    0x2
#define RTF_LLINFO     0x400
#define RTF_MULTICAST  0x800000

#define RTA_DST        0x1
#define RTA_GATEWAY    0x2
#define RTA_NETMASK    0x4
#define RTA_IFP        0x10

#endif  /* HAVE_NET_ROUTE_H */

#ifndef HAVE_NETINET_IF_ETHER_H

struct sockaddr_inarp
{
    unsigned char sin_len;
    unsigned char sin_family;
    unsigned short sin_port;
    struct in_addr sin_addr;
    unsigned char unused[8];
};

#endif  /* HAVE_NETINET_IF_ETHER_H */

C_ASSERT( sizeof(struct rt_msghdr) == 92 );
C_ASSERT( offsetof( struct rt_msghdr, rtm_msglen ) == 0 );
C_ASSERT( offsetof( struct rt_msghdr, rtm_type ) == 3 );
C_ASSERT( offsetof( struct rt_msghdr, rtm_index ) == 4 );
C_ASSERT( offsetof( struct rt_msghdr, rtm_flags ) == 8 );
C_ASSERT( offsetof( struct rt_msghdr, rtm_addrs ) == 12 );
C_ASSERT( offsetof( struct rt_msghdr, rtm_rmx.rmx_hopcount ) == 44 );
C_ASSERT( offsetof( struct rt_msghdr, rtm_rmx.rmx_expire ) == 48 );
C_ASSERT( RTM_GET == 0x4 && RTM_IFINFO == 0xe );
C_ASSERT( RTF_GATEWAY == 0x2 && RTF_LLINFO == 0x400 && RTF_MULTICAST == 0x800000 );
C_ASSERT( RTA_DST == 0x1 && RTA_GATEWAY == 0x2 && RTA_NETMASK == 0x4 && RTA_IFP == 0x10 );
C_ASSERT( sizeof(struct sockaddr_inarp) == 16 );
C_ASSERT( offsetof( struct sockaddr_inarp, sin_addr ) == 4 );

#endif  /* __APPLE__ */

#endif  /* __WINE_NSIPROXY_ROUTE_IOS_H */
