// What the shared renderer sources call into the game-side bridge, answered
// in the x64 render host.
//
// Serviced: diagnostic events go to host.log; core mode (S3) installs the
// game's frame values and answers the renderer's bridge reads from them.
//
// Unserviced (S2f bring-up scaffold, retired through S3): the renderer core links
// in the host, but these answers live in x86-only code (engine_bridge game
// half, widescreen, camp_inventory, cursor/focus input, test harness, res
// mapping, the x86 neighbour and remote-device clients). The idle host
// Renderer never runs a frame, so none of them may be reached today; each
// logs "core: unserviced <name>" once if one ever is. At S3 each one is
// replaced by a record field, a host-side owner, or deleted with its caller.
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "engine_bridge.h"
#include "owned_world_frame.h"
#include "neighbour_maps.h"
#include "neighbour_client.h"
#include "owned_resource_runtime.h"
#include "neighbour_piece.h"
#include "widescreen.h"
#include "camp_inventory.h"
#include "cursor_confinement.h"
#include "game_focus.h"
#include "test_harness.h"
#include "test_harness_command.h"
#include "res_mapping.h"
#include "res_cache_release.h"
#include "x64_remote_link.h"
#include "dlss.h"

namespace remote {
void host_log(const char* format, ...);
extern x64remote::Control* g_control; // remote_host.cpp
class Dlss;
extern Dlss* g_dlss;                    // remote_host.cpp (core mode: the device's DLSS)
extern std::atomic<bool> g_core_presented; // remote_host.cpp
}

#define UNSERVICED()                                                                   \
    do {                                                                               \
        static std::atomic_flag logged = ATOMIC_FLAG_INIT;                             \
        if (!logged.test_and_set()) remote::host_log("core: unserviced %s", __func__); \
    } while (0)

