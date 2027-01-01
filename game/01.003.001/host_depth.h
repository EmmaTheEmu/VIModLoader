#pragma once
// GTA VI PPSA01547 01.003.001 PS5 scene depth globals (disassembly-verified from eboot_01003001.bin).
// All literals in [0x400000, VP_IMAGE_END) are automatically relocated by tools/mover.py for ASLR.
#define VP_DEPTH_PYRAMID_RT 192203096ull       // 0x0b74c958: permanent R32_FLOAT SW_256B_S depth_pyramid RT (edi=0, no HTILE)
#define VP_DEPTH_PYRAMID_SRV 192203104ull      // 0x0b74c960: default SRV (tex + 0x60) of depth_pyramid
#define VP_DEPTH_PYRAMID_MIP0_SRV 192203248ull // 0x0b74c9f0: mip-0 SRV of depth_pyramid
#define VP_DEPTH_MAIN_DSV 203911848ull         // 0x0c2772a8: permanent main scene DSV (D32_FLOAT_S8X24_UINT, for DRS dims)
#define VP_DEPTH_VP_SLOT 245184236ull          // 0x0e9d36ec: active render grcViewport slot index
#define VP_DEPTH_VP_GAME_SLOT 245184232ull     // 0x0e9d36e8: active game grcViewport slot index (fallback)
#define VP_DEPTH_VIEWPORTS 234767744ull        // 0x0dfe4580: grcViewport[4] (stride 0x730, +0x6D0 frustum, +0x720 rend rect)
