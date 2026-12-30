#include "graphics_settings.h"

#include "critter_summary.h"
#include "debug_overlay_config.h"
#include "shadow_foliage.h"
#include "ui_language.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

namespace owned {
namespace {

constexpr const char* kCategories[] = {
    "Display & Anti-aliasing", "Lighting & Shadows", "Terrain", "Water",
    "Vegetation & Ground Cover", "Atmosphere", "Effects & Particles", "World",
    "Interface", "Critters",   // the Graphics tab lists Critters right after World
};

// THE preset table. Values are Lowest, Low, Medium, High, Ultra. High is exactly the
// registered default of every key (the look accepted on mid/high hardware).
// Low turns the optional passes off (critters stay at low) and keeps minimal
// sun shadows so weak GPUs stay near the game's CPU-bound frame time.
// Lowest is Low without sun shadows and ground cover, for weak integrated
// GPUs: a tester's Vega 8 iGPU (cand-1127, 1080p, D3D11) ran at Low with sun
// shadows off and spent ~2.3 ms of a 44 ms GPU frame on ground cover at
// Low/75 m; the original game had neither. Every other row equals Low.
// Reviewed by the user 2026-10-04. Each row's cost
// was measured with the F11 GPU timers at 4K.
constexpr PlayerGraphicsSetting kSettings[] = {
    // Display & Anti-aliasing
    {"display_mode", kCategories[0], "Display mode",
     "Borderless fullscreen fills the monitor. Windowed opens a movable window of the size below. "
     "Use Apply display beside Resolution to apply the change immediately.",
     "Borderless fullscreen\0" "Windowed\0", false, {0, 0, 0, 0, 0}},
    {"window_width", kCategories[0], "Resolution",
     "Windowed: the size of the game window. Borderless fullscreen: the resolution of the 3D world; "
     "the interface, text and cursor stay at the monitor's own. With Upscaling on it replaces the Upscaling quality. "
     "Use Apply display to change it without restarting.", nullptr, false, {0, 0, 0, 0, 0}},
    {"upscaler", kCategories[0], "Upscaling",
     "Renders the world at a lower resolution and rebuilds a sharp, smooth image at the screen size. "
     "Replaces anti-aliasing and render scale while on. NVIDIA DLSS needs the 64-bit render host and an RTX card; "
     "AMD FSR runs on most graphics cards from 2015 on (FSR 3.1 with Direct3D 12, FSR 2 with Direct3D 11). Off renders at the render scale.",
     nullptr, false, {0, 0, 0, 0, 0}},
    {"upscaler_quality", kCategories[0], "Upscaling quality",
     "The internal resolution of the upscaler. Quality looks best, Ultra Performance is fastest; "
     "DLAA and FSR Native AA keep the full resolution and only smooth.",
     nullptr, false, {0, 0, 0, 0, 0}},
    {"upscale_sharpness", kCategories[0], "Sharpening",
     "Sharpens the image after the upscaler, DLSS or FSR. Keep it low to stay close to the original look; 0 turns it off.",
     nullptr, false, {.2f, .2f, .2f, .2f, .2f}},
    {"frame_generation", kCategories[0], "Frame generation",
     "Adds one generated frame between each two rendered frames: about double the frames on screen for about one rendered frame "
     "of extra delay. Needs DLSS or FSR upscaling and the Direct3D 12 renderer. DLSS Frame Generation needs a GeForce RTX 40 or 50; "
     "FSR frame generation runs on any Direct3D 12 card. It pauses on full-screen menus and below the minimum FPS.",
     "Off\0" "NVIDIA DLSS Frame Generation\0" "AMD FSR frame generation\0", false, {0, 0, 0, 0, 0}},
    {"frame_generation_min_fps", kCategories[0], "Frame generation minimum FPS",
     "Frame generation pauses while the rendered frame rate is below this (generated frames at low rates feel sluggish), and resumes above it.",
     nullptr, false, {30, 30, 30, 30, 30}},
    {"latency_pacing", kCategories[0], "Latency pacing",
     "Starts each game frame later, by as much as it would otherwise wait, so input is read closer to when the frame is shown. "
     "Lower input delay at the same frame rate; never a frame cap. Direct3D 12 renderer.",
     "Off\0" "On\0", false, {0, 0, 0, 0, 0}},
    {"reflex", kCategories[0], "NVIDIA Reflex",
     "NVIDIA cards, Direct3D 12 renderer: keeps the GPU queue short for lower input delay. Boost also waits before releasing the next game frame.",
     "Off\0" "On\0" "On + Boost\0", false, {0, 0, 0, 0, 0}},
    {"render_scale", kCategories[0], "Render scale",
     "The 3D world renders at this share of the screen resolution and is sharpened back up to it. "
     "The interface, text and cursor always stay at full resolution. Lower is faster. Only with Upscaling off. The graphics presets do not change it.",
     nullptr, false, {100, 100, 100, 100, 100}},
    {"smaa", kCategories[0], "Anti-aliasing (SMAA)",
     "Smooths jagged edges in the world. Cheap.", nullptr, true, {0, 0, 1, 1, 1}},
    {"anisotropy", kCategories[0], "Texture filtering",
     "Filters textures across the world, character previews, interface and images. Higher keeps angled textures sharper.",
     "1x\0" "2x\0" "4x\0" "8x\0" "16x\0", true, {2, 2, 3, 3, 4}},
    {"vsync", kCategories[0], "VSync",
     "Matches frames to the monitor's refresh to stop tearing. Off gives the highest frame rate.",
     nullptr, false, {0, 0, 0, 0, 0}},
    {"frame_limit", kCategories[0], "Frame rate limit",
     "Caps the frame rate to save power and heat, or to keep it steady. Off is uncapped.",
     nullptr, false, {0, 0, 0, 0, 0}},
    {"background_mode", kCategories[0], "When in the background",
     "What the game does while another window is in front. Keep running: the world and the picture go on "
     "(at the background frame rate below). Pause: the world stops and the last picture stays on screen.",
     "Keep running\0" "Pause\0", false, {0, 0, 0, 0, 0}},
    {"x64_render_host", kCategories[0], "64-bit render host",
     "Runs the renderer and the graphics driver in a separate 64-bit process, leaving the game much more memory "
     "(fewer out-of-memory crashes on big maps); DLSS needs it. Applies after restarting the game. "
     "If the host does not start, the option turns itself off.",
     nullptr, false, {1, 1, 1, 1, 1}},
    {"renderer_backend", kCategories[0], "Renderer",
     "Direct3D 12 runs in the 64-bit render host and is needed for frame generation and NVIDIA Reflex. Applies after restarting the game. A graphics card that cannot start Direct3D 12 uses Direct3D 11 and the option turns itself off (the reason shows on screen and in host.log).",
     "Direct3D 11\0" "Direct3D 12\0", false, {1, 1, 1, 1, 1}},
    {"background_frame_limit", kCategories[0], "Background frame rate limit",
     "Caps the frame rate while another window is in front, so a game left running idles quietly. Off is uncapped.",
     nullptr, false, {0, 0, 0, 0, 0}},
    // Lighting & Shadows
    {"hero_light", kCategories[1], "Hero light",
     "A light follows each player-controlled hero. Off keeps nearby shadows darker.",
     nullptr, false, {0, 0, 0, 0, 0}},
    {"shadows", kCategories[1], "Sun shadows",
     "Shadows cast by the sun and moon.", nullptr, true, {0, 1, 1, 1, 1}},
    {"material_quality", kCategories[1], "Material quality",
     "Metal, leather, cloth and bone on characters, and stone, wood and plaster on buildings and props, catch the sun, the sky and lamps "
     "differently. Off keeps the plain image. The painted colours and the game's lighting stay.",
     "Off\0" "Low\0" "Medium\0" "High\0", true, {0, 0, 1, 2, 3}},
    {"shadow_cascade_quality", kCategories[1], "Shadow resolution",
     "Sharpness of sun shadows. Higher uses more video memory.",
     "Low\0" "Medium\0" "High\0", true, {0, 0, 1, 1, 2}},
    {"shadow_close_cascades", kCategories[1], "Shadow layers near the camera",
     "How many detailed shadow layers cover the area around the camera. Fewer is faster.",
     "1\0" "2\0" "3\0", true, {1, 1, 3, 3, 3}},
    {"shadow_far", kCategories[1], "Distant shadows",
     "Shadows further away from the camera.", nullptr, true, {0, 0, 1, 1, 1}},
    {"shadow_neighbour_casters", kCategories[1], "Neighbouring-map shadows",
     "Trees and objects on the neighbouring maps drawn around the play area cast sun shadows. "
     "Near limits them to the detailed layers around the camera; All also casts into the distant layers.",
     "Off\0" "Near\0" "All\0", true, {1, 1, 1, 2, 2}},
    {"shadow_softness", kCategories[1], "Soft shadows",
     "Shadow edges grow softer further from the object that casts them.",
     "Off\0" "Low\0" "High\0", true, {0, 0, 1, 1, 2}},
    {"sun_shadow_correction", kCategories[1], "Sun shadow motion",
     "Smooth movement of sun shadows. Experimental: shadow edges may become broader or darker and it can reduce frame rate. "
     "Stepped keeps the usual movement.",
     "Stepped\0" "Smooth\0", false, {0, 0, 0, 0, 0}},
    {"sun_foliage_filter", kCategories[1], "Foliage shadow filter",
     "Soft shadows of thin and cut-out casters: grass, tree crowns and bare branches. "
     "Soft: as solid objects. Steady soft: the stable, safe default while the sun moves. Fixed: a fixed soft edge, sharp branch shadows.",
     "Soft\0" "Steady soft\0" "Fixed\0", false,
     {kDefaultSunFoliageFilter, kDefaultSunFoliageFilter, kDefaultSunFoliageFilter, kDefaultSunFoliageFilter, kDefaultSunFoliageFilter}},
    {"point_shadows", kCategories[1], "Lamp and torch shadows",
     "Lamps, torches and fires cast shadows.", nullptr, true, {0, 0, 1, 1, 1}},
    {"point_shadow_quality", kCategories[1], "Lamp shadow resolution",
     "Sharpness of lamp and torch shadows. Higher uses more video memory.",
     "Low\0" "Medium\0" "High\0", true, {0, 0, 1, 2, 2}},
    {"ao_quality", kCategories[1], "Ambient occlusion",
     "Soft shading in corners, creases and where objects meet the ground.",
     "Off\0" "Low\0" "High\0", true, {0, 0, 1, 1, 2}},
    {"emissive_lights", kCategories[1], "Lava glow lighting",
     "Lava and other glowing surfaces light up their surroundings.",
     "Off\0" "On\0" "Fine\0", true, {0, 0, 1, 1, 2}},
    {"cave_brightness", kCategories[1], "Cave brightness",
     "Overall light level in caves and dungeons.", nullptr, false, {0, 0, 0, 0, 0}},
    {"cave_ambient_floor", kCategories[1], "Cave darkness floor",
     "How dark unlit parts of caves may get. Lower is darker; lamps and lava light the rest.", nullptr, false, {0, 0, 0, 0, 0}},
    {"cave_gi", kCategories[1], "Bounce light",
     "Torch, campfire, lamp and lava light bounces off the ground and rock and lights the surroundings; the sun bounces off the ground, and daylight comes in through cave exits.",
     "Off\0" "Low\0" "High\0", true, {0, 0, 1, 2, 2}},
    // Lighting & Shadows, ray tracing: the preset, then the options it sets
    // (the ray tracing preset table below). No graphics preset touches them.
    {"rt_quality", kCategories[1], "Ray tracing preset (experimental)",
     "Direct3D 12 renderer and a ray tracing graphics card. Sun shadows, ambient occlusion, bounce light, lamp light and reflections from rays. "
     "Low: sun shadows, ambient occlusion and water reflections. "
     "Medium and High add bounce light and lamp light; High also adds smooth-surface reflections (with DLSS Ray Reconstruction on). Every preset works with any upscaling or none. "
     "No preset turns DLSS Ray Reconstruction on: it is your choice below, and it costs a lot of GPU time. "
     "The presets never change upscaling. Changing an option below makes it Custom; the graphics preset never changes these options.",
     "Off\0" "Low\0" "Medium\0" "High\0" "Custom\0", false, {0, 0, 0, 0, 0}},
    {"rt_sun_shadows", kCategories[1], "Ray traced sun shadows",
     "The sun's shadows from rays instead of shadow maps: exact contact shadows and soft edges far from the caster.",
     nullptr, false, {0, 0, 0, 0, 0}},
    {"rt_ambient_occlusion", kCategories[1], "Ray traced ambient occlusion",
     "Shading of the ambient light from rays: it also knows what is off screen or hidden, under roofs and between buildings.",
     nullptr, false, {0, 0, 0, 0, 0}},
    {"rt_reflections", kCategories[1], "Ray traced reflections",
     "Water reflects the world from rays, also what is off screen (with Water reflections on).", nullptr, false, {0, 0, 0, 0, 0}},
    {"rt_reflection_surfaces", kCategories[1], "Ray traced reflections: smooth surfaces",
     "Polished metal, crystal, glass and wet surfaces also reflect from rays (needs Material quality above Off; in a ray tracing preset also DLSS Ray Reconstruction). Off: water only.", nullptr, false, {0, 0, 0, 0, 0}},
    {"rt_indirect_light", kCategories[1], "Ray traced bounce light",
     "One bounce of sun, sky and lamp light from rays.", nullptr, false, {0, 0, 0, 0, 0}},
    {"rt_direct_lights", kCategories[1], "Ray traced lamp light",
     "Light and shadows of lamps, torches, fires and lava from rays.", nullptr, false, {0, 0, 0, 0, 0}},
    {"rt_ray_reconstruction", kCategories[1], "DLSS Ray Reconstruction",
     "NVIDIA DLSS Ray Reconstruction replaces DLSS upscaling and denoises the ray traced light itself. The ray traced options work without it, except a preset's smooth-surface reflections. "
     "Costs a lot of GPU time, so it is off by default and no preset turns it on. Needs NVIDIA DLSS upscaling.", nullptr, false, {0, 0, 0, 0, 0}},
    {"rt_indirect_resolution", kCategories[1], "Bounce light resolution",
     "The size the bounce light and the ray traced ambient occlusion are traced at. Quarter is faster and coarser.",
     "Half\0" "Quarter\0", false, {0, 0, 0, 0, 0}},
    {"rt_indirect_visibility", kCategories[1], "Bounce light visibility ray",
     "One more ray per pixel checks the bounce light is not blocked; fewer light leaks.", nullptr, false, {0, 0, 0, 0, 0}},
    {"rt_indirect_spatial_samples", kCategories[1], "Bounce light neighbour samples",
     "How many neighbouring pixels share their bounce light each frame. More is less noisy and slower.", nullptr, false, {0, 0, 0, 0, 0}},
    // Terrain
    {"terrain_quality", kCategories[2], "Terrain detail",
     "Ground texture quality: less visible tiling and sharper transitions.",
     "Low\0" "Medium\0" "High\0", true, {0, 0, 1, 2, 2}},
    {"terrain_blend", kCategories[2], "Terrain blending",
     "Natural, irregular edges between ground materials instead of repeating tile shapes.",
     "Off\0" "On\0", true, {0, 0, 1, 1, 1}},
    {"terrain_cliffs", kCategories[2], "Cliff texturing",
     "Cliffs show the map's own ground art without stretching. Needs terrain blending.", nullptr, true, {0, 0, 1, 1, 1}},
    {"contact_blend", kCategories[2], "Ground contact blend",
     "Buildings, rocks and fences blend into the ground they stand on.",
     nullptr, true, {0.f, 0.f, .7f, .7f, .7f}},
    {"terrain_tessellation", kCategories[2], "Smooth cliff shapes",
     "Rounds off sharp cliff edges. Costs GPU time on all terrain.",
     "Off\0" "On\0", true, {0, 0, 0, 1, 1}},
    {"terrain_lod", kCategories[2], "Terrain level of detail",
     "Distant ground uses simpler geometry. Faster; far terrain is slightly less detailed.",
     nullptr, true, {1, 1, 1, 0, 0}},
    // Water
    {"water_reflections", kCategories[3], "Water reflections",
     "Water reflects the world and the sky.", nullptr, true, {0, 0, 0, 1, 1}},
    {"water_reflection_quality", kCategories[3], "Water reflection quality",
     "Detail of water reflections. High gives finer reflected edges; Low is faster.",
     "Low\0" "Medium\0" "High\0", true, {0, 0, 1, 2, 2}},
    {"water_physical", kCategories[3], "Realistic water",
     "Refraction, depth colour and sun glints on water. Needs water reflections.",
     nullptr, true, {0, 0, 0, 1, 1}},
    // Original water (water_simple): Lowest only.
    {"water_simple", kCategories[3], "Original water",
     "The game's own water look: the tile's texture and animation, the game's lighting and opacity, and the wave glint. "
     "Lighter on weak graphics cards. No reflections, refraction, foam or ripples.", nullptr, true, {1, 0, 0, 0, 0}},
    {"water_surf_quality", kCategories[3], "Sea surf detail",
     "Breaking waves and foam on exposed sea coasts. Low draws fewer wave layers; faster.",
     "Low\0" "Medium\0" "High\0", true, {0, 0, 1, 2, 2}},
    // Vegetation & Ground Cover
    {"ground_cover", kCategories[4], "Grass and ground cover",
     "Grass, flowers, leaves, stones and reeds on the ground.",
     "Off\0" "Low\0" "Normal\0" "High\0", true, {0, 1, 1, 2, 3}},
    {"ground_cover_distance", kCategories[4], "Ground cover distance (m)",
     "How far grass and ground cover reach. Shorter is faster.", nullptr, true, {75, 75, 100, 200, 300}},
    {"ground_cover_shadows", kCategories[4], "Ground cover shadows",
     "Sun shadows of the ground cover. Large only: fallen branches, dead bushes and cave roots. "
     "All adds grass, flowers and small debris; costs noticeably more.",
     "Off\0" "Large only\0" "All\0", true, {0, 0, 1, 1, 1}},
    // Moss, vines and lichen grown on props (#275): Low and Lowest off.
    {"hosted_plants", kCategories[4], "Moss, vines and lichen",
     "Moss, vines and lichen on stones, stumps, walls and trees. Off: none of them is loaded or drawn.",
     nullptr, true, {0, 0, 1, 1, 1}},
    // Lowest off, as the other wind extras below.
    {"tree_sway", kCategories[4], "Swaying trees",
     "Tree and bush leaves move in the wind.", nullptr, true, {0, 1, 1, 1, 1}},
    {"tree_detail_distance", kCategories[4], "Tree detail distance",
     "How far tree and bush crowns stay full 3D before they turn into a flat stand-in. "
     "Far keeps more 3D crowns in the distance and costs noticeably more; Near is faster.",
     "Near\0" "Normal\0" "Far\0", true, {0, 0, 1, 1, 1}},
    // Atmosphere
    {"sky_clouds", kCategories[5], "Sky and clouds",
     "Animated sky with clouds, sun, moon, stars and cloud shadows. Original keeps the game's sky.",
     "Original\0" "Low\0" "High\0", true, {0, 0, 1, 2, 2}},
    {"fog_preset", kCategories[5], "Fog",
     "Faithful: the game's fog. Atmospheric: haze and ground fog by time and weather. "
     "Volumetric: adds swamp mist and light shafts.",
     "Faithful\0" "Atmospheric\0" "Volumetric\0", true, {0, 0, 1, 2, 2}},
    {"fog_volume_quality", kCategories[5], "Volumetric fog quality",
     "Detail of volumetric fog (Volumetric fog only).", "Low\0" "High\0", true, {0, 0, 0, 0, 1}},
    {"sun_shafts", kCategories[5], "Sun shafts",
     "Beams of sunlight through trees, fog and mist. Simple is cheap.",
     "Off\0" "Simple\0" "Volumetric\0" "Both\0", true, {0, 0, 1, 2, 3}},
    {"fog_strength", kCategories[5], "Fog strength",
     "How thick the added haze and mist are.", nullptr, false, {0, 0, 0, 0, 0}},
    {"weather_wind_variation", kCategories[5], "Changing wind",
     "Wind changes with time and weather instead of staying steady.",
     nullptr, true, {0, 1, 1, 1, 1}},
    // Effects & Particles
    {"bloom", kCategories[6], "Bloom",
     "Soft glow around bright light: sun, lava, fire and magic.",
     "Off\0" "Low\0" "High\0", true, {0, 0, 1, 1, 2}},
    {"depth_of_field", kCategories[6], "Depth of field",
     "Blurs the far background when the camera is tilted toward the horizon. "
     "The steep gameplay view stays sharp. High gives a smoother blur. Off by default; no preset turns it on.",
     "Off\0" "Low\0" "High\0", false, {0, 0, 0, 0, 0}},
    {"depth_of_field_strength", kCategories[6], "Depth of field strength",
     "How strong the background blur is and how close behind the focus it starts. "
     "1 is subtle, 3 is strongly cinematic.", nullptr, false, {0, 0, 0, 0, 0}},
    {"ambient_particles", kCategories[6], "Ambient particles",
     "Pollen, falling leaves, dust, embers and fireflies.",
     "Off\0" "Low\0" "High\0", true, {0, 0, 1, 1, 2}},
    {"wind_trails", kCategories[6], "Wind streaks",
     "Faint streaks that trace strong gusts.", "Off\0" "Normal\0" "Dense\0", true, {0, 0, 1, 1, 2}},
    {"dune_wisps", kCategories[6], "Dune sand tendrils",
     "Thin tendrils of sand blowing off the dune crests in the desert, in the wind direction.",
     "Off\0" "Normal\0" "Dense\0", true, {0, 0, 1, 1, 2}},
    {"tumbleweeds", kCategories[6], "Tumbleweeds",
     "Balls of dry twigs roll with the wind over the Suslanger desert.", nullptr, true, {0, 1, 1, 1, 1}},
    {"soft_particles", kCategories[6], "Soft particles",
     "Fire, smoke, magic and dust fade out where they meet the ground, walls and objects instead of cutting a hard line. "
     "0 turns it off.", nullptr, true, {0.f, .5f, .5f, .5f, .5f}},
    // Fire burn: Low off; Medium and up on (settings_version 10).
    {"fire_burn", kCategories[6], "Fire burns the land",
     "Fireballs, fire walls and lightning that reaches the ground ignite grass and trees: foliage burns away, trunks and stumps "
     "stay and turn sooty, and the ground chars. Only the picture changes; loading an area resets it. Direct3D 12 renderer.",
     nullptr, true, {0, 0, 1, 1, 1}},
    {"fire_burn_structures", kCategories[6], "Fire chars structures",
     "With fire burning the land: straw huts, tents, fences and light wood burn black and pass the fire on; heavier wood "
     "and buildings char; stone and metal only take soot. Structures keep their shape and gameplay. Direct3D 12 renderer.",
     nullptr, false, {1, 1, 1, 1, 1}},
    // Fur and hair strands are separate choices (user decision 2026-12-01,
    // settings_version 15): either can be turned off alone.
    {"fur_mode", kCategories[6], "Creature fur and fur armour",
     "Furry creatures get layered fur, and fur armour and clothing grow fur strands.", "Off\0" "On\0", true, {0, 0, 1, 1, 1}},
    {"hair_strands", kCategories[6], "Hair strands",
     "Characters get hair strands grown from the scalp instead of flat hair meshes.", "Off\0" "On\0", true, {0, 0, 0, 1, 1}},
    {"precipitation", kCategories[6], "Rain and snow",
     "Rain streaks and snowflakes drawn by the renderer. Higher levels draw denser rain; Off draws no rain or snow.",
     "Off\0" "Low\0" "Medium\0" "High\0" "Ultra\0", true, {1, 1, 2, 3, 4}},
    // Lowest off (user, 2026-11-22): rain and snow still fall; the ground
    // stays dry and bare (settings_version 14).
    {"precipitation_surface", kCategories[6], "Snow cover and wet ground",
     "Snow settles on the ground, roofs and trees, rain leaves a wet sheen, and units leave tracks in snow and soft sand. "
     "Off: rain and snow still fall, the ground stays dry and bare.",
     nullptr, true, {0, 1, 1, 1, 1}},
    {"precip_strength", kCategories[6], "Rain and snow strength",
     "Varies: each shower is light, medium or heavy. Only the picture changes; the game's weather is the same.",
     "Varies\0" "Light\0" "Medium\0" "Heavy\0", false, {0, 0, 0, 0, 0}},
    {"effect_distance", kCategories[6], "Effect distance (m)",
     "How far campfires, torches, particle sources, lights and lightning are kept. 100 is the game's own range; "
     "never beyond the draw distance.", nullptr, true, {100, 100, 200, 300, 500}},
    // World
    {"neighbour_maps", kCategories[7], "Neighbouring maps",
     "Shows the land beyond the map edge (scenery only).", nullptr, true, {0, 0, 1, 1, 1}},
    {"draw_distance", kCategories[7], "Draw distance (m)",
     "How far terrain, objects and neighbouring land are drawn. The far edge fades into the sky or fog. "
     "Shorter is faster and loads less of the neighbouring maps.",
     nullptr, true, {100, 100, 200, 300, 500}},
    {"neighbour_fog_range", kCategories[7], "Neighbour haze depth",
     "How deep the haze over neighbouring land is. Higher shows more of it, up to the draw distance.",
     nullptr, false, {0, 0, 0, 0, 0}},
    // Critters: the level, then one row per type (kCritterTypeSettings: the
    // on/off switch; draw_player_setting adds its spawn weight beside it).
    {"critters", kCategories[9], "Critters",
     "Small animals and birds that react to your party.",
     "Off\0" "Low\0" "High\0", true, {1, 1, 1, 2, 2}},
#define CRITTER_TYPE_ROW(i) {kCritterTypeSettings[i].key, kCategories[9], kCritterTypeSettings[i].label, \
                             kCritterTypeSettings[i].tooltip, nullptr, false, {1, 1, 1, 1, 1}}
    CRITTER_TYPE_ROW(0), CRITTER_TYPE_ROW(1), CRITTER_TYPE_ROW(2), CRITTER_TYPE_ROW(3), CRITTER_TYPE_ROW(4),
    CRITTER_TYPE_ROW(5), CRITTER_TYPE_ROW(6), CRITTER_TYPE_ROW(7), CRITTER_TYPE_ROW(8), CRITTER_TYPE_ROW(9),
    CRITTER_TYPE_ROW(10), CRITTER_TYPE_ROW(11), CRITTER_TYPE_ROW(12), CRITTER_TYPE_ROW(13), CRITTER_TYPE_ROW(14),
    CRITTER_TYPE_ROW(15), CRITTER_TYPE_ROW(16), CRITTER_TYPE_ROW(17), CRITTER_TYPE_ROW(18),
#undef CRITTER_TYPE_ROW
    // Interface & Cursor (the menu language has its own section at the top)
    {"world_map_previews", kCategories[8], "World map previews",
     "Show each world-map section with a miniature of its selected terrain and static scenery while keeping native labels, markers and clicks. The first opening prepares the map resources.", nullptr, false, {0, 0, 0, 0, 0}},
    {"hud_fade_duration", kCategories[8], "HUD fade-out duration (ms)",
     "Shared fade-out duration for every widget after the idle delay. 0 fades instantly.", nullptr, false, {}},
    {"hud_fade_in_duration", kCategories[8], "HUD fade-in duration (ms)",
     "Shared fade-in duration on hover or meaningful updates. 0 restores visibility instantly; repeated updates keep the fade moving.", nullptr, false, {}},
    {"hud_fade_delay", kCategories[8], "HUD idle time before fade-out (ms)",
     "Time without hover or meaningful updates before fading out. A fade-in finishes first, including at 0 idle time.", nullptr, false, {}},
    {"spell_bar_auto_fade", kCategories[8], "Spell bar: auto fade",
     "Fade after the configured idle time. Hover or meaningful updates fade it in; animation alone does not count.", nullptr, false, {}},
    {"spell_bar_fade_transparency", kCategories[8], "Spell bar: faded transparency (%)",
     "Transparency reached when this widget fades. 0 stays visible; 100 hides it until hover or update.", nullptr, false, {}},
    {"ability_bar_auto_fade", kCategories[8], "Ability bar: auto fade",
     "Fade after the configured idle time. Hover or meaningful updates fade it in; animation alone does not count.", nullptr, false, {}},
    {"ability_bar_fade_transparency", kCategories[8], "Ability bar: faded transparency (%)",
     "Transparency reached when this widget fades. 0 stays visible; 100 hides it until hover or update.", nullptr, false, {}},
    {"minimap_auto_fade", kCategories[8], "Minimap: auto fade",
     "Fade after the configured idle time. Hover or meaningful updates fade it in; animation alone does not count.", nullptr, false, {}},
    {"minimap_fade_transparency", kCategories[8], "Minimap: faded transparency (%)",
     "Transparency reached when this widget fades. 0 stays visible; 100 hides it until hover or update.", nullptr, false, {}},
    {"character_info_auto_fade", kCategories[8], "Character info: auto fade",
     "Fade after the configured idle time. Hover or meaningful updates fade it in; animation alone does not count.", nullptr, false, {}},
    {"character_info_fade_transparency", kCategories[8], "Character info: faded transparency (%)",
     "Transparency reached when this widget fades. 0 stays visible; 100 hides it until hover or update.", nullptr, false, {}},
    {"portraits_auto_fade", kCategories[8], "Character portraits: auto fade",
     "Fade after the configured idle time. Hover or meaningful updates fade it in; animation alone does not count.", nullptr, false, {}},
    {"portraits_fade_transparency", kCategories[8], "Character portraits: faded transparency (%)",
     "Transparency reached when this widget fades. 0 stays visible; 100 hides it until hover or update.", nullptr, false, {}},
    {"weapon_switcher_auto_fade", kCategories[8], "Weapon switcher: auto fade",
     "Fade after the configured idle time. Hover or meaningful updates fade it in; animation alone does not count.", nullptr, false, {}},
    {"weapon_switcher_fade_transparency", kCategories[8], "Weapon switcher: faded transparency (%)",
     "Transparency reached when this widget fades. 0 stays visible; 100 hides it until hover or update.", nullptr, false, {}},
    {"quick_items_auto_fade", kCategories[8], "Quick items: auto fade",
     "Fade after the configured idle time. Hover or meaningful updates fade it in; animation alone does not count.", nullptr, false, {}},
    {"quick_items_fade_transparency", kCategories[8], "Quick items: faded transparency (%)",
     "Transparency reached when this widget fades. 0 stays visible; 100 hides it until hover or update.", nullptr, false, {}},
    {"message_panel_auto_fade", kCategories[8], "Loot and quest messages: auto fade",
     "Fade after the configured idle time. Hover or meaningful updates fade it in; animation alone does not count.", nullptr, false, {}},
    {"message_panel_fade_transparency", kCategories[8], "Loot and quest messages: faded transparency (%)",
     "Transparency reached when this widget fades. 0 stays visible; 100 hides it until hover or update.", nullptr, false, {}},
    {"stance_auto_fade", kCategories[8], "Current stance: auto fade",
     "Fade after the configured idle time. Hover or meaningful updates fade it in; animation alone does not count.", nullptr, false, {}},
    {"stance_fade_transparency", kCategories[8], "Current stance: faded transparency (%)",
     "Transparency reached when this widget fades. 0 stays visible; 100 hides it until hover or update.", nullptr, false, {}},
    {"game_speed_auto_fade", kCategories[8], "Game speed and time: auto fade",
     "Fade after the configured idle time. Hover or meaningful updates fade it in; animation alone does not count.", nullptr, false, {}},
    {"game_speed_fade_transparency", kCategories[8], "Game speed and time: faded transparency (%)",
     "Transparency reached when this widget fades. 0 stays visible; 100 hides it until hover or update.", nullptr, false, {}},
    {"stance_scale", kCategories[8], "Current stance: scale (%)",
     "Individual scale multiplied by global UI scale. Fixed in the screen corner, independent of HUD width.", nullptr, false, {}},
    {"game_speed_scale", kCategories[8], "Game speed and time: scale (%)",
     "Individual scale multiplied by global UI scale. Fixed in the screen corner, independent of HUD width.", nullptr, false, {}},
    {"ui_scale", kCategories[8], "HUD scale (%)",
     "Size of the in-mission HUD, from 50% to 120%. Changes immediately, including clickable areas. "
     "Menus, inventory and shops keep their size.", nullptr, false, {100, 100, 100, 100, 100}},
    {"combat_text_scale", kCategories[8], "Combat text scale (%)",
     "Independent size of damage numbers and floating combat indicators, including backstab and critical hits. Applies immediately.", nullptr, false, {}},
    {"spell_bar_direction", kCategories[8], "Spell icon alignment",
     "Layout direction of the spell icons. Each icon keeps its quick-slot binding and stays upright.",
     "Bottom to top\0" "Top to bottom\0" "Left to right\0" "Right to left\0", false, {}},
    {"ability_bar_direction", kCategories[8], "Ability icon alignment",
     "Layout direction of follow, steal and the other ability icons. Each keeps its original action.",
     "Bottom to top\0" "Top to bottom\0" "Left to right\0" "Right to left\0", false, {}},
    {"portrait_direction", kCategories[8], "Character portrait alignment",
     "Original centered layout or a vertical/horizontal row. Portraits, bars and click targets move together.",
     "Centered (original)\0" "Top to bottom\0" "Bottom to top\0" "Left to right\0" "Right to left\0", false, {}},
    {"message_panel_text_scale", kCategories[8], "Info panel text scale (%)",
     "Size of loot and quest text. Panel resizing changes wrapping; global HUD scale multiplies this size.", nullptr, false, {}},
    {"portrait_head", kCategories[8], "Party portraits: real head",
     "The party portraits show each member's own head and hair, with the same hair, materials and expressions as in the world, "
     "instead of the baked portrait faces.", nullptr, true, {0, 1, 1, 1, 1}},
    {"portrait_helmet", kCategories[8], "Party portraits: helmet",
     "Portraits wear the helmet the member wears. Off (the original look) shows the bare head and hair.", nullptr, false, {0, 0, 0, 0, 0}},
    {"hud_width", kCategories[8], "HUD width",
     "On ultrawide screens, keeps the map, portrait, spells and weapons within a 16:9 or 21:9 area "
     "around the centre instead of at the far edges. Applies after restarting the game.",
     "Full width\0" "21:9\0" "16:9\0", false, {0, 0, 0, 0, 0}},
    {"pillarbox_fill", kCategories[8], "Pillarbox fill",
     "Loading screens and movies made for another screen shape keep their shape; the bars beside them "
     "are black or a soft blur of the same picture.",
     "Black\0" "Blurred\0", false, {1, 1, 1, 1, 1}},
    {"camp_ui_layout", kCategories[8], "Camp layout",
     "Switch the open camp between the original UI comparison and the wide inventory grid. "
     "Keeps the current mode and transaction; no restart is needed. The wide grid needs a 16:9 or wider display.",
     "Original UI (comparison)\0" "Wide grid\0", false, {1, 1, 1, 1, 1}},
    {"cursor_scale", kCategories[8], "Cursor size (%)",
     "Size of the mouse cursor.", nullptr, false, {0, 0, 0, 0, 0}},
    {"camera_pan_smoothing", kCategories[8], "Camera pan smoothing (experimental)",
     "Smooths horizontal camera panning. Off by default. Requires compatible camera controls; "
     "unavailable if another component owns the same updates. "
     "Camera cuts may briefly slide. Turn off if loads, camera cuts or picking look wrong.",
     nullptr, false, {0, 0, 0, 0, 0}},
    {"confine_cursor", kCategories[8], "Keep cursor in the window",
     "The cursor cannot leave the game window while it has focus.", nullptr, false, {0, 0, 0, 0, 0}},
    {"highlight_briefing", kCategories[8], "Highlight briefing characters",
     "On the base screen, characters with something to say glow.", nullptr, false, {0, 0, 0, 0, 0}},
    {"highlight_selected", kCategories[8], "Highlight selected characters",
     "Your selected characters glow.", nullptr, false, {0, 0, 0, 0, 0}},
    {"highlight_hover_characters", kCategories[8], "Highlight characters under the cursor",
     "The character the cursor would act on glows softly.", nullptr, false, {0, 0, 0, 0, 0}},
    {"highlight_hover_objects", kCategories[8], "Highlight objects under the cursor",
     "Chests, levers, traps and corpses under the cursor glow softly.",
     nullptr, false, {0, 0, 0, 0, 0}},
    {"highlight_alt", kCategories[8], "Highlight interactables while Alt is held",
     "Levers, chests, traps, loot on the ground and corpses show through walls while Alt is held.",
     nullptr, false, {0, 0, 0, 0, 0}},
};

static_assert(std::size(kCritterTypeSettings) == 19, "add a CRITTER_TYPE_ROW for the new critter type");

// The rows of kSettings that read differently before settings_version 1 (the
// table of accepted candidate-66), kept only for the migration: a file saved
// on an old preset gets that preset's current values. in_preset false: the
// row was not in the old table.
struct PresetRowBeforeVersion1 { const char* key; bool in_preset; float values[kGraphicsPresetCount]; };
constexpr PresetRowBeforeVersion1 kPresetRowsBeforeVersion1[] = {
    {"shadow_close_cascades", true, {2, 2, 3, 3, 3}},
    {"ground_cover", true, {0, 0, 1, 2, 3}},
    {"ground_cover_distance", true, {100, 100, 100, 200, 300}},
    {"depth_of_field", true, {0, 0, 1, 2, 2}},
    {"precipitation", false, {0, 0, 0, 0, 0}},
};

// Rows added to the preset table by settings_version 2: an older file saved
// on a named preset never held them (shadow_neighbour_casters, candidate-72).
constexpr PresetRowBeforeVersion1 kPresetRowsBeforeVersion2[] = {
    {"shadow_neighbour_casters", false, {0, 0, 0, 0, 0}},
};

// settings_version 4 split terrain_quality Low/High into Low/Medium/High;
// migrate_settings has already moved an older file's value up one step (old
// Low is Medium, old High is High) when the preset is detected.
constexpr PresetRowBeforeVersion1 kPresetRowsBeforeVersion4[] = {
    {"terrain_quality", true, {1, 1, 1, 2, 2}},
};

// settings_version 5 put material_quality and fur_mode into the presets: an
// older file saved on a named preset held their defaults, not a choice.
constexpr PresetRowBeforeVersion1 kPresetRowsBeforeVersion5[] = {
    {"material_quality", false, {2, 2, 2, 2, 2}},
    {"fur_mode", false, {0, 0, 0, 0, 0}},
};

// settings_version 5's migration re-applied a named preset (Low: fur_mode 0)
// and then reset fur_mode's old default 0 to the new default 2, so a file
// saved at 5 on a named preset holds full fur there, not a choice (tester
// report 2026-11-05: fur on at Low). Version 6 matches such a file without it.
constexpr PresetRowBeforeVersion1 kPresetRowsBeforeVersion6[] = {
    {"fur_mode", false, {0, 0, 0, 0, 0}},
};

// settings_version 8 put dune_wisps into the presets: an older file
// saved on a named preset never held it.
constexpr PresetRowBeforeVersion1 kPresetRowsBeforeVersion8[] = {
    {"dune_wisps", false, {0, 0, 0, 0, 0}},
};

// settings_version 9 put tree_detail_distance into the presets: an
// older file saved on a named preset never held it.
constexpr PresetRowBeforeVersion1 kPresetRowsBeforeVersion9[] = {
    {"tree_detail_distance", false, {0, 0, 0, 0, 0}},
};

// settings_version 10 put fire_burn into the presets (Low off, Medium
// and up on): an older file saved on a named preset held it off, the old
// default, not a choice.
constexpr PresetRowBeforeVersion1 kPresetRowsBeforeVersion10[] = {
    {"fire_burn", false, {0, 0, 0, 0, 0}},
};

// settings_version 13 put the extras Low and Lowest still paid for into the
// presets: an older file saved on a named
// preset held their defaults, not a choice. hosted_plants is a new option.
// settings_version 14 put precipitation_surface (a new option) into the
// presets (Lowest off): an older file saved on a named preset held its default.
constexpr PresetRowBeforeVersion1 kPresetRowsBeforeVersion14[] = {
    {"precipitation_surface", false, {0, 0, 0, 0, 0}},
};

// settings_version 15 split fur_mode (0 off, 1 creature fur and fur armour,
// 2 also hair strands) into fur_mode (off/on) and hair_strands (off/on).
constexpr PresetRowBeforeVersion1 kPresetRowsBeforeVersion15[] = {
    {"fur_mode", true, {0, 0, 1, 2, 2}},
    {"hair_strands", false, {0, 0, 0, 0, 0}},
};

constexpr PresetRowBeforeVersion1 kPresetRowsBeforeVersion13[] = {
    {"ground_cover_shadows", false, {0, 0, 0, 0, 0}},
    {"hosted_plants", false, {0, 0, 0, 0, 0}},
    {"tree_sway", false, {0, 0, 0, 0, 0}},
    {"weather_wind_variation", false, {0, 0, 0, 0, 0}},
    {"tumbleweeds", false, {0, 0, 0, 0, 0}},
    {"soft_particles", false, {0, 0, 0, 0, 0}},
    {"portrait_head", false, {0, 0, 0, 0, 0}},
    {"water_simple", false, {0, 0, 0, 0, 0}},
};

bool option_matches(const RendererOption& option, float value) noexcept {
    switch (option.type) {
    case RendererOptionType::boolean: return option.boolean_value == (value != 0.0f);
    case RendererOptionType::integer: return option.integer_value == static_cast<int>(std::lround(value));
    case RendererOptionType::floating_point: return std::fabs(option.floating_value - value) < 1e-4f;
    }
    return false;
}

} // namespace

