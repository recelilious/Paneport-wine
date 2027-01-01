/*
 * Changed for Paneport on 2027-01-01: creates shader resource views from pictures,
 * and loads pictures from and into sRGB formats and more formats of DDS files,
 * and fills the mip levels in D3DX11FilterTexture().
 *
 * Copyright 2016 Andrey Gusev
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

#define COBJMACROS

#include "d3dx11.h"
#include "d3dcompiler.h"
#include "dxhelpers.h"
#include "assert.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3dx);

#define D3DERR_INVALIDCALL  0x8876086c

/*
 * These are mappings from legacy DDS header formats to DXGI formats. Some
 * don't map to a DXGI_FORMAT at all, and some only map to the default format.
 */
static DXGI_FORMAT dxgi_format_from_legacy_dds_d3dx_pixel_format_id(enum d3dx_pixel_format_id format)
{
    switch (format)
    {
        /*
         * Some of these formats do have DXGI_FORMAT equivalents, but get
         * mapped to DXGI_FORMAT_R8G8B8A8_UNORM instead.
         */
        case D3DX_PIXEL_FORMAT_P8_UINT:                  return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_P8_UINT_A8_UNORM:         return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_R8G8B8A8_UNORM:           return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_R8G8B8X8_UNORM:           return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B8G8R8_UNORM:             return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B8G8R8A8_UNORM:           return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B8G8R8X8_UNORM:           return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B5G6R5_UNORM:             return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B5G5R5X1_UNORM:           return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B5G5R5A1_UNORM:           return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B2G3R3_UNORM:             return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B2G3R3A8_UNORM:           return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B4G4R4A4_UNORM:           return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B4G4R4X4_UNORM:           return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_L8A8_UNORM:               return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_L4A4_UNORM:               return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_L8_UNORM:                 return DXGI_FORMAT_R8G8B8A8_UNORM;

        /* B10G10R10A2 doesn't exist in DXGI, both map to R10G10B10A2. */
        case D3DX_PIXEL_FORMAT_B10G10R10A2_UNORM:
        case D3DX_PIXEL_FORMAT_R10G10B10A2_UNORM:        return DXGI_FORMAT_R10G10B10A2_UNORM;

        case D3DX_PIXEL_FORMAT_U16V16W16Q16_SNORM:       return DXGI_FORMAT_R16G16B16A16_SNORM;
        case D3DX_PIXEL_FORMAT_L16_UNORM:                return DXGI_FORMAT_R16G16B16A16_UNORM;
        case D3DX_PIXEL_FORMAT_R16G16B16A16_UNORM:       return DXGI_FORMAT_R16G16B16A16_UNORM;
        case D3DX_PIXEL_FORMAT_R16G16_UNORM:             return DXGI_FORMAT_R16G16_UNORM;
        case D3DX_PIXEL_FORMAT_A8_UNORM:                 return DXGI_FORMAT_A8_UNORM;
        case D3DX_PIXEL_FORMAT_R16_FLOAT:                return DXGI_FORMAT_R16_FLOAT;
        case D3DX_PIXEL_FORMAT_R16G16_FLOAT:             return DXGI_FORMAT_R16G16_FLOAT;
        case D3DX_PIXEL_FORMAT_R16G16B16A16_FLOAT:       return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case D3DX_PIXEL_FORMAT_R32_FLOAT:                return DXGI_FORMAT_R32_FLOAT;
        case D3DX_PIXEL_FORMAT_R32G32_FLOAT:             return DXGI_FORMAT_R32G32_FLOAT;
        case D3DX_PIXEL_FORMAT_R32G32B32A32_FLOAT:       return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case D3DX_PIXEL_FORMAT_G8R8_G8B8_UNORM:          return DXGI_FORMAT_G8R8_G8B8_UNORM;
        case D3DX_PIXEL_FORMAT_R8G8_B8G8_UNORM:          return DXGI_FORMAT_R8G8_B8G8_UNORM;

        case D3DX_PIXEL_FORMAT_DXT1_UNORM:               return DXGI_FORMAT_BC1_UNORM;
        case D3DX_PIXEL_FORMAT_DXT2_UNORM:               return DXGI_FORMAT_BC2_UNORM;
        case D3DX_PIXEL_FORMAT_DXT3_UNORM:               return DXGI_FORMAT_BC2_UNORM;
        case D3DX_PIXEL_FORMAT_DXT4_UNORM:               return DXGI_FORMAT_BC3_UNORM;
        case D3DX_PIXEL_FORMAT_DXT5_UNORM:               return DXGI_FORMAT_BC3_UNORM;
        case D3DX_PIXEL_FORMAT_BC4_UNORM:                return DXGI_FORMAT_BC4_UNORM;
        case D3DX_PIXEL_FORMAT_BC4_SNORM:                return DXGI_FORMAT_BC4_SNORM;
        case D3DX_PIXEL_FORMAT_BC5_UNORM:                return DXGI_FORMAT_BC5_UNORM;
        case D3DX_PIXEL_FORMAT_BC5_SNORM:                return DXGI_FORMAT_BC5_SNORM;

        /* These formats are known and explicitly unsupported on d3dx10+. */
        case D3DX_PIXEL_FORMAT_U8V8W8Q8_SNORM:
        case D3DX_PIXEL_FORMAT_U8V8_SNORM:
        case D3DX_PIXEL_FORMAT_U8V8_SNORM_Cx:
        case D3DX_PIXEL_FORMAT_U16V16_SNORM:
        case D3DX_PIXEL_FORMAT_U8V8_SNORM_L8X8_UNORM:
        case D3DX_PIXEL_FORMAT_U10V10W10_SNORM_A2_UNORM:
        case D3DX_PIXEL_FORMAT_UYVY:
        case D3DX_PIXEL_FORMAT_YUY2:
            return DXGI_FORMAT_UNKNOWN;

        default:
            FIXME("Unknown d3dx_pixel_format_id %#x.\n", format);
            return DXGI_FORMAT_UNKNOWN;
    }
}