namespace owned {
void bridge_clear_world_map_previews(Renderer*) noexcept {}

// ---- serviced ----
void bridge_append_probe_event(const char* name, const char* detail) noexcept {
    remote::host_log("event %s: %s", name ? name : "?", detail ? detail : "");
}
void bridge_report_event(const char* event, const char* detail) noexcept {
    remote::host_log("event %s: %s", event ? event : "?", detail ? detail : "");
}
// Appended at once to a file kept open for the session (the game process
// queues these for its log writer thread instead): never an open and close
// per call, which grew with the file (camera_path rows, laptop j187).
void bridge_async_flush(unsigned) noexcept {}  // host events go to the host log at once
void bridge_async_append(const wchar_t* path, const char* bytes, std::size_t size) noexcept {
    if (!path || !bytes || !size) return;
    static std::mutex lock;
    static std::vector<std::pair<std::wstring, HANDLE>> files;
    std::lock_guard<std::mutex> guard(lock);
    HANDLE file = INVALID_HANDLE_VALUE;
    for (const auto& open : files) if (open.first == path) { file = open.second; break; }
    if (file == INVALID_HANDLE_VALUE) {
        file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        try { files.emplace_back(path, file); } catch (...) { CloseHandle(file); return; }
    }
    DWORD written = 0;
    WriteFile(file, bytes, static_cast<DWORD>(size), &written, nullptr);
}
void bridge_neighbour_diagnostic(const char* reason) noexcept {
    remote::host_log("event neighbour: %s", reason ? reason : "");
}
// The host registers no HUD frame sink (~Renderer clears its own).
void widescreen_clear_hud_frame_sink(void*) noexcept {}

// ---- serviced: core-mode frame values (S3) ----
// The game process captures BridgeFrameValues with each frame-values command
// and each present; the host installs them before the command runs (replay
// thread only), and the renderer's bridge reads answer from that copy, as
// engine_bridge.cpp answers the scene thread from its installed copy.
namespace {
BridgeFrameValues g_frame_values;
} // namespace
BridgeFrameValues bridge_capture_frame_values() noexcept { return g_frame_values; }
void bridge_install_frame_values(const BridgeFrameValues& values) noexcept {
    g_frame_values = values;
    g_scene_frame_values_installed = true; // the scene half answers from installed values (owned_world_state.cpp)
}
std::uint64_t bridge_current_world_epoch() noexcept { return g_frame_values.world_epoch; }
bool bridge_current_world_time(double& time) noexcept {
    time = g_frame_values.world_time;
    return g_frame_values.world_time_valid;
}
bool bridge_local_single_player_mission() noexcept { return g_frame_values.local_single_player; }
bool bridge_owned_sky_requested() noexcept { return g_frame_values.owned_sky_requested; }
bool bridge_read_world_environment(WorldEnvironment& output) noexcept {
    output = g_frame_values.environment;
    return output.valid;
}
SceneWorldToClipSnapshot bridge_scene_world_to_clip_snapshot() noexcept {
    SceneWorldToClipSnapshot result = g_frame_values.world_to_clip;
    if (result.scene_frame_serial != g_frame_values.frame_serial) { result.valid = false; result.world_to_clip = {}; }
    return result;
}
std::uint64_t bridge_world_draw_completion_counter() noexcept { return g_frame_values.completion_counter; }
WorldDrawCompletionSnapshot bridge_world_draw_completion_snapshot() noexcept {
    auto result = g_frame_values.completion;
    if (g_frame_values.world_draw_active || result.bridge_frame != g_frame_values.frame_serial) result.valid = false;
    return result;
}
WorldFogSnapshot bridge_world_fog_snapshot() noexcept {
    WorldFogSnapshot result = g_frame_values.fog;
    if (result.scene_frame_serial != g_frame_values.frame_serial) result = {};
    return result;
}
// The game process checks its hooks before it publishes an epoch; here a
// non-zero epoch of the installed frame is the published one.
bool bridge_character_pane_text_epoch_current(std::uint64_t ui_epoch, std::uint64_t frame_serial) noexcept {
    return ui_epoch && (ui_epoch == g_frame_values.character_pane_ui_epoch || ui_epoch == g_frame_values.chat_text_ui_epoch ||
                        ui_epoch == g_frame_values.item_card_text_ui_epoch) &&
           frame_serial == g_frame_values.frame_serial;
}
// The pane's effect list stays current for two frames (engine_bridge.cpp).
bool bridge_character_pane_list_current(std::uint64_t ui_epoch, std::uint64_t frame_serial) noexcept {
    return ui_epoch && ui_epoch == g_frame_values.character_pane_ui_epoch &&
           frame_serial <= g_frame_values.frame_serial && g_frame_values.frame_serial - frame_serial <= 2;
}

// The game thread's terrain atlas snapshot (scene_core::TerrainAtlases),
// answered as engine_bridge.cpp answers its scene thread.
namespace {
std::shared_ptr<const TerrainAtlasSnapshot> g_terrain_atlases;
} // namespace
void core_set_terrain_atlases(std::shared_ptr<const TerrainAtlasSnapshot> snapshot) noexcept {
    g_terrain_atlases = std::move(snapshot);
}
bool bridge_terrain_atlas(std::uint32_t material, std::shared_ptr<const OwnedVisualSurface>& output,
                          const char** failure) noexcept {
    output.reset();
    const char* reason = "terrain atlas read failed";
    const auto& snapshot = g_terrain_atlases;
    if (!snapshot) reason = "terrain atlases not captured by the game thread yet";
    else if (snapshot->surfaces.empty()) reason = "terrain texture wrapper not captured";
    else {
        const auto index = material % snapshot->surfaces.size();
        output = snapshot->surfaces[index];
        if (!output && index < snapshot->failures.size() && snapshot->failures[index]) reason = snapshot->failures[index];
    }
    if (!output && failure) *failure = reason;
    return output != nullptr;
}

// The game process's hook status (scene_core::GameStatus), sent at start and
// when it changes.
namespace {
bool g_owned_sky_installed = false, g_semantic_slots_installed = false, g_game_sites_all_verified = false;
const char* g_owned_weather_problem = nullptr;
const char* g_camera_pan_unavailable = "waiting for game camera status";
const char* g_addon_notice = nullptr;
const char* g_save_id_clash_notice = nullptr;
} // namespace
void core_set_game_status(bool sky, const char* weather, bool slots, bool sites, const char* camera_pan,
                          const char* addon_notice, const char* save_id_clash_notice) noexcept {
    g_owned_sky_installed = sky; g_owned_weather_problem = weather;
    g_semantic_slots_installed = slots; g_game_sites_all_verified = sites;
    g_camera_pan_unavailable = camera_pan;
    g_addon_notice = addon_notice;
    g_save_id_clash_notice = save_id_clash_notice;
}
bool bridge_owned_sky_installed() noexcept { return g_owned_sky_installed; }
const char* bridge_owned_weather_problem() noexcept { return g_owned_weather_problem; }
bool bridge_semantic_slots_installed() noexcept { return g_semantic_slots_installed; }
bool bridge_game_sites_all_verified() noexcept { return g_game_sites_all_verified; }

// The host's camp popup outcomes go back to the game process's camp state
// (cards drawn, failure notices) through Control::camp_answers.
void camp_inventory_popup_published(bool visible) noexcept {
    if (!visible && remote::g_control) InterlockedIncrement(&remote::g_control->camp_answers[0]);
}
void camp_inventory_popup_failed() noexcept { if (remote::g_control) InterlockedIncrement(&remote::g_control->camp_answers[1]); }
void camp_inventory_art_failed() noexcept { if (remote::g_control) InterlockedIncrement(&remote::g_control->camp_answers[2]); }

// The game process's owned interface layout (scene_core::WidescreenState).
namespace {
bool g_interface_owned = false;
widescreen::Layout g_widescreen_layout{};
} // namespace
void core_set_widescreen(bool interface_owned, const widescreen::Layout& layout) noexcept {
    g_interface_owned = interface_owned;
    g_widescreen_layout = layout;
    widescreen::interface_owned = interface_owned;
}
bool widescreen_interface_owned() noexcept { return g_interface_owned; }
const widescreen::Layout& widescreen_layout() noexcept { return g_widescreen_layout; }

// The game process's HUD layout editor (WidescreenState): the host's F10
// overlay draws the editor from these answers; unlock and lock go back as
// Control::hud_editing_request, the edited options as Control::option_edits
// (core_host.cpp).
namespace {
bool g_hud_available = false, g_hud_editing = false;
std::vector<HudEditorPanel> g_hud_panels;
std::vector<std::vector<HudPreviewSlot>> g_hud_previews;
const HudEditorPanel* hud_panel(HudPanel panel) noexcept {
    const auto index = static_cast<std::size_t>(panel);
    return index < g_hud_panels.size() && g_hud_panels[index].valid ? &g_hud_panels[index] : nullptr;
}
} // namespace
void core_set_hud_editor(bool available, bool editing, std::vector<HudEditorPanel>&& panels,
                         std::vector<std::vector<HudPreviewSlot>>&& previews) noexcept {
    g_hud_available = available; g_hud_editing = editing;
    g_hud_panels = std::move(panels); g_hud_previews = std::move(previews);
}
bool game_hud_editor_available() noexcept { return g_hud_available; }
bool game_hud_editing() noexcept { return g_hud_editing; }
void set_game_hud_editing(bool enabled) noexcept {
    if (enabled ? !g_hud_available : !g_hud_editing) return; // nothing to unlock or lock (also ~DebugOverlay)
    if (!remote::g_control) return;
    InterlockedExchange(&remote::g_control->hud_editing_request, enabled ? 2 : 1);
}
bool widescreen_hud_panel_bounds(HudPanel panel, HudPanelBounds& bounds) noexcept {
    const auto* found = hud_panel(panel);
    if (found) bounds = found->bounds;
    return found != nullptr;
}
bool widescreen_hud_header_bounds(HudPanel panel, HudPanelBounds& bounds) noexcept {
    const auto* found = hud_panel(panel);
    if (found && found->header_valid) bounds = found->header;
    return found && found->header_valid;
}
void widescreen_hud_position_percent(HudPanel panel, float left, float top, float width, float height, float& x,
                                     float& y) noexcept {
    const auto* found = hud_panel(panel);
    hud_position_percent(found ? found->terms : HudPositionTerms{}, g_widescreen_layout.width,
                         g_widescreen_layout.height, left, top, width, height, x, y);
}
void widescreen_hud_preview_slots(HudPanel panel, std::vector<HudPreviewSlot>& slots) {
    const auto index = static_cast<std::size_t>(panel);
    if (index < g_hud_previews.size()) slots = g_hud_previews[index];
    else slots.clear();
}

// Core mode: the footprints the game thread read for the world command the
// host is preparing (scene_core::WorldScene carries them).
bool bridge_ground_cover_footprints(std::vector<ground_cover::FootprintSplat>& output,
    std::vector<FootprintTrailPoint>* trail_points) noexcept {
    return scene_ground_cover_footprints(output, trail_points);
}

// ---- serviced: game-side switches the host does not own ----
// The weather test and strength settings belong to the game process's
// weather reader; it applies them itself from the same options.
void bridge_set_weather_visual(int, int) noexcept {}
// Renderer::apply_config_settings sets these in both processes; the game
// process applies them to its hooks, the host has none.
void bridge_set_camera_pan_smoothing(bool) noexcept {}
const char* bridge_camera_pan_smoothing_unavailable_reason() noexcept {
    return g_camera_pan_unavailable;
}
void bridge_set_terrain_lod_enabled(bool) noexcept {}
// The host publishes it to the game process (Control::terrain_lod_hidden_cm).
void bridge_set_terrain_lod_hidden_distance(float) noexcept {}
bool bridge_set_world_map_previews(Renderer*, bool) noexcept { return true; }
void bridge_set_owned_sky(bool) noexcept {}
void bridge_set_fire_burn(bool) noexcept {}
void camp_inventory_set_wide(bool) noexcept {}

// ---- engine_bridge game half ----
const char* bridge_addon_notice() noexcept { return g_addon_notice; }
const char* bridge_save_id_clash_notice() noexcept { return g_save_id_clash_notice; }
const char* bridge_takeover_notice() noexcept { UNSERVICED(); return nullptr; }
// Game-side world caches: the game process releases its own at the world change.
void bridge_release_world_caches() noexcept {}
const BridgeProfileSnapshot* bridge_latest_profile() noexcept { UNSERVICED(); return nullptr; }
void bridge_set_profile_enabled(bool) { UNSERVICED(); }
bool bridge_outer_frame_timing_supported() noexcept { UNSERVICED(); return false; }
void bridge_set_outer_frame_timing_active(bool) noexcept { UNSERVICED(); }
bool bridge_take_outer_frame_timing(std::int64_t, OuterFrameTimingSnapshot&) noexcept { UNSERVICED(); return false; }
bool bridge_outer_frame_timing_matches(const OuterFrameTimingSnapshot&, const BridgeProfileSnapshot*) noexcept { UNSERVICED(); return false; }
void bridge_post_engine_surface_material_group_scan() noexcept { UNSERVICED(); }
bool bridge_progress_movie(ProgressMovie&) noexcept { UNSERVICED(); return false; }
void bridge_request_hovered_shadow_capture() noexcept { UNSERVICED(); }
SceneRendererTimingToken bridge_scene_renderer_timing_begin(SceneRendererTimingKind) noexcept { UNSERVICED(); return {}; }
void bridge_scene_renderer_timing_end(SceneRendererTimingToken&) noexcept { UNSERVICED(); }
// Clear forms (~DebugOverlay) are no-ops here: the host never set them.
void bridge_set_camp_input_overlay(DebugOverlay* overlay) noexcept { if (overlay) UNSERVICED(); }
void bridge_set_native_terrain_animation_owned(bool) noexcept { UNSERVICED(); }
void bridge_trace_input_focus(HWND, const char*, UINT, WPARAM, int) noexcept { UNSERVICED(); }
void bridge_update_combat_portraits() noexcept { UNSERVICED(); }
void bridge_verify_renderer_ownership_after_world() noexcept { UNSERVICED(); }
SemanticContext current_semantic_context() { UNSERVICED(); return {}; }
const char* figure_fallback_reason_name(FigureFallbackReason) noexcept { UNSERVICED(); return "unserviced"; }

// ---- widescreen ----
void widescreen_hud_asset_frames(std::vector<HudAssetFrame>&) { UNSERVICED(); }
bool widescreen_hud_hovered(HudPanel) noexcept { UNSERVICED(); return false; }

// ---- camp_inventory ----
int camp_inventory_blit(const RECT&, const RECT&, CampBlitPiece (&)[kCampBlitPieces]) noexcept { UNSERVICED(); return 0; }
void camp_inventory_cancel_drag() noexcept {} // ~DebugOverlay; the host has no camp drag
bool camp_inventory_clear(const RECT&, RECT&) noexcept { UNSERVICED(); return false; }
bool camp_inventory_input(HWND, UINT, WPARAM, LPARAM, bool) noexcept { UNSERVICED(); return false; }
const char* camp_inventory_notice() noexcept { UNSERVICED(); return nullptr; }
void camp_inventory_output(unsigned, unsigned, unsigned) noexcept { UNSERVICED(); }
// Core mode: the item card glow the game process advanced for the submission
// being run (camp::SubmissionScope sets it around it; s3-store).
bool camp_inventory_preview_specular_rgb(std::uint32_t& rgb) noexcept {
    if (!camp::preview_glow) return false;
    rgb = camp::preview_glow_rgb;
    return true;
}
void camp_inventory_retire_textures() noexcept { UNSERVICED(); }
void camp_inventory_shutdown_icons() noexcept { UNSERVICED(); }
bool camp_inventory_take_decoration(CampDecoration&) noexcept { UNSERVICED(); return false; }
CampScrollCostSnapshot camp_inventory_take_scroll_cost() noexcept { UNSERVICED(); return {}; }
bool camp_inventory_wheel(POINT, short, UINT) noexcept { UNSERVICED(); return false; }

// ---- cursor confinement and game focus (game window input) ----
bool cursor_confinement_option_enabled(const RendererConfig&) noexcept { UNSERVICED(); return false; }
bool cursor_confinement_release_message(UINT, WPARAM) noexcept { UNSERVICED(); return false; }
LPARAM game_native_mouse_message(UINT, LPARAM value, bool) noexcept { UNSERVICED(); return value; }
POINT game_output_to_native(HWND, POINT point) noexcept { UNSERVICED(); return point; }
void update_cursor_confinement(CursorConfinementState&, HWND, bool, bool) noexcept { UNSERVICED(); }
void release_cursor_confinement(CursorConfinementState&) noexcept { UNSERVICED(); }
bool game_focus_swallow_activation(HWND, UINT, WPARAM) noexcept { UNSERVICED(); return false; }
void set_background_mode(int) noexcept { UNSERVICED(); }

// ---- serviced: core-mode harness (S3) ----
// The game process runs the harness file and its game verbs; the host
// Renderer runs the renderer verbs from the step each present carries and
// acks the finished step through Control (x64_remote_protocol.h).
bool harness_enabled() noexcept { return remote::g_control && remote::g_control->harness_directory[0]; }
const std::string& harness_directory() noexcept {
    static std::string directory;
    if (directory.empty() && harness_enabled()) {
        char text[sizeof(remote::g_control->harness_directory) + 1]{};
        std::memcpy(text, remote::g_control->harness_directory, sizeof(remote::g_control->harness_directory));
        directory = text;
    }
    return directory;
}
void harness_complete_entry(unsigned long entry_id, bool ok, const std::string& detail) noexcept {
    auto* control = remote::g_control;
    if (!control) return;
    const long written = control->harness_acks_written;
    auto& slot = control->harness_acks[static_cast<std::uint32_t>(written) % x64remote::kHarnessAcks];
    slot.entry_id = static_cast<std::uint32_t>(entry_id);
    slot.ok = ok ? 1u : 0u;
    strncpy_s(slot.detail, detail.c_str(), _TRUNCATE);
    MemoryBarrier();
    InterlockedIncrement(&control->harness_acks_written);
}
// The host steps only entries a present carried (they always have an id).
void harness_complete(bool ok, const std::string& detail) noexcept {
    remote::host_log("core: harness step finished without an entry id (ok=%d %s)", ok ? 1 : 0, detail.c_str());
}
bool harness_timed_out(std::uint64_t start_ms, std::uint64_t now_ms, std::uint32_t seconds) noexcept {
    return now_ms >= start_ms && now_ms - start_ms >= std::uint64_t{seconds} * 1000u;
}

// ---- test harness (game-side writers) ----
unsigned harness_camera_path_steps() noexcept { UNSERVICED(); return 0; }
bool harness_on_travel_map() noexcept { UNSERVICED(); return false; }
const HarnessCommand* harness_present_step() noexcept { UNSERVICED(); return nullptr; }
std::string harness_banner_text() { UNSERVICED(); return {}; }
void request_debug_lightning() noexcept { UNSERVICED(); }

// ---- res mapping and res cache release (game archive hooks) ----
ResCacheReleaseSnapshot res_cache_release_snapshot() noexcept { UNSERVICED(); return {}; }
ResMappingSnapshot res_mapping_snapshot() noexcept { UNSERVICED(); return {}; }
bool res_mapping_view_containing(const void*, std::uint64_t, const void*&, std::wstring&) { UNSERVICED(); return false; }
bool res_mapping_view_provenance(const void*, std::wstring&) { UNSERVICED(); return false; }

// ---- x86 neighbour client (the host runs the stream itself) ----
// Core mode: the host Renderer's neighbour stream is this process's own (the
// game process starts it with its inputs, scene_core::NeighbourBegin), as in
// standard mode. The renderer's own begin (it has the game's mounts) restarts
// the same map's stream after a world change stopped it (a reload of the same
// map: no new loader generation, so the game process sends no new begin),
// with the layout file of the game's last begin.
namespace scene_core { std::wstring core_neighbour_layout_file(); } // core_world.cpp
void neighbour_client_begin(const std::string& mpr, std::uint64_t epoch, const ResourceStoreConfig& mounts) noexcept {
    NeighbourStreamSource source;
    try { source.layout_file = scene_core::core_neighbour_layout_file(); } catch (...) {}
    source.active_terrain = [epoch]() -> std::shared_ptr<const TerrainCpuAsset> {
        const auto published = retained_static_terrain_source_snapshot();
        return published.map && published.terrain && published.map->generation == epoch ? published.terrain : nullptr;
    };
    neighbour_maps_begin(mpr, epoch, mounts, std::move(source));
}
std::string neighbour_client_error(std::uint64_t epoch) { return neighbour_maps_error(epoch); }
bool neighbour_client_remaining(std::uint64_t epoch, std::size_t& remaining) noexcept { return neighbour_maps_remaining(epoch, remaining); }
bool neighbour_client_settled(std::uint64_t epoch) noexcept { return neighbour_maps_settled(epoch); }
void neighbour_client_stop() noexcept { neighbour_maps_stop(); }
void neighbour_client_stop_epoch(std::uint64_t epoch) noexcept { neighbour_maps_stop_epoch(epoch); }
void neighbour_client_world_changed(std::uint64_t epoch) noexcept { neighbour_maps_world_changed(epoch); }
// The game process restarts the stream (scene_core::NeighbourBegin restart);
// nothing in this process runs the game's main load.
void neighbour_client_restart(const std::string&, std::uint64_t, const ResourceStoreConfig&) noexcept {}
std::unique_ptr<NeighbourPiece> neighbour_client_take(std::uint64_t epoch) noexcept { return neighbour_maps_take(epoch); }
void neighbour_client_uploaded(std::uint64_t epoch) noexcept { neighbour_maps_uploaded(epoch); }

// ---- the scene half's calls into the engine_bridge game half ----
// owned_world_*.cpp link here (S2c). Serviced: bridge events go to host.log.
// The others have no game behind them in the host: each answers what the
// x86 bridge answers with nothing captured or installed.
void append_bridge_event(const char* event, const char* detail, bool, const char* stage,
                         const char* edge, unsigned) noexcept {
    if (stage) remote::host_log("startup %s %s: %s", stage, edge ? edge : "?", detail ? detail : "");
    else remote::host_log("event %s: %s", event ? event : "?", detail ? detail : "");
}
// The startup trace (EI_RENDERER_STARTUP_TRACE) is the game process's; off here.
bool startup_begin(StartupStage) noexcept { return false; }
void startup_end(StartupStage, bool, const char*) noexcept {}
bool startup_failure(StartupStage, const char*) noexcept { return false; }
// The bridge profiler samples the game's frame (bridge_latest_profile above).
bool bridge_profile_enabled() { UNSERVICED(); return false; }
// Frame accounting only: the scene partition timing it adds to is the game
// frame's (bridge profiler).
CityRetainedOwnerGuard::CityRetainedOwnerGuard(CityRetainedOwner owner, std::int64_t) noexcept
    : index(static_cast<std::size_t>(owner)) {
    accounted = frame_acct::push(static_cast<frame_acct::Part>(frame_acct::ret_receiver_fitting + index));
}
void CityRetainedOwnerGuard::finish(std::int64_t) noexcept {
    if (accounted) { accounted = false; frame_acct::pop(); }
    active = false;
}
// The scene half takes fog from the transported table (g_scene_fog_table);
// this is the game's fog function, reached only without one.
bool retained_world_fog(void*, const std::array<float, 3>&, BYTE&) noexcept { UNSERVICED(); return false; }
// The hovered object is the game's highlight state; not transported.
VisualResourceIncarnation hovered_shadow_observation_target() noexcept { UNSERVICED(); return {}; }
// The host installs no game appearance hooks.
bool g_visual_publication_active = false;
// The installed scene command's sampled world light; the game's renderer otherwise.
FigureFallbackReason publish_native_world_lighting(void*) noexcept {
    if (g_scene_frame_values_installed)
        return g_native_world_lighting_frame.sampled ? g_native_world_lighting_frame.result
                                                     : FigureFallbackReason::unavailable;
    UNSERVICED();
    return FigureFallbackReason::unavailable;
}
// The installed scene command's terrain atlases; the game's bind otherwise.
bool bind_owned_terrain_texture(void*, std::size_t index, void* wrapper) {
    if (g_scene_terrain_textures) {
        if (!wrapper || !g_scene_bind_texture || !g_scene_sinks) return false;
        std::shared_ptr<SurfaceImage> texture;
        if (index < g_scene_terrain_textures->size()) texture = (*g_scene_terrain_textures)[index];
        g_scene_bind_texture(g_scene_sinks, texture);
        return true;
    }
    UNSERVICED();
    return false;
}

} // namespace owned

