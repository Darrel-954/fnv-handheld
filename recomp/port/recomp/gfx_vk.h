// Vulkan renderer (FNV_GFX_API=vulkan): consumes the same D3D9 command packets as the GLES one (gfx_gles.cpp) and
// presents through its own swapchain. Built in stages (see AGENTS.md "Vulkan renderer"); stage 1 is the device,
// swapchain and the back buffer (clears and Present); draws are counted, not executed yet.
#pragma once
#include <stdint.h>

struct SDL_Window;
struct Vk;
Vk* vk_create(SDL_Window* win, int window_w, int window_h);   // nullptr (logged) when Vulkan is unusable
void vk_packet(Vk* v, uint32_t op, const uint32_t* payload, uint32_t bytes);
void vk_present(Vk* v);                                      // scales the back buffer to the window and presents
void vk_overlay(Vk* v, const char* text);                    // fps overlay text ("" none); stage 1 logs it only
void vk_precompile(Vk* v, bool (*tick)());                   // the "Compiling shaders" screen before the first frame (FNV_PRECOMPILE)
void vk_settings_recompile(Vk* v, bool (*tick)());   // after a Present: a shader setting changed (OP_SHADER_SETTINGS)