static DXGI_FORMAT dxgi_format_from_d3dx_pixel_format_id(enum d3dx_pixel_format_id format)
{
    switch (format)
    {
        case D3DX_PIXEL_FORMAT_R8G8B8A8_UNORM:          return DXGI_FORMAT_R8G8B8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B8G8R8A8_UNORM:          return DXGI_FORMAT_B8G8R8A8_UNORM;
        case D3DX_PIXEL_FORMAT_B8G8R8X8_UNORM:          return DXGI_FORMAT_B8G8R8X8_UNORM;
        case D3DX_PIXEL_FORMAT_R10G10B10A2_UNORM:       return DXGI_FORMAT_R10G10B10A2_UNORM;
        case D3DX_PIXEL_FORMAT_R16G16B16A16_UNORM:      return DXGI_FORMAT_R16G16B16A16_UNORM;
        case D3DX_PIXEL_FORMAT_R8_UNORM:                return DXGI_FORMAT_R8_UNORM;
        case D3DX_PIXEL_FORMAT_R8G8_UNORM:              return DXGI_FORMAT_R8G8_UNORM;
        case D3DX_PIXEL_FORMAT_R16_UNORM:               return DXGI_FORMAT_R16_UNORM;
        case D3DX_PIXEL_FORMAT_R16G16_UNORM:            return DXGI_FORMAT_R16G16_UNORM;
        case D3DX_PIXEL_FORMAT_A8_UNORM:                return DXGI_FORMAT_A8_UNORM;
        case D3DX_PIXEL_FORMAT_R16_FLOAT:               return DXGI_FORMAT_R16_FLOAT;
        case D3DX_PIXEL_FORMAT_R16G16_FLOAT:            return DXGI_FORMAT_R16G16_FLOAT;
        case D3DX_PIXEL_FORMAT_R16G16B16A16_FLOAT:      return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case D3DX_PIXEL_FORMAT_R32_FLOAT:               return DXGI_FORMAT_R32_FLOAT;
        case D3DX_PIXEL_FORMAT_R32G32_FLOAT:            return DXGI_FORMAT_R32G32_FLOAT;
        case D3DX_PIXEL_FORMAT_R32G32B32_FLOAT:         return DXGI_FORMAT_R32G32B32_FLOAT;
        case D3DX_PIXEL_FORMAT_R32G32B32A32_FLOAT:      return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case D3DX_PIXEL_FORMAT_G8R8_G8B8_UNORM:         return DXGI_FORMAT_G8R8_G8B8_UNORM;
        case D3DX_PIXEL_FORMAT_R8G8_B8G8_UNORM:         return DXGI_FORMAT_R8G8_B8G8_UNORM;
        case D3DX_PIXEL_FORMAT_BC1_UNORM:               return DXGI_FORMAT_BC1_UNORM;
        case D3DX_PIXEL_FORMAT_BC2_UNORM:               return DXGI_FORMAT_BC2_UNORM;
        case D3DX_PIXEL_FORMAT_BC3_UNORM:               return DXGI_FORMAT_BC3_UNORM;
        case D3DX_PIXEL_FORMAT_BC4_UNORM:               return DXGI_FORMAT_BC4_UNORM;
        case D3DX_PIXEL_FORMAT_BC4_SNORM:               return DXGI_FORMAT_BC4_SNORM;
        case D3DX_PIXEL_FORMAT_BC5_UNORM:               return DXGI_FORMAT_BC5_UNORM;
        case D3DX_PIXEL_FORMAT_BC5_SNORM:               return DXGI_FORMAT_BC5_SNORM;
        case D3DX_PIXEL_FORMAT_R16G16B16A16_SNORM:      return DXGI_FORMAT_R16G16B16A16_SNORM;
        case D3DX_PIXEL_FORMAT_R11G11B10_FLOAT:         return DXGI_FORMAT_R11G11B10_FLOAT;
        case D3DX_PIXEL_FORMAT_R9G9B9E5_SHAREDEXP:      return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
        case D3DX_PIXEL_FORMAT_BC6H_UF16:               return DXGI_FORMAT_BC6H_UF16;
        case D3DX_PIXEL_FORMAT_BC6H_SF16:               return DXGI_FORMAT_BC6H_SF16;
        case D3DX_PIXEL_FORMAT_BC7_UNORM:               return DXGI_FORMAT_BC7_UNORM;
        case D3DX_PIXEL_FORMAT_R8_SNORM:                return DXGI_FORMAT_R8_SNORM;
        case D3DX_PIXEL_FORMAT_R8G8B8A8_SNORM:          return DXGI_FORMAT_R8G8B8A8_SNORM;
        case D3DX_PIXEL_FORMAT_R8G8_SNORM:              return DXGI_FORMAT_R8G8_SNORM;
        case D3DX_PIXEL_FORMAT_R16G16_SNORM:            return DXGI_FORMAT_R16G16_SNORM;

        /*
         * These have DXGI_FORMAT equivalents, but are explicitly unsupported on
         * d3dx10+.
         */
        case D3DX_PIXEL_FORMAT_B5G6R5_UNORM:
        case D3DX_PIXEL_FORMAT_B5G5R5A1_UNORM:
        case D3DX_PIXEL_FORMAT_B4G4R4A4_UNORM:
            return DXGI_FORMAT_UNKNOWN;

        default:
            FIXME("Unhandled d3dx_pixel_format_id %#x.\n", format);
            return DXGI_FORMAT_UNKNOWN;
    }
}

static D3DX11_IMAGE_FILE_FORMAT d3dx11_image_file_format_from_d3dx_image_file_format(enum d3dx_image_file_format iff)
{
    switch (iff)
    {
        case D3DX_IMAGE_FILE_FORMAT_BMP: return D3DX11_IFF_BMP;
        case D3DX_IMAGE_FILE_FORMAT_JPG: return D3DX11_IFF_JPG;
        case D3DX_IMAGE_FILE_FORMAT_PNG: return D3DX11_IFF_PNG;
        case D3DX_IMAGE_FILE_FORMAT_DDS: return D3DX11_IFF_DDS;
        case D3DX_IMAGE_FILE_FORMAT_TIFF: return D3DX11_IFF_TIFF;
        case D3DX_IMAGE_FILE_FORMAT_GIF: return D3DX11_IFF_GIF;
        case D3DX_IMAGE_FILE_FORMAT_WMP: return D3DX11_IFF_WMP;
        case D3DX_IMAGE_FILE_FORMAT_DDS_DXT10: return D3DX11_IFF_DDS;
        default:
            FIXME("No D3DX11_IMAGE_FILE_FORMAT for d3dx_image_file_format %d.\n", iff);
            return D3DX11_IFF_FORCE_DWORD;
    }
}

HRESULT WINAPI D3DX11GetImageInfoFromFileA(const char *src_file, ID3DX11ThreadPump *pump, D3DX11_IMAGE_INFO *info,
        HRESULT *result)
{
    WCHAR *buffer;
    int str_len;
    HRESULT hr;

    TRACE("src_file %s, pump %p, info %p, result %p.\n", debugstr_a(src_file), pump, info, result);

    if (!src_file)
        return E_FAIL;

    str_len = MultiByteToWideChar(CP_ACP, 0, src_file, -1, NULL, 0);
    if (!str_len)
        return HRESULT_FROM_WIN32(GetLastError());

    buffer = malloc(str_len * sizeof(*buffer));
    if (!buffer)
        return E_OUTOFMEMORY;

    MultiByteToWideChar(CP_ACP, 0, src_file, -1, buffer, str_len);
    hr = D3DX11GetImageInfoFromFileW(buffer, pump, info, result);

    free(buffer);

    return hr;
}

