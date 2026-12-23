/*
 * The gamepads of Paneport's host for DirectInput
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
 * Each slot is a joystick here, beside those of joystick_hid.c, which stay unused in such a session.
 *
 * XInput serves the same gamepads. That is so on Windows too, where a game that reads both leaves
 * out of DirectInput the devices that have "IG_" in their names (Microsoft's "XInput and
 * DirectInput"). cfgmgr32 and win32u name the gamepads for these checks, so they stay in.
 *
 * The layout is that of an Xbox 360 controller ("DirectInput and XUSB Devices"): the left stick is
 * X and Y, the right one RX and RY, both triggers share Z, the d-pad is the hat, and there are ten
 * buttons. The order of the objects and the values are those of winexinput.sys. The triggers move Z
 * apart, so two that are pulled alike read as none, and there is no force feedback.
 *
 * The state is read when the game polls or asks for it. Only a game that has set an event or a
 * buffer needs somebody to look meanwhile: then the device's read event is a timer, on which the
 * worker thread waits as it does for the reports of a HID device.
 */

#include "dinput_private.h"
#include "device_private.h"

#include "devguid.h"
#include "ddk/hidsdi.h"
#include "winternl.h"
#include "ntuser.h"
#include "xinput.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(dinput);

/* How often the worker thread looks for a game that waits, about once a frame at 120 Hz. */
#define BRIDGE_LOOK_MS 8

/* {8f0e6c52-3b7a-4d0c-9a51-6d2f4be1c300}, whose last byte is the slot. It never changes, so a game
 * can keep the instance GUID in its settings. */
static const GUID bridge_instance_guid = {0x8f0e6c52, 0x3b7a, 0x4d0c, {0x9a, 0x51, 0x6d, 0x2f, 0x4b, 0xe1, 0xc3, 0x00}};

/* the name that DirectInput has for it on Windows, by the registry's Joystick\OEM\VID_045E&PID_028E */
static const WCHAR bridge_product_name[] = L"Controller (XBOX 360 For Windows)";

#define AXIS_MAX   65535
#define AXIS_COUNT 5
#define HAT_INDEX  AXIS_COUNT

#define BUTTON_OFS(i) ((AXIS_COUNT + 1) * sizeof(LONG) + (i))

static const struct bridge_object
{
    const GUID *guid;
    DWORD ofs;
    DWORD type;
    DWORD flags;
    USAGE usage_page;
    USAGE usage;
    WORD collection;
    const WCHAR *name;
}
bridge_objects[] =
{
#define AXIS(guid, i, instance, usage, collection, name) \
    {guid, (i) * sizeof(LONG), DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(instance), DIDOI_ASPECTPOSITION, HID_USAGE_PAGE_GENERIC, usage, collection, name}
    AXIS( &GUID_XAxis, 0, 0, HID_USAGE_GENERIC_X, 1, L"X Axis" ),
    AXIS( &GUID_YAxis, 1, 1, HID_USAGE_GENERIC_Y, 1, L"Y Axis" ),
    AXIS( &GUID_RxAxis, 2, 3, HID_USAGE_GENERIC_RX, 2, L"X Rotation" ),
    AXIS( &GUID_RyAxis, 3, 4, HID_USAGE_GENERIC_RY, 2, L"Y Rotation" ),
    AXIS( &GUID_ZAxis, 4, 2, HID_USAGE_GENERIC_Z, 3, L"Z Axis" ),
#undef AXIS
    {&GUID_POV, HAT_INDEX * sizeof(LONG), DIDFT_POV | DIDFT_MAKEINSTANCE(0), 0, HID_USAGE_PAGE_GENERIC, HID_USAGE_GENERIC_HATSWITCH, 0, L"Hat Switch"},
#define BUTTON(i, name) \
    {&GUID_Button, BUTTON_OFS(i), DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(i), 0, HID_USAGE_PAGE_BUTTON, (i) + 1, 0, name}
    BUTTON( 0, L"Button 0" ),
    BUTTON( 1, L"Button 1" ),
    BUTTON( 2, L"Button 2" ),
    BUTTON( 3, L"Button 3" ),
    BUTTON( 4, L"Button 4" ),
    BUTTON( 5, L"Button 5" ),
    BUTTON( 6, L"Button 6" ),
    BUTTON( 7, L"Button 7" ),
    BUTTON( 8, L"Button 8" ),
    BUTTON( 9, L"Button 9" ),
#undef BUTTON
#define COLLECTION(i, usage, name) \
    {&GUID_Unknown, 0, DIDFT_COLLECTION | DIDFT_NODATA | DIDFT_MAKEINSTANCE(i), 0, HID_USAGE_PAGE_GENERIC, usage, 0, name}
    COLLECTION( 0, HID_USAGE_GENERIC_GAMEPAD, L"Collection 0 - Unknown 0" ),
    COLLECTION( 1, 0, L"Collection 1 - Unknown 1" ),
    COLLECTION( 2, 0, L"Collection 2 - Unknown 2" ),
    COLLECTION( 3, 0, L"Collection 3 - Unknown 3" ),
#undef COLLECTION
};

