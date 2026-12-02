// x64 render host, core mode (host.cpp --remote). The game process's link
// (Source/x64_remote_link.cpp) writes typed scene records and the retained
// scene publication stream into a shared ring (Source/x64_remote_protocol.h);
// this process owns the real device and the host Renderer (core_host.cpp),
// reads the records in order on one thread, presents into a disabled child
// window of the game window and pushes replies and frame statistics back.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_5.h>
#include <timeapi.h>
#include <dbghelp.h>
#include <wrl/client.h>

#include "../Source/x64_remote_protocol.h"
#include "../Source/scene_core.h"
#include "../Source/gpu_adapter.h"
#include "retained_replica.h"
#include <atomic>
#include "dlss.h"
#include "ui_language.h"

namespace remote {
// The device's DLSS (NGX) and whether the host Renderer presented once
// (host_bridge.cpp answers x64remote::dlss_* and host_presented with them).
Dlss* g_dlss = nullptr;
std::atomic<bool> g_core_presented{false};
extern bool g_d3d12_frames; // core_host.cpp: the D3D12 backend draws (the D3D11 device stays idle)
} // namespace remote

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

using Microsoft::WRL::ComPtr;
namespace owned { class RetainedStaticScene; RetainedStaticScene& retained_visual_scene() noexcept; }
namespace owned { void abandon_shader_marker() noexcept; } // renderer_device.cpp

using namespace x64remote;

namespace remote {
extern bool g_backend_d3d12; // core_host.cpp
extern std::wstring g_ini_path;
// One clock for the whole start, including device/NGX creation and work
// that finishes before the renderer reaches its pipeline polling loop.
ULONGLONG g_startup_started = 0;
// Display snapshot only: high 32 bits completed, low 32 bits requested.
// Pipelines publishes under its queue lock; the window never calls the GPU
// or waits for the replay thread. Storage outlives the executor/workers.
std::atomic<std::uint64_t> g_startup_pipeline_progress{0};
// QPC ticks the stream thread slept waiting for the game's records (the
// D3D12 slow host frame line names it: time the game, not the host, took).
std::atomic<std::int64_t> g_host_idle_ticks{0};
void finish_startup_paint() noexcept;
bool core_host_start(ID3D11Device* device, ID3D11DeviceContext* context, HWND window, bool core_mode,
                     std::function<void(std::uint64_t, HRESULT)> present_done, std::function<bool(std::string&)> replica_barrier,
                     std::function<void(std::uint64_t, HRESULT)> reply, std::string& problem) noexcept; // core_host.cpp
void core_host_stop() noexcept;
// Core mode (core_host.cpp): one Op::scene fragment; false names why the device is lost.
bool core_host_scene(const SceneFragment& header, const std::uint8_t* data, std::string& problem) noexcept;
namespace {

std::wstring g_log_path;

void log(const char* format, ...) {
    char text[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    SYSTEMTIME now{};
    GetLocalTime(&now);
    FILE* file = nullptr;
    if (_wfopen_s(&file, g_log_path.c_str(), L"ab") == 0 && file) {
        std::fprintf(file, "%02u:%02u:%02u.%03u %s\n", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, text);
        std::fclose(file);
    }
}

// Logs the first few occurrences of each kind of failure.
void log_limited(int& count, const char* format, ...) {
    if (count >= 8) return;
    ++count;
    char text[768];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    log("%s%s", text, count == 8 ? " (further ones not logged)" : "");
}

// ---- child windows (created and pumped on their own thread) ------------------------

constexpr UINT kCreateChild = WM_APP + 1;
constexpr UINT kDestroyChild = WM_APP + 2;
constexpr UINT kFinishStartupPaint = WM_APP + 3;
constexpr UINT_PTR kStartupTimer = 1;
constexpr ULONGLONG kStartupDelayMs = 2000;
constexpr UINT kStartupRefreshMs = 100;
HWND g_controller = nullptr;
// Window-thread only. The temporary text child uses GDI; the presentation
// child is exclusively DXGI (flip-model windows cannot mix the two APIs).
// No second device/context or game-thread dispatch.
HWND g_startup_child = nullptr;
bool g_startup_paint = false;
std::uint64_t g_startup_display_progress = 0;
wchar_t g_startup_text[128]{};

LRESULT CALLBACK child_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_NCHITTEST) return HTTRANSPARENT;
    if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_SIZE && g_startup_child && GetParent(g_startup_child) == window) {
        RECT client{};
        GetClientRect(window, &client);
        SetWindowPos(g_startup_child, nullptr, 0, 0, client.right, client.bottom, SWP_NOACTIVATE | SWP_NOZORDER);
    }
    if (message == WM_TIMER && w == kStartupTimer && window == g_startup_child) {
        bool changed = false;
        if (!g_startup_paint && GetTickCount64() - g_startup_started >= kStartupDelayMs) {
            g_startup_paint = true;
            changed = true;
            log("start window: Preparing shaders after %llu ms (device/shader preparation)",
                static_cast<unsigned long long>(GetTickCount64() - g_startup_started));
        }
        const std::uint64_t progress = g_startup_pipeline_progress.load(std::memory_order_relaxed);
        if (g_startup_paint && progress != g_startup_display_progress) {
            g_startup_display_progress = progress;
            changed = true;
        }
        if (changed) {
            InvalidateRect(window, nullptr, FALSE);
            UpdateWindow(window);
        }
        return 0;
    }
    if (message == WM_PAINT && window == g_startup_child) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        RECT client{};
        GetClientRect(window, &client);
        FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        if (g_startup_paint) {
            wchar_t text[176];
            const unsigned done = static_cast<unsigned>(g_startup_display_progress >> 32);
            const unsigned total = static_cast<unsigned>(g_startup_display_progress);
            if (total) swprintf_s(text, L"%ls (%u / %u)", g_startup_text, done, total);
            else swprintf_s(text, L"%ls", g_startup_text);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            const HGDIOBJ font = SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
            DrawTextW(dc, text, -1, &client, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, font);
        }
        EndPaint(window, &paint);
        return 0;
    }
    return DefWindowProcW(window, message, w, l);
}