namespace {
// THE ray tracing preset table: Off, Low, Medium, High. High is every option
// at the value the full set was accepted with.
// No tier needs Ray Reconstruction: the sun term and the occlusion have their
// own history, the water rays are mirror rays, and the lamp and bounce light
// run without it (user decision 2026-11-15 on laptop j227). Off turns the ray traced
// terms off and leaves the knobs at their registered defaults, so a fresh
// eid3d11.ini reads as Off and turning one term on from Off starts there.
// As with the graphics presets, a preset only writes these options; the
// options are what the renderer reads, and the preset is detected from them.
// No preset reads or writes upscaling, Ray Reconstruction or frame
// generation: Ultra, which was High's options at
// DLAA and told apart by the upscaler, is folded into High.
// rt_ray_reconstruction is not a row: it costs
// ~13 ms GPU at Medium/High (DLSS Quality) and ~27 ms at DLAA on a 3070 at
// 2560x1600, so it is the player's own toggle, off by default.
constexpr RtQualityRow kRtQualityRows[] = {
    {"rt_sun_shadows",              {0, 1, 1, 1}},
    {"rt_ambient_occlusion",        {0, 1, 1, 1}},
    {"rt_reflections",              {0, 1, 1, 1}},
    {"rt_reflection_surfaces",      {1, 0, 0, 1}},  // off: water only
    {"rt_indirect_light",           {0, 0, 1, 1}},
    {"rt_direct_lights",            {0, 0, 1, 1}},
    {"rt_indirect_resolution",      {0, 1, 0, 0}},  // 0: half of the render size a side, 1: a quarter (Low: occlusion rays only)
    {"rt_indirect_visibility",      {1, 0, 0, 1}},  // the final visibility ray
    {"rt_indirect_spatial_samples", {2, 0, 1, 2}},
};
} // namespace