/* in the order of the objects */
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

struct bridge_joystick
{
    struct dinput_device base;
    UINT slot;
    BOOL looking; /* the timer runs */
};

static inline struct bridge_joystick *impl_from_IDirectInputDevice8W( IDirectInputDevice8W *iface )
{
    return CONTAINING_RECORD( CONTAINING_RECORD( iface, struct dinput_device, IDirectInputDevice8W_iface ),
                              struct bridge_joystick, base );
}

/* Whether DirectInput has the gamepad of a slot, and its state. Everything here asks this function,
 * so a gamepad that is to be left out, say one that the game reads with XInput, is so here. */
static BOOL get_slot_gamepad( UINT slot, struct ntuser_paneport_gamepad *pad )
{
    memset( pad, 0, sizeof(*pad) );
    return NtUserCallTwoParam( slot, (ULONG_PTR)pad, NtUserCallTwoParam_GetPaneportGamepad ) && pad->connected;
}

/* Returns whether the session's joysticks come from Paneport's bridge and not from HID devices. */
BOOL bridge_joystick_is_present(void)
{
    struct ntuser_paneport_gamepad pad;
    return !!NtUserCallTwoParam( 0, (ULONG_PTR)&pad, NtUserCallTwoParam_GetPaneportGamepad );
}

static void init_device_instance( UINT slot, DWORD version, DIDEVICEINSTANCEW *instance )
{
    DWORD type = DI8DEVTYPE_GAMEPAD | (DI8DEVTYPEGAMEPAD_STANDARD << 8);

    memset( instance, 0, sizeof(*instance) );
    instance->dwSize = sizeof(*instance);
    instance->guidInstance = bridge_instance_guid;
    instance->guidInstance.Data4[7] += slot;
    instance->guidProduct = dinput_pidvid_guid;
    instance->guidProduct.Data1 = MAKELONG( PANEPORT_GAMEPAD_VENDOR_ID, PANEPORT_GAMEPAD_PRODUCT_ID );
    instance->dwDevType = device_type_for_version( type, version ) | DIDEVTYPE_HID;
    instance->wUsagePage = HID_USAGE_PAGE_GENERIC;
    instance->wUsage = HID_USAGE_GENERIC_GAMEPAD;
    wcscpy( instance->tszInstanceName, bridge_product_name );
    wcscpy( instance->tszProductName, bridge_product_name );
}

/* The index is the slot. S_FALSE stands for an empty one, which the enumeration skips. */
HRESULT bridge_joystick_enum_device( DWORD type, DWORD flags, DIDEVICEINSTANCEW *instance, DWORD version, int index )
{
    struct ntuser_paneport_gamepad pad;

    TRACE( "type %#lx, flags %#lx, instance %p, version %#lx, index %d\n", type, flags, instance, version, index );

    if (index >= PANEPORT_GAMEPAD_SLOTS) return DIERR_DEVICENOTREG;
    if (!get_slot_gamepad( index, &pad )) return S_FALSE;
    init_device_instance( index, version, instance );
    return DI_OK;
}

/* A switch has no position for two opposite directions, which cancel each other out. */
static LONG hat_value( USHORT buttons )
{
    static const LONG values[3][3] =
    {
        { 31500, 0, 4500 },
        { 27000, -1, 9000 },
        { 22500, 18000, 13500 },
    };
    UINT row = 1, column = 1;

    if (buttons & XINPUT_GAMEPAD_DPAD_UP) row--;
    if (buttons & XINPUT_GAMEPAD_DPAD_DOWN) row++;
    if (buttons & XINPUT_GAMEPAD_DPAD_LEFT) column--;
    if (buttons & XINPUT_GAMEPAD_DPAD_RIGHT) column++;
    return values[row][column];
}

