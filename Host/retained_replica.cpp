// The host's retained-scene replica (retained_replica.h).
#include "retained_replica.h"

#include "../Source/owned_asset_codec.h"
#include "../Source/retained_publication.h"
#include "../Source/retained_static_scene.h"

#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace remote {

void host_log(const char* format, ...);

using owned::codec::io;
using owned::RetainedOp;

struct RetainedReplica::State {
    // Replay thread only.
    std::vector<std::uint8_t> pending;
    // Shared with the replica thread.
    std::mutex lock;
    std::condition_variable wake;
    std::deque<std::vector<std::uint8_t>> messages;
    bool stop = false;
    // Core mode's barrier: messages handed to the replica thread and the ones
    // it finished (lock); idle is signalled when it has caught up.
    std::uint64_t enqueued = 0, finished = 0;
    std::condition_variable idle;
    // Replica thread only. Call-stream mode applies into its own scene; core
    // mode into the host's retained_visual_scene(), which its Renderer draws.
    owned::RetainedStaticScene own_scene;
    owned::RetainedStaticScene& scene;
    explicit State(owned::RetainedStaticScene* target) : scene(target ? *target : own_scene) {}
    owned::codec::AssetDecoder assets;
    std::set<std::string> literals; // stable storage for the scene's predicate pointers
    std::string failure;            // first stream failure; the replica stops applying
    std::uint64_t messages_applied = 0, refusals = 0;
    std::thread worker;

    const char* text(owned::RetainedDeltaIn& d) {
        bool present = false;
        io(d.in, present);
        if (!present) return nullptr;
        std::string value;
        io(d.in, value);
        return literals.insert(std::move(value)).first->c_str();
    }
    void refused(const char* what) {
        if (refusals++ < 8) host_log("retained replica: %s was refused here but succeeded in the game process", what);
    }
    void apply(const std::vector<std::uint8_t>& message);
    bool apply_delta(RetainedOp op, owned::RetainedDeltaIn& d);
    void run();
};

namespace {

owned::VisualResourceIncarnation resource(owned::RetainedDeltaIn& d) {
    owned::VisualResourceIncarnation value{};
    io(d.in, value.signed_id); io(d.in, value.serial);
    return value;
}

} // namespace

