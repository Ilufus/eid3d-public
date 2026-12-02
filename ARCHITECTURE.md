# EID3D architecture

This is a short tour of how EID3D is put together: what it replaces, who owns
what, how a frame is drawn, and how the 32-bit DLL and the 64-bit render host
share the work. It is a map for reading the source, not a complete reference;
the comments at the top of each file go into the details.

## The big picture

*Evil Islands* is a 32-bit Direct3D 7 game. It loads `ddraw.dll` from its own
folder before the system one, so EID3D ships as that file.

- **The game stays in charge of the game.** Gameplay, AI, combat, object
  existence, interaction and animation state and time all remain the game's.
- **EID3D draws the picture.** The DLL exports the DirectDraw entry points
  (`Source/ddraw.def`) and implements the DirectDraw 7 / Direct3D 7 objects
  itself (`Source/proxy.cpp`: the DirectDraw/Direct3D object, surfaces, the
  device, gamma control). No real DirectDraw is ever loaded. Calls the game
  still makes through those interfaces become renderer records; the world,
  water, sky, lighting, effects and much of the interface are drawn from state
  the renderer reads and owns itself.
- **Hooks only on verified bytes.** To read game state and to take over
  individual drawing steps, the engine bridge (`Source/engine_bridge.cpp`)
  detours a set of game functions and call sites. Every site the renderer reads
  or patches is listed with its expected bytes in `Source/game_sites_table.h`
  (generated from the sources). At startup each feature checks its own sites in
  the on-disk `game.exe` (`Source/game_sites.h`) and stays off if any byte
  differs; installers check the in-memory entry bytes again before patching.

```
 game.exe (32-bit)                        EID3D ddraw.dll (32-bit)
 ------------------                       --------------------------------
 gameplay, AI, animation  --hooks-->      engine bridge: game reads, captures
 DirectDraw7 / D3D7 calls --COM---->      proxy objects -> renderer records
                                                  |
                                          scene thread: prepare + draw
                                                  |
                       D3D11 in process  <--------+-------->  x64 render host
                       (standard mode)       shared-memory     (D3D11 or D3D12,
                                             record ring        DLSS, FG, RT)
```

## Who owns what

| Area | Main files | What it does |
|---|---|---|
| Scene state | `owned_world_*.cpp`, `owned_world_frame.h` | The bridge is split in two halves. The game half (in `engine_bridge.cpp`) reads game memory and captures per-frame copies. The scene half (`owned_world_prepare`, `_shadows`, `_consumers`) prepares the world only from those copies: admission, bounds, poses, shadow casters, ripples, ground-cover units. |
| Retained scene | `retained_static_scene.*`, `retained_static_submission.*` | The persistent set of map objects and their immutable models, keyed by game IDs, never by engine pointers. Static objects are submitted from here instead of being rebuilt every frame. |
| Resources | `owned_resource_store.*`, `owned_asset_loader.*`, `owned_asset_codec.*`, `res_mapping.*` | Reads the game's own archives and formats (object, model, skeleton, animation and map files) into decoded, immutable assets. |
| Terrain | `owned_terrain_*`, `terrain2*.h`, `renderer_terrain*.cpp` | Decodes map terrain and draws it. Terrain 2.0 (option `terrain2`) blends the map's own material cells with masks (`Assets/terrain2/masks`, embedded in the DLL) and a height blend, with a camera-centred material cache clipmap and tessellated cliffs. |
| Neighbour maps | `neighbour_*.cpp`, `renderer_neighbour_maps.cpp` | Loads and draws the adjacent maps around the active one on worker threads, with their own terrain and materials. |
| Water | `renderer_liquid.cpp`, `liquid_*.h`, `shaders/liquid_surface.hlsl` | Generated normal and detail maps, half-resolution screen-space reflections, refraction from a scene copy, and an interactive wave field behind wading units. |
| Sky and weather | `renderer_sky.cpp`, `sky_clouds.h`, `weather_wind.h`, `precipitation.h`, `renderer_fog.cpp` | Replaces the game's sky with raymarched volumetric clouds, a cloud shadow map and a reflection probe. One shared wind drives trees, grass and particles. Owned rain, snow and sand storms follow the game's weather state. |
| Sun shadows | `renderer_shadows.cpp`, `shadow_*.h` | Up to three close cascades plus two far maps that are kept while they still cover the view; static shadow bakes are reused. |
| Lamp shadows | `renderer_point_shadows.cpp`, `point_shadow_*.h` | Cube-face shadows in demand-sized atlases, with static and moving-caster pages. Lamps are ranked by how much they matter at the view focus. |
| Ambient occlusion | `ambient_occlusion.h`, `renderer_ambient_occlusion.cpp` | Horizon-based AO applied only to the ambient share of each pixel, which the world pass writes to a second target. |
| Bounce light | `cave_irradiance.h`, `cave_lighting.h` | A per-map irradiance volume (spherical-harmonic probes) holding the first bounce of local lights and the sun, and the light from cave exits. Caves have no sun. |
| Emissive light | `emissive_lights.h` | Lava and other emissive liquid surfaces act as soft point lights. |
| Characters and objects | `renderer_native_queue.cpp`, `native_shader.h`, `material_library.h`, `static_lod.h`, `renderer_impostors.cpp`, `renderer_fur.cpp` | Skinned figures and objects are posed and expanded on the GPU. Materials come from `Data/eid3d_materials`. Static meshes get simplified LOD levels (meshoptimizer) and far tree crowns become impostors. |
| Vegetation and life | `renderer_ground_cover.cpp`, `ground_cover*.h`, `hosted_plants.h`, `renderer_critters.cpp` | Procedural grass and plants placed on the GPU per terrain class, plants grown on specific models (`Data/eid3d_hosted`), and ambient critters. |
| Particles and VFX | `game_particles.h`, `renderer_ambient_particles.cpp`, `renderer_wind_trails.cpp`, `renderer_fire_burn.cpp`, `bloom.h`, `sun_shafts.h`, `depth_of_field.h` | The game still simulates its particles; the renderer expands, fogs and draws them on the GPU. Ambient particles, wind trails, dune wisps, burning trees and the post effects are the renderer's own. |
| Interface | `renderer_ui.cpp`, `owned_ui_layers.*`, `camp_*`, `combat_text.h`, `combat_ui.*`, `hud_*` | Interface surfaces, the camp and inventory screens (art from `Assets/camp`), floating combat text and HUD figures. Text the game draws with GDI is recorded as a recipe and replayed by the renderer. |
| Screen and input | `widescreen.*`, `cursor_*`, `camera_rotation.*`, `game_focus.*` | Hor+ widescreen with centred 4:3 content and an edge-anchored HUD, the owned cursor, cursor confinement for windowed play, and what happens when the window loses focus. |