/* The value of an axis as winexinput.sys reports it. Y grows toward the player. */
static LONG raw_axis_value( const struct ntuser_paneport_gamepad *pad, UINT index )
{
    switch (index)
    {
    case 0: return 32768 + pad->left_x;
    case 1: return 32767 - pad->left_y;
    case 2: return 32768 + pad->right_x;
    case 3: return 32767 - pad->right_y;
    default: return 32768 + (pad->left_trigger - pad->right_trigger) * 128;
    }
}

static LONG object_value( struct bridge_joystick *impl, const struct ntuser_paneport_gamepad *pad, UINT index )
{
    struct object_properties *properties = impl->base.object_properties + index;
    LONG value;

    if (index > HAT_INDEX) return (pad->buttons & bridge_buttons[index - HAT_INDEX - 1]) ? 0x80 : 0;
    if (index == HAT_INDEX) return hat_value( pad->buttons );

    value = raw_axis_value( pad, index );
    if (properties->calibration_mode == DIPROPCALIBRATIONMODE_RAW) return value;
    return scale_axis_value( value, properties );
}

/* Takes a state over, and queues an event for each object that changed. */
static BOOL set_device_state( struct bridge_joystick *impl, const struct ntuser_paneport_gamepad *pad, BOOL queue )
{
    UINT i, count = HAT_INDEX + 1 + ARRAY_SIZE(bridge_buttons);
    DWORD time = GetCurrentTime(), seq = 0;
    BOOL changed = FALSE;

    for (i = 0; i < count; i++)
    {
        BYTE *state = impl->base.device_state + bridge_objects[i].ofs;
        LONG value = object_value( impl, pad, i ), old_value = i > HAT_INDEX ? *state : *(LONG *)state;

        if (value == old_value) continue;
        if (i > HAT_INDEX) *state = value;
        else *(LONG *)state = value;
        if (!queue) continue;

        if (!changed) seq = InterlockedIncrement( (LONG *)&impl->base.dinput->evsequence ) - 1;
        changed = TRUE;
        queue_event( &impl->base.IDirectInputDevice8W_iface, i, value, time, seq );
    }

    return changed;
}

/* Has the worker thread look at the slot while the game waits for an event or has a buffer. An event
 * that the game sets while the device is acquired, which Microsoft's documentation does not allow,
 * counts from the next read on. impl->base.crit must be held. */
static void update_timer( struct bridge_joystick *impl )
{
    LARGE_INTEGER due = {.QuadPart = -1};

    if (impl->looking || (!impl->base.hEvent && !impl->base.queue_len)) return;
    if (SetWaitableTimer( impl->base.read_event, &due, BRIDGE_LOOK_MS, NULL, NULL, FALSE )) impl->looking = TRUE;
    else ERR( "Failed to set the timer, error %lu\n", GetLastError() );
}

/* Looks at the slot. When it is empty the device is lost, and the caller has to unacquire it. */
static HRESULT bridge_joystick_read( IDirectInputDevice8W *iface )
{
    struct bridge_joystick *impl = impl_from_IDirectInputDevice8W( iface );
    struct ntuser_paneport_gamepad pad;
    BOOL notify = FALSE;
    HRESULT hr = DI_OK;

    EnterCriticalSection( &impl->base.crit );
    if (impl->base.status == STATUS_ACQUIRED)
    {
        if (get_slot_gamepad( impl->slot, &pad ))
        {
            update_timer( impl );
            notify = set_device_state( impl, &pad, TRUE );
        }
        else
        {
            hr = DIERR_INPUTLOST;
            notify = TRUE;
        }
        if (notify && impl->base.hEvent) SetEvent( impl->base.hEvent );
    }
    LeaveCriticalSection( &impl->base.crit );

    return hr;
}

static HRESULT bridge_joystick_poll( IDirectInputDevice8W *iface )
{
    HRESULT hr;

    if (FAILED(hr = bridge_joystick_read( iface ))) dinput_hooks_lose_device( iface );
    else hr = DI_NOEFFECT;
    return hr;
}

