// A reload of the map that is already loaded (user decision 2026-12-26,
// relaxing the clean slate of 2026-10-13 for this one case; x64 D3D12 host).
// The landscape comes from files the neighbour stream compares before every
// world (neighbour_maps.cpp dataset_version): terrain grids, material and
// face caches, impostors, the ground cover's fields, the object-space models
// of the active map and the neighbours with their draws stay as they are.
// Whatever the save, the game clock or play wrote is released or reset:
// release_active_world_records and reset_landscape_save_state here,
// reset_ground_cover_save_state, and the resets release_world_state does on
// both paths (shadows, lamps, weather, critters, bridge caches).
#include "renderer.h"
#include "neighbour_maps.h"
#include "neighbour_piece.h"
#include "neighbour_reuse.h"
#include "engine_bridge.h"
#include "owned_resource_runtime.h"
#include "owned_terrain_front_end.h"
#include "retained_static_scene.h"
#include <algorithm>
#include <cstdio>

namespace owned {
namespace {
template<class A,class B> bool same_owner(const A& a,const B& b) noexcept {return !a.owner_before(b)&&!b.owner_before(a);}
}

const char* Renderer::landscape_keep_refusal() noexcept {
#ifdef _WIN64
    if(!d3d12_)return "not the D3D12 host";
    if(!neighbours_.owner||neighbours_.accepted.empty())return "no neighbours loaded";
    if(neighbours_.renderer_generation!=native_static_generation_)return "neighbours of an earlier renderer state";
    const auto identity=retained_static_scene_identity_snapshot();
    if(identity.status!=RetainedSceneIdentityStatus::published||identity.positive_world_epoch!=bridge_current_world_epoch())
        return "the new world is not published yet";
    const auto source=retained_static_terrain_source_snapshot();
    if(!source.map||!source.terrain)return "no map source";
    if(source.map->generation!=neighbours_.epoch)return "another map";
    if(!same_owner(ambient_terrain_,source.terrain)||!same_owner(ambient_source_map_,source.map)||!ambient_geometry_)
        return "another terrain source";
    if(impostors_.failed||impostors_.rebake)return "an impostor bake is outstanding";
    if(active_statics_.building||active_statics_.generation!=source.source_generation)return "the object models are still building";
    if(!neighbour_maps_adopted_confirmed(neighbours_.epoch,neighbours_.accepted.size()))return "the landscape files are not confirmed equal";
    return nullptr;
#else
    return "not the D3D12 host";
#endif
}

// The records, prepared handles, poses and ranges of the previous world go
// one by one, as they do in play: the neighbours' and the parked object
// models' records keep their places in the shared tables.
bool Renderer::release_active_world_records() noexcept {
    for(auto* set:{&native_static_set_,&native_terrain_set_}) {
        for(const auto& [key,draws]:set->objects) {
            (void)key;for(const auto& draw:draws)release_native_queued_draw(draw.record,false);
        }
        set->objects.clear();set->draws.clear();set->owners.clear();set->added.clear();set->added_draws=0;set->dirty=true;
    }
    auto& a=active_statics_;
    for(const auto& [object,caster]:a.casters) {
        (void)object;for(const auto record:caster.records)release_native_queued_draw(record,false);
    }
    a.casters.clear();a.keys.clear();a.handles.clear();++a.caster_revision;
    a.published_frame=native_frame_index_;
    native_active_casters_=native_active_doubled_casters_=0;
    // The neighbours' bake stays: it holds only their records.
    for(auto* bake:{&native_static_shadow_bake_,&native_terrain_shadow_bake_,&native_active_shadow_bake_,&native_fire_shadow_bake_}) {
        release_native_shadow_bake(*bake);*bake={};
    }
    native_static_shadow_records_.clear();native_terrain_shadow_records_.clear();
    if(++native_static_shadow_records_serial_==0)++native_static_shadow_records_serial_;
    if(++native_terrain_shadow_records_serial_==0)++native_terrain_shadow_records_serial_;
    native_shadow_valid_.fill(false);
    // Prepared handles: the neighbours' and the parked models' (plan
    // generation 2, adopt_active_statics) hold their meshes; every other one
    // steps its generation, so its holder prepares again.
    const auto landscape=[&](const auto& slot) {
        return !slot.owner.expired()&&(same_owner(slot.owner,neighbours_.weak_owner)||
            (same_owner(slot.owner,a.weak_owner)&&slot.identity.plan_generation==2));
    };
    for(auto& slot:native_prepared_mesh_slots_) {
        if(slot.active&&landscape(slot))continue;
        if(slot.active&&slot.source_revision&&slot.mesh&&slot.mesh->owned_references)--slot.mesh->owned_references;
        slot.mesh=nullptr;slot.active=false;slot.owner.reset();
        retire_native_world_range(slot);
        if(++slot.generation==0)++slot.generation;
    }
    for(auto& slot:native_prepared_material_slots_) {
        if(slot.active&&landscape(slot))continue;
        retire_native_material_instances(slot);slot.active=false;slot.owner.reset();
        if(++slot.generation==0)++slot.generation;
    }
    native_prepared_mesh_reuse_cursor_=native_prepared_material_reuse_cursor_=0;
    for(auto& slot:native_pose_slots_)slot.owner.reset();
    for(auto& slot:native_terrain_phases_)if(!same_owner(slot.owner,neighbours_.weak_owner))slot.owner.reset();
    native_pose_work_.clear();
    retire_native_source_values();
    trim_native_material_groups();
    if(++native_static_generation_==0)++native_static_generation_;
    neighbours_.renderer_generation=native_static_generation_;
    native_layout_changed();
    // The unit and item meshes the new world does not use go with the reuse
    // sweep (update_world_reuse); its texture sweep goes by the last use, which
    // a baked neighbour set does not mark: its groups count as used now.
    world_reuse_pending_=true;world_reuse_early_done_=true;world_reuse_frame_=native_frame_index_;world_reuse_queue_=native_queue_epoch_;
    std::size_t live=0;
    for(const auto& record:native_instance_records_) {
        if(!record.occupied)continue;
        ++live;
        if(record.group_bound&&record.command.state_bucket<native_state_buckets_.size())
            native_state_buckets_[record.command.state_bucket].selection_epoch=native_queue_epoch_;
    }
    advance_native_queue_epoch();
    std::size_t expected=neighbours_.ordered.size();
    for(const auto& chunk:neighbours_.opaque)for(const auto& [key,draws]:chunk.objects){(void)key;expected+=draws.size();}
    for(const auto& [key,model]:a.models){(void)key;for(const auto& node:model.nodes)if(node.record!=UINT_MAX)++expected;}
    char text[200];
    // A record of the old world left behind would name released ranges.
#ifdef _WIN64
    const bool kept=live==expected&&neighbour_maps_keep_adopted(neighbours_.epoch,neighbours_.accepted.size());
#else
    const bool kept=false; // landscape_keep_refusal never lets this process here
#endif
    std::snprintf(text,sizeof(text),"%s: %zu neighbours, %zu object models; records live %zu, theirs %zu",
        kept?"kept":live==expected?"FAILED: the neighbour stream moved on":"FAILED: record counts differ",neighbours_.accepted.size(),a.models.size(),live,expected);
    bridge_report_event("landscape_keep",text);
    if(!kept)return false;
    // The game's terrain surfaces have new ids in every world.
    terrain_textures_d3d12_.clear();terrain_pages_d3d12_={};
    return true;
}

// Map-keyed state the kept map generation would otherwise carry over.
void Renderer::reset_landscape_save_state() noexcept {
    reset_fire_burns();
    ambient_weather_hours_=-1;ambient_displacement_={};ambient_sand_front_=0; // as a new map (rebuild_ambient_particle_map)
    snow_cover_=0;snow_cover_hours_=-1;snow_cover_generation_=UINT64_MAX;
    // Weather that settles from the new world's own when the map generation
    // steps: rain haze, wetness, the precipitation ramp and drift, wind trails.
    fog_world_generation_=UINT64_MAX;wet_generation_=UINT64_MAX;
    precipitation_ramp_generation_=UINT64_MAX;precipitation_drift_generation_=UINT64_MAX;
    wind_trails_generation_=UINT64_MAX;dune_wisps_time_=-1;
    emissive_generation_=UINT64_MAX;emissive_published_=0;
    cave_volume_map_generation_=0;cave_volume_active_=false;
    liquid_wave_map_generation_=0;liquid_unit_ease_.clear();liquid_ease_clock_=-1;
#ifdef _WIN64
    auto& rt=rt12_;
    rt.figures_next.clear();rt.figure_bottom.reset();rt.figures_in_scene=false;rt.figure_topology.clear();
    rt.source_valid=false;rt.scene_dirty=true;rt.shadow_frame=UINT64_MAX;
    rt.store_valid.clear();rt.store_probe_ids.clear();rt.store_ticket=0;rt.store_probe_frame=0; // ids of released records
#endif
}
} // namespace owned
