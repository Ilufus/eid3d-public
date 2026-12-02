# Data folders and files EID3D reads

This page lists the files EID3D reads besides the game's own executable, and
what each one does. Formats are described only as far as the renderer's code
defines them.

## Where the files sit

EID3D runs as `ddraw.dll` beside `game.exe`. With the 64-bit render host on,
`eid3d11_x64_host.exe` sits in the same folder. Both look for their data
folders **next to their own file**, so in practice next to `game.exe`:

```
<game.exe folder>\
    game.exe
    ddraw.dll
    eid3d11_x64_host.exe
    eid3d11.ini
    eid3d_materials\
        classes.json
        units.json
        scenery.json        (optional)
        burn.json           (optional)
        maps\               (region maps and their .json sidecars)
        critters\           (town cat figure and coats)
    eid3d_hosted\
        hosted_plants.bin
```

In installs where `game.exe` lives in an `Engine` folder, this is
`Engine\eid3d_materials` and `Engine\eid3d_hosted`.

All data in these folders is read once, when the game starts (or the first
time a feature needs it). Restart the game after any change.

---

## eid3d_materials

The material data. The step-by-step guide for modders is
[materials.md](materials.md); this section lists what the code reads.

### classes.json (required)

Without it, material shading is off and the renderer shows the notice
`Material shading off: eid3d_materials\classes.json missing`. A file that
fails to parse turns material shading off the same way, with the reason.
Size limit: 4 MB.

Top-level keys the code reads:

| Key | Required | Meaning |
|---|---|---|
| `classes` | yes | Object of named classes (see below). |
| `items` | yes | `"<type>/<code>": "<class name>"`. The code also tries `"<type>/*"` when the exact code is not listed. Keys are matched in lower case. A value that names an unknown class is an error. |
| `skin` | yes | Class name used for character skin, hair and any layer that is not an item. |
| `fallback` | yes | Class name used for an item whose type and code are not in `items`. |
| `metal_diffuse_keep` | no | Number, clamped to 0..1. |
| `metal_mask` | no | Object: `saturation`, `cloth_saturation`, `brown_hue` (`[min, max]`), `min_value`, `leather` (class name), `cloth` (class name). Used by the "Metal masks" option to read off-tint texels on metal items as leather or cloth. |
| `terrain` | no | Ground roughness by cell class: `ground`, `hard`, `grass`, `snow`, `ice`, `sand`, `mud`, `flat`. Each value is clamped to 0.05..1. Missing values keep the built-in defaults (0.92, 0.78, 0.95, 0.55, 0.25, 0.88, 0.6, 0.78). |

Other top-level keys (such as comments) are ignored.

Fields of one class in `classes`:

| Field | Required | Notes |
|---|---|---|
| `index` | yes | Whole number 1..254, unique. This is the palette value used in region maps. |
| `roughness`, `metal`, `f0` | yes | Numbers. |
| `relief`, `sheen` | no | Numbers. |
| `strands`, `bare`, `gem`, `crystal`, `inherit_primary` | no | `true` / `false`. |
| `coat` | no | Number, clamped to 0..7.9. |
| `weave` | no | Number, clamped to 0..1. |
| `roughness_min`, `relief_min` | no | Numbers. |
| `tint` | no | `[min, max]` in degrees (exactly two numbers). |

Rules the loader enforces (a violation turns material shading off with the
reason in the log):

- For a non-metal (`metal` below 0.5), `f0` from 0.09 up to (not including)
  0.11 is reserved for crystals: a class with `"crystal": true` must use it, and
  no other class may.
- A crystal must not be a metal.
- For a non-metal, `f0` of 0.12 and up is reserved for gems: a class with
  `"gem": true` must have `f0` from 0.12 to 0.25, and no other non-metal may
  use 0.12 or more.

Modders can add classes and `items` lines. Fields such as `color` and
`comment` are not read by the renderer.

### units.json (required)

Material classes for textures that are not equipment: creatures, monsters,
fixed NPC bodies. Without it, material shading is off
(`eid3d_materials\units.json missing`). Size limit: 4 MB.

- `textures`: `"<texture name>": "<class name>"`, or
  `{"class": "<class name>", "model": "<model>", "parts": {"<part>": "<class name>"}}`.
  Texture names are matched in lower case. A class name that is not in
  `classes.json` is an error and turns material shading off. With `parts`,
  the renderer opens
  `<model>.mod` from the game's resources and gives each listed figure part's
  UV area its own class. A part the renderer cannot read keeps the texture's
  class (logged once). Other fields (such as `review`) are ignored.
- `skins`: `"<model>": "<class name>"`. A composed base skin layer named
  `<model>skin_NN` takes this class.

