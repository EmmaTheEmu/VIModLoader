#pragma once
// GTA VI PPSA01547 01.003.001 PS5 scene depth & HDR environment globals (disassembly-verified from eboot_01003001.bin).
// All literals in [0x400000, VP_IMAGE_END) are automatically relocated by tools/mover.py for ASLR.
#define VP_DEPTH_PYRAMID_RT 192203096ull       // 0x0b74c958: permanent R32_FLOAT SW_256B_S depth_pyramid RT (edi=0, no HTILE)
#define VP_DEPTH_PYRAMID_SRV 192203104ull      // 0x0b74c960: default SRV (tex + 0x60) of depth_pyramid
#define VP_DEPTH_PYRAMID_MIP0_SRV 192203248ull // 0x0b74c9f0: mip-0 SRV of depth_pyramid
#define VP_DEPTH_MAIN_DSV 203911848ull         // 0x0c2772a8: permanent main scene DSV (D32_FLOAT_S8X24_UINT, for DRS dims)
#define VP_DEPTH_COPY_RT 205126760ull          // 0x0c39fc68: full-res 1-mip R32_FLOAT depth copy RT (transient 0x78002f)
#define VP_DEPTH_HALF_RT 203911864ull          // 0x0c2772b8: half-res 2-mip R32_FLOAT depth RT (transient 0x65002f)
#define VP_DEPTH_VP_SLOT 245184236ull          // 0x0e9d36ec: active render grcViewport slot index
#define VP_DEPTH_VP_GAME_SLOT 245184232ull     // 0x0e9d36e8: active game grcViewport slot index (fallback)
#define VP_DEPTH_VIEWPORTS 234767744ull        // 0x0dfe4580: grcViewport[4] (stride 0x730, +0x6D0 frustum, +0x720 rend rect)

// Permanent live HDR scene color & reflection cubemaps (0x27c9600 edi=0 flags=0x88 -> uncompressed, zero DCC)
#define VP_ENV_HALF_HDR_A 198214424ull         // 0x0bd08318: permanent half-res R11G11B10_FLOAT HDR color A RT (SRV 0x0bd08320)
#define VP_ENV_HALF_HDR_B 198214440ull         // 0x0bd08328: permanent half-res R11G11B10_FLOAT HDR color B RT (Bloom input, SRV 0x0bd08330)
#define VP_ENV_MAIN_HDR 203911712ull           // 0x0c277220: permanent full-res R16G16B16A16_FLOAT main HDR color RT (SRV 0x0c277228)
#define VP_ENV_SKY_CUBE 203040880ull           // 0x0c1a2870: permanent 6-face R11G11B10_FLOAT sky scattering cubemap RT
#define VP_ENV_PREFILT_CUBE 203786760ull       // 0x0c258a08: prefilter_env_map reflection cubemap target