bool RetainedReplica::State::apply_delta(RetainedOp op, owned::RetainedDeltaIn& d) {
    using namespace owned;
    auto& in = d.in;
    switch (op) {
    case RetainedOp::begin_source: {
        MobSourceRole role{}; io(in, role);
        const char* name = text(d); const char* mob = text(d);
        if (in.done()) scene.begin_source(role, name, mob);
        break;
    }
    case RetainedOp::record_parser_source: {
        std::uint64_t transaction = 0; io(in, transaction);
        const char* name = text(d);
        if (in.done()) scene.record_parser_source(transaction, name);
        break;
    }
    case RetainedOp::record_admission: {
        std::uint64_t transaction = 0; std::uint32_t nid = 0, family = 0; std::int32_t id = 0;
        io(in, transaction); io(in, nid); io(in, family); io(in, id);
        if (in.done()) scene.record_admission(transaction, nid, family, id);
        break;
    }
    case RetainedOp::finish_source: {
        std::uint64_t transaction = 0; bool success = false, parser = false;
        io(in, transaction); io(in, success); io(in, parser);
        std::string name;
        if (in.done()) scene.finish_source(transaction, success, parser, name);
        break;
    }
    case RetainedOp::abandon_source: {
        std::uint64_t transaction = 0; io(in, transaction);
        if (in.done()) scene.abandon_source(transaction);
        break;
    }
    case RetainedOp::publish_source: {
        std::uint64_t transaction = 0; io(in, transaction);
        std::shared_ptr<const OwnedMapSnapshot> snapshot; d.ref(snapshot);
        if (in.done() && !scene.publish_source(transaction, snapshot)) refused("publish_source");
        break;
    }
    case RetainedOp::lifecycle_added: {
        LifecycleIdentity identity{}; io(in, identity);
        if (in.done()) scene.lifecycle_added(identity);
        break;
    }
    case RetainedOp::lifecycle_removed: {
        std::int32_t id = 0; io(in, id);
        if (in.done()) scene.lifecycle_removed(id);
        break;
    }
    case RetainedOp::positive_lifecycle_reset: {
        std::uint64_t epoch = 0; io(in, epoch);
        if (in.done()) scene.positive_lifecycle_reset(epoch);
        break;
    }
    case RetainedOp::reset: if (in.done()) scene.reset(); break;
    case RetainedOp::visual_detach: {
        std::int32_t id = 0; io(in, id);
        if (in.done() && !scene.visual_detach(id)) refused("visual_detach");
        break;
    }
    case RetainedOp::visual_retire_detached: {
        std::int32_t id = 0; io(in, id);
        if (in.done()) scene.visual_retire_detached(id);
        break;
    }
    case RetainedOp::retainer_cleared:
        // The replica never sets a retainer: its (null) context matches.
        if (in.done()) scene.visual_clear_surface_texture_retainer(nullptr);
        break;
    case RetainedOp::visual_seed: {
        std::int32_t id = 0; io(in, id);
        std::shared_ptr<const VisualAssemblyAsset> assembly; d.ref(assembly);
        VisualObjectPose pose; delta_io(d, pose);
        if (in.done()) scene.visual_seed(id, std::move(assembly), pose);
        break;
    }
    case RetainedOp::visual_reconcile_seeds: {
        std::vector<std::int32_t> eligible; bool authoritative = false;
        io(in, eligible); io(in, authoritative);
        std::vector<std::int32_t> missing;
        if (in.done()) scene.visual_reconcile_seeds(eligible, authoritative, missing);
        break;
    }
    case RetainedOp::visual_begin_resource: {
        std::int32_t id = 0; io(in, id);
        if (in.done()) scene.visual_begin_resource(id);
        break;
    }
    case RetainedOp::visual_finish_resource: {
        const auto r = resource(d); bool success = false; io(in, success);
        if (in.done()) scene.visual_finish_resource(r, success);
        break;
    }
    case RetainedOp::visual_destroy_resource: {
        std::int32_t id = 0; io(in, id);
        if (in.done()) scene.visual_destroy_resource(id);
        break;
    }
    case RetainedOp::visual_declare_mesh: {
        const auto r = resource(d); bool present = false; io(in, present);
        if (in.done()) scene.visual_declare_mesh(r, present);
        break;
    }
    case RetainedOp::visual_bind_database: {
        const auto r = resource(d); std::uint64_t generation = 0; io(in, generation);
        std::shared_ptr<const AnimationDatabaseAsset> database; d.ref(database);
        if (in.done()) scene.visual_bind_database(r, generation, std::move(database));
        break;
    }
    case RetainedOp::visual_publish_assembly: {
        const auto r = resource(d);
        std::shared_ptr<const VisualAssemblyAsset> assembly; d.ref(assembly);
        bool weapons = false; io(in, weapons);
        if (in.done()) scene.visual_publish_assembly(r, std::move(assembly), weapons);
        break;
    }
    case RetainedOp::visual_publish_proportions: {
        const auto r = resource(d);
        std::array<float,3> shape{}, center_shift{}, scale{};
        io(in, shape); io(in, center_shift); io(in, scale);
        if (in.done()) scene.visual_publish_proportions(r, shape, center_shift, scale);
        break;
    }
    case RetainedOp::visual_publish_materials: {
        const auto r = resource(d); std::uint32_t count = 0; io(in, count);
        std::vector<std::shared_ptr<const MaterialCpuAsset>> materials;
        for (std::uint32_t n = 0; n < count && n < 4096u; ++n) {
            std::shared_ptr<const MaterialCpuAsset> material; d.ref(material);
            materials.push_back(std::move(material));
        }
        if (in.done() && materials.size() == count) scene.visual_publish_materials(r, std::move(materials));
        break;
    }
    case RetainedOp::visual_replace_surface: {
        std::uint64_t id = 0; io(in, id);
        std::shared_ptr<const OwnedVisualSurface> surface; d.ref(surface);
        if (in.done()) scene.visual_replace_surface(id, std::move(surface));
        break;
    }
    case RetainedOp::visual_replace_generated_texture: {
        std::string name; io(in, name);
        std::shared_ptr<const TextureCpuAsset> texture; d.ref(texture);
        TextureValueSource source{}; io(in, source);
        if (in.done()) scene.visual_replace_generated_texture(name, std::move(texture), source);
        break;
    }
    case RetainedOp::visual_publish_route: {
        const auto r = resource(d); bool present = false; io(in, present);
        std::shared_ptr<CompiledVisualRoute> route;
        if (present) { route = std::make_shared<CompiledVisualRoute>(); delta_io(d, *route); }
        if (in.done()) scene.visual_publish_route(r, std::move(route));
        break;
    }
    case RetainedOp::visual_publish_intent: {
        const auto r = resource(d); VisualPoseIntent intent; delta_io(d, intent);
        std::array<float, 3> root{}; io(in, root);
        if (in.done()) scene.visual_publish_intent(r, std::move(intent), root);
        break;
    }
    case RetainedOp::visual_publish_preview: {
        const auto r = resource(d); std::uint32_t view = 0; VisualClipSelection selection;
        io(in, view); delta_io(d, selection);
        if (in.done()) scene.visual_publish_preview(r, view, selection);
        break;
    }
    case RetainedOp::material_publish_composition: {
        std::string name; MaterialComposition value;
        io(in, name); io(in, value.layers); io(in, value.slots); io(in, value.dimension);
        io(in, value.user_data);
        if (in.done()) scene.material_publish_composition(name, std::move(value));
        break;
    }
    case RetainedOp::visual_publish_root_rotation: {
        const auto r = resource(d); std::array<float, 4> rotation{}; double time = 0;
        io(in, rotation); io(in, time);
        if (in.done()) scene.visual_publish_root_rotation(r, rotation, time);
        break;
    }
    case RetainedOp::visual_append_idle: {
        const auto r = resource(d); std::uint64_t event = 0; double time = 0;
        io(in, event); io(in, time);
        VisualClipSelection selection; delta_io(d, selection);
        if (in.done()) scene.visual_append_idle(r, event, time, std::move(selection));
        break;
    }
    case RetainedOp::visual_publish_tick_values: {
        const auto r = resource(d); VisualTickValues values; delta_io(d, values);
        if (in.done()) scene.visual_publish_tick_values(r, values);
        break;
    }
    case RetainedOp::visual_publish_detection: {
        const auto r = resource(d); bool detected = false; io(in, detected);
        if (in.done()) scene.visual_publish_detection(r, detected);
        break;
    }
    case RetainedOp::visual_reject_detection: {
        const auto r = resource(d); const char* predicate = text(d);
        if (in.done()) scene.visual_reject_detection(r, predicate);
        break;
    }
    case RetainedOp::visual_reject_detected_unit_detection: {
        const char* predicate = text(d);
        if (in.done()) scene.visual_reject_detected_unit_detection(predicate);
        break;
    }
    case RetainedOp::visual_publish_object_pose: {
        VisualObjectPublicationSnapshot snapshot; delta_io(d, snapshot);
        VisualObjectPose values; delta_io(d, values);
        if (in.done()) scene.visual_publish_object_pose(snapshot, values);
        break;
    }
    case RetainedOp::visual_reject_object_pose_if_current: {
        VisualObjectPublicationSnapshot snapshot; delta_io(d, snapshot);
        RetainedVisualStatus reason{}; io(in, reason);
        const char* predicate = text(d); const char* scope = text(d);
        if (in.done()) scene.visual_reject_object_pose_if_current(snapshot, reason, predicate, scope);
        break;
    }
    case RetainedOp::visual_publish_forced_weapon_ids: {
        std::vector<std::int32_t> ids; io(in, ids);
        if (in.done()) scene.visual_publish_forced_weapon_ids(ids);
        break;
    }
    case RetainedOp::visual_publish_bridges: {
        std::vector<VisualBridgePlane> planes; io(in, planes);
        if (in.done()) scene.visual_publish_bridges(planes);
        break;
    }
    case RetainedOp::visual_publish_quest_lights: {
        std::vector<RetainedQuestLight> lights; delta_io(d, lights);
        if (in.done()) scene.visual_publish_quest_lights(std::move(lights));
        break;
    }
    case RetainedOp::visual_publish_highlight: {
        RetainedHighlightState state; delta_io(d, state);
        if (in.done()) scene.visual_publish_highlight(state);
        break;
    }
    case RetainedOp::visual_publish_fire_spells: {
        std::vector<RetainedFireSpell> spells; delta_io(d, spells);
        if (in.done()) scene.visual_publish_fire_spells(std::move(spells));
        break;
    }
    case RetainedOp::visual_publish_world_point_lights: {
        std::vector<RetainedWorldPointLight> lights; delta_io(d, lights);
        if (in.done()) scene.visual_publish_world_point_lights(std::move(lights));
        break;
    }
    case RetainedOp::visual_reject: {
        const auto r = resource(d); RetainedVisualStatus reason{}; io(in, reason);
        const char* predicate = text(d); const char* scope = text(d);
        if (in.done()) scene.visual_reject(r, reason, predicate, scope);
        break;
    }
    case RetainedOp::visual_reject_all: {
        RetainedVisualStatus reason{}; io(in, reason);
        const char* predicate = text(d); const char* scope = text(d);
        if (in.done()) scene.visual_reject_all(reason, predicate, scope);
        break;
    }
    case RetainedOp::visual_commit_tick: {
        double time = 0; io(in, time);
        if (in.done()) scene.visual_commit_tick(time);
        break;
    }
    case RetainedOp::publish_terrain_geometry: {
        std::uint64_t generation = 0, revision = 0; bool present = false;
        io(in, generation); io(in, revision); io(in, present);
        OwnedTerrainGeometryValues values;
        if (present) delta_io(d, values);
        if (in.done()) scene.publish_terrain_geometry(generation, revision, present ? &values : nullptr);
        break;
    }
    case RetainedOp::publish_terrain_texture: {
        std::uint64_t generation = 0, revision = 0; std::uint32_t material = 0;
        io(in, generation); io(in, revision); io(in, material);
        std::shared_ptr<const OwnedVisualSurface> surface; d.ref(surface);
        if (in.done()) scene.publish_terrain_texture(generation, revision, material, std::move(surface));
        break;
    }
    default: return false;
    }
    return in.done();
}