## The frame

The game thread only reads game memory, copies what the frame needs into
commands and queues them. With the scene thread option on (the default,
`Source/scene_thread.h`), a separate thread owns the renderer, runs every piece
of scene preparation, records the frame and presents it. At most one presenting
frame is in flight.

Each pass binds the state it reads (`Source/frame_plan.h`) instead of relying on
what the previous pass left behind. On Direct3D 11 a world frame runs in this
order:

1. **Shadows.** The scene half picks the sun and lamp shadow casters; the sun
   maps and lamp cube faces are drawn.
2. **World flush** (`renderer_flush.cpp`, `flush_native`):
   - compute passes pose skinned figures and build each record's world-space
     vertices and indirect draw arguments, choosing LOD levels;
   - the sky is drawn behind the first world batch;
   - a depth prepass for opaque batches, then a full-screen sun-shadow mask,
     then the material pass tested against that depth;
   - a hierarchical depth pyramid is built once opaque terrain is drawn, so
     terrain can occlude objects in the same frame;
   - water: half-resolution reflections, then the water bodies; neighbour-map
     water last, so wading legs refract; ground marks over the finished water.
3. **World composite** (`renderer_frame.cpp`, `composite_world`): ambient
   occlusion, ambient particles, wind trails, dune wisps and precipitation, then
   SMAA 1x (or a plain copy when a temporal upscaler runs), depth of field, sun
   rays, bloom, and finally DLSS, FSR 2 or a filtered upscale to the output size.
4. **Interface.** Only after the world: held-back combat text, selection
   rectangles, HUD, menus and camp screens, the cursor and the game's gamma
   ramp, then the F10 overlay.
5. **Present**, with an optional frame-rate limit (`frame_limiter.h`).

World always comes before interface; nothing in the interface is drawn with the
world's fog, lights or shadows.

Upscaling options (`dlss_frame.h`, `fsr2_upscaler.h`, `scene_composite.h`):
render scale, NVIDIA DLSS (including DLAA), AMD FSR 2.2.1 (an independently
written Direct3D 11 dispatcher around AMD's unmodified shaders in
`ThirdParty/fsr2`) and SMAA (`ThirdParty/smaa`). One RCAS sharpening strength
follows either temporal upscaler.

## Direct3D 11 in process, or the 64-bit render host

The DLL can draw in two ways.

**Standard mode.** The 32-bit DLL creates its own Direct3D 11 device and does
everything inside the game process.

**Render host** (option `x64_render_host`). `eid3d11_x64_host.exe`, built from
`Host/` and the same renderer sources, is launched next to the game and owns
the real device. It exists because:

- the game is a 32-bit process, and moving the device, driver and GPU
  resources out leaves the game far more address space on big maps;