LRESULT CALLBACK controller_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == kCreateChild) {
        const auto parent = reinterpret_cast<HWND>(l);
        RECT client{};
        GetClientRect(parent, &client);
        // Disabled child of the game window: mouse input over it reaches the game.
        HWND child = CreateWindowExW(WS_EX_NOPARENTNOTIFY, L"EID3D11RemoteChild", L"EI x64 remote",
                                     WS_CHILD | WS_DISABLED | WS_CLIPSIBLINGS | WS_VISIBLE, 0, 0, client.right, client.bottom,
                                     parent, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (child && g_backend_d3d12) {
            g_startup_child = CreateWindowExW(WS_EX_NOPARENTNOTIFY, L"EID3D11RemoteChild", L"",
                WS_CHILD | WS_DISABLED | WS_CLIPSIBLINGS, 0, 0, client.right, client.bottom,
                child, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (g_startup_child) {
                // Opaque from creation, before device/NGX work. Only the
                // text waits two seconds; never paint the DXGI HWND with GDI.
                SetWindowPos(g_startup_child, HWND_TOP, 0, 0, client.right, client.bottom, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                InvalidateRect(g_startup_child, nullptr, FALSE);
                UpdateWindow(g_startup_child);
                if (!SetTimer(g_startup_child, kStartupTimer, kStartupRefreshMs, nullptr))
                    log("start window: timer failed: %lu", GetLastError());
            } else log("start window: text child creation failed: %lu", GetLastError());
        }
        return reinterpret_cast<LRESULT>(child);
    }
    if (message == kFinishStartupPaint) {
        if (g_startup_child) {
            KillTimer(g_startup_child, kStartupTimer);
            DestroyWindow(g_startup_child);
        }
        g_startup_child = nullptr;
        g_startup_paint = false;
        return 0;
    }
    if (message == kDestroyChild) {
        DestroyWindow(reinterpret_cast<HWND>(l));
        return 0;
    }
    return DefWindowProcW(window, message, w, l);
}

DWORD WINAPI window_thread(LPVOID ready) {
    owned::set_ui_language(GetPrivateProfileIntW(L"graphics", L"ui_language", 0, g_ini_path.c_str()));
    MultiByteToWideChar(CP_UTF8, 0, owned::ui_text("Preparing shaders"), -1, g_startup_text, ARRAYSIZE(g_startup_text));
    WNDCLASSW child{};
    child.lpfnWndProc = child_proc;
    child.hInstance = GetModuleHandleW(nullptr);
    child.lpszClassName = L"EID3D11RemoteChild";
    child.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&child);
    WNDCLASSW controller{};
    controller.lpfnWndProc = controller_proc;
    controller.hInstance = GetModuleHandleW(nullptr);
    controller.lpszClassName = L"EID3D11RemoteController";
    RegisterClassW(&controller);
    g_controller = CreateWindowExW(0, controller.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, controller.hInstance, nullptr);
    SetEvent(static_cast<HANDLE>(ready));
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return 0;
}

// ---- ring reader ----------------------------------------------------------------------

struct Reader {
    const std::uint8_t* at;
    template <class T> T get() noexcept {
        T value;
        std::memcpy(&value, at, sizeof(T));
        at += sizeof(T);
        return value;
    }
    const std::uint8_t* bytes(std::size_t count) noexcept {
        const std::uint8_t* p = at;
        at += count;
        return p;
    }
};

class Replay {
public:
    Replay(Control* control, std::uint8_t* ring, HANDLE game, HANDLE events[4]) noexcept
        : control_(control), ring_(ring), game_(game), work_(events[0]), space_(events[1]),
          reply_(events[2]), present_(events[3]), retained_(&owned::retained_visual_scene()) {}

    bool create_device() {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3};
        const UINT flags = control_->requested_flags & ~UINT(D3D11_CREATE_DEVICE_DEBUG);
        D3D_FEATURE_LEVEL level{};
        // Hybrid laptops: the high-performance GPU, not adapter 0 (Source/gpu_adapter.h).
        // The D3D12 backend chooses the same way (Host/d3d12/d3d12_core.cpp).
        const gpu_adapter::Choice gpu = gpu_adapter::choose();
        log("gpu adapter: %s", gpu.why);
        HRESULT hr = D3D11CreateDevice(gpu.adapter.Get(), gpu.adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                                       nullptr, flags, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device_, &level, &immediate_);
        if (FAILED(hr)) { log("D3D11CreateDevice failed: %08lx", static_cast<unsigned long>(hr)); return false; }
        ComPtr<IDXGIDevice> dxgi;
        device_.As(&dxgi);
        ComPtr<IDXGIAdapter> adapter;
        dxgi->GetAdapter(&adapter);
        adapter.As(&adapter3_);
        ComPtr<IDXGIFactory2> factory;
        adapter->GetParent(IID_PPV_ARGS(&factory));
        // The capability snapshot the game process reads at connect.
        Capabilities& caps = control_->caps;
        caps.feature_level = level;
        caps.creation_flags = flags;
        ComPtr<IDXGIFactory5> factory5;
        BOOL tearing = FALSE;
        if (factory && SUCCEEDED(factory.As(&factory5)) &&
            SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))))
            caps.tearing = tearing ? 1u : 0u;
        DXGI_ADAPTER_DESC1 desc{};
        ComPtr<IDXGIAdapter1> adapter1;
        if (SUCCEEDED(adapter.As(&adapter1)) && SUCCEEDED(adapter1->GetDesc1(&desc))) {
            std::memcpy(caps.adapter.description, desc.Description, sizeof(caps.adapter.description));
            caps.adapter.vendor = desc.VendorId;
            caps.adapter.device = desc.DeviceId;
            caps.adapter.subsys = desc.SubSysId;
            caps.adapter.revision = desc.Revision;
            caps.adapter.dedicated_video = desc.DedicatedVideoMemory;
            caps.adapter.dedicated_system = desc.DedicatedSystemMemory;
            caps.adapter.shared_system = desc.SharedSystemMemory;
            caps.adapter.luid_low = desc.AdapterLuid.LowPart;
            caps.adapter.luid_high = desc.AdapterLuid.HighPart;
            caps.adapter.flags = desc.Flags;
        }
        LARGE_INTEGER umd{};
        if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd))) caps.adapter.umd_version = umd.QuadPart;
        refresh_memory();
        // D3D12 owns its NGX instance. This adapter-query device never uses
        // DLSS on that backend; a refused D3D12 start initializes D3D11 below.
        if (!g_backend_d3d12)
            dlss_.initialize(device_.Get(), g_log_path.substr(0, g_log_path.find_last_of(L"\\/") + 1), caps,
                             [](const char* text) { log("%s", text); });
        else log("DLSS: skipping NGX on the D3D11 adapter-query device (renderer_backend=d3d12)");
        g_dlss = &dlss_; // the host Renderer evaluates on the selected backend
        for (auto& q : frame_queries_) {
            D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            device_->CreateQuery(&qd, &q.disjoint);
            qd.Query = D3D11_QUERY_TIMESTAMP;
            device_->CreateQuery(&qd, &q.begin);
            device_->CreateQuery(&qd, &q.end);
        }
        char name[128]{};
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
        log("device: %s feature_level=%x flags=%x tearing=%u", name, static_cast<unsigned>(level), flags, caps.tearing);
        return true;
    }

    // The host Renderer (core_host.cpp) adopts the one device.
    ID3D11Device* device() const noexcept { return device_.Get(); }
    ID3D11DeviceContext* immediate() const noexcept { return immediate_.Get(); }

    // A synchronous scene command's answer (the readback area holds its bytes).
    void core_reply(std::uint64_t serial, HRESULT hr) noexcept { reply(serial, hr); }
    // Every retained publication sent before the next scene record is applied.
    bool wait_replica(std::string& failure) noexcept { return retained_.wait_caught_up(failure); }
    // The host Renderer presented the game's present `serial`.
    void core_presented(std::uint64_t serial, HRESULT hr) noexcept {
        frame_end();
        const std::int64_t end = now();
        if (frame_start_) frame_ms_ += (end - frame_start_) * qpc_to_ms_;
        frame_start_ = end;
        ++presents_;
        frame_begin();
        if (FAILED(hr)) { log_limited(present_failures_, "core Present failed: %08lx", static_cast<unsigned long>(hr)); check_removed(hr); }
        ++control_->host_frames;
        if (SUCCEEDED(hr) && !g_core_presented.load(std::memory_order_relaxed)) {
            log("core: first frame presented (host_ms=%llu hr=%08lx)",
                static_cast<unsigned long long>(GetTickCount64() - g_startup_started), static_cast<unsigned long>(hr));
            finish_startup_paint();
        }
        if (SUCCEEDED(hr)) g_core_presented.store(true, std::memory_order_release);
        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&control_->presents_done), static_cast<LONG64>(serial));
        if (control_->present_waiting) SetEvent(present_);
    }

    // Control::host_heartbeat for the lifetime of run(): a helper thread bumps
    // it once a second while the stream thread's CPU cycles advance. A driver
    // compiling one pipeline for a minute inside a record (Intel Iris Xe,
    // #296) keeps beating; a stream thread blocked on a lock or an event does
    // not, so the game still declares it lost after 20 s.
    struct Heartbeat {
        Control* control;
        HANDLE owner = nullptr, stop = nullptr, thread = nullptr;
        static DWORD WINAPI beat(void* raw) {
            auto* self = static_cast<Heartbeat*>(raw);
            ULONG64 last = 0;
            QueryThreadCycleTime(self->owner, &last);
            while (WaitForSingleObject(self->stop, 1000) == WAIT_TIMEOUT) {
                ULONG64 cycles = 0;
                if (QueryThreadCycleTime(self->owner, &cycles) && cycles != last) InterlockedIncrement(&self->control->host_heartbeat);
                last = cycles;
            }
            return 0;
        }
        explicit Heartbeat(Control* c) : control(c) {
            if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &owner,
                                 THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0)) owner = nullptr;
            stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (owner && stop) thread = CreateThread(nullptr, 0, beat, this, 0, nullptr);
            if (!thread) log("heartbeat thread failed: %lu (a long driver compile can then lose the host after 20 s)", GetLastError());
        }
        ~Heartbeat() {
            if (thread) { SetEvent(stop); WaitForSingleObject(thread, INFINITE); CloseHandle(thread); }
            if (stop) CloseHandle(stop);
            if (owner) CloseHandle(owner);
        }
        Heartbeat(const Heartbeat&) = delete;
        Heartbeat& operator=(const Heartbeat&) = delete;
    };

    // Returns when the game exits or the stream is unusable.
    void run() {
        const Heartbeat heartbeat(control_);
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        qpc_to_ms_ = 1000.0 / static_cast<double>(frequency.QuadPart);
        std::int64_t position = 0, published = 0;
        for (;;) {
            const std::int64_t end = InterlockedCompareExchange64(&control_->write_pos, 0, 0);
            if (position == end) {
                batch_start_ = 0; // idle time is not replay time
                maintain();
                // Asleep until the game process publishes (it signals while
                // host_sleeping is set).
                InterlockedExchange(&control_->host_sleeping, 1);
                if (InterlockedCompareExchange64(&control_->write_pos, 0, 0) != position) {
                    InterlockedExchange(&control_->host_sleeping, 0);
                    continue;
                }
                const HANDLE waits[2] = {work_, game_};
                const std::int64_t idle_start = now();
                const DWORD woke = WaitForMultipleObjects(2, waits, FALSE, 100);
                const std::int64_t idle_ticks = now() - idle_start;
                idle_ms_ += idle_ticks * qpc_to_ms_;
                g_host_idle_ticks.fetch_add(idle_ticks, std::memory_order_relaxed);
                InterlockedExchange(&control_->host_sleeping, 0);
                if (woke == WAIT_OBJECT_0 + 1) { log("game exited"); break; }
                continue;
            }
            while (position < end) {
                const std::uint32_t offset = static_cast<std::uint32_t>(position % control_->ring_bytes);
                const auto* record = reinterpret_cast<const Record*>(ring_ + offset);
                if (record->size < sizeof(Record) || (record->size & 7u) || record->size > control_->ring_bytes - offset ||
                    record->op >= static_cast<std::uint16_t>(Op::count)) {
                    log("corrupt record at %lld (size %u op %u): stream stopped", static_cast<long long>(position), record->size, record->op);
                    InterlockedExchange(&control_->device_removed, static_cast<long>(DXGI_ERROR_DRIVER_INTERNAL_ERROR));
                    return;
                }
                // Read once, before executing: the record's bytes are never
                // read again after the call.
                const std::uint32_t size = record->size;
                // Temporary (equipment lag, 2026-11-06): a record whose
                // execution takes over 20 ms is named (op, scene command id,
                // bytes), at most 200 lines a session.
                std::uint16_t scene_command = 0xffff;
                if (record->op == static_cast<std::uint16_t>(Op::scene) && size >= sizeof(Record) + sizeof(SceneFragment))
                    scene_command = reinterpret_cast<const SceneFragment*>(record + 1)->command;
                const std::uint16_t record_op = record->op;
                const std::int64_t record_start = now();
                execute(*record);
                const double record_ms = (now() - record_start) * qpc_to_ms_;
                if (record_ms > 20.0 && slow_records_ < 200) {
                    ++slow_records_;
                    log("slow record: op=%u cmd=%d %u bytes took %.1f ms", static_cast<unsigned>(record_op),
                        scene_command == 0xffff ? -1 : static_cast<int>(scene_command), size, record_ms);
                }
                note_frame_record(scene_command, record_ms);
                ++records_;
                position += size;
                bool due = position - published >= 256 * 1024;
                // Every 64 records: publish at least every 50 ms, so a slow
                // but progressing stream (a first load) is not a stalled host
                // to the game process, and log a batch that took > 1 s.
                if ((++batch_records_ & 63u) == 0) {
                    const std::int64_t t = now();
                    const double batch_ms = (t - batch_start_) * qpc_to_ms_;
                    if (batch_start_ && batch_ms > 1000.0) log_limited(slow_batches_, "slow stream: 64 records took %.0f ms", batch_ms);
                    batch_start_ = t;
                    if ((t - published_at_) * qpc_to_ms_ >= 50.0) due = true;
                }
                if (due) {
                    publish(position);
                    published = position;
                    published_at_ = now();
                }
            }
            publish(position);
            published = position;
            published_at_ = now();
        }
    }