HRESULT WINAPI D3DX11GetImageInfoFromFileW(const WCHAR *src_file, ID3DX11ThreadPump *pump, D3DX11_IMAGE_INFO *info,
        HRESULT *result)
{
    void *buffer = NULL;
    DWORD size = 0;
    HRESULT hr;

    TRACE("src_file %s, pump %p, info %p, result %p.\n", debugstr_w(src_file), pump, info, result);

    if (!src_file)
        return E_FAIL;

    if (pump)
        FIXME("D3DX11 thread pump is currently unimplemented.\n");

    if (SUCCEEDED((hr = load_file(src_file, &buffer, &size))))
    {
        hr = get_image_info(buffer, size, info);
        free(buffer);
    }
    if (result)
        *result = hr;
    return hr;
}

HRESULT WINAPI D3DX11GetImageInfoFromResourceA(HMODULE module, const char *resource, ID3DX11ThreadPump *pump,
        D3DX11_IMAGE_INFO *info, HRESULT *result)
{
    uint32_t size;
    void *buffer;
    HRESULT hr;

    TRACE("module %p, resource %s, pump %p, info %p, result %p.\n",
            module, debugstr_a(resource), pump, info, result);

    if (pump)
        FIXME("D3DX11 thread pump is currently unimplemented.\n");

    if (FAILED((hr = d3dx_load_resource_a(module, resource, &buffer, &size))))
        return hr;
    hr = get_image_info(buffer, size, info);
    if (result)
        *result = hr;
    return hr;
}

HRESULT WINAPI D3DX11GetImageInfoFromResourceW(HMODULE module, const WCHAR *resource, ID3DX11ThreadPump *pump,
        D3DX11_IMAGE_INFO *info, HRESULT *result)
{
    uint32_t size;
    void *buffer;
    HRESULT hr;

    TRACE("module %p, resource %s, pump %p, info %p, result %p.\n",
            module, debugstr_w(resource), pump, info, result);

    if (pump)
        FIXME("D3DX11 thread pump is currently unimplemented.\n");

    if (FAILED((hr = d3dx_load_resource_w(module, resource, &buffer, &size))))
        return hr;
    hr = get_image_info(buffer, size, info);
    if (result)
        *result = hr;
    return hr;
}

static HRESULT d3dx11_image_info_from_d3dx_image(D3DX11_IMAGE_INFO *info, struct d3dx_image *image)
{
    D3DX11_IMAGE_FILE_FORMAT iff = d3dx11_image_file_format_from_d3dx_image_file_format(image->image_file_format);
    DXGI_FORMAT format;

    memset(info, 0, sizeof(*info));
    switch (image->image_file_format)
    {
        case D3DX_IMAGE_FILE_FORMAT_DDS_DXT10:
            format = dxgi_format_from_d3dx_pixel_format_id(image->format);
            if (format != DXGI_FORMAT_UNKNOWN && d3dx_dxgi_format_is_srgb(image->dxgi_format))
                format = image->dxgi_format;
            break;

        case D3DX_IMAGE_FILE_FORMAT_DDS:
            format = dxgi_format_from_legacy_dds_d3dx_pixel_format_id(image->format);
            break;

        default:
            if (iff == D3DX11_IFF_FORCE_DWORD)
                return E_FAIL;

            /* All other image file formats use the default format. */
            format = DXGI_FORMAT_R8G8B8A8_UNORM;
            break;
    }

    if (format == DXGI_FORMAT_UNKNOWN)
    {
        WARN("Tried to load file with unsupported pixel format %#x.\n", image->format);
        return E_FAIL;
    }

    switch (image->resource_type)
    {
        case D3DX_RESOURCE_TYPE_TEXTURE_2D:
            info->ResourceDimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
            break;

        case D3DX_RESOURCE_TYPE_CUBE_TEXTURE:
            info->ResourceDimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
            info->MiscFlags |= D3D11_RESOURCE_MISC_TEXTURECUBE;
            break;

        case D3DX_RESOURCE_TYPE_TEXTURE_3D:
            info->ResourceDimension = D3D11_RESOURCE_DIMENSION_TEXTURE3D;
            break;

        default:
            ERR("Unhandled resource type %d.\n", image->resource_type);
            return E_FAIL;
    }

    info->ImageFileFormat = iff;
    info->Width = image->size.width;
    info->Height = image->size.height;
    info->Depth = image->size.depth;
    info->ArraySize = image->layer_count;
    info->MipLevels = image->mip_levels;
    info->Format = format;
    return S_OK;
}

HRESULT get_image_info(const void *data, SIZE_T size, D3DX11_IMAGE_INFO *img_info)
{
    struct d3dx_image image;
    HRESULT hr;

    if (!data || !size)
        return E_FAIL;

    hr = d3dx_image_init(data, size, &image, 0, D3DX_IMAGE_INFO_ONLY | D3DX_IMAGE_SUPPORT_DXT10);
    if (SUCCEEDED(hr))
        hr = d3dx11_image_info_from_d3dx_image(img_info, &image);

    if (hr != S_OK)
    {
        WARN("Invalid or unsupported image file.\n");
        return E_FAIL;
    }
    return S_OK;
}

static void init_load_info(const D3DX11_IMAGE_LOAD_INFO *load_info, D3DX11_IMAGE_LOAD_INFO *out)
{
    if (load_info)
    {
        *out = *load_info;
        return;
    }

    out->Width = D3DX11_DEFAULT;
    out->Height = D3DX11_DEFAULT;
    out->Depth = D3DX11_DEFAULT;
    out->FirstMipLevel = D3DX11_DEFAULT;
    out->MipLevels = D3DX11_DEFAULT;
    out->Usage = D3DX11_DEFAULT;
    out->BindFlags = D3DX11_DEFAULT;
    out->CpuAccessFlags = D3DX11_DEFAULT;
    out->MiscFlags = D3DX11_DEFAULT;
    out->Format = D3DX11_DEFAULT;
    out->Filter = D3DX11_DEFAULT;
    out->MipFilter = D3DX11_DEFAULT;
    out->pSrcInfo = NULL;
}

