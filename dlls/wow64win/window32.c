/*
 * Parameters of window calls that are pointers of a 32-bit process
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
 * Some window calls take numbers whose meaning depends on a code or on a message, and which are
 * pointers for some of them. Where the addresses of a 32-bit process are host addresses, all of
 * them pass as numbers. A process with a window (wine/wow64window.h) needs its pointers
 * translated, and its numbers left alone, so the functions below know which are which. A message
 * parameter that win32u only hands on may be translated without need: the program gets it back
 * truncated, which is what it passed.
 */

#include <stdarg.h>

#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "wingdi.h"
#include "winuser.h"
#include "dbt.h"
#include "wow64win_private.h"


/* the parameter of NtUserCallOneParam */
ULONG_PTR one_param_32to64( ULONG param, ULONG code )
{
    switch (code)
    {
    case NtUserCallOneParam_EnableThunkLock:
    case NtUserCallOneParam_GetPrimaryMonitorRect:
    case NtUserCallOneParam_GetVirtualScreenRect:
    case NtUserCallOneParam_D3DKMTOpenAdapterFromGdiDisplayName:
    case NtUserCallOneParam_GetAsyncKeyboardState:
        return (ULONG_PTR)UlongToPtr( param );
    default:
        return param;
    }
}


/* the parameters of NtUserCallTwoParam */
void two_param_32to64( ULONG_PTR *param1, ULONG_PTR *param2, ULONG code )
{
    switch (code)
    {
    case NtUserCallTwoParam_AdjustWindowRect:
        *param1 = (ULONG_PTR)UlongToPtr( *param1 );
        *param2 = (ULONG_PTR)UlongToPtr( *param2 );
        break;
    case NtUserCallTwoParam_GetDialogProc:
    case NtUserCallTwoParam_MonitorFromRect:
    case NtUserCallTwoParam_GetVirtualScreenRect:
    case NtUserAllocWinProc:
        *param1 = (ULONG_PTR)UlongToPtr( *param1 );
        break;
    case NtUserCallTwoParam_GetMonitorInfo:
    case NtUserCallTwoParam_SetIconParam:
    case NtUserCallTwoParam_SetIMECompositionRect:
    case NtUserCallTwoParam_GetPaneportGamepad:
        *param2 = (ULONG_PTR)UlongToPtr( *param2 );
        break;
    }
}


/* the parameter of NtUserCallHwndParam, for the codes whose structure is the same in 32 bits */
ULONG_PTR hwnd_param_32to64( ULONG param, ULONG code )
{
    switch (code)
    {
    case NtUserCallHwndParam_ClientToScreen:
    case NtUserCallHwndParam_ExposeWindowSurface:
    case NtUserCallHwndParam_GetChildRect:
    case NtUserCallHwndParam_GetPrivateData:
    case NtUserCallHwndParam_GetWindowInfo:
    case NtUserCallHwndParam_GetWindowThread:
    case NtUserCallHwndParam_ScreenToClient:
    case NtUserCallHwndParam_SetDialogInfo:
    case NtUserCallHwndParam_SetMDIClientInfo:
    case NtUserCallHwndParam_SetPrivateData:
    case NtUserCallHwndParam_SetRawWindowPos:
        return (ULONG_PTR)UlongToPtr( param );
    default:
        return param;
    }
}


/* the parameters of a message that a 32-bit program sends */
void message_params_32to64( UINT msg, WPARAM *wparam, LPARAM *lparam )
{
    switch (msg)
    {
    case EM_GETSEL:
    case SBM_GETRANGE:
    case CB_GETEDITSEL:
        *wparam = (WPARAM)UlongToPtr( *wparam );
        break;

    case WM_DEVICECHANGE:
        if (!(*wparam & 0x8000)) return;
        break;

    case WM_NCCREATE:
    case WM_CREATE:
    case WM_GETTEXT:
    case WM_SETTEXT:
    case WM_ASKCBFORMATNAME:
    case WM_WININICHANGE:
    case WM_DEVMODECHANGE:
    case WM_GETMINMAXINFO:
    case WM_DRAWITEM:
    case WM_MEASUREITEM:
    case WM_DELETEITEM:
    case WM_COMPAREITEM:
    case WM_WINDOWPOSCHANGING:
    case WM_WINDOWPOSCHANGED:
    case WM_NCCALCSIZE:
    case WM_COPYDATA:
    case WM_NOTIFY:
    case WM_HELP:
    case WM_STYLECHANGING:
    case WM_STYLECHANGED:
    case WM_GETDLGCODE:
    case WM_NEXTMENU:
    case WM_SIZING:
    case WM_MOVING:
    case WM_MDICREATE:
    case WM_MDIGETACTIVE:
    case WM_PAINTCLIPBOARD:
    case SBM_SETSCROLLINFO:
    case SBM_GETSCROLLINFO:
    case SBM_GETSCROLLBARINFO:
    case EM_REPLACESEL:
    case EM_GETRECT:
    case EM_SETRECT:
    case EM_SETRECTNP:
    case EM_GETLINE:
    case EM_SETTABSTOPS:
    case CB_DIR:
    case CB_ADDSTRING:
    case CB_INSERTSTRING:
    case CB_FINDSTRING:
    case CB_FINDSTRINGEXACT:
    case CB_SELECTSTRING:
    case CB_GETLBTEXT:
    case CB_GETDROPPEDCONTROLRECT:
    case CB_GETCOMBOBOXINFO:
    case LB_DIR:
    case LB_ADDFILE:
    case LB_ADDSTRING:
    case LB_INSERTSTRING:
    case LB_FINDSTRING:
    case LB_FINDSTRINGEXACT:
    case LB_SELECTSTRING:
    case LB_GETTEXT:
    case LB_GETITEMRECT:
    case LB_GETSELITEMS:
    case LB_SETTABSTOPS:
        break;

    default:
        return;
    }
    *lparam = (LPARAM)UlongToPtr( *lparam );
}
