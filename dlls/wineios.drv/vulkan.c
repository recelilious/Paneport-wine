/*
 * iOS driver for Paneport: Vulkan
 *
 * Copyright 2026 recelilious and the Paneport contributors
 * Copyright 2017 Roderick Colenbrander
 *
 * Adapted from dlls/winemac.drv/vulkan.c. Paneport bundles no Vulkan implementation yet, so
 * nothing runs this code.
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <dlfcn.h>

#include "iosdrv.h"
#include "wine/vulkan.h"
#include "wine/vulkan_driver.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);

static VkResult iosdrv_vulkan_surface_create( struct client_surface *client, const struct vulkan_instance *instance,
                                              VkSurfaceKHR *handle )
{
    VkMetalSurfaceCreateInfoEXT info = { .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT };

    TRACE( "%s %p %p\n", debugstr_client_surface( client ), instance, handle );

    if (!(info.pLayer = iosdrv_client_surface_acquire_layer( client ))) return VK_ERROR_INCOMPATIBLE_DRIVER;
    return instance->p_vkCreateMetalSurfaceEXT( instance->host.instance, &info, NULL /* allocator */, handle );
}

static VkBool32 iosdrv_get_physical_device_presentation_support( struct vulkan_physical_device *physical_device,
                                                                 uint32_t index )
{
    return VK_TRUE;
}

static void iosdrv_map_instance_extensions( struct vulkan_instance_extensions *extensions )
{
    if (extensions->has_VK_KHR_win32_surface) extensions->has_VK_EXT_metal_surface = 1;
    if (extensions->has_VK_EXT_metal_surface) extensions->has_VK_KHR_win32_surface = 1;
}

static void iosdrv_map_device_extensions( struct vulkan_device_extensions *extensions )
{
}

static const struct vulkan_driver_funcs iosdrv_vulkan_driver_funcs =
{
    .p_vulkan_surface_create = iosdrv_vulkan_surface_create,
    .p_get_physical_device_presentation_support = iosdrv_get_physical_device_presentation_support,
    .p_map_instance_extensions = iosdrv_map_instance_extensions,
    .p_map_device_extensions = iosdrv_map_device_extensions,
};

/***********************************************************************
 *           VulkanInit   (IOSDRV.@)
 */
UINT iosdrv_VulkanInit( UINT version, void *vulkan_handle, const struct vulkan_driver_funcs **driver_funcs )
{
    if (version != WINE_VULKAN_DRIVER_VERSION)
    {
        ERR( "version mismatch, win32u wants %u but driver has %u\n", version, WINE_VULKAN_DRIVER_VERSION );
        return STATUS_INVALID_PARAMETER;
    }
    if (!dlsym( vulkan_handle, "vkCreateMetalSurfaceEXT" )) return STATUS_NOT_SUPPORTED;

    *driver_funcs = &iosdrv_vulkan_driver_funcs;
    return STATUS_SUCCESS;
}
