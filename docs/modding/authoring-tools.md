# Authoring scripts

EID3D's shipped data (`eid3d_materials` region maps, burn maps,
`hosted_plants.bin`, and the desert plant meshes built into the DLL) was
produced by Python scripts. This page describes each script, its inputs and
outputs, and whether it is included in this repository. Scripts marked "not yet" are not part of
this repository yet; this page describes what they produce.

## Common requirements

- Python 3 with `numpy` and `Pillow` (`PIL`). The scripts are run as
  `py -3 -I Tools/<script>.py ...`.
- **Game root.** Scripts that read game art take a game root folder that
  holds `Base\Res\*.res` and, where Deja Vu art is used,
  `MODS\Dejavu\res\*.res`. They read textures (`.mmp`) and the item database
  straight from those archives. The mod archives are read so that a mod's art
  takes precedence over the base game's.
- **Maps folder.** The output folder for region maps, normally
  `Data\eid3d_materials\maps`. Several scripts read `classes.json` from the
  folder above it, so the maps folder must sit inside an `eid3d_materials`
  folder.
- **Outputs.** Region maps are 8-bit palette PNGs holding class indices only
  (no game art), each with a `.json` sidecar naming the tool, the codes and the
  source texture. See [data-folders.md](data-folders.md#maps).
- **Review images.** Most map scripts also write a review image that shows the
  game art beside the labels. These images contain game art: keep them local
  and never publish them.

## Material region maps

| Script | What it does | Inputs | Outputs | In this repository |
|---|---|---|---|---|
| `material-armour-maps.py` | Armour layers whose item class covers two materials: chain mail next to plates (by local contrast and low saturation), and metal fittings on dyed cloth armour (reviewed families only), plus reviewed boxes. Leaves families that already have a reviewed map. | game root, maps folder, review image path | coded and family region maps with sidecars; review image | not yet |
| `material-armour-constancy.py` | Metal armour whose codes repaint one painting: texels painted alike in every code become straps or cloth; grey texels alike in every code of battle leather become metal; reviewed per-code colour rules. Merges into existing maps (changes only unlabelled texels). Run after the armour, dragon and fur map scripts. | game root, maps folder | updated coded maps and sidecars | not yet |
| `material-dragon-maps.py` | Dragon-hide item families: green scale keeps the item class; other texels become cloth, gold trim or strap. Also scale-mail sets (scale field as chain mail, smooth texels as cloth). | game root, maps folder, review image path | family and coded maps with sidecars; review image | not yet |
| `material-fur-maps.py` | Fur item families: texels shared across a family's fur codes (bone, teeth, eyes, straps, metal, cloth) get non-strand classes by colour; the pelt keeps the item class; plus hand-reviewed regions. | game root, maps folder, review folder | fur family and coded maps with sidecars; one review image per map | not yet |
| `material-weapon-maps.py` | Weapon and shield families: texels identical in every material code (haft, bow body, string, grip) are not the item material and become wood, strap, cord or gold trim; also dragon scale painted on bone art. Uses `material-weapon-signatures.json`. | game root, maps folder, review image path; `material-weapon-signatures.json` | family and coded maps with sidecars; review image | not yet |
| `material-weapon-reuse.py` | For weapon textures without a map, reuses a sibling map of the same family when the UV layout and the labelled art match. | game root, a JSON list of textures without a map, optional `apply` | maps and sidecars in `Data/eid3d_materials/maps` | not yet |
| `material-weapon-boxes.py` | Reviewed rectangles (and, for shields and helmets, ellipses and colour rules) from `material-weapon-boxes.json`, applied over existing weapon maps or as new maps. Run after the weapon map, reuse and armour-constancy scripts. Loads helpers from `material-weapon-maps.py`. | game root, maps folder; `material-weapon-boxes.json` | updated or new maps with sidecars | not yet |
| `material-unit-maps.py` | Dragon unit textures (one shared UV layout): horns, claws and teeth, wing membranes and other regions by reviewed shapes and colour. Needs the Deja Vu dragon textures. | game root (with Deja Vu), maps folder, review image path | unit maps with sidecars; review image | not yet |
| `material-unit-boxes.py` | Reviewed boxes per unit texture from `material-unit-boxes.json` (lizardmen gear, horns and mouths of furry creatures), optionally limited by colour rules. | game root, maps folder; `material-unit-boxes.json` | unit maps with sidecars | not yet |
| `material-enemy-maps.py` | Golem and elemental unit textures by colour (crystal, gems, gold, molten veins, lava, snow, obsidian, steel blades), plus reviewed boxes. Reads `classes.json` and `units.json` from the repository's `Data\eid3d_materials`. | game root, maps folder, optional review image path | unit maps with sidecars; review image | not yet |
| `material-golem-maps.py` | The Deja Vu final-fight golem's body, damage stages and blade: blue crystal facets, brass trim and blood by colour. Reads only Deja Vu's `bahtexture.res`. | game root (with Deja Vu), maps folder, review image path | unit maps with sidecars; review image | yes, `Tools/material-golem-maps.py`. Needs Deja Vu installed under the game root. |
| `material-scenery-maps.py` | Scenery textures listed in `scenery.json`: reviewed UV boxes from `material-scenery-boxes.json` (gate leaves, iron straps, door studs), with optional grey and crystal colour rules that need the game. Reads `classes.json` from the repository's `Data\eid3d_materials`. | maps folder, optional `--game <root>`, optional `--review <png>` | scenery maps with sidecars; review image of the labels only (no game art) | not yet |

## Fire burn maps

| Script | What it does | Inputs | Outputs | In this repository |
|---|---|---|---|---|
| `fire-burn-materials.py` | Writes the fire burn label maps for tree, bush and orc-structure atlases from rectangles and one polygon written in the script (512 x 512 labels: 0 inert, 1 plant wood, 2 foliage, 3 structure). Reads no game data. | none | `burn_<texture>.png` in `Data/eid3d_materials/maps` (found relative to the script) | yes, `Tools/fire-burn-materials.py`. Needs only Python 3 and Pillow. |

## Plant exporters

| Script | What it does | Inputs | Outputs | In this repository |
|---|---|---|---|---|
| `export-hosted-plants.py` | Grows moss, vines and lichen on their host models and writes `hosted_plants.bin` (layout in `Source/hosted_plants.h`): host fingerprints, plant meshes, binding data for hosts that are not a plain scaled copy, and the plants' own DXT1 textures. | a prototype folder of plant-generation modules; output path | `Data/eid3d_hosted/hosted_plants.bin` | not yet |
| `export-desert-plants.py` | Exports the desert plant set as a C++ header (`Source/desert_plants_mesh.h`): geometry, vertex colours and atlas crops only; the art comes from the game's own atlases at run time. | a prototype folder of plant-generation modules; output path | `Source/desert_plants_mesh.h` (compiled into the DLL; not run-time data) | not yet |

None of the scripts contains an absolute local path, and none copies game art
into the maps it ships; only the review images hold game art.
