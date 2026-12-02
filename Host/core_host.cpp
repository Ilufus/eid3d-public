// x64 host core: the renderer core built into the host, and the host halves
// of the Renderer members whose x86 halves live in renderer_game.cpp.
//
// Core mode (the 64-bit render host option): the host Renderer owns the
// frame. It presents its own swap chain in a child of the game window
// and runs the typed scene commands of Op::scene (scene_core.h) on the replay
// thread, the single owner of the immediate context. A command that does not
// decode, an unknown id or a command before the layout check loses the
// device naming it.
#include "renderer.h"
#include "owned_resource_runtime.h"
#include "owned_asset_codec.h"
#include "neighbour_maps.h"
#include "combat_ui.h"
#include "game_focus.h"
#include "retained_static_scene.h"
#include "scene_core.h"
#include "scene_core_types.h"
#include "scene_core_world.h"
#include "scene_wire.h"
#include "x64_remote_protocol.h"
#include "dlss.h"
#include "error_report.h"
#include "reflex.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace owned {
void core_set_terrain_atlases(std::shared_ptr<const TerrainAtlasSnapshot> snapshot) noexcept; // host_bridge.cpp
void migrate_settings(RendererConfig& config, const wchar_t* save_path) noexcept; // renderer_device.cpp
void core_set_game_status(bool sky, const char* weather, bool slots, bool sites, const char* camera_pan,
                          const char* addon_notice, const char* save_id_clash_notice) noexcept;
void core_set_widescreen(bool interface_owned, const widescreen::Layout& layout) noexcept;
void core_set_hud_editor(bool available, bool editing, std::vector<HudEditorPanel>&& panels,
                         std::vector<std::vector<HudPreviewSlot>>&& previews) noexcept; // host_bridge.cpp
extern std::atomic<bool> g_load_reveal_enabled;                     // owned_world_state.cpp
extern std::atomic<std::uint64_t> g_load_reveal_revealed_epoch;
namespace scene_core { // core_camp.cpp
int core_camp_resolve(Renderer&, std::uint64_t, std::uint64_t);
void core_camp_world_epoch(std::uint64_t);
void core_camp_frame(Renderer&);
void core_camp_retire(std::uint64_t, std::uint64_t);
void core_camp_stop() noexcept;
}
}

namespace remote {
void host_log(const char* format, ...);
extern x64remote::Control* g_control; // remote_host.cpp
extern Dlss* g_dlss;                   // remote_host.cpp (the device's DLSS)
// renderer_backend=d3d12: asked for on the command line (host.cpp
// --backend d3d12); g_d3d12 is the executor once it started, and
// g_d3d12_frames tells the replay to leave the D3D11 device idle.
bool g_backend_d3d12 = false;
// The game's ini (host.cpp --ini): the overlay starts from it before the
// start's shader preparation, so its progress window can show.
std::wstring g_ini_path;
extern ULONGLONG g_startup_started; // remote_host.cpp: before device/NGX creation
void finish_startup_paint() noexcept;
bool g_d3d12_frames = false;
std::unique_ptr<owned::D3D12Frame> g_d3d12;
// Direct3D 12 was refused at this start (core_host_start): the first config
// command turns renderer_backend off and saves it, so the next start does not
// retry and the notice and log line come once.
bool g_d3d12_refused_save = false;
// Direct3D 12 was set aside as this GPU's first-run default (core_host_start):
// the same save, without the refusal notice.
bool g_d3d12_default_save = false;

// The renderer is still the first-run default, not a player's choice, while
// eid3d11.ini has no [setup] first_run_done: the player has not yet closed
// the first-run settings window, the only place a player-mode install can
// choose a renderer before that key is written (a fresh install, a
// crash-prompt reset). Developer mode never writes it, so it is excluded.
bool first_run_backend_default() noexcept {
    if (owned::renderer_developer_mode() || g_ini_path.empty()) return false;
    wchar_t value[16]{};
    GetPrivateProfileStringW(L"setup", L"first_run_done", L"", value, 16, g_ini_path.c_str());
    return !(_wcsicmp(value, L"true") == 0 || _wcsicmp(value, L"1") == 0);
}

// Why this adapter defaults to Direct3D 11, or null. Integrated: the
// adapter's non-local budget is 0 (the first-run preset check) or D3D12
// reports UMA. No hardware ray tracing: DXR tier below 1.1 (NVIDIA before
// RTX 20, AMD before RX 6000), the GPUs that predate DLSS. Not 1.0: NVIDIA's
// compute fallback reports tier 1.0 on GTX 10 and 16 cards (a GTX 1070 Ti
// tester was defaulted to Direct3D 12 by it), and the renderer's ray
// tracing needs 1.1 anyway. The same class test picks the first-run preset
// (debug_overlay.cpp suggest_for_adapter).
const char* d3d11_default_reason(ID3D12Device* device) noexcept {
    if (!device) return nullptr;
    D3D12_FEATURE_DATA_ARCHITECTURE architecture{};
    bool integrated = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &architecture, sizeof(architecture))) &&
                      architecture.UMA;
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter)))) {
        DXGI_QUERY_VIDEO_MEMORY_INFO non_local{};
        if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &non_local)) && !non_local.Budget)
            integrated = true;
    }
    if (integrated) return "integrated GPU";
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5))) ||
        options5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
        return "no hardware ray tracing (DXR tier below 1.1)";
    return nullptr;
}
}
namespace d3d12 { // Host/d3d12/d3d12_frame.cpp
std::unique_ptr<owned::D3D12Frame> create_frame_executor(HWND child, const std::wstring& directory, std::string& reason);
const std::string& frame_executor_failure(owned::D3D12Frame& frame) noexcept;
const std::string& frame_executor_runtime_note(owned::D3D12Frame& frame) noexcept;
}

