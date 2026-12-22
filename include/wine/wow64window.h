/*
 * The addresses of a 32-bit process in its window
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
 * The WoW64 layer of Wine takes a 32-bit pointer for a host address with its upper half zero. On
 * Apple silicon nothing can be mapped below 4 GiB, so a 32-bit process has a window there: 4 GiB
 * of host addresses at a multiple of 4 GiB, in which the address a of the process lies at base + a.
 *
 * A host address in the window becomes an address of the process by truncation, as before, so
 * PtrToUlong and its kin stay as they are. The other direction adds the base, and this header
 * gives ULongToPtr that meaning in the code that includes it: the WoW64 modules and the Unix
 * libraries. Two ranges stay as they are, because Windows code passes numbers there and not
 * addresses, and because no memory is ever mapped in them: the lowest 64 KiB, with NULL, atoms and
 * resource identifiers, and the highest 64 KiB, with -1 and its neighbours and the handles of
 * window procedures. A number elsewhere that travels as a pointer, such as the context of an APC,
 * comes back unchanged, since it is truncated on its way back.
 *
 * The base comes from the TEB. The 64-bit TEB of a 32-bit process lies in the window next to the
 * 32-bit one, so its upper half is the base. It is 0 where the process has the low 4 GiB itself.
 */

#ifndef __WINE_WINE_WOW64WINDOW_H
#define __WINE_WINE_WOW64WINDOW_H

#include <winternl.h>

#ifdef _WIN64

#define WOW64_WINDOW_SIZE ((ULONG_PTR)1 << 32)

/* the base of the window of the current process, or 0 without one */
static inline ULONG_PTR wow64_window_base(void)
{
    TEB *teb = NtCurrentTeb();

    if (!teb || !teb->WowTebOffset) return 0;
    return (ULONG_PTR)teb & ~(WOW64_WINDOW_SIZE - 1);
}

/* the host address for a pointer of the 32-bit process */
static inline void *wow64_window_ptr( ULONG addr )
{
    if (addr < 0x10000 || addr >= 0xffff0000) return (void *)(ULONG_PTR)addr;
    return (void *)(wow64_window_base() + addr);
}

/* the address in the 32-bit process for a host address, in the width of a host address, to
 * compare it with a limit of the process */
static inline ULONG_PTR wow64_window_offset( const void *ptr )
{
    return (ULONG_PTR)ptr - ((ULONG_PTR)ptr >= WOW64_WINDOW_SIZE ? wow64_window_base() : 0);
}

#undef ULongToPtr
#undef UlongToPtr
#define ULongToPtr(addr) wow64_window_ptr(addr)
#define UlongToPtr(addr) wow64_window_ptr(addr)

#endif  /* _WIN64 */

#endif  /* __WINE_WINE_WOW64WINDOW_H */
