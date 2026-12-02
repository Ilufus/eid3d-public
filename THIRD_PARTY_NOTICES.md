# Third-party notices

The renderer's own source is covered by `LICENSE.md` (PolyForm Noncommercial 1.0.0) and `NOTICE.md`. The components below keep
their own licences.

## Included in this repository

| Component | Version | Location | Licence |
|---|---|---|---|
| Dear ImGui (Omar Cornut) | 1.92.9b, commit f1cc2ae1 | `ThirdParty/imgui` | MIT, `ThirdParty/imgui/LICENSE.txt` |
| meshoptimizer (Arseny Kapoulkine), simplifier and allocator only | 1.1 | `ThirdParty/meshoptimizer` | MIT, `ThirdParty/meshoptimizer/LICENSE.md` |
| SMAA (Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro, Diego Gutierrez) | upstream `iryoku/smaa` | `ThirdParty/smaa`; generated `Source/smaa_embedded.h` | MIT, `ThirdParty/smaa/LICENSE.txt` |
| AMD FidelityFX Super Resolution 2 shaders (Advanced Micro Devices, Inc.) | 2.2.1 | `ThirdParty/fsr2`; generated `Source/fsr2_embedded.h` | MIT, `ThirdParty/fsr2/LICENSE.txt` |

`Source/smaa_embedded.h` and `Source/fsr2_embedded.h` are generated from the
files above by `Tools/embed-smaa.py` and `Tools/embed-fsr2.py`; each keeps the
upstream licence text at its top.

## Not in this repository: fetched by the builder, runtime files shipped with builds

None of the following is part of this repository. `BUILDING.md` says where to get
each one. A build copies only the runtime files listed here (and the licence texts)
next to the x64 host.

| Component | Used for | Shipped with a build | Licence |
|---|---|---|---|
| NVIDIA DLSS SDK (NGX) | DLSS super resolution, frame generation, ray reconstruction | `nvngx_dlss.dll`, `nvngx_dlssg.dll`, `nvngx_dlssd.dll`; the static `nvsdk_ngx_s.lib` is linked into `eid3d11_x64_host.exe` | NVIDIA RTX SDKs licence (`LICENSE.txt` in the SDK) |
| NVIDIA RTXDI library 3.2.0 | ray traced lamp light and indirect light (ReSTIR DI and GI) | its HLSL headers are compiled into the host's shader programs at build time | NVIDIA RTX SDKs licence (`LICENSE.txt` in the library) |
| NVIDIA NVAPI | Reflex low latency | the static `nvapi64.lib` is linked into the host | MIT (`License.txt` in the NVAPI release) |
| AMD FidelityFX SDK 2.3.0 | FSR 3.1 upscaling and frame generation | `amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll`, `amd_fidelityfx_framegeneration_dx12.dll` | API headers: MIT; signed DLLs: AMD binary licence (`Kits/FidelityFX/docs/license.md`) |
| Microsoft DirectX 12 Agility SDK 1.620.2 | Direct3D 12 runtime for the x64 host | `D3D12\D3D12Core.dll` (listed as distributable) | Microsoft DirectX licence (`LICENSE.txt` in the package) |
| Microsoft DirectX Shader Compiler (DXC) 1.9.2609 | compiling the host's DXIL programs at build time | nothing (build tool only) | MIT, University of Illinois/NCSA, Microsoft licence |

This software contains source code provided by NVIDIA Corporation: the ray
traced lamp light (`rt_direct_lights`) and indirect light (`rt_indirect_light`)
programs include the NVIDIA RTXDI library's headers when they are compiled.

NVIDIA, DLSS, GeForce RTX and Reflex are trademarks of NVIDIA Corporation. AMD and
FidelityFX are trademarks of Advanced Micro Devices, Inc. DirectX and Direct3D are
trademarks of Microsoft Corporation. This project is not affiliated with or endorsed
by any of them.

## Used with permission

- Some shading techniques (terrain anti-tiling and slope projection, soft
  shadows, water absorption and glint terms, point-shadow fading) and the
  floating combat text layout were adapted, with the author's permission, from
  the graphics code of addon.dll, the Evil Islands engine extension by Demoth.
- The town cat model (`Data/eid3d_materials/critters/cat.bin`) is converted from a
  cat model by LostSoulOne (https://github.com/LostSoulOne), based on the game's
  tiger.

## Evil Islands

Evil Islands is a game by Nival Interactive. This repository contains no game
files. The renderer runs with a copy of the game you own.
