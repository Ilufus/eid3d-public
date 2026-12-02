// EID3D11 x64 render host: owns the real D3D11 device and the renderer in
// core mode (the 64-bit render host option). Launched by
// Source/x64_remote_link.cpp as
//   eid3d11_x64_host.exe --remote --pid <game pid> --hwnd <game window>
// and exits with the game. host.log is written next to the executable.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <string>

namespace remote {
int remote_main(DWORD pid, HWND game_window, const std::wstring& log_path);
extern bool g_backend_d3d12; // core_host.cpp: renderer_backend=d3d12 (--backend d3d12)
extern std::wstring g_ini_path; // core_host.cpp: the game's ini (--ini)
}
namespace d3d12 {
void start_core_bringup(HWND game_window, const std::wstring& directory);
void stop_core_bringup();
}

static_assert(sizeof(void*) == 8, "the render host is an x64 process");

// D3D12 Agility SDK 1.620.2 (NuGet Microsoft.Direct3D.D3D12; Host\build.cmd
// copies its D3D12Core.dll to D3D12\ beside this exe). The D3D12 runtime reads
// these exports from the process exe and loads that D3D12Core.dll when it is
// newer than Windows' own; otherwise (an OS without Agility support, a missing
// or mismatched file) Windows' own runtime runs. Windows 10's own runtime stops
// at shader model 6.5; the D3D12 backend needs 6.6. Must equal the shipped
// DLL's version (D3D12_SDK_VERSION in that package's d3d12.h).
extern "C" {
__declspec(dllexport) extern const UINT D3D12SDKVersion = 620;
__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}

// Hybrid laptops: NVIDIA Optimus and AMD switchable-graphics drivers read
// these exports from the process exe and run it on the discrete GPU. The
// devices themselves are created on the high-performance adapter by
// Source/gpu_adapter.h; these keep the drivers' own profile in agreement.
extern "C" {
__declspec(dllexport) extern const DWORD NvOptimusEnablement = 1;
__declspec(dllexport) extern const int AmdPowerXpressRequestHighPerformance = 1;
}

int wmain(int argc, wchar_t** argv) {
    DWORD pid = 0;
    unsigned long long hwnd_value = 0;
    bool remote = false;
    for (int i = 1; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--remote")) remote = true;
        if (i + 1 < argc && !wcscmp(argv[i], L"--pid")) pid = wcstoul(argv[i + 1], nullptr, 10);
        if (i + 1 < argc && !wcscmp(argv[i], L"--hwnd")) hwnd_value = wcstoull(argv[i + 1], nullptr, 10);
        if (i + 1 < argc && !wcscmp(argv[i], L"--backend") && !wcscmp(argv[i + 1], L"d3d12")) remote::g_backend_d3d12 = true;
        if (i + 1 < argc && !wcscmp(argv[i], L"--ini")) remote::g_ini_path = argv[i + 1];
    }
    if (!remote || !pid) return 2;
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::wstring path(self);
    const std::wstring log_path = path.substr(0, path.find_last_of(L"\\/") + 1) + L"host.log";
    // The previous session's log survives one more launch (a game run
    // after the user's own session overwrote the log of the session that
    // showed the bug).
    MoveFileExW(log_path.c_str(), (path.substr(0, path.find_last_of(L"\\/") + 1) + L"host.prev.log").c_str(),
                MOVEFILE_REPLACE_EXISTING);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HWND game_window = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(hwnd_value));
    // Opt-in D3D12 core bring-up (Host/d3d12/d3d12_bringup.cpp): a diagnostic
    // D3D12 window above the D3D11 host's, which keeps running the game.
    wchar_t d3d12_core[4]{};
    const bool d3d12 = GetEnvironmentVariableW(L"EI_RENDERER_X64_D3D12_CORE", d3d12_core, 4) == 1 && d3d12_core[0] == L'1';
    if (d3d12) d3d12::start_core_bringup(game_window, path.substr(0, path.find_last_of(L"\\/") + 1));
    const int result = remote::remote_main(pid, game_window, log_path);
    if (d3d12) d3d12::stop_core_bringup();
    return result;
}
