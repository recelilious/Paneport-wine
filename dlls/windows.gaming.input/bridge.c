/*
 * The gamepads of Paneport's host for Windows.Gaming.Input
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
 * Paneport's single-process mode has no HID devices and no plug and play service: the host keeps
 * the state of four gamepad slots, which win32u reads from its bridge, as it does for xinput1_3.
 * Each controller in a slot is a provider here, beside the HID provider of provider.c, which stays
 * unused in such a session. The controllers that are there already are in the game's lists when it
 * gets its first factory, and a thread looks for those that come and go. A reading does not wait
 * for that thread: it takes the state from the bridge at the moment of the call.
 */

#include "private.h"

#include "winuser.h"
#include "winternl.h"
#include "ntuser.h"
#include "xinput.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(input);

#define BRIDGE_SLOTS 4

/* How often the thread looks at the slots. Nobody notices a quarter of a second between plugging a
 * controller in and the game's hearing of it, and four short wake-ups a second cost no battery that
 * counts beside a game that draws. It also bounds the time in which a controller can leave and
 * another take its slot unnoticed, which a longer interval would stretch. */
#define BRIDGE_LOOK_MS 250

/* The slots hold XInput's states. The host cannot say which controller is behind one, so each has
 * the identity that such a pad has on Windows, by the names in Microsoft's xusb22.inf. */
#define BRIDGE_VENDOR_ID  0x045e
#define BRIDGE_PRODUCT_ID 0x028e
static const WCHAR bridge_display_name[] = L"Xbox 360 Controller for Windows";

/* The layout that gamepad.c reads and that winebus.sys gives such a pad: ten buttons in this order,
 * the d-pad as switch 0, and the axes left Y, left X, right Y, right X, left and right trigger. */
static const USHORT bridge_buttons[] =
{
    XINPUT_GAMEPAD_A,
    XINPUT_GAMEPAD_B,
    XINPUT_GAMEPAD_X,
    XINPUT_GAMEPAD_Y,
    XINPUT_GAMEPAD_LEFT_SHOULDER,
    XINPUT_GAMEPAD_RIGHT_SHOULDER,
    XINPUT_GAMEPAD_BACK,
    XINPUT_GAMEPAD_START,
    XINPUT_GAMEPAD_LEFT_THUMB,
    XINPUT_GAMEPAD_RIGHT_THUMB,
};
#define BRIDGE_AXES     6
#define BRIDGE_SWITCHES 1

struct bridge_pad
{
    IWineGameControllerProvider IWineGameControllerProvider_iface;
    IGameControllerProvider IGameControllerProvider_iface;
    LONG ref;

    UINT slot;
    LONG gone; /* the controller has left the slot, and whatever is in it now is another one */
    BOOL announced; /* its added events are raised */
    struct WineGameControllerVibration vibration;
};

/* Returns whether the session has Paneport's bridge. The state says whether the slot has a
 * controller, and is zero when it has none. */
static BOOL read_slot( UINT slot, struct ntuser_paneport_gamepad *state )
{
    memset( state, 0, sizeof(*state) );
    return NtUserCallTwoParam( slot, (ULONG_PTR)state, NtUserCallTwoParam_GetPaneportGamepad );
}

/* -32768, 0 and 32767 become exactly 0.0, 0.5 and 1.0, so that a stick at rest reads 0.0 in a
 * GamepadReading and both of its ends are reached. */
static DOUBLE stick_axis( SHORT value )
{
    return 0.5 + value / (value < 0 ? 65536. : 65534.);
}

/* A switch has no position for two opposite directions, which cancel each other out. */
static GameControllerSwitchPosition dpad_position( USHORT buttons )
{
    static const GameControllerSwitchPosition positions[3][3] =
    {
        { GameControllerSwitchPosition_UpLeft, GameControllerSwitchPosition_Up, GameControllerSwitchPosition_UpRight },
        { GameControllerSwitchPosition_Left, GameControllerSwitchPosition_Center, GameControllerSwitchPosition_Right },
        { GameControllerSwitchPosition_DownLeft, GameControllerSwitchPosition_Down, GameControllerSwitchPosition_DownRight },
    };
    UINT row = 1, column = 1;

    if (buttons & XINPUT_GAMEPAD_DPAD_UP) row--;
    if (buttons & XINPUT_GAMEPAD_DPAD_DOWN) row++;
    if (buttons & XINPUT_GAMEPAD_DPAD_LEFT) column--;
    if (buttons & XINPUT_GAMEPAD_DPAD_RIGHT) column++;
    return positions[row][column];
}

