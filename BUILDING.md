# Building

The renderer is two binaries built from one source tree:

- `ddraw.dll`: the 32-bit renderer the game loads (Direct3D 11);
- `eid3d11_x64_host.exe`: the 64-bit render host (Direct3D 12, ray tracing,
  DLSS, FSR 3 frame generation, Reflex).

## Requirements

- Windows 10 or 11.
- Visual Studio 2022 (any edition) with **Desktop development with C++**,
  including the x86 and x64 MSVC tools and a Windows 10/11 SDK. `nmake`, `cl`,
  `rc` and `fxc` come from these; the build finds Visual Studio itself.
- PowerShell 5.1 (part of Windows).
- Git, optional: when the checkout is a Git repository the build stamps its
  commit into the DLL (the in-game overlay shows it); otherwise it says
  `unversioned`.

The 32-bit `ddraw.dll` needs nothing else. The x64 host needs six SDKs that are
not part of this repository (their licences do not allow it, or they are large
binary packages). Download each one and either unpack it under `external\` in
this checkout, with the folder names below, or set the environment variable.

| SDK | Version | Where to get it | Folder under `external\` | Or set |
|---|---|---|---|---|
| NVIDIA DLSS SDK | 310.9.16 (tag `v310.9.16`) | <https://github.com/NVIDIA/DLSS> | `dlss` (holds `include\nvsdk_ngx.h`) | `EID3D11_DLSS_SDK` |
| AMD FidelityFX SDK | 2.3.0 | <https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases> | `fidelityfx-sdk` (holds `Kits\FidelityFX\api\include\ffx_api.h`) | `EID3D11_FFX_SDK` (the `Kits\FidelityFX` folder) |
| NVIDIA NVAPI | commit `70d337d` | <https://github.com/NVIDIA/nvapi> | `nvapi` (holds `nvapi.h`, `amd64\nvapi64.lib`) | `EID3D11_NVAPI_SDK` |
| Microsoft DirectX 12 Agility SDK | 1.620.2 | NuGet package `Microsoft.Direct3D.D3D12` 1.620.2 (<https://www.nuget.org/packages/Microsoft.Direct3D.D3D12/1.620.2>); a `.nupkg` is a zip file | `agility-sdk` (holds `build\native\bin\x64\D3D12Core.dll`) | `EID3D11_AGILITY_SDK` |
| Microsoft DirectX Shader Compiler | 1.9.2609 | <https://github.com/microsoft/DirectXShaderCompiler/releases> | `dxc` (holds `bin\x64\dxc.exe`, `dxcompiler.dll`, `dxil.dll`) | `EID3D11_DXC` (the `bin\x64` folder) |
| NVIDIA RTXDI library | 3.2.0 (commit `b67f61cd`) | <https://github.com/NVIDIA-RTX/RTXDI-Library> | `rtxdi` (holds `Include\Rtxdi\RtxdiParameters.h`) | `EID3D11_RTXDI_SDK` |

`external\` is ignored by Git. Use the versions listed: the DXC that ships with
the Windows SDK (1.6) fails on several of the water programs, and a different DXC
version recompiles every program.

## Build

From any command prompt in the checkout:

```bat
build-local-x86.cmd
```

The build is incremental. The first build compiles every shader program (a few
minutes); later builds recompile only what changed.

Options (environment variables):

- `EID3D11_SKIP_HOST=1`: build only `ddraw.dll` (no SDKs needed).
- `EID3D11_PRESET_CACHE=1`: also write the shipped presets' specialised shaders
  to `build\x86\Release\eid3d11_shader_cache` (for a release package, so players
  do not compile them on first start).
- `EID3D11_SHADER_STORE=<folder>`: share compiled programs between several
  checkouts.

## Output

- `build\x86\Release\ddraw.dll`
- `build\x64-host\eid3d11_x64_host.exe`, the DLSS, FidelityFX and
  `D3D12\D3D12Core.dll` runtime files, and the SDK licence texts.

## Installing into the game

Copy beside the game's `game.exe` (back up any existing `ddraw.dll` first):

- `ddraw.dll`;
- everything in `build\x64-host\` except the `obj`, `dxil` and `dxil-store-*`
  folders (the host exe, the DLLs, the `D3D12` folder and the licence texts);
- the folders `Data\eid3d_materials` and `Data\eid3d_hosted`.

The renderer keeps its settings in `eid3d11.ini` beside the DLL. F10 opens the
graphics settings in game.
