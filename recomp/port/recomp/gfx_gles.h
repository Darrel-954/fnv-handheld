// GLES 3 backend for the Direct3D 9 command ring (gfx_gles.cpp), driven by host_linux_gfx.cpp's renderer thread.
#pragma once
#include <stdint.h>

struct Gles;
Gles* gles_create(int window_w, int window_h);
void gles_packet(Gles* g, uint32_t op, const uint32_t* payload, uint32_t bytes);
void gles_present(Gles* g);
void gles_overlay(Gles* g, const char* text);   // text drawn at the top of the window by gles_present ("" none)             // blit the back buffer to the window (the caller swaps)
void gles_precompile(Gles* g, bool (*tick)(), void (*swap)());   // the "Compiling shaders" screen before the first frame (FNV_PRECOMPILE)
void gles_settings_recompile(Gles* g, bool (*tick)(), void (*swap)());   // after a Present: a shader setting changed
void gfx_drain_forever();               // host_linux_gfx.cpp: consume the ring without drawing