HRESULT load_texture_data(const void *data, SIZE_T size, D3DX11_IMAGE_LOAD_INFO *load_info,
        D3D11_SUBRESOURCE_DATA **resource_data)
{
    uint32_t loaded_mip_level_count, max_mip_level_count, loaded_layer_count;
    const struct pixel_format_desc *fmt_desc, *src_desc, *level_desc;
    struct d3dx_subresource_data *sub_rsrcs = NULL;
    uint32_t srgb_conversion = 0, srgb_flags = 0, srgb_average;
    BOOL src_srgb, dst_srgb;
    D3DX11_IMAGE_INFO img_info;
    struct d3dx_image image;
    unsigned int i, j;
    HRESULT hr = S_OK;

    if (!data || !size)
        return E_FAIL;

    *resource_data = NULL;
    hr = d3dx_image_init(data, size, &image, 0, D3DX_IMAGE_SUPPORT_DXT10);
    if (FAILED(hr))
        return E_FAIL;

    hr = d3dx11_image_info_from_d3dx_image(&img_info, &image);
    if (FAILED(hr))
    {
        WARN("Invalid or unsupported image file, hr %#lx.\n", hr);
        hr = E_FAIL;
        goto end;
    }

    loaded_layer_count = img_info.ArraySize;
    if ((loaded_layer_count > 1) && (img_info.ResourceDimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D))
    {
        TRACE("Ignoring array size variable %u for 3D texture.\n", img_info.ArraySize);
        loaded_layer_count = 1;
    }

    if (load_info->FirstMipLevel == D3DX11_DEFAULT || load_info->FirstMipLevel >= img_info.MipLevels)
        load_info->FirstMipLevel = 0;

    if (load_info->Format == D3DX11_DEFAULT || load_info->Format == DXGI_FORMAT_FROM_FILE)
        load_info->Format = img_info.Format;
    fmt_desc = get_d3dx_pixel_format_info(d3dx_pixel_format_id_from_dxgi_format(load_info->Format));
    if (fmt_desc->format == D3DX_PIXEL_FORMAT_COUNT)
    {
        FIXME("Unknown DXGI format supplied, %#x.\n", load_info->Format);
        hr = E_NOTIMPL;
        goto end;
    }

    src_srgb = d3dx_dxgi_format_is_srgb(img_info.Format);
    dst_srgb = d3dx_dxgi_format_is_srgb(load_info->Format);
    /* A default filter has every bit set, and asks for none of these. */
    if (load_info->Filter != D3DX11_DEFAULT)
        srgb_flags = load_info->Filter & D3DX11_FILTER_SRGB;

    /* Potentially round up width/height to align with block size. */
    if (!load_info->Width || load_info->Width == D3DX11_FROM_FILE || load_info->Width == D3DX11_DEFAULT)
        load_info->Width = img_info.Width;
    load_info->Width = (load_info->Width + fmt_desc->block_width - 1) & ~(fmt_desc->block_width - 1);
    if (!load_info->Height || load_info->Height == D3DX11_FROM_FILE || load_info->Height == D3DX11_DEFAULT)
        load_info->Height = img_info.Height;
    load_info->Height = (load_info->Height + fmt_desc->block_height - 1) & ~(fmt_desc->block_height - 1);
    if (!load_info->Depth || load_info->Depth == D3DX11_FROM_FILE || load_info->Depth == D3DX11_DEFAULT)
        load_info->Depth = img_info.Depth;

    if ((load_info->Depth > 1) && (img_info.ResourceDimension != D3D11_RESOURCE_DIMENSION_TEXTURE3D))
    {
        WARN("Invalid depth value %u for image with dimension %d.\n", load_info->Depth, img_info.ResourceDimension);
        hr = E_FAIL;
        goto end;
    }

    max_mip_level_count = d3dx_get_max_mip_levels_for_size(load_info->Width, load_info->Height, load_info->Depth);
    if (!load_info->MipLevels || load_info->MipLevels == D3DX11_DEFAULT || load_info->MipLevels == D3DX11_FROM_FILE)
        load_info->MipLevels = (load_info->MipLevels == D3DX11_FROM_FILE) ? img_info.MipLevels : max_mip_level_count;
    load_info->MipLevels = min(max_mip_level_count, load_info->MipLevels);
    /* No level can be made in these formats, so the texture gets those of the file. */
    if (is_packed_format(fmt_desc))
        load_info->MipLevels = min(load_info->MipLevels, img_info.MipLevels - load_info->FirstMipLevel);

    if ((load_info->Width != image.size.width) || (load_info->Height != image.size.height)
            || (load_info->Depth != image.size.depth) || (load_info->MipLevels != image.mip_levels)
            || (fmt_desc->format != image.format) || (src_srgb != dst_srgb))
    {
        if (!load_info->Filter || load_info->Filter == D3DX11_DEFAULT)
            load_info->Filter = D3DX11_FILTER_LINEAR;
        if (FAILED(hr = d3dx_validate_filter(load_info->Filter)))
        {
            WARN("Invalid filter argument %#x.\n", load_info->Filter);
            goto end;
        }
    }
    else
    {
        load_info->Filter = D3DX11_FILTER_NONE;
    }

    /*
     * A flag of the filter says the same as an sRGB format on its side. Native
     * takes no notice of the flags when the texture is what GetImageInfo says
     * of the file. It converts last: it makes the levels in the space of the
     * file, and only the format of the file and the flags of the mip filter
     * say how it averages.
     */
    if (load_info->Width != img_info.Width || load_info->Height != img_info.Height
            || load_info->Depth != img_info.Depth || load_info->MipLevels != img_info.MipLevels
            || load_info->Format != img_info.Format)
    {
        if (srgb_flags & D3DX11_FILTER_SRGB_IN)
            src_srgb = TRUE;
        if (srgb_flags & D3DX11_FILTER_SRGB_OUT)
            dst_srgb = TRUE;
    }
    if (src_srgb != dst_srgb)
        srgb_conversion = src_srgb ? D3DX11_FILTER_SRGB_IN : D3DX11_FILTER_SRGB_OUT;
    srgb_average = d3dx_dxgi_format_is_srgb(img_info.Format) ? D3DX11_FILTER_SRGB : 0;
    load_info->Filter = (load_info->Filter & ~D3DX11_FILTER_SRGB) | srgb_average;

    /* Compressed levels cannot be converted in place. */
    level_desc = fmt_desc;
    if (srgb_conversion && is_compressed_format(fmt_desc))
        level_desc = get_d3dx_pixel_format_info(D3DX_PIXEL_FORMAT_R8G8B8A8_UNORM);

    hr = d3dx_create_subresource_data_for_texture(load_info->Width, load_info->Height, load_info->Depth,
            load_info->MipLevels, loaded_layer_count, level_desc, &sub_rsrcs);
    if (FAILED(hr))
        goto end;

    src_desc = get_d3dx_pixel_format_info(image.format);
    loaded_mip_level_count = min(img_info.MipLevels - load_info->FirstMipLevel, load_info->MipLevels);
    for (i = 0; i < loaded_layer_count; ++i)
    {
        struct volume dst_size = { load_info->Width, load_info->Height, load_info->Depth };

        for (j = 0; j < loaded_mip_level_count; ++j)
        {
            struct d3dx_subresource_data *sub_rsrc = &sub_rsrcs[i * load_info->MipLevels + j];
            const RECT unaligned_rect = { 0, 0, dst_size.width, dst_size.height };
            struct d3dx_pixels src_pixels, dst_pixels;

            hr = d3dx_image_get_pixels(&image, i, j + load_info->FirstMipLevel, &src_pixels);
            if (FAILED(hr))
                goto end;

            set_d3dx_pixels(&dst_pixels, sub_rsrc->data, sub_rsrc->row_pitch, sub_rsrc->slice_pitch, NULL, dst_size.width,
                    dst_size.height, dst_size.depth, &unaligned_rect);

            hr = d3dx_load_pixels_from_pixels(&dst_pixels, level_desc, &src_pixels, src_desc, load_info->Filter, 0);
            if (FAILED(hr))
                goto end;

            d3dx_get_next_mip_level_size(&dst_size);
        }
    }

    if (loaded_mip_level_count < load_info->MipLevels)
    {
        struct volume base_level_size = { load_info->Width, load_info->Height, load_info->Depth };
        const uint32_t base_level = loaded_mip_level_count - 1;

        if (!load_info->MipFilter || load_info->MipFilter == D3DX11_DEFAULT)
            load_info->MipFilter = D3DX11_FILTER_LINEAR;
        if (FAILED(hr = d3dx_validate_filter(load_info->MipFilter)))
        {
            WARN("Invalid mip filter argument %#x.\n", load_info->MipFilter);
            goto end;
        }
        load_info->MipFilter |= srgb_average;

        d3dx_get_mip_level_size(&base_level_size, base_level);
        for (i = 0; i < loaded_layer_count; ++i)
        {
            struct volume src_size, dst_size;

            src_size = dst_size = base_level_size;
            for (j = base_level; j < (load_info->MipLevels - 1); ++j)
            {
                struct d3dx_subresource_data *dst_data = &sub_rsrcs[i * load_info->MipLevels + j + 1];
                struct d3dx_subresource_data *src_data = &sub_rsrcs[i * load_info->MipLevels + j];
                const RECT src_unaligned_rect = { 0, 0, src_size.width, src_size.height };
                struct d3dx_pixels src_pixels, dst_pixels;
                RECT dst_unaligned_rect;

                d3dx_get_next_mip_level_size(&dst_size);
                SetRect(&dst_unaligned_rect, 0, 0, dst_size.width, dst_size.height);
                set_d3dx_pixels(&dst_pixels, dst_data->data, dst_data->row_pitch, dst_data->slice_pitch, NULL,
                        dst_size.width, dst_size.height, dst_size.depth, &dst_unaligned_rect);
                set_d3dx_pixels(&src_pixels, src_data->data, src_data->row_pitch, src_data->slice_pitch, NULL,
                        src_size.width, src_size.height, src_size.depth, &src_unaligned_rect);

                hr = d3dx_load_pixels_from_pixels(&dst_pixels, level_desc, &src_pixels, level_desc,
                        load_info->MipFilter, 0);
                if (FAILED(hr))
                    goto end;

                src_size = dst_size;
            }
        }
    }

    if (srgb_conversion)
    {
        hr = d3dx_convert_subresource_data_srgb(&sub_rsrcs, level_desc, fmt_desc, load_info->Width,
                load_info->Height, load_info->Depth, load_info->MipLevels, loaded_layer_count, srgb_conversion);
        if (FAILED(hr))
            goto end;
    }

    *resource_data = (D3D11_SUBRESOURCE_DATA *)sub_rsrcs;
    sub_rsrcs = NULL;

    load_info->Usage = (load_info->Usage == D3DX11_DEFAULT) ? D3D11_USAGE_DEFAULT : load_info->Usage;
    load_info->BindFlags = (load_info->BindFlags == D3DX11_DEFAULT) ? D3D11_BIND_SHADER_RESOURCE : load_info->BindFlags;
    load_info->CpuAccessFlags = (load_info->CpuAccessFlags == D3DX11_DEFAULT) ? 0 : load_info->CpuAccessFlags;
    load_info->MiscFlags = (load_info->MiscFlags == D3DX11_DEFAULT) ? 0 : load_info->MiscFlags;
    load_info->MiscFlags |= img_info.MiscFlags;
    /*
     * Must be present in order to get resource dimension for texture
     * creation.
     */
    assert(load_info->pSrcInfo);
    *load_info->pSrcInfo = img_info;

end:
    d3dx_image_cleanup(&image);
    free(sub_rsrcs);
    return hr;
}

