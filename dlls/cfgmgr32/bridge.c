/*
 * The gamepads of Paneport's host in the device lists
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
 * Paneport's single-process mode has no HID devices and no plug and play service, so the registry
 * names no gamepad. A program that reads both XInput and DirectInput looks for "IG_" in the names
 * of the devices, to leave out of DirectInput what XInput serves already: Microsoft's sample asks
 * WMI, whose Win32_PnPEntity reads the registry's Enum key, and others ask setupapi, which reads
 * the lists of this module. So a gamepad in a slot of the host has the two entries that a real one
 * gets from ntoskrnl.exe, but for the device: the path of the interface cannot be opened.
 *
 * The keys of a gamepad are volatile, and are brought up to date whenever a program asks for a
 * list. No thread does it, and a program that asks for no list pays nothing. The processes of a
 * session share the registry, so each look asks the keys, not what this process wrote last.
 */

#include "cfgmgr32_private.h"

#include "ntuser.h"

WINE_DEFAULT_DEBUG_CHANNEL(setupapi);

static const WCHAR enum_hid_key[] = L"System\\CurrentControlSet\\Enum\\HID";
static const WCHAR hid_interfaces_key[] =
    L"System\\CurrentControlSet\\Control\\DeviceClasses\\{4d1e55b2-f16f-11cf-88cb-001111000030}";

/* as input.inf of Windows names a game controller that needs no driver of its own */
static const WCHAR device_desc[] = L"HID-compliant game controller";
static const WCHAR class_name[] = L"HIDClass";
static const WCHAR class_guid[] = L"{745a17a0-74d3-11d0-b6fe-00a0c90f57da}";
static const WCHAR hardware_ids[] = L"HID\\VID_045E&PID_028E&IG_00\0HID_DEVICE_SYSTEM_GAME\0"
                                    L"HID_DEVICE_UP:0001_U:0005\0HID_DEVICE\0";

struct gamepad_names
{
    WCHAR path[PANEPORT_GAMEPAD_PATH_LEN];            /* \\?\HID#<device>#<instance>#{<class>} */
    WCHAR interface_key[PANEPORT_GAMEPAD_PATH_LEN];   /* ##?#HID#<device>#<instance>#{<class>} */
    WCHAR device_instance[PANEPORT_GAMEPAD_PATH_LEN]; /* HID\<device>\<instance> */
};

static void init_gamepad_names( UINT slot, struct gamepad_names *names )
{
    WCHAR *tmp;

    get_paneport_gamepad_path( slot, names->path );

    wcscpy( names->interface_key, names->path );
    for (tmp = names->interface_key; *tmp; tmp++) if (*tmp == '\\') *tmp = '#';

    wcscpy( names->device_instance, names->path + 4 );
    *wcsrchr( names->device_instance, '#' ) = 0;
    for (tmp = names->device_instance; *tmp; tmp++) if (*tmp == '#') *tmp = '\\';
}

/* The key below Enum, without the enumerator. */
static const WCHAR *get_device_key( const struct gamepad_names *names )
{
    return wcschr( names->device_instance, '\\' ) + 1;
}

static LSTATUS create_volatile_key( HKEY root, const WCHAR *path, HKEY *key )
{
    return RegCreateKeyExW( root, path, 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, key, NULL );
}

/* The parent stays, as setupapi has to be able to write lasting keys below it. */
static LSTATUS create_gamepad_key( const WCHAR *parent, const WCHAR *path, HKEY *key )
{
    HKEY root;
    LSTATUS err;

    if ((err = RegCreateKeyExW( HKEY_LOCAL_MACHINE, parent, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &root, NULL ))) return err;
    err = create_volatile_key( root, path, key );
    RegCloseKey( root );
    return err;
}

static void delete_gamepad_key( const WCHAR *parent, const WCHAR *path )
{
    HKEY root;

    if (RegOpenKeyExW( HKEY_LOCAL_MACHINE, parent, 0, KEY_ALL_ACCESS, &root )) return;
    RegDeleteTreeW( root, path );
    RegCloseKey( root );
}