const RtQualityRow* rt_quality_rows(std::size_t& count) noexcept {
    count = std::size(kRtQualityRows);
    return kRtQualityRows;
}

bool rt_scene_wanted(const RendererConfig& config) noexcept {
    for (const char* key : {"rt_sun_shadows", "rt_direct_lights", "rt_indirect_light", "rt_ambient_occlusion", "rt_reflections"}) {
        const RendererOption* option = config.find(key);
        if (option && option->type == RendererOptionType::boolean && option->boolean_value) return true;
    }
    return false;
}

RtQuality detect_rt_quality(const RendererConfig& config) noexcept {
    if (!rt_scene_wanted(config)) return RtQuality::off;
    const RendererOption* options[std::size(kRtQualityRows)]{};
    for (std::size_t n = 0; n < std::size(kRtQualityRows); ++n) options[n] = config.find(kRtQualityRows[n].key);
    for (int tier = static_cast<int>(RtQuality::low); tier <= static_cast<int>(RtQuality::high); ++tier) {
        bool matches = true;
        for (std::size_t n = 0; n < std::size(kRtQualityRows) && matches; ++n)
            matches = !options[n] || option_matches(*options[n], kRtQualityRows[n].values[tier]);
        if (matches) return static_cast<RtQuality>(tier);
    }
    return RtQuality::custom;
}