/* The device keeps to its slot, so it can be acquired again when a gamepad is back in it. */
static HRESULT bridge_joystick_acquire( IDirectInputDevice8W *iface )
{
    struct bridge_joystick *impl = impl_from_IDirectInputDevice8W( iface );
    struct ntuser_paneport_gamepad pad;

    if (!get_slot_gamepad( impl->slot, &pad )) return DIERR_UNPLUGGED;
    update_timer( impl );
    return DI_OK;
}

static HRESULT bridge_joystick_unacquire( IDirectInputDevice8W *iface )
{
    struct bridge_joystick *impl = impl_from_IDirectInputDevice8W( iface );

    if (impl->looking) CancelWaitableTimer( impl->base.read_event );
    impl->looking = FALSE;
    return DI_OK;
}

static void bridge_joystick_destroy( IDirectInputDevice8W *iface )
{
    struct bridge_joystick *impl = impl_from_IDirectInputDevice8W( iface );
    TRACE( "iface %p.\n", iface );
    CloseHandle( impl->base.read_event );
}

static BOOL match_object( const struct bridge_object *object, const DIPROPHEADER *filter, DWORD flags )
{
    if (flags != DIDFT_ALL && !(flags & DIDFT_GETTYPE( object->type ))) return FALSE;

    switch (filter->dwHow)
    {
    case DIPH_DEVICE: return TRUE;
    case DIPH_BYOFFSET: return filter->dwObj == object->ofs;
    case DIPH_BYID: return (filter->dwObj & 0x00ffffff) == (object->type & 0x00ffffff);
    case DIPH_BYUSAGE: return filter->dwObj == MAKELONG( object->usage, object->usage_page );
    }

    FIXME( "unimplemented filter dwHow %#lx dwObj %#lx\n", filter->dwHow, filter->dwObj );
    return FALSE;
}

static HRESULT bridge_joystick_enum_objects( IDirectInputDevice8W *iface, const DIPROPHEADER *filter, DWORD flags,
                                             enum_object_callback callback, void *context )
{
    struct bridge_joystick *impl = impl_from_IDirectInputDevice8W( iface );
    DIDEVICEOBJECTINSTANCEW instance = {.dwSize = sizeof(instance)};
    UINT i;
    BOOL ret;

    for (i = 0; i < ARRAY_SIZE(bridge_objects); i++)
    {
        const struct bridge_object *object = bridge_objects + i;

        if (!match_object( object, filter, flags )) continue;
        instance.guidType = *object->guid;
        instance.dwOfs = object->ofs;
        instance.dwType = object->type;
        instance.dwFlags = object->flags;
        instance.wCollectionNumber = object->collection;
        instance.wUsagePage = object->usage_page;
        instance.wUsage = object->usage;
        wcscpy( instance.tszName, object->name );

        /* a collection has no data, which the index says */
        ret = callback( &impl->base, (object->type & DIDFT_COLLECTION) ? -1 : i, NULL, &instance, context );
        if (ret != DIENUM_CONTINUE) return ret;
    }

    return DIENUM_CONTINUE;
}

static HRESULT bridge_joystick_get_property( IDirectInputDevice8W *iface, DWORD property, DIPROPHEADER *header,
                                             const DIDEVICEOBJECTINSTANCEW *instance )
{
    struct bridge_joystick *impl = impl_from_IDirectInputDevice8W( iface );
    WCHAR path[PANEPORT_GAMEPAD_PATH_LEN];

    switch (property)
    {
    case (DWORD_PTR)DIPROP_PRODUCTNAME:
        lstrcpynW( ((DIPROPSTRING *)header)->wsz, impl->base.instance.tszProductName, MAX_PATH );
        return DI_OK;

    case (DWORD_PTR)DIPROP_INSTANCENAME:
        lstrcpynW( ((DIPROPSTRING *)header)->wsz, impl->base.instance.tszInstanceName, MAX_PATH );
        return DI_OK;

    case (DWORD_PTR)DIPROP_VIDPID:
        ((DIPROPDWORD *)header)->dwData = MAKELONG( PANEPORT_GAMEPAD_VENDOR_ID, PANEPORT_GAMEPAD_PRODUCT_ID );
        return DI_OK;

    case (DWORD_PTR)DIPROP_JOYSTICKID:
        ((DIPROPDWORD *)header)->dwData = impl->slot;
        return DI_OK;

    /* the name alone: there is no device that CreateFile could open */
    case (DWORD_PTR)DIPROP_GUIDANDPATH:
        get_paneport_gamepad_path( impl->slot, path );
        CharLowerW( path );
        ((DIPROPGUIDANDPATH *)header)->guidClass = GUID_DEVCLASS_HIDCLASS;
        lstrcpynW( ((DIPROPGUIDANDPATH *)header)->wszPath, path, MAX_PATH );
        return DI_OK;
    }

    return DIERR_UNSUPPORTED;
}

