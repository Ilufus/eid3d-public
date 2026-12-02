// x64 host, core mode (S3): the bridge's queued world commands run on the
// host Renderer through the scene half (owned_world_*.cpp), as the game
// process's scene thread runs them. Replay thread only.
#include "renderer.h"
#include "owned_resource_runtime.h"
#include "owned_asset_codec.h"
#include "owned_resource_store.h"
#include "retained_static_scene.h"
#include "scene_core_world.h"
#include "scene_sinks.h"
#include "neighbour_maps.h"
#include "neighbour_remote.h"

#include <cstdio>
#include <mutex>
#include <memory>
#include <unordered_map>

namespace owned {
namespace scene_core {
namespace {

// The hand-off the scene half installs its sinks through: SceneSinks over the
// command's device-state copy on the host Renderer.
BridgeSceneHandoff host_handoff() noexcept {
    BridgeSceneHandoff handoff{};
    handoff.install_sinks = &SceneSinks::install;
    handoff.bind_texture = &SceneSinks::bind;
    handoff.set_wound = &SceneSinks::setWound;
    handoff.adopt_sinks = &SceneSinks::adopt;
    return handoff;
}

std::shared_ptr<SceneSinks> host_sinks(Renderer& renderer, SceneSinkState& state) {
    auto sinks = std::make_shared<SceneSinks>();
    sinks->renderer = &renderer;
    sinks->state = state.state;
    sinks->frame = state.frame;
    sinks->frame_valid = state.frame_valid;
    sinks->bound = std::move(state.bound);
    sinks->camp_state = state.camp_state;
    return sinks;
}

// The world frame the last WorldScene prepared (its game-side sequence).
std::uint64_t g_world_sequence = 0;

} // namespace

RetainedTerrainSourceSnapshot core_terrain_source(std::uint64_t generation, std::uint64_t revision, bool present) {
    if (!present) return {};
    auto source = retained_visual_scene().terrain_source_snapshot();
    if (source.terrain && source.source_generation == generation && source.source_revision == revision) return source;
    static std::uint64_t misses = 0;
    if (++misses <= 8 || !(misses & (misses - 1))) {
        char detail[192];
        std::snprintf(detail, sizeof(detail),
                      "game generation=%llu revision=%llu host generation=%llu revision=%llu present=%d misses=%llu "
                      "(that frame's terrain is omitted)",
                      static_cast<unsigned long long>(generation), static_cast<unsigned long long>(revision),
                      static_cast<unsigned long long>(source.source_generation),
                      static_cast<unsigned long long>(source.source_revision), source.terrain ? 1 : 0,
                      static_cast<unsigned long long>(misses));
        bridge_report_event("core_terrain_source_mismatch", detail);
    }
    return {};
}

// The game's per-entity fog values in the host frame's order (matched by
// entity: resource id and serial). An entity the game process did not have
// keeps -1 (omitted, as a missing fog value is in standard mode). The first
// mismatch of order or membership is logged once with its counts.
std::vector<std::int16_t> remap_fog(const RetainedVisualFrame& frame, std::vector<std::int16_t> fog,
                                    const std::vector<std::int32_t>& ids, const std::vector<std::uint64_t>& serials) {
    const auto& entities = frame.entities;
    if (ids.size() != fog.size() || serials.size() != fog.size()) return std::vector<std::int16_t>(entities.size(), -1);
    bool same = entities.size() == ids.size();
    for (std::size_t i = 0; same && i < entities.size(); ++i)
        same = entities[i].resource.signed_id == ids[i] && entities[i].resource.serial == serials[i];
    if (same) return fog;
    std::unordered_map<std::uint64_t, std::int16_t> by_entity;
    by_entity.reserve(ids.size());
    for (std::size_t i = 0; i < ids.size(); ++i)
        by_entity[(std::uint64_t(std::uint32_t(ids[i])) << 32) ^ serials[i]] = fog[i];
    std::vector<std::int16_t> mapped(entities.size(), -1);
    std::size_t missing = 0;
    for (std::size_t i = 0; i < entities.size(); ++i) {
        const auto found = by_entity.find((std::uint64_t(std::uint32_t(entities[i].resource.signed_id)) << 32) ^ entities[i].resource.serial);
        if (found != by_entity.end()) mapped[i] = found->second; else ++missing;
    }
    static bool logged = false;
    if (!logged) {
        logged = true;
        char detail[192];
        std::snprintf(detail, sizeof(detail), "game entities=%zu host entities=%zu host entities without a game value=%zu (matched by entity)",
                      ids.size(), entities.size(), missing);
        bridge_report_event("core_fog_order_differs", detail);
    }
    return mapped;
}

// The host's own resource store over the game's mounts (ResourceMounts),
// reopened when the mounts change; null until the mounts arrived.
std::shared_ptr<ResourceStore> core_resource_store() noexcept {
    try {
        ResourceStoreConfig mounts;
        if (!owned_resource_runtime_mounts(mounts)) return nullptr;
        static std::mutex lock;
        static ResourceStoreConfig opened;
        static std::shared_ptr<ResourceStore> store;
        std::lock_guard<std::mutex> guard(lock);
        if (!store || opened.archives != mounts.archives || opened.loose_roots != mounts.loose_roots ||
            opened.archive_kinds != mounts.archive_kinds) {
            auto fresh = std::make_shared<ResourceStore>();
            ResourceFailure failure;
            if (!fresh->open(mounts, failure)) return nullptr;
            store = std::move(fresh);
            opened = mounts;
        }
        return store;
    } catch (...) { return nullptr; }
}

// Core mode: a terrain asset's texture pages cross as their count only (the
// x86 loader's pages hold its store). Without them every page kept one level
// and its terrain material (cliff side projection, contact and tile blend)
// stayed off: stretched cliff faces, hard contact edges and
// contact_blend_atlas_incompatible for mixed 1024/2048 pages (user, 112b237d).
// The host reads the same shipped chains from its own store over the game's
// mounts (ResourceMounts), as the loader does.
void resolve_core_terrain_pages(TerrainCpuAsset& terrain) noexcept {
    try {
        const auto store = core_resource_store();
        if (!store) {
            static bool logged = false;
            if (!logged) { logged = true; bridge_report_event("core_terrain_pages", "the game's mounts had not arrived or the host could not open its resource store; this map's terrain pages keep one level"); }
            return;
        }
        std::size_t resolved = 0;
        for (std::size_t page = 0; page < terrain.pages.size() && page < terrain.texture_resources.size(); ++page) {
            auto& output = terrain.pages[page];
            output.store = store;
            // A one-level page gets the pool layout's chain, as the x86 loader
            // gives it (Dejavu zone11's one-level 2048 page drew purple).
            output.normalise_to_pool = true;
            ResourceFailure failure;
            if (!store->locate(terrain.texture_resources[page] + ".mmp", output.location, failure) ||
                !output.ensure_upload_bytes(failure, true)) {
                output = {};
                continue;
            }
            ++resolved;
        }
        char text[192];
        std::snprintf(text, sizeof(text), "%s: %zu of %zu pages with a shipped mip chain", terrain.map_header_resource.c_str(), resolved,
                      terrain.pages.size());
        bridge_report_event("core_terrain_pages", text);
    } catch (...) {
    }
}

void WorldBegin::run(Renderer&) {
    begin_owned_terrain_world_frame();
    reset_owned_visual_world_frame();
    g_owned_visual_world_frame.diagnostic.profile_frame = profile_frame;
}

void WorldEnd::run(Renderer&) {
    end_owned_terrain_world_frame();
    reset_owned_visual_world_frame();
}

// The retained values the game evaluated at the seam come from the host's
// replica at the same time (the barrier made it the game's scene).
void WorldScene::run(Renderer& renderer) {
    OwnedSceneCommand command;
    command.world_to_clip = world_to_clip;
    command.camera_anchor_z = camera_anchor_z;
    command.inputs.pass = pass;
    command.inputs.time = time;
    command.inputs.flags = flags;
    command.inputs.draw_undetected = draw_undetected;
    command.inputs.shadow_source_revision = shadow_source_revision;
    command.inputs.values = retained_visual_scene().visual_frame_value(time, false);
    command.terrain = std::move(terrain);
    command.lighting = lighting;
    command.fog = remap_fog(*command.inputs.values, std::move(fog), fog_ids, fog_serials);
    command.fog_revision = fog_revision;
    command.terrain_textures = std::move(terrain_textures);
    command.terrain_shadow_textures = std::move(terrain_shadow_textures);
    command.footprints = std::move(footprints);
    command.sinks = host_sinks(renderer, sinks);
    command.handoff = host_handoff();
    g_world_sequence = world_sequence;
    run_owned_visual_scene(command);
}

void Preview::run(Renderer& renderer) {
    // The prepared resources of each preview view, kept while it shows the
    // same incarnation (as the game process keeps them per view).
    struct ViewCache { VisualResourceIncarnation resource{}; std::shared_ptr<VisualPreparedResources> prepared; };
    static std::unordered_map<std::uint64_t, ViewCache> views;
    // A party portrait is interface: the world is finished when the HUD
    // draws it. On D3D12 the composite otherwise waited for the depth clear,
    // and a portrait panel drawn before it went into the world flush with the
    // world's fog and atmosphere (the black head and HP/MP bars, proven with
    // pixel diagnostics). Composite first, as interface particles do.
    if (view == 2) (void)renderer.composite_world();
    OwnedPreviewCommand command;
    std::uint64_t revision = 0;
    auto& scene = retained_visual_scene();
    if (!scene.visual_preview_source(resource, command.sample, revision) ||
        !scene.visual_preview_selection(resource, view, command.sample.selection)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            bridge_report_event("core_preview_unresolved", "the host replica has no source or selection for a preview (omitted)");
        }
        return;
    }
    command.sample.lifecycle = lifecycle;
    command.sample.values.unit = true;
    command.sample.pose.phase = phase;
    if (bare_head) {
        // Owned portrait, helmet option off: the same bare assembly the game process builds.
        struct Bare {
            std::shared_ptr<const VisualAssemblyAsset> source, value;
            std::int32_t hair = -1;
        };
        static std::unordered_map<std::uint64_t, Bare> bares;
        auto& bare = bares[std::uint64_t(std::uint32_t(resource.signed_id))];
        if (bare.source != command.sample.assembly || bare.hair != portrait_hair) {
            bare.source = command.sample.assembly; bare.value.reset();
            bare.hair = portrait_hair;
            const char* reason = "bare_head_model";
            // The .mod is resolved only for a bare figure not read before
            // (build_owned_portrait_bare_assembly keeps them by model and name).
            const auto store = core_resource_store();
            if (store && command.sample.assembly->skeleton) {
                const std::string name = command.sample.assembly->skeleton->visual_reference + ".mod";
                bare.value = build_owned_portrait_bare_assembly(*command.sample.assembly,
                    [&store, &name](ResourceBlob& model) { ResourceFailure failure; return store->resolve(name, model, failure); },
                    [&store](const std::string& texture, ResourceBlob& blob) { ResourceFailure failure; return store->resolve(texture, blob, failure); },
                    portrait_hair, reason);
            }
            if (!bare.value) bridge_report_event("core_portrait_bare_head_omitted", reason);
        }
        if (!bare.value) return;   // omitted (logged), never the helmeted head instead
        command.sample.assembly = bare.value;
    }
    auto& cache = views[(std::uint64_t(std::uint32_t(resource.signed_id)) << 8) | (view & 0xffu)];
    if (!cache.prepared || cache.resource.signed_id != resource.signed_id || cache.resource.serial != resource.serial) {
        cache.prepared = std::make_shared<VisualPreparedResources>();
        cache.resource = resource;
    }
    command.sample.prepared = cache.prepared;
    command.texture_time = texture_time;
    command.fog = fog;
    command.base_world = base_world;
    command.world_to_clip = world_to_clip;
    command.presentation_serial = presentation_serial;
    command.parts = std::move(parts);
    for (auto& set : sets) command.sets.push_back(host_sinks(renderer, set));
    command.handoff = host_handoff();
    command.portrait = view == 2;   // engine_bridge.cpp kPortraitPreviewView
    command.portrait_lighting = portrait_lighting;
    // Owned portrait expression: the same pictures from the host's store.
    // Every expression of a face is built off this thread when the face is
    // first shown (face_neutral arrives with the neutral face too).
    const auto pictures = [](const std::string& neutral_name, const std::string& expression_name,
                             std::shared_ptr<const TextureCpuAsset>& neutral,
                             std::shared_ptr<const TextureCpuAsset>& expression) {
        const auto store = core_resource_store();
        if (!store) return false;
        for (const char* suffix : {".x4.mmp", ".x2.mmp", ".mmp"}) {
            ResourceBlob a, b; ResourceFailure failure;
            if (!store->resolve(neutral_name + suffix, a, failure) || !store->resolve(expression_name + suffix, b, failure))
                continue;
            neutral = retained_visual_texture_asset(a, failure);
            expression = retained_visual_texture_asset(b, failure);
            return neutral && expression;
        }
        return false;
    };
    if (!face_neutral.empty()) {
        static std::unordered_map<std::uint64_t, std::string> prefetched;
        auto& seen = prefetched[std::uint64_t(std::uint32_t(resource.signed_id))];
        if (seen != face_neutral) { seen = face_neutral; prefetch_owned_portrait_overlays(face_neutral, pictures); }
    }
    if (!face_expression.empty()) {
        struct Overlay { std::string key; std::shared_ptr<OwnedPortraitOverlay> value; };
        static std::unordered_map<std::uint64_t, Overlay> overlays;
        auto& overlay = overlays[std::uint64_t(std::uint32_t(resource.signed_id))];
        const std::string key = face_neutral + '|' + face_expression;
        if (overlay.key != key) {
            overlay.key = key;
            std::int32_t index = 0;
            for (std::int32_t e = 1; e <= 3; ++e)
                if (owned_portrait_expression_name(face_neutral, e) == face_expression) index = e;
            const char* reason = "face_picture_missing";
            overlay.value = index ? owned_portrait_overlay(face_neutral, index, pictures, reason) : nullptr;
            if (!index) reason = "expression_name";
            if (!overlay.value) bridge_report_event("core_portrait_expression_omitted", reason);
        }
        if (!overlay.value) return;   // the portrait is omitted (logged), never drawn without its expression
        command.portrait_overlay = overlay.value;
    }
    // The portrait's depth stays inside its frame (run_owned_preview_command).
    command.portrait_clip = portrait_clip;
    run_owned_preview_command(command);
}

void WoundLayer::run(Renderer& renderer) {
    const auto handoff = host_handoff();
    const auto layer_sinks = host_sinks(renderer, sinks);
    bool same_world = world_sequence == g_world_sequence && g_owned_visual_world_frame.values;
    // Each request names its sample by the game process's frame order: find
    // the same entity in the host's frame.
    if (same_world) {
        const auto& entities = g_owned_visual_world_frame.values->entities;
        for (std::size_t i = 0; i < requests.size(); ++i) {
            const std::int32_t id = i < sample_ids.size() ? sample_ids[i] : 0;
            const std::uint64_t serial = i < sample_serials.size() ? sample_serials[i] : 0;
            std::size_t found = entities.size();
            if (requests[i].sample < entities.size() && entities[requests[i].sample].resource.signed_id == id &&
                entities[requests[i].sample].resource.serial == serial) found = requests[i].sample;
            else for (std::size_t e = 0; e < entities.size(); ++e)
                if (entities[e].resource.signed_id == id && entities[e].resource.serial == serial) { found = e; break; }
            if (found == entities.size()) { same_world = false; break; }
            requests[i].sample = found;
        }
    }
    run_owned_wound_layer(requests, wounds, layer_sinks.get(), handoff, same_world);
}

void TransparentTerrain::run(Renderer& host) {
    const auto handoff = host_handoff();
    const auto queued_sinks = host_sinks(host, sinks);
    install_owned_scene_inputs(queued_sinks.get(), handoff, &textures, nullptr, nullptr, 0);
    g_owned_terrain_frame = std::move(terrain);
    g_native_world_lighting_frame = lighting;
    if (!submit_source_owned_terrain_commands(renderer, g_owned_terrain_frame.front_end.transparent_commands, nullptr)) {
        g_owned_terrain_frame.front_end.failed_after_claim = true;
        report_owned_terrain_omission(OwnedTerrainRangeAction::omit_invalid);
    }
    clear_owned_scene_inputs(handoff);
}

namespace {
// The layout file of the game process's last neighbour begin: the host
// Renderer restarts the same map's stream itself after a world change
// (release_world_state stops it; neighbour_client_begin in host_bridge.cpp).
std::wstring g_neighbour_layout_file;
} // namespace
std::wstring core_neighbour_layout_file() {
    return g_neighbour_layout_file;
}

void NeighbourBegin::run(Renderer& renderer) {
    NeighbourRemoteBegin begin;
    if (!decode_neighbour_begin(inputs.data(), inputs.size(), begin)) {
        bridge_report_event("core_neighbour_begin_failed", "the game's neighbour inputs did not decode (no neighbour maps)");
        return;
    }
    // This host's renderer owns the water settings; the game process's copy
    // (begin.no_sea_maps) did not carry it (lake4-calm-d12 still built the
    // lake map zone19 as sea).
    neighbour_maps_set_no_sea_maps(renderer.liquid_surf_field_no_sea_maps());
    NeighbourStreamSource source;
    source.layout_file = begin.layout_file;
    try { g_neighbour_layout_file = begin.layout_file; } catch (...) {}
    const std::uint64_t map_epoch = epoch;
    source.active_terrain = [map_epoch]() -> std::shared_ptr<const TerrainCpuAsset> {
        const auto published = retained_static_terrain_source_snapshot();
        return published.map && published.terrain && published.map->generation == map_epoch ? published.terrain : nullptr;
    };
    if (restart) neighbour_maps_restart(begin.mpr, epoch, begin.mounts, std::move(source));
    else neighbour_maps_begin(begin.mpr, epoch, begin.mounts, std::move(source));
}

void NeighbourStop::run(Renderer&) {
    if (epoch) neighbour_maps_stop_epoch(epoch); else neighbour_maps_stop();
}

} // namespace scene_core
} // namespace owned
