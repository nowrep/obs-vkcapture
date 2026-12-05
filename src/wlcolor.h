/*
OBS Linux Vulkan/OpenGL game capture
Copyright (C) 2026 SwiperN0Swiping <30219929+SwiperN0Swiping@users.noreply.github.com>

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#pragma once

#include "plugin-macros.h"

#include <stdint.h>
#include <vulkan/vulkan.h>

#if HAVE_WAYLAND

void wlcolor_install(void);

uint32_t wlcolor_surface_id(void *wl_surface);

uint32_t wlcolor_generation(void);

VkColorSpaceKHR wlcolor_declared(uint32_t surface_id, VkColorSpaceKHR fallback);

#else

static inline void wlcolor_install(void) {}
static inline uint32_t wlcolor_surface_id(void *wl_surface) { (void)wl_surface; return 0; }
static inline uint32_t wlcolor_generation(void) { return 0; }
static inline VkColorSpaceKHR wlcolor_declared(uint32_t surface_id, VkColorSpaceKHR fallback)
{
    (void)surface_id;
    return fallback;
}

#endif