private:
    static std::int64_t now() noexcept {
        LARGE_INTEGER value{};
        QueryPerformanceCounter(&value);
        return value.QuadPart;
    }

    // GPU time of each host frame: timestamps from the end of one Present to
    // just before the next, read back without waiting.
    struct FrameQueries {
        ComPtr<ID3D11Query> disjoint, begin, end;
        bool open = false, pending = false;
    };
    void frame_begin() noexcept {
        if (g_d3d12_frames) return;  // the D3D11 device stays idle under the D3D12 backend
        auto& q = frame_queries_[frame_query_index_ % kFrameQueries];
        if (q.pending || q.open || !q.disjoint) return;
        immediate_->Begin(q.disjoint.Get());
        immediate_->End(q.begin.Get());
        q.open = true;
    }
    void frame_end() noexcept {
        if (g_d3d12_frames) return;
        auto& q = frame_queries_[frame_query_index_ % kFrameQueries];
        if (q.open) {
            immediate_->End(q.end.Get());
            immediate_->End(q.disjoint.Get());
            q.open = false;
            q.pending = true;
            ++frame_query_index_;
        }
        for (auto& old : frame_queries_) {
            if (!old.pending) continue;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
            UINT64 begin = 0, end = 0;
            if (immediate_->GetData(old.disjoint.Get(), &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                immediate_->GetData(old.begin.Get(), &begin, sizeof(begin), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                immediate_->GetData(old.end.Get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
                continue;
            old.pending = false;
            if (disjoint.Disjoint || !disjoint.Frequency) continue;
            gpu_ms_ += double(end - begin) * 1000.0 / double(disjoint.Frequency);
            ++gpu_samples_;
        }
    }

    void publish(std::int64_t position) noexcept {
        InterlockedExchange64(&control_->read_pos, position);
        if (control_->space_waiting) SetEvent(space_);
    }

    void reply(std::uint64_t serial, HRESULT hr) noexcept {
        control_->reply_hr = hr;
        MemoryBarrier();
        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&control_->reply_serial), static_cast<LONG64>(serial));
        if (control_->reply_waiting) SetEvent(reply_);
    }

    // The game process loses the device with this reason at its next
    // Present and the game closes naming it. First wins.
    void fail_device(HRESULT hr, const char* format, ...) noexcept {
        if (control_->device_removed) return;
        char text[sizeof(control_->host_reason)];
        va_list args;
        va_start(args, format);
        std::vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        std::memcpy(control_->host_reason, text, sizeof(text));
        MemoryBarrier();
        InterlockedCompareExchange(&control_->device_removed, static_cast<long>(FAILED(hr) ? hr : E_FAIL), 0);
        log("device failed for the game process: %s (%08lx)", text, static_cast<unsigned long>(hr));
    }
    void check_removed(HRESULT hr) noexcept {
        if (hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET && hr != DXGI_ERROR_DEVICE_HUNG) return;
        const HRESULT reason = device_->GetDeviceRemovedReason();
        if (!control_->device_removed) {
            log("device removed: %08lx (reason %08lx)", static_cast<unsigned long>(hr), static_cast<unsigned long>(reason));
            InterlockedExchange(&control_->device_removed, static_cast<long>(FAILED(reason) ? reason : hr));
        }
    }

    void refresh_memory() noexcept {
        if (!adapter3_) return;
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, non_local{};
        adapter3_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
        adapter3_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &non_local);
        InterlockedIncrement(&control_->stats_sequence);
        control_->local = {local.Budget, local.CurrentUsage, local.AvailableForReservation, local.CurrentReservation};
        control_->non_local = {non_local.Budget, non_local.CurrentUsage, non_local.AvailableForReservation, non_local.CurrentReservation};
        InterlockedIncrement(&control_->stats_sequence);
    }

    // Twice a second video memory; every 5 s the stream report line.
    void maintain() {
        const ULONGLONG now = GetTickCount64();
        if (now - last_memory_ >= 500) { refresh_memory(); last_memory_ = now; }
        if (now - last_report_ >= 5000 && presents_) {
            const double n = double(presents_);
            log("stream: presents=%llu records=%llu (%.0f/present) | per frame ms: frame=%.2f idle=%.2f gpu=%.2f (%llu)",
                static_cast<unsigned long long>(presents_), static_cast<unsigned long long>(records_), double(records_) / n,
                frame_ms_ / n, idle_ms_ / n, gpu_samples_ ? gpu_ms_ / double(gpu_samples_) : 0.0,
                static_cast<unsigned long long>(gpu_samples_));
            presents_ = records_ = gpu_samples_ = 0;
            frame_ms_ = idle_ms_ = gpu_ms_ = 0;
            last_report_ = now;
        }
    }

    void execute(const Record& record) {
        Reader r{reinterpret_cast<const std::uint8_t*>(&record) + sizeof(Record)};
        switch (static_cast<Op>(record.op)) {
        case Op::pad: break;
        case Op::retained: { const auto header = r.get<RetainedFragment>(); retained_.fragment(header, r.bytes(header.bytes)); break; }
        case Op::scene: {
            const auto header = r.get<SceneFragment>();
            std::string problem;
            if (header.bytes > record.size - sizeof(Record) - sizeof(SceneFragment)) problem = "a scene fragment overran its record";
            if (problem.empty() && core_host_scene(header, r.bytes(header.bytes), problem)) break;
            fail_device(DXGI_ERROR_DRIVER_INTERNAL_ERROR, "core mode: %s", problem.c_str());
            break;
        }
        default: fail_device(DXGI_ERROR_DRIVER_INTERNAL_ERROR, "unknown record op %u", record.op); break;
        }
    }

    Control* control_;
    std::uint8_t* ring_;
    HANDLE game_, work_, space_, reply_, present_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> immediate_;
    ComPtr<IDXGIAdapter3> adapter3_;
    RetainedReplica retained_;
    std::uint64_t records_ = 0, presents_ = 0;
    double qpc_to_ms_ = 0, frame_ms_ = 0, idle_ms_ = 0, gpu_ms_ = 0;
    std::int64_t frame_start_ = 0;
    std::uint32_t batch_records_ = 0;
    std::int64_t batch_start_ = 0, published_at_ = 0;
    int slow_batches_ = 0, present_failures_ = 0, slow_records_ = 0;
    // the records between two presents by scene command (index 256: a
    // non-scene record, retained publication). Records over 150 ms in all
    // name their top commands at the present that ends them (200 lines a
    // session): the first play frames after a reveal spent 200-260 ms outside
    // any marked pass (tail_after_trim, engine_frame_begin) in records unnamed.
    double frame_record_ms_[257]{};
    unsigned frame_record_count_[257]{};
    double frame_records_total_ = 0;
    int slow_frame_record_lines_ = 0;
    void note_frame_record(std::uint16_t command, double ms) noexcept {
        const unsigned bucket = command == 0xffff ? 256u : (std::min)(unsigned(command), 255u);
        frame_record_ms_[bucket] += ms;
        ++frame_record_count_[bucket];
        frame_records_total_ += ms;
        if (command != static_cast<std::uint16_t>(owned::scene_core::Command::present)) return;
        if (frame_records_total_ > 150.0 && slow_frame_record_lines_ < 200) {
            ++slow_frame_record_lines_;
            unsigned order[5] = {UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX};
            for (unsigned i = 0; i < 257; ++i) {
                if (!frame_record_count_[i]) continue;
                for (unsigned k = 0; k < 5; ++k)
                    if (order[k] == UINT_MAX || frame_record_ms_[i] > frame_record_ms_[order[k]]) {
                        for (unsigned m = 4; m > k; --m) order[m] = order[m - 1];
                        order[k] = i;
                        break;
                    }
            }
            char text[512];
            int n = std::snprintf(text, sizeof(text), "slow frame records: %.1f ms of records up to present %llu:",
                                  frame_records_total_, static_cast<unsigned long long>(presents_));
            for (unsigned k = 0; k < 5 && order[k] != UINT_MAX && n > 0 && n < int(sizeof(text)); ++k) {
                const unsigned i = order[k];
                n += std::snprintf(text + n, sizeof(text) - std::size_t(n), "%s %s(%u) %.1f ms x%u", k ? "," : "",
                                   i == 256 ? "retained" : owned::scene_core::command_name(std::uint16_t(i)), i == 256 ? 0u : i,
                                   frame_record_ms_[i], frame_record_count_[i]);
            }
            log("%s", text);
        }
        std::fill(std::begin(frame_record_ms_), std::end(frame_record_ms_), 0.0);
        std::fill(std::begin(frame_record_count_), std::end(frame_record_count_), 0u);
        frame_records_total_ = 0;
    }
    std::uint64_t gpu_samples_ = 0;
    Dlss dlss_; // released before the device (declared after it)
    static constexpr int kFrameQueries = 4;
    FrameQueries frame_queries_[kFrameQueries];
    std::uint64_t frame_query_index_ = 0;
    ULONGLONG last_memory_ = 0, last_report_ = 0;
};

} // namespace