namespace owned {

// The game-thread frame start reads game state: x86 only. In core mode the
// game process runs it and sends what it decided.
void Renderer::begin_scene_game() {
    static std::atomic_flag logged = ATOMIC_FLAG_INIT;
    if (!logged.test_and_set()) remote::host_log("core: unserviced Renderer::begin_scene_game");
}

// The scene thread is the x86 split of game and renderer threads; the host
// has one replay thread owning the device, so scene mode never turns on.
void Renderer::set_scene_mode(bool active) noexcept {
    if (!active) return;
    static std::atomic_flag logged = ATOMIC_FLAG_INIT;
    if (!logged.test_and_set()) remote::host_log("core: unserviced Renderer::set_scene_mode(true)");
}

// The game-process halves of core mode (renderer_game.cpp). The host
// Renderer is never in core mode itself: these are unreachable here.
HRESULT Renderer::core_ensure() { return E_NOTIMPL; }
HRESULT Renderer::core_resize(UINT, UINT) { return E_NOTIMPL; }
HRESULT Renderer::core_capture(SurfaceImage&, const RECT&, const RECT&) { return E_NOTIMPL; }
HRESULT Renderer::core_readback_surface(SurfaceImage&) { return E_NOTIMPL; }
HRESULT Renderer::core_readback(bool, std::uint64_t, std::uint64_t, const RECT&, std::vector<std::uint8_t>&, UINT, UINT) {
    return E_NOTIMPL;
}
HRESULT Renderer::core_restore_surface_pixels(SurfaceImage&) { return E_NOTIMPL; }
HRESULT Renderer::core_removed_reason() const noexcept { return S_OK; }
void Renderer::core_send(std::uint16_t, const std::vector<std::uint8_t>&) noexcept {}
void Renderer::core_send_fill(std::uint16_t, std::size_t, void (*)(void*, std::uint8_t*), void*) noexcept {}
void Renderer::core_sync_combat() noexcept {}
void Renderer::core_send_mounts() noexcept {}
void core_stream_delta_reset() noexcept {}  // the game process sends the deltas
void Renderer::core_refuse(const char* site) noexcept {
    remote::host_log("core: host Renderer refused a post at %s (internal error)", site ? site : "?");
}

namespace scene_core {

void resolve_core_terrain_pages(TerrainCpuAsset& terrain) noexcept; // core_world.cpp
std::function<void(std::uint64_t, HRESULT)> g_present_done; // set by core_host_start
void remote_requested_clear() noexcept; // core_host.cpp, remote namespace: requests are per present

// The game thread's present: its bridge values are this frame's.
static std::int64_t g_host_free_qpc = 0;  // QPC when the previous Present::run ended (latency_pacing)

void Present::run(Renderer& renderer) {
    bridge_install_frame_values(inputs.bridge);
    renderer.core_foreground_ = game_foreground;
    auto& overlay = renderer.debug_overlay_;
    overlay.set_external_focus(game_foreground);
    // The overlay's messages the game window received since the last present.
    static long inputs_read = 0;
    if (remote::g_control) {
        auto& control = *remote::g_control;
        const long written = control.overlay_inputs_written;
        MemoryBarrier();
        if (written - inputs_read > static_cast<long>(x64remote::kOverlayInputs)) inputs_read = written - x64remote::kOverlayInputs;
        for (; inputs_read != written; ++inputs_read) {
            const auto& slot = control.overlay_inputs[static_cast<std::uint32_t>(inputs_read) % x64remote::kOverlayInputs];
            overlay.process_forwarded_input(slot.message, slot.wparam, slot.lparam);
        }
        // The game process's address space for the F10 memory line.
        debug_overlay_set_game_address_space(static_cast<std::uint32_t>(control.game_va_used_mb),
                                             static_cast<std::uint32_t>(control.game_va_largest_free_mb));
    }
    // Reflex (D3D12 backend; reflex.h): this frame's id is the game's present
    // serial; the host took its present record (simulation end) and renders.
    reflex::configure(remote::g_d3d12 ? remote::g_d3d12->device() : nullptr,
                      remote::g_d3d12 ? std::clamp(configured_integer(overlay.config(), "reflex", 0), 0, 2) : 0);
    reflex::set_frame(serial, frame_start_qpc);
    reflex::marker(reflex::Marker::simulation_end, serial);
    reflex::marker(reflex::Marker::render_start, serial);
    const HRESULT hr = renderer.present_frame(&inputs);
    reflex::marker(reflex::Marker::render_end, serial);
    // latency_pacing (D3D12 backend): the game's next frame starts later
    // (Control::release_delay_us, slept in the game process after its present
    // wait) so its present record reaches the host just before the host can
    // take it. Signal: how long the record waited for the host, queue = the
    // host's previous frame end minus the game's present call (one QPC clock;
    // negative: the host waited for the game). An integral controller holds
    // it near 0.5 ms. Run 0e4fda5e controlled the ring wait instead, whose
    // ~1.9 ms floor (replaying the frame's last records) it could never
    // reach, under a clamp that grew with the slowed frame: 102 -> 33 fps.
    // Now the clamp is half the unpaced frame interval (learnt while the
    // delay is 0), and a frame interval 3% over it backs the delay off.
    if (remote::g_control) {
        static double delay_ms = 0, interval_ms = 0, unpaced_ms = 0;
        static std::int64_t last_taken = 0;
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        const double to_ms = 1000.0 / double(frequency.QuadPart);
        const std::int64_t taken = reflex::frame_taken();
        if (last_taken && taken > last_taken) {
            const double sample = double(taken - last_taken) * to_ms;
            if (sample < 100.0) interval_ms = interval_ms > 0 ? interval_ms * 0.9 + sample * 0.1 : sample;
        }
        last_taken = taken;
        if (delay_ms <= 0.0 && interval_ms > 0) unpaced_ms = interval_ms;
        const bool on = remote::g_d3d12 && configured_integer(overlay.config(), "latency_pacing", 0) != 0;
        const std::int64_t sent = inputs.recorder_present_entry;
        const double ring_ms = sent > 0 && taken > sent ? double(taken - sent) * to_ms : 0.0;
        const double queue_ms = sent > 0 && g_host_free_qpc > 0 ? double(g_host_free_qpc - sent) * to_ms : 0.0;
        if (!on || queue_ms < -100.0 || queue_ms > 100.0) delay_ms = on ? delay_ms : 0.0;
        else {
            delay_ms += 0.1 * (queue_ms - 0.5);
            if (unpaced_ms > 0 && interval_ms > unpaced_ms * 1.03) delay_ms *= 0.9;  // throughput guard
            delay_ms = std::clamp(delay_ms, 0.0, 0.5 * unpaced_ms);
        }
        InterlockedExchange(&remote::g_control->release_delay_us, static_cast<long>(delay_ms * 1000.0));
        reflex::pacing_sample(on, delay_ms, ring_ms, queue_ms, interval_ms, unpaced_ms);
    }
    // A D3D12 backend failure ends the game through the named device-removed
    // box (no D3D11 frame takes over).
    if (remote::g_d3d12 && remote::g_control && !remote::g_control->device_removed) {
        const std::string& failure = d3d12::frame_executor_failure(*remote::g_d3d12);
        if (!failure.empty()) {
            auto& control = *remote::g_control;
            strncpy_s(control.host_reason, ("Direct3D 12 backend: " + failure).c_str(), _TRUNCATE);
            MemoryBarrier();
            InterlockedCompareExchange(&control.device_removed, static_cast<long>(FAILED(hr) ? hr : DXGI_ERROR_DEVICE_REMOVED), 0);
        }
    }
    if (remote::g_control && overlay.initialized()) {
        auto& control = *remote::g_control;
        InterlockedExchange(&control.overlay_flags, overlay.captures_input() ? 1 : 0);
        DisplaySettings apply;
        if (overlay.consume_display_apply(apply)) {
            control.display_mode = static_cast<std::int32_t>(apply.mode);
            control.display_width = apply.window_width; control.display_height = apply.window_height;
            MemoryBarrier();
            InterlockedIncrement(&control.display_apply_serial);
        }
        InterlockedExchange(&control.config_saved, static_cast<long>(overlay.config().saves()));
        // The HUD layout editor: what the overlay changed while the game's
        // layout is unlocked goes to the game process at once, so its HUD
        // follows the drag; lock saves the ini as before.
        struct Sent { bool boolean; int integer; float floating; };
        static std::vector<Sent> sent;
        const auto& options = overlay.config().options();
        if (game_hud_editing() && sent.size() == options.size()) {
            for (std::size_t i = 0; i < options.size(); ++i) {
                const auto& option = options[i];
                auto& last = sent[i];
                const bool changed = option.type == RendererOptionType::boolean ? option.boolean_value != last.boolean
                                   : option.type == RendererOptionType::integer ? option.integer_value != last.integer
                                   : option.type == RendererOptionType::floating_point && option.floating_value != last.floating;
                if (!changed || option.key.size() >= sizeof(x64remote::Control::OptionEdit::key)) continue;
                const long written = control.option_edits_written;
                auto& slot = control.option_edits[static_cast<std::uint32_t>(written) % x64remote::kOptionEdits];
                strncpy_s(slot.key, option.key.c_str(), _TRUNCATE);
                slot.type = static_cast<std::uint32_t>(option.type);
                slot.integer = option.type == RendererOptionType::boolean ? (option.boolean_value ? 1 : 0) : option.integer_value;
                slot.floating = option.floating_value;
                MemoryBarrier();
                InterlockedExchange(&control.option_edits_written, written + 1);
                last = {option.boolean_value, option.integer_value, option.floating_value};
            }
        } else {
            sent.resize(options.size());
            for (std::size_t i = 0; i < options.size(); ++i)
                sent[i] = {options[i].boolean_value, options[i].integer_value, options[i].floating_value};
        }
    }
    // The border fog the host's neighbour stream published goes to the game
    // process, whose per-entity fog continues the band with it.
    if (remote::g_control) {
        static std::uint64_t published = 0;
        const std::uint64_t revision = neighbour_border_fog_revision();
        if (revision != published) {
            published = revision;
            const auto fog = neighbour_border_fog();
            const double values[17]{fog.active.x0, fog.active.y0, fog.active.x1, fog.active.y1,
                fog.edges.x0, fog.edges.y0, fog.edges.x1, fog.edges.y1, fog.range,
                fog.contacts.lo[0], fog.contacts.lo[1], fog.contacts.lo[2], fog.contacts.lo[3],
                fog.contacts.hi[0], fog.contacts.hi[1], fog.contacts.hi[2], fog.contacts.hi[3]};
            auto& control = *remote::g_control;
            InterlockedIncrement(&control.border_fog_sequence);
            MemoryBarrier();
            std::memcpy(const_cast<double*>(control.border_fog), values, sizeof(values));
            control.border_fog_revision = revision;
            MemoryBarrier();
            InterlockedIncrement(&control.border_fog_sequence);
        }
    }
    // reflex 2: the driver's sleep before presents_done releases the game's
    // next frame (it waits while more than frames_ahead presents are behind).
    // NVAPI's contract (nvapi.h, NvAPI_D3D_SetLatencyMarker): frame ids
    // strictly increase, SIMULATION_START is the first marker of a frame,
    // after the previous frame's Sleep. So the next id (serial + 1) starts
    // here, and every marker of frame N comes before any of frame N + 1.
    reflex::sleep();
    reflex::marker(reflex::Marker::simulation_start, serial + 1);
    if (g_present_done) g_present_done(serial, hr);
    // A progress-movie decode the host's load reveal asked for goes to the game
    // process (it owns the game's binkw32) through Control.
    std::string path;
    unsigned width = 0, height = 0, frames = 0, shown = 0;
    std::uint64_t request = 0;
    if (remote::g_control && renderer.core_take_progress_request(path, width, height, frames, shown, request)) {
        auto& control = *remote::g_control;
        control.progress_width = width; control.progress_height = height;
        control.progress_frames = frames; control.progress_shown = shown;
        strncpy_s(control.progress_path, path.c_str(), _TRUNCATE);
        MemoryBarrier();
        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&control.progress_serial), static_cast<LONG64>(request));
    }
    // The load reveal state this present's apply_load_reveal set goes to the
    // game process, whose world Draw entry pauses the game while the loading
    // picture is held.
    if (remote::g_control) {
        auto& control = *remote::g_control;
        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&control.load_reveal_revealed_epoch),
            static_cast<LONG64>(g_load_reveal_revealed_epoch.load(std::memory_order_relaxed)));
        InterlockedExchange(&control.load_reveal_enabled, g_load_reveal_enabled.load(std::memory_order_relaxed) ? 1 : 0);
    }
    remote_requested_clear();
    LARGE_INTEGER free_at{};
    QueryPerformanceCounter(&free_at);
    g_host_free_qpc = free_at.QuadPart;  // latency_pacing: the host can take the next present from here
}

