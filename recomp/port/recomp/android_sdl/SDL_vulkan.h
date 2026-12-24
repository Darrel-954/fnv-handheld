// Android stand-in (see SDL.h here) for the SDL Vulkan calls gfx_vk.cpp makes: the system loader (libvulkan.so,
// loaded at run time), no window surface and no instance extensions (what the AHardwareBuffer path needs is core in
// Vulkan 1.1). gfx_vk.cpp's FNV_ANDROID path renders into the frame link's AHardwareBuffers (android_sdl::link_connect)
// instead of a swapchain.
#pragma once
#include "SDL.h"
#include <dlfcn.h>
#include <vulkan/vulkan.h>
inline void* SDL_Vulkan_GetVkGetInstanceProcAddr()
{
    static void* lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { android_sdl::err = "libvulkan.so not found"; return nullptr; }
    return dlsym(lib, "vkGetInstanceProcAddr");
}
inline bool SDL_Vulkan_GetInstanceExtensions(SDL_Window*, unsigned* n, const char**) { *n = 0; return true; }
inline bool SDL_Vulkan_CreateSurface(SDL_Window*, VkInstance, VkSurfaceKHR* s) { *s = VK_NULL_HANDLE; return true; }
inline void SDL_Vulkan_GetDrawableSize(SDL_Window* w, int* x, int* y) { *x = w ? w->w : 0; *y = w ? w->h : 0; }