// The log for the host's other files (host_bridge.cpp, core_host.cpp, ...).
void host_log(const char* format, ...) {
    char text[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    log("%s", text);
}

// The shared control block (the crash filter; host_bridge's core-mode harness acks).
Control* g_control = nullptr;

namespace {

// A host crash is logged (code, address as module+offset, thread) with a
// small minidump beside the log (host_crash_<pid>.dmp: every thread's stack),
// and reported to the game process as a failed start or a removed device,
// instead of a silent exit.
LONG WINAPI crash_filter(EXCEPTION_POINTERS* info) {
    const auto* record = info ? info->ExceptionRecord : nullptr;
    void* address = record ? record->ExceptionAddress : nullptr;
    HMODULE module = nullptr;
    char module_path[MAX_PATH] = "?";
    if (address && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                      static_cast<const char*>(address), &module))
        GetModuleFileNameA(module, module_path, MAX_PATH);
    const char* module_name = std::strrchr(module_path, '\\') ? std::strrchr(module_path, '\\') + 1 : module_path;
    log("HOST CRASH: exception %08lx at %p (%s+0x%llx) on thread %lu", record ? static_cast<unsigned long>(record->ExceptionCode) : 0ul,
        address, module_name,
        static_cast<unsigned long long>(module ? static_cast<const char*>(address) - reinterpret_cast<const char*>(module) : 0),
        GetCurrentThreadId());
    const std::wstring dump_path = g_log_path.substr(0, g_log_path.find_last_of(L"\\/") + 1) + L"host_crash_" +
                                   std::to_wstring(GetCurrentProcessId()) + L".dmp";
    const HANDLE dump = CreateFileW(dump_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (dump != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION exception{GetCurrentThreadId(), info, FALSE};
        const BOOL written = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), dump,
                                               static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules),
                                               info ? &exception : nullptr, nullptr, nullptr);
        CloseHandle(dump);
        log("HOST CRASH: minidump %s", written ? "written beside host.log" : "failed");
    }
    if (g_control) {
        if (!g_control->host_ready) InterlockedExchange(&g_control->host_ready, 2);
        InterlockedCompareExchange(&g_control->device_removed, static_cast<long>(DXGI_ERROR_DRIVER_INTERNAL_ERROR), 0);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// Watches the game process for the host's whole life (it is the thread's
// parameter). Once the game is gone, a shader preparation the host is in
// was not ended by a driver crash, so its crash marker is dropped and never
// written again. Before the host reported ready, nothing is left to serve:
// the host exits at once instead of finishing a long preparation (the
// main thread may be inside the driver for many seconds). After ready, the
// replay loop sees the exit and shuts the host down normally (tens of ms);
// a main thread stuck elsewhere never reaches that check (a host on this PC
// outlived its game by 35+ min, its log silent since the stall), so a host
// still running 15 s after the game ends itself.
DWORD WINAPI game_watch_thread(void* game) {
    if (WaitForSingleObject(static_cast<HANDLE>(game), INFINITE) != WAIT_OBJECT_0) return 0;
    owned::abandon_shader_marker();
    if (g_control && !g_control->host_ready) {
        log("game exited during host startup: shader crash marker dropped; host exits");
        TerminateProcess(GetCurrentProcess(), 8);
    }
    Sleep(15000);
    log("the game exited 15 s ago and the host has not shut down (its main thread is stuck); host exits");
    TerminateProcess(GetCurrentProcess(), 9);
    return 0;
}

// A start the host refuses: the game process names `reason` (host_reason).
int refuse(Control* control, const char* reason, int code) {
    log("start refused: %s", reason);
    strncpy_s(control->host_reason, reason, _TRUNCATE);
    MemoryBarrier();
    InterlockedExchange(&control->host_ready, 2);
    return code;
}
} // namespace