HRESULT create_d3d_texture(ID3D11Device *device, D3DX11_IMAGE_LOAD_INFO *load_info,
        D3D11_SUBRESOURCE_DATA *resource_data, ID3D11Resource **texture)
{
    HRESULT hr;

    *texture = NULL;
    switch (load_info->pSrcInfo->ResourceDimension)
    {
        case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
        {
            D3D11_TEXTURE2D_DESC texture_2d_desc = { 0 };
            ID3D11Texture2D *texture_2d;

            texture_2d_desc.Width = load_info->Width;
            texture_2d_desc.Height = load_info->Height;
            texture_2d_desc.MipLevels = load_info->MipLevels;
            texture_2d_desc.ArraySize = load_info->pSrcInfo->ArraySize;
            texture_2d_desc.Format = load_info->Format;
            texture_2d_desc.SampleDesc.Count = 1;
            texture_2d_desc.Usage = load_info->Usage;
            texture_2d_desc.BindFlags = load_info->BindFlags;
            texture_2d_desc.CPUAccessFlags = load_info->CpuAccessFlags;
            texture_2d_desc.MiscFlags = load_info->MiscFlags;

            if (FAILED(hr = ID3D11Device_CreateTexture2D(device, &texture_2d_desc, resource_data, &texture_2d)))
            {
                WARN("Texture creation failed, hr %#lx.\n", hr);
                return hr;
            }
            *texture = (ID3D11Resource *)texture_2d;
            break;
        }

        case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
        {
            D3D11_TEXTURE3D_DESC texture_3d_desc = { 0 };
            ID3D11Texture3D *texture_3d;

            texture_3d_desc.Width = load_info->Width;
            texture_3d_desc.Height = load_info->Height;
            texture_3d_desc.Depth = load_info->Depth;
            texture_3d_desc.MipLevels = load_info->MipLevels;
            texture_3d_desc.Format = load_info->Format;
            texture_3d_desc.Usage = load_info->Usage;
            texture_3d_desc.BindFlags = load_info->BindFlags;
            texture_3d_desc.CPUAccessFlags = load_info->CpuAccessFlags;
            texture_3d_desc.MiscFlags = load_info->MiscFlags;

            if (FAILED(hr = ID3D11Device_CreateTexture3D(device, &texture_3d_desc, resource_data, &texture_3d)))
            {
                WARN("Texture creation failed, hr %#lx.\n", hr);
                return hr;
            }
            *texture = (ID3D11Resource *)texture_3d;
            break;
        }

        default:
            FIXME("Unhandled resource dimension %d.\n", load_info->pSrcInfo->ResourceDimension);
            return E_NOTIMPL;
    }

    return S_OK;
}