static inline struct bridge_pad *impl_from_IWineGameControllerProvider( IWineGameControllerProvider *iface )
{
    return CONTAINING_RECORD( iface, struct bridge_pad, IWineGameControllerProvider_iface );
}

static HRESULT WINAPI bridge_pad_QueryInterface( IWineGameControllerProvider *iface, REFIID iid, void **out )
{
    struct bridge_pad *impl = impl_from_IWineGameControllerProvider( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IInspectable ) ||
        IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IWineGameControllerProvider ))
    {
        IInspectable_AddRef( (*out = &impl->IWineGameControllerProvider_iface) );
        return S_OK;
    }

    if (IsEqualGUID( iid, &IID_IGameControllerProvider ))
    {
        IInspectable_AddRef( (*out = &impl->IGameControllerProvider_iface) );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI bridge_pad_AddRef( IWineGameControllerProvider *iface )
{
    struct bridge_pad *impl = impl_from_IWineGameControllerProvider( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI bridge_pad_Release( IWineGameControllerProvider *iface )
{
    struct bridge_pad *impl = impl_from_IWineGameControllerProvider( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );

    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );

    if (!ref) free( impl );
    return ref;
}

static HRESULT WINAPI bridge_pad_GetIids( IWineGameControllerProvider *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI bridge_pad_GetRuntimeClassName( IWineGameControllerProvider *iface, HSTRING *class_name )
{
    FIXME( "iface %p, class_name %p stub!\n", iface, class_name );
    return E_NOTIMPL;
}

static HRESULT WINAPI bridge_pad_GetTrustLevel( IWineGameControllerProvider *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

/* The ID stays the same for a controller that comes back to its slot, as it does on Windows for one
 * that comes back to its port. */
static HRESULT WINAPI bridge_pad_get_NonRoamableId( IWineGameControllerProvider *iface, HSTRING *value )
{
    struct bridge_pad *impl = impl_from_IWineGameControllerProvider( iface );
    WCHAR buffer[32];

    TRACE( "iface %p, value %p.\n", iface, value );

    swprintf( buffer, ARRAY_SIZE(buffer), L"{wgi/nrid/paneport-%u}", impl->slot );
    return WindowsCreateString( buffer, wcslen( buffer ), value );
}

static HRESULT WINAPI bridge_pad_get_DisplayName( IWineGameControllerProvider *iface, HSTRING *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    return WindowsCreateString( bridge_display_name, wcslen( bridge_display_name ), value );
}

static HRESULT WINAPI bridge_pad_get_Type( IWineGameControllerProvider *iface, WineGameControllerType *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = WineGameControllerType_Gamepad;
    return S_OK;
}

static HRESULT WINAPI bridge_pad_get_AxisCount( IWineGameControllerProvider *iface, INT32 *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = BRIDGE_AXES;
    return S_OK;
}

static HRESULT WINAPI bridge_pad_get_ButtonCount( IWineGameControllerProvider *iface, INT32 *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = ARRAY_SIZE(bridge_buttons);
    return S_OK;
}

static HRESULT WINAPI bridge_pad_get_SwitchCount( IWineGameControllerProvider *iface, INT32 *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = BRIDGE_SWITCHES;
    return S_OK;
}

/* A controller that has left its slot is at rest for good. A game may hold on to it, and must not
 * read the one that took the slot after it. */
static HRESULT WINAPI bridge_pad_get_State( IWineGameControllerProvider *iface, struct WineGameControllerState *out )
{
    struct bridge_pad *impl = impl_from_IWineGameControllerProvider( iface );
    struct ntuser_paneport_gamepad pad = {0};
    UINT i;

    TRACE( "iface %p, out %p.\n", iface, out );

    if (!ReadNoFence( &impl->gone ))
    {
        read_slot( impl->slot, &pad );
        if (!pad.connected) InterlockedExchange( &impl->gone, TRUE );
    }

    /* gamepad.c compares whole states, so nothing of it may stay undefined */
    memset( out, 0, sizeof(*out) );
    for (i = 0; i < ARRAY_SIZE(bridge_buttons); i++) out->buttons[i] = !!(pad.buttons & bridge_buttons[i]);
    out->switches[0] = dpad_position( pad.buttons );
    out->axes[0] = stick_axis( pad.left_y );
    out->axes[1] = stick_axis( pad.left_x );
    out->axes[2] = stick_axis( pad.right_y );
    out->axes[3] = stick_axis( pad.right_x );
    out->axes[4] = pad.left_trigger / 255.;
    out->axes[5] = pad.right_trigger / 255.;
    out->timestamp = GetTickCount64();
    return S_OK;
}

static HRESULT WINAPI bridge_pad_get_Vibration( IWineGameControllerProvider *iface, struct WineGameControllerVibration *out )
{
    struct bridge_pad *impl = impl_from_IWineGameControllerProvider( iface );
    TRACE( "iface %p, out %p.\n", iface, out );
    *out = impl->vibration;
    return S_OK;
}

/* The bridge has no way to the controller's motors yet, so this has no effect, as in XInputSetState. */
static HRESULT WINAPI bridge_pad_put_Vibration( IWineGameControllerProvider *iface, struct WineGameControllerVibration value )
{
    struct bridge_pad *impl = impl_from_IWineGameControllerProvider( iface );
    TRACE( "iface %p, value %p.\n", iface, &value );
    impl->vibration = value;
    return S_OK;
}

static HRESULT WINAPI bridge_pad_get_ForceFeedbackMotor( IWineGameControllerProvider *iface, IForceFeedbackMotor **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static const struct IWineGameControllerProviderVtbl bridge_pad_vtbl =
{
    bridge_pad_QueryInterface,
    bridge_pad_AddRef,
    bridge_pad_Release,
    /* IInspectable methods */
    bridge_pad_GetIids,
    bridge_pad_GetRuntimeClassName,
    bridge_pad_GetTrustLevel,
    /* IWineGameControllerProvider methods */
    bridge_pad_get_NonRoamableId,
    bridge_pad_get_DisplayName,
    bridge_pad_get_Type,
    bridge_pad_get_AxisCount,
    bridge_pad_get_ButtonCount,
    bridge_pad_get_SwitchCount,
    bridge_pad_get_State,
    bridge_pad_get_Vibration,
    bridge_pad_put_Vibration,
    bridge_pad_get_ForceFeedbackMotor,
};

DEFINE_IINSPECTABLE( game_provider, IGameControllerProvider, struct bridge_pad, IWineGameControllerProvider_iface )

static HRESULT WINAPI game_provider_get_FirmwareVersionInfo( IGameControllerProvider *iface, GameControllerVersionInfo *value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI game_provider_get_HardwareProductId( IGameControllerProvider *iface, UINT16 *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = BRIDGE_PRODUCT_ID;
    return S_OK;
}

static HRESULT WINAPI game_provider_get_HardwareVendorId( IGameControllerProvider *iface, UINT16 *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = BRIDGE_VENDOR_ID;
    return S_OK;
}

static HRESULT WINAPI game_provider_get_HardwareVersionInfo( IGameControllerProvider *iface, GameControllerVersionInfo *value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI game_provider_get_IsConnected( IGameControllerProvider *iface, boolean *value )
{
    struct bridge_pad *impl = impl_from_IGameControllerProvider( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = !ReadNoFence( &impl->gone );
    return S_OK;
}

static const struct IGameControllerProviderVtbl game_provider_vtbl =
{
    game_provider_QueryInterface,
    game_provider_AddRef,
    game_provider_Release,
    /* IInspectable methods */
    game_provider_GetIids,
    game_provider_GetRuntimeClassName,
    game_provider_GetTrustLevel,
    /* IGameControllerProvider methods */
    game_provider_get_FirmwareVersionInfo,
    game_provider_get_HardwareProductId,
    game_provider_get_HardwareVendorId,
    game_provider_get_HardwareVersionInfo,
    game_provider_get_IsConnected,
};

static struct bridge_pad *bridge_pad_create( UINT slot )
{
    struct bridge_pad *impl;

    if (!(impl = calloc( 1, sizeof(*impl) ))) return NULL;
    impl->IWineGameControllerProvider_iface.lpVtbl = &bridge_pad_vtbl;
    impl->IGameControllerProvider_iface.lpVtbl = &game_provider_vtbl;
    impl->ref = 1;
    impl->slot = slot;

    TRACE( "created WineGameControllerProvider %p for slot %u\n", impl, slot );
    return impl;
}

/* The controllers in the slots. The start fills them, and from then on only the monitor thread comes
 * here, so they need no lock. */
static struct bridge_pad *bridge_pads[BRIDGE_SLOTS];

/* Puts the controller of a slot in the game's lists, without an event. */
static void create_slot_pad( UINT slot )
{
    struct ntuser_paneport_gamepad pad;

    if (bridge_pads[slot] || !read_slot( slot, &pad ) || !pad.connected) return;
    if (!(bridge_pads[slot] = bridge_pad_create( slot ))) return;
    manager_create_bridge_pad( &bridge_pads[slot]->IGameControllerProvider_iface );
}

/* Raises the added events of the controller of a slot, once. */
static void announce_slot_pad( UINT slot )
{
    struct bridge_pad *impl = bridge_pads[slot];

    if (!impl || impl->announced) return;
    impl->announced = TRUE;
    manager_announce_bridge_pad( &impl->IGameControllerProvider_iface );
}

/* Raises the events of one slot. A reading that found the slot empty has marked the controller as
 * gone, also when another one is in the slot by now. No lock is held while the game's handlers run. */
static void look_at_slot( UINT slot )
{
    struct bridge_pad *impl = bridge_pads[slot];
    struct ntuser_paneport_gamepad pad;

    /* also for one that has left since the start, so that the game hears of it before it goes */
    announce_slot_pad( slot );

    read_slot( slot, &pad );
    if (impl && (!pad.connected || ReadNoFence( &impl->gone )))
    {
        InterlockedExchange( &impl->gone, TRUE );
        bridge_pads[slot] = NULL;
        manager_remove_bridge_pad( &impl->IGameControllerProvider_iface );
        IGameControllerProvider_Release( &impl->IGameControllerProvider_iface );
    }

    create_slot_pad( slot );
    announce_slot_pad( slot );
}

/* The thread lives until the process ends. It sleeps before its first look, so that a game that has
 * just got its factory can register its handlers and hears of the controllers that are there. */
static DWORD WINAPI bridge_monitor_proc( void *param )
{
    UINT slot;

    SetThreadDescription( GetCurrentThread(), L"wine_wginput_bridge" );

    for (;;)
    {
        Sleep( BRIDGE_LOOK_MS );
        for (slot = 0; slot < BRIDGE_SLOTS; slot++) look_at_slot( slot );
    }
    return 0;
}

/* Returns whether the session's gamepads come from Paneport's bridge and not from HID devices. */
BOOL bridge_is_present(void)
{
    struct ntuser_paneport_gamepad pad;
    return read_slot( 0, &pad );
}

/* The monitor thread runs this library's code for as long as the process lives. Pinning takes the
 * loader's lock, so it comes before the once of the start: a DllMain that asks for a factory holds
 * that lock while it waits for the once. */
void bridge_pin_module(void)
{
    static LONG pinned;
    HMODULE module;

    if (ReadNoFence( &pinned ) || !bridge_is_present()) return;
    if (GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            (const WCHAR *)bridge_monitor_proc, &module ))
        InterlockedExchange( &pinned, TRUE );
    else
        ERR( "Failed to pin the module, error %lu\n", GetLastError() );
}

/* A game may read the lists once and register no handler, so they hold the controllers before it
 * gets the factory. When the thread cannot be created, the next activation tries again. */
BOOL bridge_start_monitor(void)
{
    HANDLE thread;
    UINT slot;

    for (slot = 0; slot < BRIDGE_SLOTS; slot++) create_slot_pad( slot );

    if (!(thread = CreateThread( NULL, 0, bridge_monitor_proc, NULL, 0, NULL )))
    {
        ERR( "Failed to create monitor thread, error %lu\n", GetLastError() );
        return FALSE;
    }
    CloseHandle( thread );
    return TRUE;
}