// Called after a successful GPU present, or before D3D11's preparation on
// a refused D3D12 start. Post to the owning thread: a successful present
// must not wait for window dispatch/destruction. Repeated calls are harmless.
void finish_startup_paint() noexcept {
    if (g_controller && !PostMessageW(g_controller, kFinishStartupPaint, 0, 0))
        log("start window: could not post retirement: %lu", GetLastError());
}

int remote_main(DWORD pid, HWND game_window, const std::wstring& log_path) {
    g_startup_started = GetTickCount64();
    g_log_path = log_path;
    SetUnhandledExceptionFilter(crash_filter);
    log("---- render host start, game pid=%lu hwnd=%p", pid, static_cast<void*>(game_window));
    wchar_t name[96];
    swprintf_s(name, L"Local\\eid3d11_x64r_%lu", pid);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
    if (!mapping) { log("shared memory %ls not found: %lu", name, GetLastError()); return 3; }
    auto* head = static_cast<Control*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Control)));
    if (!head) { log("shared memory control mapping failed: %lu", GetLastError()); return 3; }
    if (head->magic != kMagic || head->version != kVersion || head->control_bytes != sizeof(Control)) {
        log("shared memory of another version (magic %08x version %u control %u bytes, expected %zu)", head->magic,
            head->version, head->control_bytes, sizeof(Control));
        return 3;
    }
    const std::uint32_t ring_bytes = head->ring_bytes;
    const std::size_t readback_bytes = head->readback_bytes;
    UnmapViewOfFile(head);
    auto* view = static_cast<std::uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
        sizeof(Control) + std::size_t(ring_bytes) + readback_bytes));
    if (!view) { log("ring mapping failed: %lu", GetLastError()); return 3; }
    auto* control = reinterpret_cast<Control*>(view);
    g_control = control;
    log("shared memory: ring %u MB, readback %zu MB", ring_bytes >> 20, readback_bytes >> 20);
    HANDLE events[4]{};
    const wchar_t* kinds[4] = {L"work", L"space", L"reply", L"present"};
    for (int i = 0; i < 4; ++i) {
        swprintf_s(name, L"Local\\eid3d11_x64r_%s_%lu", kinds[i], pid);
        events[i] = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, name);
        if (!events[i]) { log("event %ls missing: %lu", kinds[i], GetLastError()); InterlockedExchange(&control->host_ready, 2); return 3; }
    }
    // The call-stream device mode was removed (S7): the host serves core mode only.
    if (!control->core_mode) return refuse(control, "the game process asked for the removed call-stream mode", 3);
    HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, pid); // only to see it exit
    if (!game) { log("cannot open the game process: %lu", GetLastError()); InterlockedExchange(&control->host_ready, 2); return 3; }
    if (HANDLE watch = CreateThread(nullptr, 0, game_watch_thread, game, 0, nullptr)) CloseHandle(watch);
    else log("game watch thread failed: %lu (a game closed during startup leaves the host preparing)", GetLastError());
    HANDLE window_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE windows = CreateThread(nullptr, 0, window_thread, window_ready, 0, nullptr);
    if (!windows || WaitForSingleObject(window_ready, 5000) != WAIT_OBJECT_0 || !g_controller) {
        log("window thread failed: %lu", GetLastError());
        InterlockedExchange(&control->host_ready, 2);
        return 4;
    }
    timeBeginPeriod(1);
    // The child and its timer must exist before either device or NGX starts:
    // even a synchronous driver call then leaves visible startup feedback.
    const HWND core_child = reinterpret_cast<HWND>(SendMessageW(g_controller, kCreateChild, 0, reinterpret_cast<LPARAM>(game_window)));
    if (!core_child) return refuse(control, "the host could not create its child window", 6);
    Replay replay(control, view + sizeof(Control), game, events);
    if (!replay.create_device()) { log("device creation failed (above)"); InterlockedExchange(&control->host_ready, 2); return 5; }
    // The host Renderer presents into its own disabled child of the game window.
    {
        std::string problem;
        if (!core_host_start(replay.device(), replay.immediate(), core_child, true,
                                  [&replay](std::uint64_t serial, HRESULT hr) { replay.core_presented(serial, hr); },
                                  [&replay](std::string& failure) { return replay.wait_replica(failure); },
                                  [&replay](std::uint64_t serial, HRESULT hr) { replay.core_reply(serial, hr); }, problem))
            if (problem.empty()) problem = "the host Renderer did not start";
        if (!problem.empty()) {
            core_host_stop();
            return refuse(control, problem.c_str(), 6);
        }
        log("core mode: host Renderer presents in child %p of game window %p", static_cast<void*>(core_child),
            static_cast<void*>(game_window));
    }
    InterlockedExchange(&control->host_ready, 1);
    log("ready: ring %u MB, frames ahead %u", ring_bytes >> 20, control->frames_ahead);
    replay.run();
    core_host_stop();
    if (core_child) SendMessageW(g_controller, kDestroyChild, 0, reinterpret_cast<LPARAM>(core_child));
    timeEndPeriod(1);
    log("---- render host exit");
    return 0;
}

} // namespace remote