// TEMPORARY (removed at S3): one event per load.

void RetainedReplica::State::apply(const std::vector<std::uint8_t>& message) {
    owned::codec::In in(message.data(), message.size());
    std::uint8_t tag = 0;
    io(in, tag);
    if (!failure.empty()) return;
    std::string error;
    bool ok = in.ok();
    try {
        if (tag == owned::codec::kAssetDefine) ok = ok && assets.define(in, error);
        else if (tag == owned::codec::kAssetRelease) ok = ok && assets.release(in, error);
        else {
            owned::RetainedDeltaIn delta(in, assets);
            ok = ok && tag >= static_cast<std::uint8_t>(RetainedOp::begin_source) &&
                tag < static_cast<std::uint8_t>(RetainedOp::end) && apply_delta(static_cast<RetainedOp>(tag), delta);
            if (!ok && error.empty()) error = "malformed or unknown delta " + std::to_string(tag);
        }
    } catch (...) {
        ok = false;
        error = "allocation failed applying message " + std::to_string(tag);
    }
    if (ok) { ++messages_applied; return; }
    failure = error.empty() ? "stream failure" : error;
    host_log("retained replica: stopped after %llu messages: %s (core mode loses the device)",
             static_cast<unsigned long long>(messages_applied), failure.c_str());
}

