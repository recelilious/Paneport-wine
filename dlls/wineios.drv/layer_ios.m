/*
 * iOS driver for Paneport: the layer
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdio.h>

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

/* iosdrv_mutex guards everything here. This file includes no Windows header, whose names clash
 * with Apple's, so the declarations are those of iosdrv.h. */

void iosdrv_layer_set( void *new_layer );
int iosdrv_layer_present( const void *bits, unsigned int width, unsigned int height, unsigned int stride );
void *iosdrv_layer_get(void);
void iosdrv_layer_device_name( char *name, size_t size );
unsigned int iosdrv_layer_state(void);
unsigned int iosdrv_layer_changed(void);
void iosdrv_layer_wait(void);
void iosdrv_wait_presents(void);
void iosdrv_cursor_set_layer( void *layer );

static CAMetalLayer *layer;
static id<MTLCommandQueue> queue;
static id<MTLCommandBuffer> last_present;
static unsigned int last_width, last_height;  /* of last_present */
static unsigned int state;  /* grows when the layer or its properties change */


/***********************************************************************
 *           iosdrv_layer_set
 *
 * Takes the layer that the host attached, or NULL. The GPU is done with the old one afterwards.
 */
void iosdrv_layer_set( void *new_layer )
{
    CAMetalLayer *old_layer = layer;

    if (new_layer == layer) return;
    @autoreleasepool
    {
        /* the cursor is a sublayer of the layer that the host takes back, so it leaves first */
        iosdrv_cursor_set_layer( NULL );
        /* no thread takes the old layer while the wait for the swapchain gives the lock up */
        layer = nil;
        state++;
        iosdrv_wait_presents();
        [last_present waitUntilCompleted];
        [last_present release];
        last_present = nil;
        [old_layer release];
        layer = [(CAMetalLayer *)new_layer retain];
        iosdrv_cursor_set_layer( layer );
    }
}

unsigned int iosdrv_layer_state(void)
{
    return state;
}

unsigned int iosdrv_layer_changed(void)
{
    return ++state;
}

/* Waits until the GPU is done with the last image of the windows. */
void iosdrv_layer_wait(void)
{
    [last_present waitUntilCompleted];
}

void *iosdrv_layer_get(void)
{
    return layer;
}

void iosdrv_layer_device_name( char *name, size_t size )
{
    @autoreleasepool
    {
        id<MTLDevice> device = layer.device ? [layer.device retain] : MTLCreateSystemDefaultDevice();

        snprintf( name, size, "%s", device ? device.name.UTF8String : "Metal" );
        [device release];
    }
}


/***********************************************************************
 *           iosdrv_layer_present
 *
 * Presents an image of 32-bit BGRA pixels, which the layer scales to its own size. The driver sets
 * every property that it relies on, because the layer may have had another owner before.
 */
int iosdrv_layer_present( const void *bits, unsigned int width, unsigned int height, unsigned int stride )
{
    @autoreleasepool
    {
        CGColorSpaceRef colorspace = CGColorSpaceCreateWithName( kCGColorSpaceSRGB );
        id<MTLCommandBuffer> commands;
        id<MTLBlitCommandEncoder> blit;
        id<CAMetalDrawable> drawable;
        id<MTLBuffer> buffer;

        /* the GPU is done with the drawables of the old size before the layer gets another */
        if (width != last_width || height != last_height) [last_present waitUntilCompleted];
        last_width = width;
        last_height = height;

        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (!layer.device)
        {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            layer.device = device;
            [device release];
        }
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.colorspace = colorspace;
        layer.framebufferOnly = NO;
        layer.drawableSize = CGSizeMake( width, height );
        [CATransaction commit];
        state++;
        CGColorSpaceRelease( colorspace );

        if (queue.device != layer.device)
        {
            [queue release];
            queue = [layer.device newCommandQueue];
        }
        if (!(drawable = [layer nextDrawable])) return 0;
        buffer = [layer.device newBufferWithBytes:bits length:(NSUInteger)stride * height
                                          options:MTLResourceStorageModeShared];
        if (!buffer) return 0;

        commands = [queue commandBuffer];
        if (!(blit = [commands blitCommandEncoder]))
        {
            [buffer release];
            return 0;
        }
        [blit copyFromBuffer:buffer
                sourceOffset:0
           sourceBytesPerRow:stride
         sourceBytesPerImage:(NSUInteger)stride * height
                  sourceSize:MTLSizeMake( width, height, 1 )
                   toTexture:drawable.texture
            destinationSlice:0
            destinationLevel:0
           destinationOrigin:MTLOriginMake( 0, 0, 0 )];
        [blit endEncoding];
        [commands presentDrawable:drawable];
        [commands commit];

        [last_present release];
        last_present = [commands retain];
        [buffer release];
        return 1;
    }
}