void TerrainAtlases::run(Renderer&) { core_set_terrain_atlases(std::move(snapshot)); }
void Resize::run(Renderer& renderer) {
    if (renderer.hwnd_) SetWindowPos(renderer.hwnd_, HWND_TOP, 0, 0, static_cast<int>(width), static_cast<int>(height),
                                     SWP_NOACTIVATE | SWP_NOMOVE);
    const HRESULT hr = renderer.resize(width, height);
    if (FAILED(hr)) {
        char text[96];
        std::snprintf(text, sizeof(text), "host Renderer resize to %ux%u failed: %08lx", width, height, static_cast<unsigned long>(hr));
        remote::host_log("core: %s", text);
        // A failed resize leaves no frame to present: the game closes through
        // the named device-removed box (as a host scene command failure does).
        if (auto* control = remote::g_control; control && !control->device_removed) {
            strncpy_s(control->host_reason, text, _TRUNCATE);
            MemoryBarrier();
            InterlockedCompareExchange(&control->device_removed, static_cast<long>(FAILED(hr) ? hr : E_FAIL), 0);
        }
    }
}

std::function<void(std::uint64_t, HRESULT)> g_reply; // set by core_host_start

void Readback::run(Renderer& renderer) {
    HRESULT hr = S_OK;
    auto& copy = renderer.core_readback_copy_;
    if (raw) {
        // A released game-process surface restores from the bytes last
        // written here. The D3D11 backend may have released them after its
        // upload: they come back from the GPU home first, exactly as the x86
        // renderer restores its own (block formats as raw blocks).
        // Another generation: E_PENDING.
        if (first_byte == 0) {
            copy.clear();
            const auto found = renderer.core_surfaces_.find(id);
            auto* image = found != renderer.core_surfaces_.end() ? found->second.get() : nullptr;
            if (!image || image->generation != generation) hr = E_PENDING;
            else if (image->cpu_released && !renderer.d3d12_) hr = renderer.restore_surface_pixels(*image);
            if (SUCCEEDED(hr) && (image->cpu_released || image->pixels.empty())) hr = E_PENDING;
            if (SUCCEEDED(hr)) try {
                copy.assign(image->pixels.data(), image->pixels.data() + image->pixels.size());
            } catch (...) { hr = E_OUTOFMEMORY; }
        } else if (copy.empty()) hr = E_PENDING;
    } else if (first_byte == 0 && renderer.d3d12_) {
        copy.clear();
        std::vector<std::uint8_t> pixels;
        UINT width = 0, height = 0;
        UINT x0 = left, y0 = top, x1 = right, y1 = bottom;
        if (back_buffer && renderer.hit_test_active_ && renderer.hit_test12_) {
            // The zone hit-test frame: its own target, flushed (capture_source's rule).
            hr = renderer.flush_native();
            if (SUCCEEDED(hr)) hr = renderer.d3d12_->read_texture(*renderer.hit_test12_, pixels, width, height);
        } else if (back_buffer) {
            hr = renderer.composite_world();
            if (SUCCEEDED(hr)) hr = renderer.render_pending_blits();
            if (SUCCEEDED(hr)) hr = renderer.d3d12_->read_back_buffer(pixels, width, height);
        } else {
            const auto found = renderer.core_surfaces_.find(id);
            const auto* image = found != renderer.core_surfaces_.end() ? found->second.get() : nullptr;
            if (!image || image->generation != generation || !image->d3d12) hr = E_INVALIDARG;
            else {
                // A save picture: scaled on the GPU first, only that read.
                hr = scaled_width ? renderer.d3d12_->read_scaled(*image->d3d12, d3d12_stretch_program(), scaled_width, scaled_height,
                                                                 pixels, width, height)
                                  : renderer.d3d12_->read_texture(*image->d3d12, pixels, width, height);
                x0 = y0 = 0; x1 = width; y1 = height;
            }
        }
        if (hr == S_FALSE) hr = E_FAIL; // No image while minimized.
        if (SUCCEEDED(hr)) {
            if (x1 <= x0 || y1 <= y0 || x1 > width || y1 > height) hr = E_INVALIDARG;
            else if (x0 == 0 && y0 == 0 && x1 == width && y1 == height) copy = std::move(pixels);
            else try {
                const std::size_t row = std::size_t(x1 - x0) * 4u;
                copy.resize(row * (y1 - y0));
                for (UINT y = y0; y < y1; ++y)
                    std::memcpy(copy.data() + std::size_t(y - y0) * row,
                                pixels.data() + (std::size_t(y) * width + x0) * 4u, row);
            } catch (const std::bad_alloc&) { hr = E_OUTOFMEMORY; }
        }
    } else if (first_byte == 0 && scaled_width && !back_buffer) {
        // A save picture: the surface's GPU home scaled first, only that read.
        copy.clear();
        const auto found = renderer.core_surfaces_.find(id);
        const auto* image = found != renderer.core_surfaces_.end() ? found->second.get() : nullptr;
        hr = !image || image->generation != generation || !image->srv ? E_INVALIDARG
                                                                      : renderer.scaled_bgra(image->srv.Get(), scaled_width, scaled_height, copy);
    } else if (first_byte == 0) {
        copy.clear();
        ComPtr<ID3D11Texture2D> source;
        D3D11_BOX box{left, top, 0, right, bottom, 1};
        if (back_buffer) {
            hr = renderer.capture_source(source);  // the zone hit-test target during that frame
        } else {
            const auto found = renderer.core_surfaces_.find(id);
            const auto* image = found != renderer.core_surfaces_.end() ? found->second.get() : nullptr;
            if (!image || image->generation != generation || !image->texture) hr = E_INVALIDARG;
            else { source = image->texture; box = D3D11_BOX{0, 0, 0, image->width, image->height, 1}; }
        }
        D3D11_TEXTURE2D_DESC desc{};
        if (SUCCEEDED(hr)) {
            source->GetDesc(&desc);
            if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || desc.SampleDesc.Count != 1 || box.right <= box.left ||
                box.bottom <= box.top || box.right > desc.Width || box.bottom > desc.Height)
                hr = E_NOTIMPL;
        }
        ComPtr<ID3D11Texture2D> staging;
        if (SUCCEEDED(hr)) {
            D3D11_TEXTURE2D_DESC sd = desc;
            sd.Width = box.right - box.left; sd.Height = box.bottom - box.top; sd.MipLevels = sd.ArraySize = 1;
            sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
            hr = renderer.device_->CreateTexture2D(&sd, nullptr, &staging);
        }
        if (SUCCEEDED(hr)) {
            renderer.context_->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, source.Get(), 0, &box);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            hr = renderer.context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
            if (SUCCEEDED(hr)) {
                const std::size_t row = std::size_t(box.right - box.left) * 4u, rows = box.bottom - box.top;
                try {
                    copy.resize(row * rows);
                    for (std::size_t y = 0; y < rows; ++y)
                        std::memcpy(copy.data() + y * row, static_cast<const std::uint8_t*>(mapped.pData) + y * mapped.RowPitch, row);
                } catch (...) { hr = E_OUTOFMEMORY; }
                renderer.context_->Unmap(staging.Get(), 0);
            }
        }
    }
    auto* control = remote::g_control;
    if (SUCCEEDED(hr) && control) {
        auto* area = reinterpret_cast<std::uint8_t*>(control) + sizeof(x64remote::Control) + control->ring_bytes;
        if (std::size_t(first_byte) + bytes > copy.size() || bytes > control->readback_bytes) hr = E_INVALIDARG;
        else std::memcpy(area, copy.data() + first_byte, bytes);
    }
    if (FAILED(hr) && !(raw && hr == E_PENDING)) Renderer::report_scene_failure("core_readback", hr);
    if (g_reply) g_reply(reply, hr);
}