RtQuality migrate_rt_quality(RendererConfig& config) noexcept {
    const RendererOption* option = config.find("rt_quality");
    if (!option || option->type != RendererOptionType::integer) return RtQuality::custom;
    // The stored numbering of those builds: 0 Off .. 3 High, 4 Ultra (now High), 5 Custom.
    const int stored = std::clamp(option->integer_value, 0, 5);
    const RtQuality saved = stored >= 5 ? RtQuality::custom : stored == 4 ? RtQuality::high : static_cast<RtQuality>(stored);
    if (saved != RtQuality::custom) select_rt_quality(config, saved);
    config.reset_to_default("rt_quality");
    return saved;
}

void select_rt_quality(RendererConfig& config, RtQuality tier) noexcept {
    if (tier == RtQuality::custom) return;
    const int index = static_cast<int>(tier);
    for (const auto& row : kRtQualityRows) {
        const RendererOption* option = config.find(row.key);
        if (!option) continue;
        if (option->type == RendererOptionType::boolean) config.set_boolean(row.key, row.values[index] != 0.0f);
        else if (option->type == RendererOptionType::integer)
            config.set_integer(row.key, static_cast<int>(std::lround(row.values[index])));
    }
}

const char* graphics_preset_name(GraphicsPreset preset) noexcept {
    switch (preset) {
    case GraphicsPreset::lowest: return "Lowest";
    case GraphicsPreset::low: return "Low";
    case GraphicsPreset::medium: return "Medium";
    case GraphicsPreset::high: return "High";
    case GraphicsPreset::ultra: return "Ultra";
    default: return "Custom";
    }
}