static void dump_image_info(const D3DX11_IMAGE_INFO *image_info)
{
    if (!image_info)
    {
        TRACE("image info (null).\n");
        return;
    }
    TRACE("image info: Width %u, Height %u, Depth %u, ArraySize %u, MipLevels %u.\n",
            image_info->Width, image_info->Height, image_info->Depth, image_info->ArraySize, image_info->MipLevels);
    TRACE("MiscFlags %#x, Format %#x, ResourceDimension %u, ImageFileFormat %u.\n",
            image_info->MiscFlags, image_info->Format, image_info->ResourceDimension, image_info->ImageFileFormat);
}

static void dump_image_load_info(const D3DX11_IMAGE_LOAD_INFO *load_info)
{
    if (!load_info)
    {
        TRACE("load info (null).\n");
        return;
    }
    TRACE("Width %u, Height %u, Depth %u, FirstMipLevel %u, MipLevels %u, Usage %u.\n",
            load_info->Width, load_info->Height, load_info->Depth, load_info->FirstMipLevel,
            load_info->MipLevels, load_info->Usage);
    TRACE("BindFlags %#x, CpuAccessFlags %#x, MiscFlags %#x, Format %u (%#x), Filter %u, MipFilter %u.\n",
            load_info->BindFlags, load_info->CpuAccessFlags, load_info->MiscFlags,
            load_info->Format, load_info->Format, load_info->Filter, load_info->MipFilter);
    dump_image_info(load_info->pSrcInfo);
}

static HRESULT create_texture(ID3D11Device *device, const void *data, SIZE_T size,
        D3DX11_IMAGE_LOAD_INFO *load_info, ID3D11Resource **texture)
{
    D3D11_SUBRESOURCE_DATA *resource_data;
    D3DX11_IMAGE_LOAD_INFO load_info_copy;
    D3DX11_IMAGE_INFO img_info;
    HRESULT hr;

    if (TRACE_ON(d3dx))
        dump_image_load_info(load_info);

    init_load_info(load_info, &load_info_copy);
    if (!load_info_copy.pSrcInfo)
        load_info_copy.pSrcInfo = &img_info;

    if (FAILED((hr = load_texture_data(data, size, &load_info_copy, &resource_data))))
        return hr;
    hr = create_d3d_texture(device, &load_info_copy, resource_data, texture);
    free(resource_data);
    return hr;
}

HRESULT WINAPI D3DX11CreateTextureFromFileA(ID3D11Device *device, const char *src_file,
        D3DX11_IMAGE_LOAD_INFO *load_info, ID3DX11ThreadPump *pump, ID3D11Resource **texture, HRESULT *hresult)
{
    WCHAR *buffer;
    int str_len;
    HRESULT hr;

    TRACE("device %p, src_file %s, load_info %p, pump %p, texture %p, hresult %p.\n",
            device, debugstr_a(src_file), load_info, pump, texture, hresult);

    if (!device)
        return E_INVALIDARG;
    if (!src_file)
        return E_FAIL;

    if (!(str_len = MultiByteToWideChar(CP_ACP, 0, src_file, -1, NULL, 0)))
        return HRESULT_FROM_WIN32(GetLastError());

    if (!(buffer = malloc(str_len * sizeof(*buffer))))
        return E_OUTOFMEMORY;

    MultiByteToWideChar(CP_ACP, 0, src_file, -1, buffer, str_len);
    hr = D3DX11CreateTextureFromFileW(device, buffer, load_info, pump, texture, hresult);

    free(buffer);

    return hr;
}

HRESULT WINAPI D3DX11CreateTextureFromFileW(ID3D11Device *device, const WCHAR *src_file,
        D3DX11_IMAGE_LOAD_INFO *load_info, ID3DX11ThreadPump *pump, ID3D11Resource **texture, HRESULT *hresult)
{
    void *buffer = NULL;
    DWORD size = 0;
    HRESULT hr;

    TRACE("device %p, src_file %s, load_info %p, pump %p, texture %p, hresult %p.\n",
            device, debugstr_w(src_file), load_info, pump, texture, hresult);

    if (!device)
        return E_INVALIDARG;
    if (!src_file)
        return E_FAIL;

    if (pump)
        FIXME("D3DX11 thread pump is currently unimplemented.\n");

    if (SUCCEEDED((hr = load_file(src_file, &buffer, &size))))
    {
        hr = create_texture(device, buffer, size, load_info, texture);
        free(buffer);
    }
    if (hresult)
        *hresult = hr;
    return hr;
}

HRESULT WINAPI D3DX11CreateTextureFromResourceA(ID3D11Device *device, HMODULE module, const char *resource,
        D3DX11_IMAGE_LOAD_INFO *load_info, ID3DX11ThreadPump *pump, ID3D11Resource **texture, HRESULT *hresult)
{
    uint32_t size;
    void *buffer;
    HRESULT hr;

    TRACE("device %p, module %p, resource %s, load_info %p, pump %p, texture %p, hresult %p.\n",
            device, module, debugstr_a(resource), load_info, pump, texture, hresult);

    if (!device)
        return E_INVALIDARG;

    if (pump)
        FIXME("D3DX11 thread pump is currently unimplemented.\n");

    if (FAILED((hr = d3dx_load_resource_a(module, resource, &buffer, &size))))
        return hr;
    hr = create_texture(device, buffer, size, load_info, texture);
    if (hresult)
        *hresult = hr;
    return hr;
}

HRESULT WINAPI D3DX11CreateTextureFromResourceW(ID3D11Device *device, HMODULE module, const WCHAR *resource,
        D3DX11_IMAGE_LOAD_INFO *load_info, ID3DX11ThreadPump *pump, ID3D11Resource **texture, HRESULT *hresult)
{
    uint32_t size;
    void *buffer;
    HRESULT hr;

    TRACE("device %p, module %p, resource %s, load_info %p, pump %p, texture %p, hresult %p.\n",
            device, module, debugstr_w(resource), load_info, pump, texture, hresult);

    if (!device)
        return E_INVALIDARG;

    if (pump)
        FIXME("D3DX11 thread pump is currently unimplemented.\n");

    if (FAILED((hr = d3dx_load_resource_w(module, resource, &buffer, &size))))
        return hr;
    hr = create_texture(device, buffer, size, load_info, texture);
    if (hresult)
        *hresult = hr;
    return hr;
}