void CaptureRequest::run(Renderer& renderer) {
    // Pass timing is off until asked for: run it for a few seconds first, so the
    // capture carries averages from before its own stall (as request_capture does
    // for the overlay).
    if (!renderer.core_capture_warmup_) {
        renderer.core_capture_warmup_ = 180;
        renderer.profiler_.reset_pass_timing();  // only the frames right before this press
    }
    if (package) renderer.debug_overlay_.add_graphics_reset_notice("Diagnostics: collecting, keep playing for a few seconds.");
    if (package) start_diagnostics_package();  // Shift+F11: the zip is built here, where the capture is written
}

void ProgressFrames::run(Renderer& renderer) {
    renderer.core_progress_frames(serial, width, height, frames, failure);
}

void WidescreenState::run(Renderer&) {
    core_set_widescreen(interface_owned, layout);
    core_set_hud_editor(hud_editor_available, hud_editing, std::move(hud_panels), std::move(hud_previews));
}
void ResourceMounts::run(Renderer&) { owned_resource_runtime_adopt_mounts(mounts, text_mounts, data_mounts); }
void CombatState::run(Renderer&) {
    if (combat_ui_decode_game(bytes.data(), bytes.size())) return;
    static bool logged = false;
    if (!logged) { logged = true; remote::host_log("core: the combat UI state did not decode; its last state stays"); }
}
void InvalidateCampPopup::run(Renderer& renderer) { renderer.invalidate_camp_popup(); }
void DisplayApplyResult::run(Renderer& renderer) {
    DisplaySettings settings;
    settings.mode = static_cast<DisplayMode>(mode); settings.window_width = width; settings.window_height = height;
    renderer.debug_overlay_.finish_display_apply(settings, static_cast<HRESULT>(result), message.c_str());
}