const char* graphics_preset_summary(GraphicsPreset preset) noexcept {
    switch (preset) {
    case GraphicsPreset::lowest: return "Lightest. For weak integrated graphics: Low without sun shadows and without grass. "
                                        "If it is still slow, lower the render scale.";
    case GraphicsPreset::low: return "Light. For older and entry-level cards: original sky and fog, grass only nearby, "
                                     "simple shadows.";
    case GraphicsPreset::medium: return "Balanced for mid-range cards: most effects at their low levels.";
    case GraphicsPreset::high: return "The intended look. For recent mid to high-end cards.";
    case GraphicsPreset::ultra: return "Everything at its highest level. For high-end cards.";
    default: return "Your own selection of advanced options.";
    }
}

const PlayerGraphicsSetting* player_graphics_settings(std::size_t& count) noexcept {
    count = std::size(kSettings);
    return kSettings;
}

const char* const* player_graphics_categories(std::size_t& count) noexcept {
    count = std::size(kCategories);
    return kCategories;
}

std::size_t apply_graphics_preset(RendererConfig& config, GraphicsPreset preset) noexcept {
    if (preset == GraphicsPreset::custom) return 0;
    const auto index = static_cast<std::size_t>(preset);
    std::size_t applied = 0;
    for (const auto& setting : kSettings) {
        if (!setting.in_preset) continue;
        const RendererOption* option = config.find(setting.key);
        if (!option) continue;
        const float value = setting.values[index];
        bool set = false;
        switch (option->type) {
        case RendererOptionType::boolean: set = config.set_boolean(setting.key, value != 0.0f); break;
        case RendererOptionType::integer: set = config.set_integer(setting.key, static_cast<int>(std::lround(value))); break;
        case RendererOptionType::floating_point: set = config.set_floating_point(setting.key, value); break;
        }
        applied += set ? 1u : 0u;
    }
    return applied;
}