static HRESULT create_shader_resource_view(ID3D11Device *device, const void *data, SIZE_T size,
        D3DX11_IMAGE_LOAD_INFO *load_info, ID3D11ShaderResourceView **view)
{
    D3D11_SHADER_RESOURCE_VIEW_DESC view_desc, *desc = NULL;
    D3D11_RESOURCE_DIMENSION dimension;
    D3D11_TEXTURE2D_DESC texture_desc;
    ID3D11Resource *texture;
    HRESULT hr;

    if (FAILED((hr = create_texture(device, data, size, load_info, &texture))))
        return hr;

    /* Without a description the view has the format, the kind and all mip
     * levels of the texture. Of a picture with several slices native shows
     * the first one, and the shader of the program then reads a Texture2D. */
    ID3D11Resource_GetType(texture, &dimension);
    if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
    {
        ID3D11Texture2D_GetDesc((ID3D11Texture2D *)texture, &texture_desc);
        if (texture_desc.ArraySize > 1 && !(texture_desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE))
        {
            view_desc.Format = texture_desc.Format;
            view_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            view_desc.Texture2D.MostDetailedMip = 0;
            view_desc.Texture2D.MipLevels = texture_desc.MipLevels;
            desc = &view_desc;
        }
    }

    /* The view holds the only reference to the texture. */
    *view = NULL;
    hr = ID3D11Device_CreateShaderResourceView(device, texture, desc, view);
    if (FAILED(hr))
        WARN("View creation failed, hr %#lx.\n", hr);
    ID3D11Resource_Release(texture);
    return hr;
}

HRESULT WINAPI D3DX11CreateShaderResourceViewFromFileA(ID3D11Device *device, const char *src_file,
        D3DX11_IMAGE_LOAD_INFO *load_info, ID3DX11ThreadPump *pump,
        ID3D11ShaderResourceView **view, HRESULT *hresult)
{
    WCHAR *buffer;
    int str_len;
    HRESULT hr;

    TRACE("device %p, src_file %s, load_info %p, pump %p, view %p, hresult %p.\n",
            device, debugstr_a(src_file), load_info, pump, view, hresult);

    if (!device)
        return E_INVALIDARG;
    if (!src_file)
        return E_FAIL;

    if (!(str_len = MultiByteToWideChar(CP_ACP, 0, src_file, -1, NULL, 0)))
        return HRESULT_FROM_WIN32(GetLastError());

    if (!(buffer = malloc(str_len * sizeof(*buffer))))
        return E_OUTOFMEMORY;

    MultiByteToWideChar(CP_ACP, 0, src_file, -1, buffer, str_len);
    hr = D3DX11CreateShaderResourceViewFromFileW(device, buffer, load_info, pump, view, hresult);

    free(buffer);

    return hr;
}

HRESULT WINAPI D3DX11CreateShaderResourceViewFromFileW(ID3D11Device *device, const WCHAR *src_file,
        D3DX11_IMAGE_LOAD_INFO *load_info, ID3DX11ThreadPump *pump,
        ID3D11ShaderResourceView **view, HRESULT *hresult)
{
    void *buffer = NULL;
    DWORD size = 0;
    HRESULT hr;

    TRACE("device %p, src_file %s, load_info %p, pump %p, view %p, hresult %p.\n",
            device, debugstr_w(src_file), load_info, pump, view, hresult);

    if (!device)
        return E_INVALIDARG;
    if (!src_file)
        return E_FAIL;

    /* The view is there when the call returns, so a wait for the pump finds
     * nothing left to do. */
    if (pump)
        FIXME("The thread pump is not used.\n");

    if (SUCCEEDED((hr = load_file(src_file, &buffer, &size))))
    {
        hr = create_shader_resource_view(device, buffer, size, load_info, view);
        free(buffer);
    }
    if (hresult)
        *hresult = hr;
    return hr;
}

HRESULT WINAPI D3DX11CreateShaderResourceViewFromResourceA(ID3D11Device *device, HMODULE module,
        const char *resource, D3DX11_IMAGE_LOAD_INFO *load_info, ID3DX11ThreadPump *pump,
        ID3D11ShaderResourceView **view, HRESULT *hresult)
{
    uint32_t size;
    void *buffer;
    HRESULT hr;

    TRACE("device %p, module %p, resource %s, load_info %p, pump %p, view %p, hresult %p.\n",
            device, module, debugstr_a(resource), load_info, pump, view, hresult);

    if (FAILED((hr = d3dx_load_resource_a(module, resource, &buffer, &size))))
        return hr;
    return D3DX11CreateShaderResourceViewFromMemory(device, buffer, size, load_info, pump, view, hresult);
}

HRESULT WINAPI D3DX11CreateShaderResourceViewFromResourceW(ID3D11Device *device, HMODULE module,
        const WCHAR *resource, D3DX11_IMAGE_LOAD_INFO *load_info, ID3DX11ThreadPump *pump,
        ID3D11ShaderResourceView **view, HRESULT *hresult)
{
    uint32_t size;
    void *buffer;
    HRESULT hr;

    TRACE("device %p, module %p, resource %s, load_info %p, pump %p, view %p, hresult %p.\n",
            device, module, debugstr_w(resource), load_info, pump, view, hresult);

    if (FAILED((hr = d3dx_load_resource_w(module, resource, &buffer, &size))))
        return hr;
    return D3DX11CreateShaderResourceViewFromMemory(device, buffer, size, load_info, pump, view, hresult);
}

HRESULT WINAPI D3DX11CreateShaderResourceViewFromMemory(ID3D11Device *device, const void *data,
        SIZE_T data_size, D3DX11_IMAGE_LOAD_INFO *load_info, ID3DX11ThreadPump *pump,
        ID3D11ShaderResourceView **view, HRESULT *hresult)
{
    HRESULT hr;

    TRACE("device %p, data %p, data_size %Iu, load_info %p, pump %p, view %p, hresult %p.\n",
            device, data, data_size, load_info, pump, view, hresult);

    if (!device)
        return E_INVALIDARG;
    if (!data)
        return E_FAIL;

    if (pump)
        FIXME("The thread pump is not used.\n");

    hr = create_shader_resource_view(device, data, data_size, load_info, view);
    if (hresult)
        *hresult = hr;
    return hr;
}

HRESULT WINAPI D3DX11CreateTextureFromMemory(ID3D11Device *device, const void *data,
        SIZE_T data_size, D3DX11_IMAGE_LOAD_INFO *load_info, ID3DX11ThreadPump *pump,
        ID3D11Resource **texture, HRESULT *hresult)
{
    HRESULT hr;

    TRACE("device %p, data %p, data_size %Iu, load_info %p, pump %p, texture %p, hresult %p.\n",
            device, data, data_size, load_info, pump, texture, hresult);

    if (!device)
        return E_INVALIDARG;
    if (!data)
        return E_FAIL;

    if (pump)
        FIXME("D3DX11 thread pump is currently unimplemented.\n");

    hr = create_texture(device, data, data_size, load_info, texture);
    if (hresult)
        *hresult = hr;
    return hr;
}

