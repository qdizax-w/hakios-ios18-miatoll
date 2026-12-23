// What the tests expect of the chip the build is for: written here by hand from the sources named, so that the tables in
// a6xx.hpp and this are two readings of them and not one.
#pragma once

#include <cstdint>

namespace chip {

#ifndef ARCTURUS_ENGINE_A618
// the Adreno 635: Mesa's freedreno_devices.h, __info14; the kernel's bsd/dev/darwin.adreno.c
inline constexpr uint32_t kId = 0x06030500;
inline constexpr uint32_t kInstrCache = 127;            // groups of a shader's preload
inline constexpr uint32_t kFibers = 4096, kSps = 2;     // a stage's private memory is laid out by them
inline constexpr uint32_t kCcuSysmem = 0x10000000;      // colour cache after two CCUs' depth caches: 0x20000, in 4 KiB at bit 23
inline constexpr uint32_t kTpl1DbgEco = 0x05008000, kVpcDbgEco = 0x02000000, kSpChicken = 5120, kUcheClientPf = 132;
inline constexpr bool kLpac = true;                     // the id registers' second copies (SP_CS_CNTL_0, HLSQ_CS_CTRL_REG1)
inline constexpr bool kCubic = true;                    // the sampler's cubic filter
inline constexpr bool kTiles = true;                    // the bins the tiled tests count are this chip's
#else
// the Adreno 618: Mesa's freedreno_devices.py, the row of 615, 616, 618 and 619; the kernel's bsd/dev/board/adreno618.c
inline constexpr uint32_t kId = 0x06010800;
inline constexpr uint32_t kInstrCache = 64;
inline constexpr uint32_t kFibers = 2048, kSps = 1;
inline constexpr uint32_t kCcuSysmem = 0x08000000;      // one CCU's depth cache before it: 0x10000
inline constexpr uint32_t kTpl1DbgEco = 0x00108000, kVpcDbgEco = 0, kSpChicken = 0x430, kUcheClientPf = 4;
inline constexpr bool kLpac = false;
inline constexpr bool kCubic = false;
inline constexpr bool kTiles = false;                   // bins 32 rows tall at least and one CCU's share of GMEM: other counts
#endif

}  // namespace chip

// a test that counts the A635's bins: said and left out of another chip's build, where the plug-in leaves GMEM off
#define TILES_OF_THE_A635()                                                                       \
    do {                                                                                          \
        if (!chip::kTiles) {                                                                      \
            std::printf("       (counts the A635's bins: not run for this chip)\n");              \
            return;                                                                               \
        }                                                                                         \
    } while (0)