void RetainedReplica::State::run() {
    for (;;) {
        std::vector<std::uint8_t> message;
        {
            std::unique_lock<std::mutex> guard(lock);
            wake.wait(guard, [&] { return stop || !messages.empty(); });
            if (messages.empty()) return; // stop, drained
            message = std::move(messages.front());
            messages.pop_front();
        }
        apply(message);
        {
            std::lock_guard<std::mutex> guard(lock);
            ++finished;
        }
        idle.notify_all();
    }
}

RetainedReplica::RetainedReplica(owned::RetainedStaticScene* target) : state_(std::make_unique<State>(target)) {
    if (!target) state_->scene.set_replica();
    state_->worker = std::thread([state = state_.get()] { state->run(); });
}

bool RetainedReplica::wait_caught_up(std::string& failure) noexcept {
    std::unique_lock<std::mutex> guard(state_->lock);
    state_->idle.wait(guard, [&] { return state_->stop || state_->finished == state_->enqueued; });
    // The replica thread writes failure before it counts the message finished.
    if (state_->failure.empty()) return true;
    try { failure = state_->failure; } catch (...) {}
    return false;
}

RetainedReplica::~RetainedReplica() {
    {
        std::lock_guard<std::mutex> guard(state_->lock);
        state_->stop = true;
        state_->messages.clear(); // the game is gone: nothing left to compare
    }
    state_->wake.notify_one();
    state_->idle.notify_all();
    if (state_->worker.joinable()) state_->worker.join();
}

void RetainedReplica::fragment(const x64remote::RetainedFragment& header, const std::uint8_t* data) noexcept {
    try {
        state_->pending.insert(state_->pending.end(), data, data + header.bytes);
        if (!header.last) return;
        {
            std::lock_guard<std::mutex> guard(state_->lock);
            state_->messages.push_back(std::move(state_->pending));
            ++state_->enqueued;
        }
        state_->pending = {};
        state_->wake.notify_one();
    } catch (...) {
        // An empty message fails to decode: the replica stops (core mode
        // loses the device) instead of silently skipping a message.
        state_->pending = {};
        try {
            std::lock_guard<std::mutex> guard(state_->lock);
            state_->messages.emplace_back();
            ++state_->enqueued;
        } catch (...) {}
        state_->wake.notify_one();
    }
}

} // namespace remote