static LSTATUS set_string( HKEY key, const WCHAR *name, const WCHAR *value )
{
    return RegSetValueExW( key, name, 0, REG_SZ, (const BYTE *)value, (wcslen( value ) + 1) * sizeof(WCHAR) );
}

static LSTATUS list_gamepad( const struct gamepad_names *names )
{
    HKEY key, subkey;
    DWORD linked = 1;
    LSTATUS err;

    if ((err = create_gamepad_key( enum_hid_key, get_device_key( names ), &key ))) return err;
    if (!(err = set_string( key, L"DeviceDesc", device_desc )) &&
        !(err = set_string( key, L"Class", class_name )) &&
        !(err = set_string( key, L"ClassGUID", class_guid )))
        err = RegSetValueExW( key, L"HardwareID", 0, REG_MULTI_SZ, (const BYTE *)hardware_ids, sizeof(hardware_ids) );
    RegCloseKey( key );
    if (err) return err;

    if ((err = create_gamepad_key( hid_interfaces_key, names->interface_key, &key ))) return err;
    if (!(err = set_string( key, L"DeviceInstance", names->device_instance )) &&
        !(err = create_volatile_key( key, L"#", &subkey )))
    {
        err = set_string( subkey, L"SymbolicLink", names->path );
        RegCloseKey( subkey );
        if (!err && !(err = create_volatile_key( key, L"#\\Control", &subkey )))
        {
            err = RegSetValueExW( subkey, L"Linked", 0, REG_DWORD, (const BYTE *)&linked, sizeof(linked) );
            RegCloseKey( subkey );
        }
    }
    RegCloseKey( key );
    return err;
}

static BOOL value_exists( const WCHAR *parent, const WCHAR *path, const WCHAR *subkey, const WCHAR *name )
{
    WCHAR full[ARRAY_SIZE(hid_interfaces_key) + PANEPORT_GAMEPAD_PATH_LEN + 16];

    swprintf( full, ARRAY_SIZE(full), L"%s\\%s%s", parent, path, subkey );
    return !RegGetValueW( HKEY_LOCAL_MACHINE, full, name, RRF_RT_ANY, NULL, NULL, NULL );
}

/* Asks for the value that list_gamepad() writes last in each of the two entries: another process may
 * have removed one of them, or be about to complete it. */
static BOOL is_gamepad_listed( const struct gamepad_names *names )
{
    return value_exists( enum_hid_key, get_device_key( names ), L"", L"HardwareID" ) &&
           value_exists( hid_interfaces_key, names->interface_key, L"\\#\\Control", L"Linked" );
}

static void unlist_gamepad( const struct gamepad_names *names )
{
    delete_gamepad_key( hid_interfaces_key, names->interface_key );
    delete_gamepad_key( enum_hid_key, get_device_key( names ) );
}

/* Makes the lists name the gamepads that are in the host's slots now. */
void update_paneport_gamepads(void)
{
    static ULONG_PTR (WINAPI *pNtUserCallTwoParam)(ULONG_PTR arg1, ULONG_PTR arg2, ULONG code);
    static SRWLOCK lock = SRWLOCK_INIT;
    struct ntuser_paneport_gamepad pad;
    struct gamepad_names names;
    LSTATUS err;
    UINT slot;

    AcquireSRWLockExclusive( &lock );

    /* This module does not import win32u, which is there with user32. */
    if (!pNtUserCallTwoParam)
        pNtUserCallTwoParam = (void *)GetProcAddress( GetModuleHandleW( L"win32u.dll" ), "NtUserCallTwoParam" );

    for (slot = 0; pNtUserCallTwoParam && slot < PANEPORT_GAMEPAD_SLOTS; slot++)
    {
        if (!pNtUserCallTwoParam( slot, (ULONG_PTR)&pad, NtUserCallTwoParam_GetPaneportGamepad )) break;
        init_gamepad_names( slot, &names );

        if (!pad.connected) unlist_gamepad( &names );
        else if (!is_gamepad_listed( &names ) && (err = list_gamepad( &names )))
        {
            ERR( "Failed to list the gamepad of slot %u, error %lu\n", slot, err );
            unlist_gamepad( &names );
        }
    }

    ReleaseSRWLockExclusive( &lock );
}