namespace {
GraphicsPreset detect_preset(const RendererConfig& config, int saved_version) noexcept {
    for (int index = 0; index < kGraphicsPresetCount; ++index) {
        bool matches = true;
        for (const auto& setting : kSettings) {
            bool in_preset = setting.in_preset;
            const float* values = setting.values;
            if (saved_version < 1)
                for (const auto& row : kPresetRowsBeforeVersion1)
                    if (std::strcmp(row.key, setting.key) == 0) { in_preset = row.in_preset; values = row.values; }
            if (saved_version < 2)
                for (const auto& row : kPresetRowsBeforeVersion2)
                    if (std::strcmp(row.key, setting.key) == 0) { in_preset = row.in_preset; values = row.values; }
            if (saved_version < 4)
                for (const auto& row : kPresetRowsBeforeVersion4)
                    if (std::strcmp(row.key, setting.key) == 0) { in_preset = row.in_preset; values = row.values; }
            if (saved_version < 5)
                for (const auto& row : kPresetRowsBeforeVersion5)
                    if (std::strcmp(row.key, setting.key) == 0) { in_preset = row.in_preset; values = row.values; }
            if (saved_version < 6)
                for (const auto& row : kPresetRowsBeforeVersion6)
                    if (std::strcmp(row.key, setting.key) == 0) { in_preset = row.in_preset; values = row.values; }
            if (saved_version < 8)
                for (const auto& row : kPresetRowsBeforeVersion8)
                    if (std::strcmp(row.key, setting.key) == 0) { in_preset = row.in_preset; values = row.values; }
            if (saved_version < 9)
                for (const auto& row : kPresetRowsBeforeVersion9)
                    if (std::strcmp(row.key, setting.key) == 0) { in_preset = row.in_preset; values = row.values; }
            if (saved_version < 10)
                for (const auto& row : kPresetRowsBeforeVersion10)
                    if (std::strcmp(row.key, setting.key) == 0) { in_preset = row.in_preset; values = row.values; }
            if (saved_version < 13)
                for (const auto& row : kPresetRowsBeforeVersion13)
                    if (std::strcmp(row.key, setting.key) == 0) { in_preset = row.in_preset; values = row.values; }
            if (saved_version < 14)
                for (const auto& row : kPresetRowsBeforeVersion14)
                    if (std::strcmp(row.key, setting.key) == 0) { in_preset = row.in_preset; values = row.values; }
            if (saved_version < 15)
                for (const auto& row : kPresetRowsBeforeVersion15)
                    if (std::strcmp(row.key, setting.key) == 0) { in_preset = row.in_preset; values = row.values; }
            if (!in_preset) continue;
            const RendererOption* option = config.find(setting.key);
            if (option && !option_matches(*option, values[index])) { matches = false; break; }
        }
        if (matches) return static_cast<GraphicsPreset>(index);
    }
    return GraphicsPreset::custom;
}
} // namespace