void GameStatus::run(Renderer&) {
    core_set_game_status(owned_sky_installed, owned_weather_problem, semantic_slots_installed,
                         game_sites_all_verified, camera_pan_unavailable, addon_notice, save_id_clash_notice);
}

// The game process's options: every registered key the host knows. A key the
// host lacks is a build mismatch of the option list: named once.
void Config::run(Renderer& renderer) {
    // The F10 overlay (and the combat UI it draws) on the host's child
    // window, with the game's ini, once.
    if (!renderer.debug_overlay_.initialized() && !config_path.empty() && renderer.hwnd_ && renderer.device_) {
        if (renderer.d3d12_) renderer.debug_overlay_.set_renderer(&renderer.d3d12_->overlay_renderer());
        const HRESULT hr = renderer.debug_overlay_.initialize_host(renderer.hwnd_, renderer.device_.Get(),
                                                                   renderer.context_.Get(), config_path.c_str());
        remote::host_log("core: F10 overlay on the host %s (hr=%08lx)", SUCCEEDED(hr) ? "ready" : "FAILED",
                         static_cast<unsigned long>(hr));
        // The host alone writes the ini in core mode: it migrates the file it
        // just loaded and saves it (the game process migrated only its copy).
        if (renderer.debug_overlay_.initialized()) migrate_settings(renderer.debug_overlay_.config(), config_path.c_str());
    }
    auto& config = renderer.debug_overlay_.config();
    for (const auto& option : options) {
        const RendererOption* own = config.find(option.key.c_str());
        if (!own || static_cast<std::uint8_t>(own->type) != option.type) {
            static std::atomic_flag logged = ATOMIC_FLAG_INIT;
            if (!logged.test_and_set())
                remote::host_log("core: option %s from the game is not registered alike in the host (ignored)", option.key.c_str());
            continue;
        }
        switch (own->type) {
        case RendererOptionType::boolean: config.set_boolean(option.key.c_str(), option.boolean_value); break;
        case RendererOptionType::integer: config.set_integer(option.key.c_str(), option.integer_value); break;
        case RendererOptionType::floating_point: config.set_floating_point(option.key.c_str(), option.floating_value); break;
        case RendererOptionType::text: config.set_text(option.key.c_str(), option.text_value.c_str()); break;
        }
    }
    // A refused Direct3D 12 turns its option off, as a failed host does
    // (x64remote::core_wanted). After the game's values: they still hold 1.
    if (remote::g_d3d12_refused_save || remote::g_d3d12_default_save) {
        const bool refused = remote::g_d3d12_refused_save;
        remote::g_d3d12_refused_save = remote::g_d3d12_default_save = false;
        if (configured_integer(config, "renderer_backend", 1) == 1) {
            config.set_integer("renderer_backend", 0);
            save = true;
            remote::host_log(refused ? "core: renderer_backend turned off (Direct3D 12 refused at this start); saved to the ini"
                                     : "core: renderer_backend 0 (first-run default for this GPU); saved to the ini");
        }
    }
    // First run: the adapter suggestion (Lowest on an integrated GPU) over the
    // game's values once, before the first frame, saved so the game process
    // reloads the same options.
    if (renderer.debug_overlay_.reapply_first_run_suggestion()) {
        save = true;
        remote::host_log("core: first-run suggestion applied over the game's options; saved to the ini");
    }
    config.set_overlay_mode(overlay_mode);
    config.set_debug_resource_view(debug_resource_view);
    // The game process's own saves (HUD layout edit end, a display Apply):
    // written here, the only ini writer in core mode.
    if (save) renderer.debug_overlay_.request_save();
    // The game's values replace the defaults ensure_host started with: the
    // startup settings follow them once, before the first frame.
    static bool applied = false;
    if (!applied) { applied = true; renderer.apply_config_settings(); }
}

} // namespace scene_core
} // namespace owned