HRESULT WINAPI D3DX11FilterTexture(ID3D11DeviceContext *context, ID3D11Resource *texture, UINT src_level, UINT filter)
{
    const struct pixel_format_desc *fmt_desc;
    D3D11_TEXTURE2D_DESC desc, staging_desc;
    D3D11_RESOURCE_DIMENSION dimension;
    ID3D11Texture2D *staging;
    ID3D11Device *device;
    unsigned int i, j;
    HRESULT hr;

    TRACE("context %p, texture %p, src_level %u, filter %#x.\n", context, texture, src_level, filter);

    if (!context || !texture)
        return D3DERR_INVALIDCALL;
    if (src_level == D3DX11_DEFAULT)
        src_level = 0;
    if (!filter || filter == D3DX11_DEFAULT)
        filter = D3DX11_FILTER_LINEAR;
    if (FAILED(hr = d3dx_validate_filter(filter)))
        return hr;

    ID3D11Resource_GetType(texture, &dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
    {
        FIXME("Unhandled resource dimension %d.\n", dimension);
        return E_NOTIMPL;
    }
    ID3D11Texture2D_GetDesc((ID3D11Texture2D *)texture, &desc);
    if (desc.Usage == D3D11_USAGE_IMMUTABLE)
        return D3DERR_INVALIDCALL;
    if (src_level >= desc.MipLevels - 1)
        return S_OK;

    fmt_desc = get_d3dx_pixel_format_info(d3dx_pixel_format_id_from_dxgi_format(desc.Format));
    if (!is_conversion_from_supported(fmt_desc) || !is_conversion_to_supported(fmt_desc))
        return E_NOTIMPL;
    if (d3dx_dxgi_format_is_srgb(desc.Format))
        filter |= D3DX11_FILTER_SRGB;

    staging_desc = desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    staging_desc.MiscFlags = 0;
    ID3D11Resource_GetDevice(texture, &device);
    hr = ID3D11Device_CreateTexture2D(device, &staging_desc, NULL, &staging);
    ID3D11Device_Release(device);
    if (FAILED(hr))
        return hr;
    ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)staging, texture);

    for (i = 0; i < desc.ArraySize; ++i)
    {
        struct volume src_size = { desc.Width, desc.Height, 1 };

        d3dx_get_mip_level_size(&src_size, src_level);
        for (j = src_level; j < desc.MipLevels - 1; ++j)
        {
            const RECT src_rect = { 0, 0, src_size.width, src_size.height };
            const unsigned int src_idx = i * desc.MipLevels + j;
            D3D11_MAPPED_SUBRESOURCE src_map, dst_map;
            struct d3dx_pixels src_pixels, dst_pixels;
            struct volume dst_size = src_size;
            RECT dst_rect;

            d3dx_get_next_mip_level_size(&dst_size);
            SetRect(&dst_rect, 0, 0, dst_size.width, dst_size.height);
            hr = ID3D11DeviceContext_Map(context, (ID3D11Resource *)staging, src_idx, D3D11_MAP_READ, 0, &src_map);
            if (FAILED(hr))
                goto exit;
            hr = ID3D11DeviceContext_Map(context, (ID3D11Resource *)staging, src_idx + 1, D3D11_MAP_READ_WRITE, 0,
                    &dst_map);
            if (SUCCEEDED(hr))
            {
                set_d3dx_pixels(&src_pixels, src_map.pData, src_map.RowPitch, src_map.DepthPitch, NULL,
                        src_size.width, src_size.height, 1, &src_rect);
                set_d3dx_pixels(&dst_pixels, dst_map.pData, dst_map.RowPitch, dst_map.DepthPitch, NULL,
                        dst_size.width, dst_size.height, 1, &dst_rect);
                hr = d3dx_load_pixels_from_pixels(&dst_pixels, fmt_desc, &src_pixels, fmt_desc, filter, 0);
                ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, src_idx + 1);
            }
            ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, src_idx);
            if (FAILED(hr))
                goto exit;
            src_size = dst_size;
        }
    }

    /* The copies come last, so that no Map() has to wait for one of them. */
    for (i = 0; i < desc.ArraySize; ++i)
    {
        for (j = src_level + 1; j < desc.MipLevels; ++j)
            ID3D11DeviceContext_CopySubresourceRegion(context, texture, i * desc.MipLevels + j, 0, 0, 0,
                    (ID3D11Resource *)staging, i * desc.MipLevels + j, NULL);
    }

exit:
    ID3D11Texture2D_Release(staging);
    return hr;
}

HRESULT WINAPI D3DX11SaveTextureToFileW(ID3D11DeviceContext *context, ID3D11Resource *texture,
        D3DX11_IMAGE_FILE_FORMAT format, const WCHAR *filename)
{
    FIXME("context %p, texture %p, format %u, filename %s stub!\n",
            context, texture, format, debugstr_w(filename));

    return E_NOTIMPL;
}

HRESULT WINAPI D3DX11SaveTextureToFileA(ID3D11DeviceContext *context, ID3D11Resource *texture,
        D3DX11_IMAGE_FILE_FORMAT format, const char *filename)
{
    FIXME("context %p, texture %p, format %u, filename %s stub!\n",
            context, texture, format, debugstr_a(filename));

    return E_NOTIMPL;
}

HRESULT WINAPI D3DX11SaveTextureToMemory(ID3D11DeviceContext *context, ID3D11Resource *texture,
        D3DX11_IMAGE_FILE_FORMAT format, ID3D10Blob **buffer, UINT flags)
{
    FIXME("context %p, texture %p, format %u, buffer %p, flags %#x stub!\n",
            context, texture, format, buffer, flags);

    return E_NOTIMPL;
}

HRESULT WINAPI D3DX11LoadTextureFromTexture(ID3D11DeviceContext *context, ID3D11Resource *src_texture,
        D3DX11_TEXTURE_LOAD_INFO *info, ID3D11Resource *dst_texture)
{
    FIXME("context %p, src_texture %p, info %p, dst_texture %p stub!\n",
            context, src_texture, info, dst_texture);

    return E_NOTIMPL;
}

HRESULT WINAPI D3DX11GetImageInfoFromMemory(const void *src_data, SIZE_T src_data_size, ID3DX11ThreadPump *pump,
        D3DX11_IMAGE_INFO *img_info, HRESULT *hresult)
{
    HRESULT hr;

    TRACE("src_data %p, src_data_size %Iu, pump %p, img_info %p, hresult %p.\n", src_data, src_data_size, pump,
            img_info, hresult);

    if (!src_data)
        return E_FAIL;
    if (pump)
        FIXME("D3DX11 thread pump is currently unimplemented.\n");

    hr = get_image_info(src_data, src_data_size, img_info);
    if (hresult)
        *hresult = hr;
    return hr;
}
