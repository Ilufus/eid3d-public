# Settings and test views for modders

EID3D keeps all its settings in `eid3d11.ini` next to `ddraw.dll` (the
`game.exe` folder). It uses no registry settings. This page lists what a
modder needs to test data: the settings window, the developer views, the
material view, and the capture keys.

## Keys

| Key | What it does |
|---|---|
| F10 | Opens or closes the player settings window. |
| Shift+F10 | Cycles the developer views: hidden, monitor, configuration. Does nothing unless `[overlay] developer_views=true` is set (see below). |
| F11 | Captures the next frame, pass by pass. |
| Shift+F11 | Captures a frame and packs it with the logs into a diagnostics zip. |
| Ctrl+F11 | Freezes or unfreezes the culling camera (a developer tool). |

When the environment variable `EI_RENDERER_DEVELOPER` is set (to anything
other than `0`), F10 and Shift+F10 swap roles: F10 cycles the developer views
and Shift+F10 opens the player settings.

## The F10 settings window

The player window holds the preset slider (Lowest, Low, Medium, High,
Ultra), the language, and two tabs, **Graphics** and **Interface**, with the
player options grouped by category. If `game.exe` runs without 4 GB memory
mode, the window offers a button to enable it (restart required).

The material view and other diagnostic options are not in this window; they
are in the developer views.

## Developer views

Add this to `eid3d11.ini` (with the game closed):

```ini
[overlay]
developer_views=true
```

Then Shift+F10 cycles:

1. **hidden**;
2. **monitor**: a compact performance read-out;
3. **configuration**: the renderer window with the tabs Performance,
   Graphics, Interface, Diagnostics, Resources and Attribution markers.

The Graphics tab lists every registered option grouped by section
("Materials", "Shadows", "Graphics" and so on), with a search box. Options in
the group "Diagnostics" have their own tab. "Apply and save" writes the
values to `eid3d11.ini`.

Without `developer_views=true`, the saved developer view is reset to hidden at
every start, and Shift+F10 does nothing.

## Testing material maps: the material view

The option `material_view` (Graphics tab, group "Materials", "Material view")
replaces the shaded image with one material channel:

| Value | Shows |
|---|---|
| 0 | Normal shading |
| 1 | Roughness (dark = glossy, light = rough) |
| 2 | Metal (white = metal; **magenta = a lit unit without a material profile**) |
| 3 | Dielectric F0 (red), sheen (green), crevice occlusion (blue) |

It can also be set directly in the ini:

```ini
[graphics]
material_view=2
```

Material data is read once at game start, so restart after changing
`eid3d_materials` files. `material_quality` must be above 0 for unit
materials to be applied.

## eid3d11.ini format

```ini
[overlay]
mode=hidden
debug_resource_view=disabled
developer_views=true

[setup]
settings_version=...

[graphics]
material_view=0
...
```

- Lines starting with `;` or `#` are comments. Section and key names are not
  case-sensitive.
- Booleans accept `true`/`false`, `1`/`0`, `on`/`off`.
- Numbers outside an option's range are clamped to it. Unknown keys are
  ignored.
- The renderer rewrites the whole file when it saves settings. Edit it while
  the game is closed.
- `[setup]` holds first-run and migration state that the renderer manages
  itself.

### [overlay]

| Key | Values | Default |
|---|---|---|
| `mode` | `hidden`, `compact` (monitor), `full` (configuration) | `hidden` |
| `developer_views` | `true` / `false` | not set (false) |
| `debug_resource_view` | `disabled`, `raw_depth`, `linearized_depth`, `stencil`, `ambient_occlusion`, `shadows`, `shadow_cascade_coverage` (other names exist but are marked unavailable) | `disabled` |

### [graphics]: options useful for testing mod data