GraphicsPreset detect_graphics_preset(const RendererConfig& config) noexcept {
    return detect_preset(config, 15); // the current table
}

bool graphics_preset_row(const char* key) noexcept {
    for (const auto& setting : kSettings)
        if (std::strcmp(setting.key, key) == 0) return setting.in_preset;
    return false;
}

GraphicsPreset reapply_graphics_preset_before(RendererConfig& config, int saved_version) noexcept {
    const GraphicsPreset preset = detect_preset(config, saved_version);
    if (preset == GraphicsPreset::custom) return preset;
    apply_graphics_preset(config, preset);
    // A row that has left the preset (depth_of_field) held the old preset's
    // value, not a player choice: back to its default.
    if (saved_version < 1) for (const auto& row : kPresetRowsBeforeVersion1) {
        if (!row.in_preset) continue;
        const auto current = std::find_if(std::begin(kSettings), std::end(kSettings),
            [&](const PlayerGraphicsSetting& setting) { return std::strcmp(setting.key, row.key) == 0; });
        if (current != std::end(kSettings) && !current->in_preset) config.reset_to_default(row.key);
    }
    return preset;
}

GraphicsPreset suggest_graphics_preset(bool integrated, bool modern, std::uint64_t video_memory_bytes) noexcept {
    constexpr std::uint64_t mib = 1024ull * 1024ull;
    // Every iGPU gets Lowest: its budget is a share of system memory, so the
    // size cannot tell a weak one from a strong one; a stronger one moves up.
    if (integrated) return GraphicsPreset::lowest;
    // Older discrete cards (GTX 10 and 16, Radeon before RX 6000) start on
    // Low whatever their memory: an 8 GB GTX 1070 is not a High card (user
    // decision 2026-11-21, "start on low").
    if (!modern) return GraphicsPreset::low;
    if (video_memory_bytes < 1800 * mib) return GraphicsPreset::low;  // 2 GB class
    if (video_memory_bytes < 6 * 1024 * mib) return GraphicsPreset::medium;  // 3-6 GB class
    if (video_memory_bytes < 13 * 1024 * mib + 512 * mib) return GraphicsPreset::high;  // 8-12 GB class
    return GraphicsPreset::ultra;  // 16 GB and up
}