- NVIDIA's DLSS runtime and the Direct3D 12 features are 64-bit only;
- Direct3D 12 (option `renderer_backend`) enables DLSS and FSR 3 frame
  generation, NVIDIA Reflex and the ray traced options.

How they talk (`Source/x64_remote_link.cpp`, `Source/x64_remote_protocol.h`):

- one shared-memory block per game process with a control area, a record ring
  and a readback area, plus named events for "records published", "ring space
  freed", "reply ready" and "present done";
- records are fixed-width and carry no pointers (only the game window handle);
- the retained scene is mirrored by a publication stream: every change to it is
  recorded as one delta, assets first (`retained_publication.cpp`,
  `owned_asset_codec.h`), and the host replays it into its own copy
  (`Host/retained_replica.cpp`);
- typed scene commands (`scene_core.h`, `scene_wire.h`) carry the frame's
  captured values; the host runs the same scene half (`Host/core_world.cpp`)
  and renderer on its replay thread;
- neighbour pieces built in the host travel as fixed-width records with an
  object table of GPU handles (`neighbour_piece_wire.cpp`).

What runs where: hooks, game reads, input, widescreen layout and the camp's
item bookkeeping stay in the game process. Scene preparation, neighbour maps,
camp icon decoding (`Host/core_camp.cpp`), every GPU resource and presentation
run in the host. The host presents into a child window of the game window that
lets mouse input through. If it fails to start, the option turns itself off.

On Direct3D 12 (`Host/d3d12/`) a separate executor consumes the same records:
one global root signature, bindless descriptor heaps, ring allocators, a
flip-model presenter and GPU timestamps. Anything it cannot draw yet is omitted
and named on screen and in the log, never sent to Direct3D 11. Frame generation
uses either an app-side pacer for DLSS-G (`d3d12_pacer.*`) or the FidelityFX
proxy swap chain for FSR 3.1 (`d3d12_fsr_fg.*`); Reflex lives in
`Host/reflex.cpp`. The ray traced options (sun shadows, ambient occlusion,
reflections, bounce light and lamp light, plus DLSS Ray Reconstruction) are
D3D12-only and have their own preset group.

## Shaders

- **One program list.** Every feature appends its programs to a fixed list
  (`append_*_shader_programs`). The world's main shader is assembled from shared
  HLSL fragments (`Source/native_shader.h`, `Source/shaders/`), one source for
  the terrain, object, shadow and tessellation stages.
- **DXBC in the DLL.** At build time `Tools/shader_embed.cpp` compiles the list
  with the production sources and writes a table that is linked into
  `ddraw.dll` as a resource (`Source/shader_cache.h`). Entries are keyed by a
  hash of the program, so a changed program misses and is compiled at run time.
  The build is incremental, and `EID3D11_SHADER_STORE` shares compiled programs
  between checkouts.
- **DXIL in the host.** `shader_embed --dxil-sources` writes the same list for
  the host; `Host/host.mak` compiles it with dxc for shader model 6.6 and links
  each program as a resource (`Source/dxil_table.h`).
- **Specialised programs.** Settings switch off whole shader stages through
  specialised pixel programs. `EID3D11_PRESET_CACHE=1` precompiles the shipped
  presets' variants into `eid3d11_shader_cache` beside the DLL, so players do
  not compile them on first start. Pipelines are also warmed up behind the
  loading picture (`renderer_warmup.cpp`).

## Data flow

```
game memory --(bridge, game thread)--> captured frame copies + retained scene deltas
     --> scene commands --(scene thread or host)--> scene half: visibility, LOD, poses, casters
     --> native queue records (instances, materials, poses)
     --> GPU buffers and textures --> passes --> composite --> interface --> present
```

- Assets come from the game's own archives through the resource store, decoded
  once per map and shared by the retained scene, neighbour maps and the host.
- Simulation visibility and render visibility are separate: the renderer's
  culling and LOD never change what the game considers visible or selectable.
- `Data/eid3d_materials` gives every unit and object texture a material class
  (`classes.json`, `units.json`, `scenery.json`, per-texture region maps in
  `maps/`; see `MODDING.txt` there). `Data/eid3d_hosted/hosted_plants.bin`
  holds the generated hosted-plant meshes.
- Settings live in `eid3d11.ini` beside the DLL. F10 opens the settings window
  (Dear ImGui, `debug_overlay.cpp`); `graphics_settings.cpp` holds the
  player options by category and the Low/Medium/High/Ultra presets, with ray
  tracing as its own preset group.

## Coexisting with addon.dll

Many players run the community engine extension addon.dll, which patches game
functions too. EID3D finds the addon's internals in the loaded image by code
shape rather than per-build tables (`addon_discovery.*`), and when a game entry
it wants already carries the addon's hook dispatcher, it chains through that
dispatcher so the addon keeps working (`addon_hook_chain.*`); unknown foreign
patches are rejected with a named reason instead of being overwritten.