A unit texture can also have a region map `maps\<texture>.png` (see
[maps](#maps)); its 0 means the class from `units.json`.

Modders can add entries.

### scenery.json (optional)

The same `textures` format as `units.json`, for static world objects (gates,
doors, walls, rocks). A name listed in both files takes the `units.json` entry.
Used when the "World object materials" and "Scenery materials" options are on.
An unlisted world texture keeps the renderer's texture-derived world response.
Size limit: 4 MB. The file is optional, but if it is present and fails to
parse (or names an unknown class), material shading is off, as with
`units.json`.

`no_ground_contact`: a list of texture names whose objects never take the
ground contact blend (terrain colour on the object's base). It is read once at
game start, whatever the material settings. A malformed list is ignored with
one log line.

Modders can add entries.

### burn.json (optional)

Fire classes of world object textures, used by the D3D12 options "Fire burns
the land" and "Fire chars structures":

```json
{"textures": {"<texture name>": "burn" | "char" | "soot" | "none"}}
```

Other values are ignored. A file that fails to parse turns the structure fire
classes off (one log line). Size limit: 1 MB. Unlisted textures do not change.

Modders can add entries.

### maps

`eid3d_materials\maps\` holds 8-bit palette (or 8-bit grey) PNG files whose
pixel values are class indices. A PNG in any other pixel format is ignored with
the log line `region map <name>: not an 8-bit indexed PNG; map ignored`.
Largest size: 4096 x 4096 pixels; file size up to 16 MB.

Three kinds of map share the folder:

| Kind | File name | 0 means |
|---|---|---|
| Item region map | `<family>.<code>.<variant>@WxH.png`, `<family>.<code>.<variant>.png`, `<family>.<variant>@WxH.png`, `<family>.<variant>.png` (tried in this order) | the item's own class |
| Unit or scenery map | `<texture>.png` | the class from `units.json` or `scenery.json` |
| Fire burn map | `burn_<texture>.png` | inert |

Item maps:

- `WxH` is the game texture's size in pixels.
- If no map is found for another humanoid model's equipment (names starting
  with `un` but not `unhuma`), the renderer tries the same lookup with the
  human `unhuma<kind>_<NN>` family name, so human maps also serve other
  models wearing the same equipment art.
- An optional sidecar `<same name>.json` restricts the map: `"type"` (the
  item's material type) and `"codes"` (list of material codes). If the item
  does not match, the map is skipped and the next name in the order is tried.
  A sidecar that cannot be read makes the renderer ignore the map (logged).
  Other sidecar fields are ignored. Size limit: 1 MB.

Unit and scenery maps are looked up without a type or code, so a sidecar with
`type` or `codes` stops them from applying.

Fire burn maps hold only the values 0 to 3 (0 inert, 1 plant wood, 2 foliage,
3 structure). A burn map with any value above 3 is not used.

Modders can add maps. A map takes precedence as described above, so adding a
more specific name overrides a shipped family map for that texture.

### critters

`eid3d_materials\critters\` holds the town cat:

| File | Format |
|---|---|
| `cat.bin` | Binary (`EICT` header, version 1), written by the authoring script. Not meant to be edited by hand. |
| `cat_tabby.png`, `cat_ginger.png`, `cat_grey.png`, `cat_black.png`, `cat_white.png`, `cat_tuxedo.png` | RGB or RGBA PNG coats, exactly 256 x 256 pixels. |

The cat is animated with the game tiger's animation, so the tiger model must be
present in the game data. If `cat.bin` is missing or damaged, or any coat is
missing or not 256 x 256, the cats are not drawn and the reason is logged.

A modder can repaint a coat by replacing its PNG with another 256 x 256 image.
New critter kinds cannot be added through data.

---

## eid3d_hosted

### hosted_plants.bin

Moss, vines and lichen that grow on specific world models (stones, stumps,
walls, trees) and the cave lichen colonies. Binary, written by the authoring
script; the file starts with `HPL2` and a version that must match the
renderer build. The ranges inside are checked once when the file is opened.

- Missing, damaged or from another build: no hosted plants are drawn, with one
  log line (`hosted_plants_omitted`).
- Each host model is matched by a fingerprint of its parts (names, triangle
  counts and bounds). If a mod replaces a host model with a different one, the
  plants on that model are left out, with one log line.
- The "Moss, vines and lichen" option (`hosted_plants`) turns them off.

Modders cannot add or edit entries by hand.

---

## Built into the DLL (not read at run time)

These are compiled into `ddraw.dll` and cannot be replaced by files:

- `Assets\camp\`: interface art for the wide camp screens.
- `Assets\terrain2\masks\`: blend masks for ground transitions.
- The desert plant meshes (a generated source header).
- Water normal and detail textures (generated in code).
- The built-in terrain tile family presets.

---

## Water

Water has no data folder. Two text options in `eid3d11.ini` (section
`[graphics]`) name maps by their map name, comma-separated. They take effect
on the next map load.

| Key | Default | Meaning |
|---|---|---|
| `water_surf_no_sea_maps` | `zone7` | Water on these maps never counts as sea: no surf, sea colour or foam. |
| `water_lake_maps` | `zone18,zone19` | Open water on these maps is an inland lake: no sea swell, shore waves, surf, foam or sea colour. |

A mod that adds maps with lakes or enclosed water can list them here.

---

## Game and mod files the renderer reads

EID3D reads the game's resources the way the game does (see
[mod-support.md](mod-support.md) for how the active mod is found). Besides
models, textures and maps, it reads:

| File | From | Use |
|---|---|---|
| `items.idb` | the database archives (the mod's first, then `database.res`) | Item types and material codes, used to name equipment textures' materials. Without it, material shading is off. |
| `<model>.mod` | the game's resources | Figure parts listed in `units.json` `parts`. |
| `map.txt` | the text archives (the mod's first, then `texts.res`) | Cave exits for the bounce light. |
| `Config\lights<region>.ini` (`gipat`, `ingos`, `suslanger`) | the game's work folder | Cave lighting. |
| `eid3d11_terrain_families.json` | the game's resources (optional) | Terrain tile family overrides (below). |
| `ei_atlas_profile_<namespace>_<hash>.json` | the game's resources (optional) | A map editor's tile family profile (below). |
| `world-map-layouts.json` | the folder of the loaded `addon.dll` | Placement of neighbouring maps (see [mod-support.md](mod-support.md)). |

"The game's resources" means, in this order: the mod's `Maps` folder, the
game's `Maps` folder, then the archives in the game's own search order. A loose
file in a `Maps` folder therefore overrides the same name inside an archive.

### Terrain tile families

The ground blend needs to know which terrain material (family) sits at each
corner of each tile of a map's tile atlas. The renderer takes this, in order,
from:

1. a tile family profile shipped with the map's resources, named
   `ei_atlas_profile_<namespace>_<hash>.json`, where `<namespace>` is the
   lower-case map namespace and `<hash>` the first 16 hex digits of the
   SHA-256 of that namespace;
2. a built-in preset for the namespace and slot count, when the map fits it;
3. families worked out from the placements on every map of that atlas.

The profile fields the code reads: `mprNamespace`, `cornerSpace` (must be
`tile-preview-nw-ne-se-sw-v1`), `atlasSlotCount` (must equal the atlas's slot
count), `families` (`id`, `name`), and `slots` (`slot`, `assigned`,
`ambiguous`, `signature` with `northWest`, `northEast`, `southEast`,
`southWest` family ids). Only slots with `assigned` true and `ambiguous`
false are used.

The first word of a family name sets its material class for blending and
for the `terrain` roughness in `classes.json`: `stone`, `rock`, `rubble`,
`lava` are hard; `paving`, `slabs`, `water` are flat; `grass`, `snow`, `ice`,
`sand` are their own class; `swamp` and `mud` are mud; any other word is
ground.

`eid3d11_terrain_families.json` (optional) can switch "preserve authored"
blending per family:

```json
{"schema": 1,
 "families": [{"namespace": "<namespace>", "familyId": 12, "preserveAuthored": true}]}
```

Rules for other namespaces are skipped; family ids the atlas does not know are
counted in the log and skipped. A malformed file keeps the defaults.

---

## Files EID3D writes

These sit beside `ddraw.dll` unless noted. They are not data to edit, except
`eid3d11.ini` and the profiles.

| File or folder | What |
|---|---|
| `eid3d11.ini` | Settings (see [settings.md](settings.md)). |
| `eid3d11_profiles\*.ini` | Shared HUD layout profiles. |
| `eid3d11_shader_cache\` | Compiled shader cache. |
| `eid3d11.running` | Crash detection marker while the game runs. |
| `host.log`, `host.prev.log` | The 64-bit render host's log (this and the previous session). |
| `owned_renderer.log`, `owned_exceptions.log`, `x86_remote.log`, `d3d12_core.log` | Other renderer logs. |
| `%LOCALAPPDATA%\EID3D11\bridge.jsonl` | The 32-bit renderer's event log. |
| `%LOCALAPPDATA%\EID3D11\captures\` | F11 captures. |
| `EID3D11 reports\` (in the parent of the `game.exe` folder) or `%LOCALAPPDATA%\EID3D11\reports\` | Error reports and Shift+F11 packages. |

The environment variable `EI_RENDERER_DEBUG_DIR` moves `bridge.jsonl` and the
captures to another folder.

Renderer messages about data (region maps, sidecars, material files) are
written as `materials` events: to `host.log` when the 64-bit render host draws,
and to `bridge.jsonl` when the 32-bit renderer does.