PresentationSettings presentation_settings(const RendererConfig& config, bool developer) noexcept {
    PresentationSettings result{};
    if (developer) return result;
    if (const auto* vsync = config.find("vsync"); vsync && vsync->type == RendererOptionType::boolean)
        result.sync_interval = vsync->boolean_value ? 1u : 0u;
    if (const auto* limit = config.find("frame_limit"); limit && limit->type == RendererOptionType::integer)
        result.frame_limit = limit->integer_value > 0 ? limit->integer_value : 0;
    return result;
}

static_assert(std::size(kFrameLimitChoices) == kFrameLimitChoiceCount, "frame-limit choices");

int frame_limit_choice(int fps) noexcept {
    for (int index = 0; index < kFrameLimitChoiceCount; ++index)
        if (kFrameLimitChoices[index] == fps) return index;
    return kFrameLimitChoiceCount;
}

DisplaySettings read_display_settings(const wchar_t* ini_path) noexcept {
    DisplaySettings result{};
    if (!ini_path || !*ini_path) return result;
    const auto read = [ini_path](const wchar_t* key) {
        return static_cast<int>(GetPrivateProfileIntW(L"graphics", key, 0, ini_path));
    };
    result.mode = read(L"display_mode") == 1 ? DisplayMode::windowed : DisplayMode::borderless;
    result.window_width = (std::max)(0, read(L"window_width"));
    result.window_height = (std::max)(0, read(L"window_height"));
    // Borderless uses the size since settings_version 17 (migrate_settings).
    if (result.mode == DisplayMode::borderless &&
        GetPrivateProfileIntW(L"setup", L"settings_version", 0, ini_path) < 17)
        result.window_width = result.window_height = 0;
    return result;
}

ClientSize borderless_render_size(const DisplaySettings& settings, int output_width, int output_height) noexcept {
    if (settings.mode != DisplayMode::borderless || settings.window_width <= 0 || settings.window_height <= 0 ||
        output_width <= 0 || output_height <= 0) return {};
    // At least a third of the output per side, the upscalers' own limit.
    const double scale = std::clamp((std::min)(double(settings.window_width) / output_width,
                                               double(settings.window_height) / output_height), 1.0 / 3, 1.0);
    return {(std::max)(1, int(output_width * scale + .5)), (std::max)(1, int(output_height * scale + .5))};
}

ClientSize windowed_client_size(const DisplaySettings& settings, int monitor_width, int monitor_height,
                                int max_client_width, int max_client_height) noexcept {
    const bool native = settings.window_width <= 0 || settings.window_height <= 0;
    ClientSize size{native ? monitor_width : settings.window_width,
                    native ? monitor_height : settings.window_height};
    size.width = (std::max)(1, (std::min)(size.width, max_client_width));
    size.height = (std::max)(1, (std::min)(size.height, max_client_height));
    return size;
}

bool renderer_developer_mode() noexcept {
    char value[8]{};
    const DWORD length = GetEnvironmentVariableA("EI_RENDERER_DEVELOPER", value, sizeof(value));
    return length > 0 && length < sizeof(value) && !(value[0] == '0' && value[1] == '\0');
}

} // namespace owned