static const struct dinput_device_vtbl bridge_joystick_vtbl =
{
    bridge_joystick_destroy,
    bridge_joystick_poll,
    bridge_joystick_read,
    bridge_joystick_acquire,
    bridge_joystick_unacquire,
    bridge_joystick_enum_objects,
    bridge_joystick_get_property,
};

/* The defaults of Microsoft's documentation: a range of 0 to 0xffff, no dead zone and a saturation
 * of the whole range. */
static void init_object_properties( struct bridge_joystick *impl )
{
    UINT i;

    for (i = 0; i <= HAT_INDEX; i++)
    {
        struct object_properties *properties = impl->base.object_properties + i;

        properties->bit_size = i < HAT_INDEX ? 16 : 4;
        properties->logical_min = i < HAT_INDEX ? 0 : 1;
        properties->logical_max = i < HAT_INDEX ? AXIS_MAX : 8;
        properties->physical_min = 0;
        properties->physical_max = i < HAT_INDEX ? AXIS_MAX : 0x103b;
        properties->range_min = 0;
        properties->range_max = i < HAT_INDEX ? AXIS_MAX : 31500;
        properties->saturation = 10000;
        properties->granularity = 1;
    }
}

/* Takes the GUID of an instance, or that of the product or GUID_Joystick for the first gamepad there
 * is. GUID_Joystick with a number in its first field stands for that slot, as in joystick_hid.c. */
static HRESULT find_slot( const GUID *guid, UINT *slot )
{
    struct ntuser_paneport_gamepad pad;
    DIDEVICEINSTANCEW instance;
    GUID joystick = GUID_Joystick;

    for (*slot = 0; *slot < PANEPORT_GAMEPAD_SLOTS; ++*slot)
    {
        if (!get_slot_gamepad( *slot, &pad )) continue;
        init_device_instance( *slot, 0x0800, &instance );
        joystick.Data1 = GUID_Joystick.Data1 + *slot;
        if (IsEqualGUID( guid, &instance.guidInstance ) || IsEqualGUID( guid, &joystick )) return DI_OK;
        if (IsEqualGUID( guid, &instance.guidProduct ) || IsEqualGUID( guid, &GUID_Joystick )) return DI_OK;
    }

    return DIERR_DEVICENOTREG;
}

HRESULT bridge_joystick_create_device( struct dinput *dinput, const GUID *guid, IDirectInputDevice8W **out )
{
    static const struct ntuser_paneport_gamepad rest;
    struct bridge_joystick *impl;
    HRESULT hr;
    UINT slot;

    TRACE( "dinput %p, guid %s, out %p\n", dinput, debugstr_guid( guid ), out );

    *out = NULL;
    if (FAILED(hr = find_slot( guid, &slot ))) return hr;

    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    dinput_device_init( &impl->base, &bridge_joystick_vtbl, guid, dinput );
    impl->base.crit.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": bridge_joystick.base.crit");
    impl->base.dwCoopLevel = DISCL_NONEXCLUSIVE | DISCL_BACKGROUND;
    impl->slot = slot;

    init_device_instance( slot, dinput->dwVersion, &impl->base.instance );
    impl->base.caps.dwDevType = impl->base.instance.dwDevType;

    if (!(impl->base.read_event = CreateWaitableTimerW( NULL, FALSE, NULL ))) hr = DIERR_OUTOFMEMORY;
    else hr = dinput_device_init_device_format( &impl->base.IDirectInputDevice8W_iface );
    if (FAILED(hr))
    {
        IDirectInputDevice_Release( &impl->base.IDirectInputDevice8W_iface );
        return hr;
    }

    init_object_properties( impl );
    set_device_state( impl, &rest, FALSE );

    *out = &impl->base.IDirectInputDevice8W_iface;
    return DI_OK;
}