namespace remote {
namespace {
std::unique_ptr<owned::Renderer> g_core;

// Core mode: the owned texture cache resolves completed visual sources through
// the surface table; a miss asks the game process for that generation's write
// (Control::surface_requests, deduplicated per present) and stays pending.
std::vector<std::pair<std::uint64_t, std::uint64_t>> g_requested;
HRESULT resolve_core_surface(void*, ID3D11Device*, std::uint64_t id, std::uint64_t generation,
                             Microsoft::WRL::ComPtr<ID3D11Texture2D>& texture, owned::SurfaceImage*& image) {
    HRESULT hr = g_core ? g_core->core_resolve_surface(id, generation, texture, image) : E_FAIL;
    // A camp icon the host decoded itself: never a game surface write.
    if (hr == E_PENDING) switch (owned::scene_core::core_camp_resolve(*g_core, id, generation)) {
    case 1: return g_core->core_resolve_surface(id, generation, texture, image);
    case 2: return hr;
    default: break;
    }
    if (hr != E_PENDING || !g_control) return hr;
    const auto key = std::make_pair(id, generation);
    for (const auto& requested : g_requested) if (requested == key) return hr;
    try { g_requested.push_back(key); } catch (...) {}
    const long written = g_control->surface_requests_written;
    auto& slot = g_control->surface_requests[static_cast<std::uint32_t>(written) % x64remote::kSurfaceRequests];
    slot.id = id; slot.generation = generation;
    MemoryBarrier();
    InterlockedIncrement(&g_control->surface_requests_written);
    return hr;
}
bool g_core_mode = false;

// Core mode: the scene message being assembled from its fragments, and
// whether the layout check passed (it must be the first message).
std::vector<std::uint8_t> g_scene_message;
std::uint16_t g_scene_command = 0;
bool g_layout_checked = false;
// The last frame envelope the game sent (a message with flag 0 reuses it).
owned::scene_core::FrameEnvelope g_envelope;
bool g_envelope_valid = false;
// Core mode: waits until the replica applied every publication sent before
// the command being run (core_host_start).
std::function<bool(std::string&)> g_replica_barrier;

// renderer_backend=d3d12 (M1a, menus): the commands the D3D12 backend runs.
// Any other command still decodes (the stream stays in step) and is omitted
// by name instead of running against the idle D3D11 device; a world one also
// turns the frame's world area into the marker colour.
enum class D3D12Service { runs, omit, world_omit };
template <class C> constexpr D3D12Service d3d12_service() {
    using namespace owned;
    if constexpr (std::is_same_v<C, scene_cmd::BeginEngineFrame> || std::is_same_v<C, scene_cmd::BeginScene> ||
                  std::is_same_v<C, scene_cmd::EndScene> || std::is_same_v<C, scene_cmd::Clear> ||
                  std::is_same_v<C, scene_cmd::MarkLoadPicture> || std::is_same_v<C, scene_core::Present> ||
                  std::is_same_v<C, scene_core::Config> || std::is_same_v<C, scene_ui::SurfaceWrite> ||
                  std::is_same_v<C, scene_ui::Blits> || std::is_same_v<C, scene_ui::PresentImage> ||
                  std::is_same_v<C, scene_ui::Cursor> || std::is_same_v<C, scene_ui::RetireSurface> ||
                  std::is_same_v<C, scene_ui::FlushUi> || std::is_same_v<C, scene_core::Resize> ||
                  std::is_same_v<C, scene_core::Readback> || std::is_same_v<C, scene_ui::Capture> ||
                  std::is_same_v<C, scene_core::ProgressFrames> ||
                  std::is_same_v<C, scene_core::CaptureRequest> || std::is_same_v<C, scene_core::TerrainAtlases> ||
                  std::is_same_v<C, scene_core::GameStatus> || std::is_same_v<C, scene_core::WidescreenState> ||
                  std::is_same_v<C, scene_core::ResourceMounts> || std::is_same_v<C, scene_core::CombatState> ||
                  std::is_same_v<C, scene_core::InvalidateCampPopup> || std::is_same_v<C, scene_core::DisplayApplyResult> ||
                  std::is_same_v<C, scene_ui::GlyphAtlas> || std::is_same_v<C, scene_ui::CharacterPaneText> ||
                  std::is_same_v<C, scene_ui::ScreenRectangle> || std::is_same_v<C, scene_cmd::FlushNative> ||
                  std::is_same_v<C, scene_ui::HudFrameLayer> || std::is_same_v<C, scene_ui::Packet> ||
                  std::is_same_v<C, scene_ui::PacketStoreEvict> ||
                  std::is_same_v<C, scene_cmd::CompositeWorld> || std::is_same_v<C, scene_cmd::HitTestFrame> ||
                  // The camp: its popup target, decoration, item icons (M1b).
                  std::is_same_v<C, scene_ui::CampDecorationFrame> || std::is_same_v<C, scene_ui::BeginCampPopup> ||
                  std::is_same_v<C, scene_ui::EndCampPopup> || std::is_same_v<C, scene_ui::ResetCampPopup> ||
                  std::is_same_v<C, scene_ui::RetireCampTexture> || std::is_same_v<C, scene_core::CampIconMounts> ||
                  std::is_same_v<C, scene_core::CampIconRequest> || std::is_same_v<C, scene_core::CampIconPriority> ||
                  std::is_same_v<C, scene_core::CampIconBind> ||
                  // The world (M2b): its frame and scene run; every renderer entry point
                  // they reach that is not ported yet names its own omission.
                  std::is_same_v<C, scene_core::WorldBegin> || std::is_same_v<C, scene_core::WorldEnd> ||
                  std::is_same_v<C, scene_core::WorldScene> || std::is_same_v<C, scene_cmd::WorldLighting> ||
                  std::is_same_v<C, scene_core::TransparentTerrain> ||
                  // M2c: the pane and camp preview figures (prepared records after the composite).
                  std::is_same_v<C, scene_core::Preview> ||
                  std::is_same_v<C, scene_core::MapPreviewActivate> ||
                  std::is_same_v<C, scene_core::MapPreviewPrecache> ||
                  std::is_same_v<C, scene_core::MapPreviewRetire> ||
                  std::is_same_v<C, scene_core::MapPreviewDraw> ||
                  std::is_same_v<C, scene_core::MapMarkerBegin> ||
                  std::is_same_v<C, scene_core::MapMarkerEnd> ||
                  std::is_same_v<C, scene_core::MapMarkersDraw> ||
                  // M2d: the neighbour map stream (its pieces draw through the native sets).
                  std::is_same_v<C, scene_core::NeighbourBegin> || std::is_same_v<C, scene_core::NeighbourStop> ||
                  // M2e: wound layers (prepared records with the wound surface, through the host table).
                  std::is_same_v<C, scene_core::WoundLayer> ||
                  // M2e: the game's effects (particles, lightning, selection, glyphs, ground prints).
                  std::is_same_v<C, scene_cmd::GameParticles> || std::is_same_v<C, scene_cmd::GameRibbon> ||
                  std::is_same_v<C, scene_cmd::GameSelection> || std::is_same_v<C, scene_cmd::GameGlyphs> ||
                  std::is_same_v<C, scene_cmd::GamePrintRun> ||
                  // The native queue's CPU state: the per-EndScene shadow collection
                  // aborts and the queue's discard, checkpoints and rollback. Left
                  // unserviced, an open sun or point collection stays open (its maps
                  // keep their old depth and begin refuses every later frame) and a
                  // rolled-back submission is still drawn.
                  std::is_same_v<C, scene_cmd::AbortDirectionalShadows> ||
                  std::is_same_v<C, scene_cmd::AbortPointShadowFaces> ||
                  std::is_same_v<C, scene_cmd::DiscardNative> || std::is_same_v<C, scene_cmd::TakeNativeCheckpoint> ||
                  std::is_same_v<C, scene_cmd::ReleaseNativeCheckpoint> || std::is_same_v<C, scene_cmd::RollbackNative>)
        return D3D12Service::runs;
    else if constexpr (false)
        return D3D12Service::world_omit;
    else
        return D3D12Service::omit;
}

// Decodes one typed command (envelope flag, envelope, fields) and runs it.
template <class C> bool run_command(const std::uint8_t* data, std::size_t bytes, std::string& problem) {
    using owned::scene_core::FrameEnvelope;
    scene_wire::In in{data, data + bytes};
    std::uint8_t flag = 0;
    scene_wire::field(in, flag);
    if (flag) {
        if (!C::frame_values) { problem = "a frame envelope on a command without frame values"; return false; }
        FrameEnvelope envelope;
        scene_wire::field(in, envelope);
        if (in.failed) { problem = "frame envelope did not decode"; return false; }
        g_envelope = std::move(envelope);
        g_envelope_valid = true;
    }
    if (!g_core) { problem = "no host Renderer"; return false; }
    // Commands that read the retained scene (some while they decode: the
    // terrain source) see exactly the publications the game sent before them.
    if constexpr (C::frame_values || std::is_same_v<C, owned::scene_core::Present>)
        if (g_replica_barrier) {
            std::string failure;
            if (!g_replica_barrier(failure)) { problem = "the retained replica stopped: " + failure; return false; }
        }
    C command{};
    scene_wire::field(in, command);
    if (!in.ok()) { problem = "fields did not decode to the message size"; return false; }
    if constexpr (d3d12_service<C>() != D3D12Service::runs) {
        if (g_d3d12) {
            g_d3d12->omit(owned::scene_core::command_name(static_cast<std::uint16_t>(owned::scene_core::wire_command<C>::id)),
                          d3d12_service<C>() == D3D12Service::world_omit);
            return true;
        }
    }
    if constexpr (C::frame_values) {
        if (!g_envelope_valid) { problem = "frame values before any envelope"; return false; }
        owned::bridge_install_frame_values(g_envelope.values);
        const auto previous = owned::widescreen::hud_blit;
        owned::widescreen::hud_blit = g_envelope.hud;
        command.run(*g_core);
        owned::widescreen::hud_blit = previous;
    } else {
        command.run(*g_core);
    }
    if constexpr (std::is_same_v<C, owned::scene_cmd::BeginEngineFrame>) {
        // Old-world icon requests retire once the renderer itself released
        // that world: its frame begin flushed the previous work and nothing
        // was left pending (a failed flush keeps both for the next frame).
        if (g_core->world_state_epoch() == command.world_epoch)
            owned::scene_core::core_camp_world_epoch(command.world_epoch);
        owned::scene_core::core_camp_frame(*g_core);
    }
    if constexpr (std::is_same_v<C, owned::scene_ui::RetireCampTexture>)
        owned::scene_core::core_camp_retire(command.surface_id, command.generation);
    return true;
}

bool run_scene_message(std::uint16_t command, const std::uint8_t* data, std::size_t bytes, std::string& problem) {
    using owned::scene_core::Command;
    if (command != static_cast<std::uint16_t>(Command::layout) && !g_layout_checked) {
        problem = "before the layout check";
        return false;
    }
    switch (static_cast<Command>(command)) {
    case Command::layout:
        if (!scene_wire::check_layouts(data, bytes, problem)) return false;
        g_layout_checked = true;
        host_log("core: wire layout check passed (%zu types)", scene_wire::pod_layouts().size());
        return true;
#define SCENE_CORE_RUN(name, type) \
    case Command::name: return run_command<type>(data, bytes, problem);
    SCENE_CORE_COMMANDS(SCENE_CORE_RUN)
#undef SCENE_CORE_RUN
    default:
        problem = "unknown command id " + std::to_string(command);
        return false;
    }
}
} // namespace

// Replay thread, Op::scene: appends the fragment; a whole message runs at
// once. A command that fails to decode or run names itself in `problem`.
bool core_host_scene(const x64remote::SceneFragment& header, const std::uint8_t* data, std::string& problem) noexcept try {
    if (!g_scene_message.empty() && header.command != g_scene_command) {
        problem = "scene fragments of two commands interleaved";
        return false;
    }
    g_scene_command = header.command;
    if (!header.last || !g_scene_message.empty()) {
        g_scene_message.insert(g_scene_message.end(), data, data + header.bytes);
        if (!header.last) return true;
        data = g_scene_message.data();
    }
    const std::size_t bytes = g_scene_message.empty() ? header.bytes : g_scene_message.size();
    const bool ok = run_scene_message(header.command, data, bytes, problem);
    // The UI flush dropped cached quads the game's overlay mirror claims.
    if (ok && g_core && g_core->take_overlay_mirror_reset() && g_control) InterlockedIncrement(&g_control->overlay_mirror_resets);
    if (ok && g_core && g_control)
        InterlockedExchange(&g_control->terrain_lod_hidden_cm, static_cast<long>(g_core->terrain_lod_hidden_distance() * 100.0f));
    if (!ok) problem = std::string("scene command ") + owned::scene_core::command_name(header.command) + ": " +
                       (problem.empty() ? "failed" : problem);
    g_scene_message.clear();
    return ok;
} catch (...) {
    problem = std::string("scene command ") + owned::scene_core::command_name(header.command) + " threw";
    g_scene_message.clear();
    return false;
}

// Replay thread, after the host device exists and before replay starts.
// Call-stream mode: an idle Renderer on the device. Core mode: the Renderer
// takes `window` (the host's child of the game window) for its swap chain
// and creates its frame resources; present_done publishes each present.
// False: core mode could not start (the caller fails the device).
bool core_host_start(ID3D11Device* device, ID3D11DeviceContext* context, HWND window, bool core_mode,
                     std::function<void(std::uint64_t, HRESULT)> present_done, std::function<bool(std::string&)> replica_barrier,
                     std::function<void(std::uint64_t, HRESULT)> reply, std::string& problem) noexcept {
    RECT client{};
    if (!window || !GetClientRect(window, &client)) client = RECT{0, 0, 1, 1};
    const UINT width = UINT(client.right - client.left), height = UINT(client.bottom - client.top);
    g_core_mode = core_mode;
    try {
        auto core = std::make_unique<owned::Renderer>();
        HRESULT hr = core->adopt_host_device(device, context, width, height);
        if (FAILED(hr)) {
            host_log("core: Renderer failed to adopt the host device: %08lx", static_cast<unsigned long>(hr));
            problem = "the host Renderer could not adopt the device";
            return !core_mode;
        }
        if (core_mode) {
            owned::scene_core::g_present_done = std::move(present_done);
            g_replica_barrier = std::move(replica_barrier);
            owned::scene_core::g_reply = std::move(reply);
            core->set_surface_texture_resolver(&resolve_core_surface, nullptr);
            owned::set_terrain_page_resolver(&owned::scene_core::resolve_core_terrain_pages);
            // renderer_backend=d3d12: the D3D12 executor in this child window,
            // or (below the floor, a failed call) the D3D11 host naming why.
            static char refused[200] = {};
            if (g_backend_d3d12) {
                wchar_t self[MAX_PATH]{};
                GetModuleFileNameW(nullptr, self, MAX_PATH);
                std::wstring directory(self);
                directory = directory.substr(0, directory.find_last_of(L"\\/") + 1);
                std::string why;
                g_d3d12 = d3d12::create_frame_executor(window, directory, why);
                // First-run renderer default: an
                // integrated GPU or one without hardware ray tracing runs the
                // host on Direct3D 11 (Iris Xe at Lowest: 85 fps against 31).
                // Not an error: no notice, one log line and event, saved once.
                const char* default_d3d11 = g_d3d12 && first_run_backend_default() ? d3d11_default_reason(g_d3d12->device()) : nullptr;
                if (default_d3d11) {
                    g_d3d12.reset();
                    host_log("core: first-run renderer default: Direct3D 11 (%s); Direct3D 12 stays a choice in F10", default_d3d11);
                    owned::bridge_report_event("renderer_default_d3d11", default_d3d11);
                    g_d3d12_default_save = true;  // renderer_backend 0 (Config::run)
                    if (g_dlss && g_control)
                        g_dlss->initialize(device, directory, g_control->caps, [](const char* text) { host_log("%s", text); });
                } else if (g_d3d12) {
                    core->set_d3d12_frame(g_d3d12.get());
                    g_d3d12_frames = true;
                    // DLSS (NGX) starts only on the executor's device; a feature
                    // release waits for the frames that may still run it.
                    if (g_dlss && g_control)
                        g_dlss->initialize_d3d12(g_d3d12->device(), directory, g_control->caps, [] { return !g_d3d12 || g_d3d12->wait_idle(); },
                                                 [](std::uint64_t& recording, std::uint64_t& completed) {
                                                     if (g_d3d12) g_d3d12->fence_state(recording, completed);
                                                 }, [](const char* text) { host_log("%s", text); });
                    // Windows' own runtime after the bundled one failed: on screen too (no silent fallback).
                    const std::string& note = d3d12::frame_executor_runtime_note(*g_d3d12);
                    if (!note.empty()) core->set_d3d12_runtime_notice(false, note.c_str());
                    host_log("core: renderer_backend=d3d12: the Direct3D 12 backend draws%s", note.empty() ? "" : " (Windows' own runtime)");
                } else {
                    host_log("core: renderer_backend=d3d12 refused: %s; the Direct3D 11 host runs", why.c_str());
                    std::snprintf(refused, sizeof(refused), "64-bit render host, Direct3D 11 (Direct3D 12 refused: %s)", why.c_str());
                    core->set_d3d12_runtime_notice(true, why.c_str()); // the player sees it on screen (no silent fallback)
                    g_d3d12_refused_save = true;                        // and the option turns off (Config::run)
                    // This start really uses D3D11, whose NGX setup was deferred
                    // until the requested backend had been selected.
                    if (g_dlss && g_control)
                        g_dlss->initialize(device, directory, g_control->caps, [](const char* text) { host_log("%s", text); });
                }
            }
            if (!g_ini_path.empty())
                host_log("core: F10 overlay on the host %s before the start's shader preparation",
                         core->host_start_overlay(window, g_ini_path.c_str()) ? "ready" : "FAILED (no progress window)");
            if (g_d3d12) core->host_warm_d3d12(window, g_startup_started, &finish_startup_paint);
            else finish_startup_paint(); // D3D11 prepare_shaders owns its first progress frame
            hr = core->ensure_host(window, width, height);
            if (SUCCEEDED(hr) && refused[0]) owned::debug_overlay_set_running_renderer(refused, true);
            if (FAILED(hr)) {
                char text[96];
                std::snprintf(text, sizeof(text), "the host Renderer could not start its frame (%08lx)", static_cast<unsigned long>(hr));
                host_log("core: %s", text);
                problem = text;
                return false;
            }
        }
        g_core = std::move(core);
        owned::scene_core::g_decode_renderer = g_core.get(); // this (replay) thread decodes
        host_log("core: %s Renderer on the host device (%ux%u, %zu KB object)", core_mode ? "core-mode" : "idle", width,
                 height, sizeof(owned::Renderer) >> 10);
        return true;
    } catch (...) {
        host_log("core: Renderer creation threw");
        problem = "the host Renderer creation threw";
        return !core_mode;
    }
}

// Replay thread, after replay ends and before the device goes.
void core_host_stop() noexcept {
    if (!g_core) return;
    // The game left through its clean exit: the over-budget marker goes
    // (the host writes the ini in core mode). A crash leaves it set.
    if (g_control && InterlockedCompareExchange(&g_control->game_clean_exit, 0, 0)) {
        g_core->host_game_exited_cleanly();
        host_log("core: the game exited cleanly");
    }
    owned::scene_core::core_camp_stop();
    owned::scene_core::g_decode_renderer = nullptr;
    g_core.reset();
    // NGX on the executor's device goes before the device (it waits for the GPU).
    if (g_d3d12 && g_dlss) g_dlss->shutdown();
    // After the Renderer: its surfaces and caches hold the executor's textures.
    g_d3d12.reset();
    g_d3d12_frames = false;
    owned::scene_core::g_present_done = nullptr;
    g_replica_barrier = nullptr;
    owned::scene_core::g_reply = nullptr;
    host_log("core: Renderer released");
}

} // namespace remote

namespace owned::scene_core {
// A request stays outstanding for one present: the game sends the write with
// its next frame, and a generation still missing then is asked for again.
void remote_requested_clear() noexcept { remote::g_requested.clear(); }
} // namespace owned::scene_core
