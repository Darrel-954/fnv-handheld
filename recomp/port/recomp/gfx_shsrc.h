// Shader bytecode from the game's own files, for the program / pipeline warm-up (gfx_gles.cpp, gfx_vk.cpp).
//
// Skyrim creates its shaders only when an area first needs them, so a list of programs seen before cannot be built
// ahead from the game's shader objects alone. Its compiled D3D9 shaders are on disk, though: the .fxp files of
// "Data/Skyrim - Shaders.bsa" (stored uncompressed) and a few embedded in the executable. shsrc_start() maps those
// files, finds every shader token stream in them (version token .. end token 0x0000FFFF, the span pal_d3d9.cpp hashes
// for OP_CREATE_SHADER) on a background thread and keeps a copy of the ones whose SHA-1 key is wanted. Nothing is
// written: the bytecode comes from the user's own game files each run.
#pragma once
#include <stdint.h>
#include <string>
#include <unordered_set>
#include <vector>

// Start the scan (once). need: the shader keys (40 hex digits, as gfx_gles.cpp's shader_key) the warm-up lists.
void shsrc_start(const std::unordered_set<std::string>& need);
// The bytecode of a wanted shader once the scan is done, else null. stage: 0 vertex, 1 pixel.
const std::vector<uint32_t>* shsrc_find(const std::string& key, uint32_t* stage);
// The scan has finished (found or not).
bool shsrc_done();
// Free the copies (the warm-up is over).
void shsrc_release();
// SHA-1 of a byte span (pal_d3d9.cpp's, the OP_CREATE_SHADER key).
void pal_sha1(const uint8_t* p, uint32_t n, uint32_t out[5]);