| Key | Values | Default | What it does |
|---|---|---|---|
| `material_quality` | 0..3 | 2 | 0 off; 1 sun and sky highlights; 2 adds lamp and fire highlights, crevice occlusion and cloth sheen; 3 adds sky reflection and lamp highlights on world objects. |
| `material_view` | 0..3 | 0 | The material view above. |
| `material_metal_mask` | true/false | true | Off-tint texels on metal items read as leather or cloth (uses `metal_mask` in `classes.json`). Off: each metal layer is uniformly metal. |
| `material_world` | true/false | true | Relief and highlights on world objects derived from their texture. |
| `material_scenery` | true/false | true | World objects listed in `scenery.json` take their classes. Needs `material_world`. |
| `material_crystal_see_through` | true/false | true | Crystal-class world objects show the scene behind them. |
| `material_terrain` | true/false | true | Ground relief and roughness by terrain class. |
| `fur_mode` | 0..2 | 2 | 0 off; 1 creature fur and fur armour; 2 also hair strands. |
| `fur_debug` | 0..4 | 0 | 1 fur only; 2 colour records only; 3 wound layer only; 4 identity colours (wound magenta, own colour blue, fur green). |
| `hosted_plants` | true/false | true | Moss, vines and lichen from `eid3d_hosted\hosted_plants.bin`. |
| `hosted_lod` | 0..3 | 0 | Forces a detail tier for hosted plants (0 automatic). |
| `critters` | 0..2 | 2 | Ambient critters (including the town cats). |
| `critter_labels` | 0..1 | 0 | Labels every live critter. |
| `critter_showcase` | 0..3 | 0 | One of every critter in rows in front of the camera (2 twice the size, 3 without depth test). |
| `fire_burn` | true/false | true | Fire burns grass and trees (Direct3D 12 only). |
| `fire_burn_structures` | true/false | true | Fire chars structures by `burn.json` (Direct3D 12 only). |
| `fire_burn_debug_view` | 0..3 | 0 | 1 shows burn labels (grey inert, orange wood, green foliage, blue structure); 2 burn state; 3 snow cover over a burn. |
| `terrain_blend` | 0..1 | 1 | Ground transitions blended by tile families. |
| `neighbour_maps` | true/false | true | Neighbouring maps around the current one. |
| `ground_cover` | 0..3 | 2 | Procedural grass and debris. |
| `water_surf_no_sea_maps` | map names, comma-separated | `zone7` | Maps whose water never counts as sea. Next map load. |
| `water_lake_maps` | map names, comma-separated | `zone18,zone19` | Maps whose open water is a lake. Next map load. |
| `renderer_backend` | 0..1 | 1 | 0 Direct3D 11; 1 Direct3D 12 (in the 64-bit host). Restart. |
| `x64_render_host` | true/false | true | Runs the renderer in the separate 64-bit process. Restart. |
| `interface_profile` | profile name | `default` | The HUD layout profile in `eid3d11_profiles` that receives interface changes. |

The two text options (`water_surf_no_sea_maps`, `water_lake_maps`) are not
shown in any window; set them in the ini.

## F11: frame capture

F11 captures the next frame. The capture is a folder
`captures\frame_<number>` under `%LOCALAPPDATA%\EID3D11` (or under the folder
named by the environment variable `EI_RENDERER_DEBUG_DIR`), with a JSON file of
the frame's timings and one BMP image per render pass. When the developer
views are hidden, the capture is taken after about 90 frames so the timings
are the same as with the overlay on.

## Shift+F11: diagnostics package

Shift+F11 takes the same capture and then writes one zip with:

- `host.log`, `host.prev.log`, `x86_remote.log`, `d3d12_core.log`,
  `owned_renderer.log`, `owned_exceptions.log`;
- `eid3d11.ini`;
- the last 8 MB of `bridge.jsonl`;
- the newest crash dump of the last day, if any;
- the capture's JSON files and its final images as PNG;
- `summary.txt` with the system, GPU, driver, settings and file hashes.

The zip goes to the folder `EID3D11 reports` in the parent folder of the
`game.exe` folder, or, if that cannot be written, to
`%LOCALAPPDATA%\EID3D11\reports`. A message in game names the saved file.
Attach it to an issue when reporting a problem.