// ---- the game process's link (x64_remote_link.h): in the host the Renderer is on the real device ----
namespace x64remote {
// The host Renderer is never the game process's core-mode client.
bool core_wanted() noexcept { return false; }
bool core_active() noexcept { return false; }
void signal_clean_exit() noexcept {}
const char* remote_notice() noexcept { UNSERVICED(); return nullptr; }
// The host is running: nothing blocks the option it serves.
const char* host_unavailable_reason() noexcept { return nullptr; }
// The host's overlay reads its own process (debug_overlay.cpp core branch).
std::uint64_t host_private_bytes() noexcept { return 0; }
bool host_presented() noexcept { return remote::g_core_presented.load(std::memory_order_acquire); }
// Core mode: DLSS on the host device (remote_host.cpp's NGX instance).
bool dlss_caps(DlssCaps& out) noexcept {
    out = {};
    if (!remote::g_control || !remote::g_dlss) { strncpy_s(out.reason, "the host's DLSS is not initialised", _TRUNCATE); return false; }
    out.initializing = !remote::g_dlss->poll_initialize(remote::g_control->caps);
    const auto& caps = remote::g_control->caps;
    out.available = caps.dlss_available != 0;
    std::memcpy(out.reason, caps.dlss_reason, sizeof(out.reason));
    out.reason[sizeof(out.reason) - 1] = 0;
    return out.available;
}
static DlssEvaluateRecord dlss_record(const DlssEvaluate& e) noexcept {
    DlssEvaluateRecord record{};
    record.jitter_x = e.jitter_x; record.jitter_y = e.jitter_y;
    record.mv_scale_x = e.mv_scale_x; record.mv_scale_y = e.mv_scale_y;
    record.render_w = e.render_w; record.render_h = e.render_h; record.out_w = e.out_w; record.out_h = e.out_h;
    record.mode = e.mode; record.sharpness = e.sharpness;
    record.flags = (e.reset ? dlss_reset : 0u) | (e.hdr ? dlss_hdr : 0u) | (e.depth_inverted ? dlss_depth_inverted : 0u) |
                   (e.bias_mask ? dlss_bias_mask : 0u) | (e.ray_reconstruction ? dlss_ray_reconstruction : 0u) |
                   (e.ray_reconstruction && e.specular_hit_distance ? dlss_specular_hit_distance : 0u);
    std::memcpy(record.world_to_view, e.world_to_view, sizeof(record.world_to_view));
    std::memcpy(record.view_to_clip, e.view_to_clip, sizeof(record.view_to_clip));
    return record;
}
HRESULT dlss_evaluate_d3d12(ID3D12GraphicsCommandList* list, ID3D12Resource* const* resources, const DlssEvaluate& e) noexcept {
    if (!remote::g_dlss || !list) return E_NOTIMPL;
    char error[160]{};
    if (!remote::g_dlss->evaluate_d3d12(list, dlss_record(e), resources, error, sizeof(error))) {
        remote::host_log("core: DLSS evaluation failed: %s", error);
        return E_FAIL;
    }
    return S_OK;
}
HRESULT dlss_evaluate(ID3D11DeviceContext* context, const DlssEvaluate& e) noexcept {
    if (!remote::g_dlss || !context) return E_NOTIMPL;
    const DlssEvaluateRecord record = dlss_record(e);
    char error[160]{};
    if (!remote::g_dlss->evaluate(context, record, e.color, e.depth, e.motion, e.output, e.exposure, error, sizeof(error))) {
        remote::host_log("core: DLSS evaluation failed: %s", error);
        return E_FAIL;
    }
    return S_OK;
}
bool dlss_ray_reconstruction_caps(char* reason, std::size_t reason_bytes) noexcept {
    if (!remote::g_dlss) { strncpy_s(reason, reason_bytes, "the host's DLSS is not initialised", _TRUNCATE); return false; }
    return remote::g_dlss->ray_reconstruction_caps(reason, reason_bytes);
}
void dlss_release() noexcept { if (remote::g_dlss) remote::g_dlss->release(); }
bool dlssg_caps(DlssgCaps& out) noexcept {
    out = {};
    if (!remote::g_dlss) { strncpy_s(out.reason, "the host's DLSS is not initialised", _TRUNCATE); return false; }
    return remote::g_dlss->frame_generation_caps(out);
}
HRESULT dlssg_evaluate_d3d12(ID3D12GraphicsCommandList* list, ID3D12Resource* const* resources, const DlssgEvaluate& e) noexcept {
    if (!remote::g_dlss || !list) return E_NOTIMPL;
    char error[200]{};
    if (!remote::g_dlss->evaluate_frame_generation_d3d12(list, e, resources, error, sizeof(error))) {
        remote::host_log("core: DLSS Frame Generation failed: %s", error);
        return E_FAIL;
    }
    return S_OK;
}
void dlssg_release() noexcept { if (remote::g_dlss) remote::g_dlss->release_frame_generation(); }
std::uint64_t dlssg_vram_estimate(UINT width, UINT height, UINT render_w, UINT render_h) noexcept {
    return remote::g_dlss ? remote::g_dlss->frame_generation_vram(width, height, render_w, render_h) : 0;
}
bool dlss_render_size(UINT out_w, UINT out_h, int mode, UINT& render_w, UINT& render_h, bool ray_reconstruction,
                      DlssRenderBounds* bounds) noexcept {
    unsigned w = 0, h = 0;
    if (!remote::g_dlss || !remote::g_dlss->optimal(out_w, out_h, mode, w, h, ray_reconstruction, bounds)) return false;
    render_w = w; render_h = h;
    return true;
}
} // namespace x64remote
