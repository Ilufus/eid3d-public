# How EID3D finds the game and mods

EID3D draws the original game and mods with the same renderer. This page
describes, from the code, how it recognises the game executable, how it finds
the active mod's data, how it detects `addon.dll`, and what is handled
specially for particular mods.

## 1. The game executable

### Recognised by layout, not by name or hash

When `ddraw.dll` loads, EID3D reads the running executable file from disk (its
name does not matter) and checks two things:

1. **The image layout**: a 32-bit Windows executable whose image size and
   section table match one of the two known engines:
   - **base**: the original game's `game.exe` layout. Copies of the game that
     keep this executable (for example GOG, EI Starter, and mods that run on the
     stock executable with `addon.dll`) use this profile.
   - **LiA**: the LiA add-on engine's executable. Its support is marked
     experimental in the source.
   Any other layout is unsupported.
2. **The bytes at every place EID3D reads or patches** (the "game sites"). The
   sites are grouped by feature (engine bridge, cursor, resource mapping,
   resource cache, interface text, HUD, unit appearance, widescreen, focus,
   world projection, camera pan, test harness). If any byte of a group differs,
   only that group's features turn off.

The file's SHA-256 is logged for identification only; it is never used to
accept or reject the executable. The 4 GB memory patch EID3D offers in the
settings window changes only the executable header, so the patched
`game.exe` keeps its layout (the original is saved as `game.exe.bak`).

On the LiA engine, only these groups can turn on: engine bridge, HUD, unit
appearance, widescreen, interface text, world projection, focus and camera
pan. Some features report themselves unavailable there (for example the
numeric amounts of addon combat effects).

### What you see when something does not match

| Situation | On-screen notice |
|---|---|
| The engine bridge sites do not match (unknown executable) | `EID3D11: game.exe not verified - plain D3D wrapper only, no owned visuals (see bridge.jsonl)` |
| Some feature groups do not match | `EID3D11: some game.exe sites differ - those features are off (see bridge.jsonl)` |

The event `game_image_sites` in `bridge.jsonl` (in `%LOCALAPPDATA%\EID3D11`)
records the executable's SHA-256, whether the layout matched, and how many
sites failed.

## 2. Finding the active mod's data

EID3D reads models, textures, maps and game databases itself, in the same
order the game uses. It finds them through the game's registry settings:

1. **The registry root.** The game executable names its own registry key
   (under `HKEY_CURRENT_USER`). EID3D reads that name from the running
   executable instead of assuming one, so a stock install, EI Starter and
   packages that renamed the key all work. The name must start with
   `Software\`.
2. **Paths.** Under `<root>\Path Settings`, EID3D reads `Work path` (default
   `.\`) and `Resources path` (default `.\Res\`).
3. **The mod folder.** Only when the root is
   `Software\Gipat.Ru\EI_Starter\EvilIslands` (an EI Starter start), EID3D
   reads the mod folder from `Software\Gipat.Ru\EI_Starter\Settings`, value
   `AddonPath`. With any other root, no mod folder is used.
4. **The mod's archive list.** From the mod folder, EID3D reads `config.reg`
   (the game's compiled registry format) and its `[RES]` section. It uses the
   lists for `figures.res`, `textures.res`, `texts.res`, `redress.res`,
   `menus.res` and `database.res`. Paths are relative to the mod folder. An
   entry starting with `-` drops the base game's archive of that family.
   If `config.reg` cannot be read or is malformed, the renderer's own resource
   loading is off and the reason goes to `owned_renderer.log`.

The resulting search order:

- loose files: `<mod folder>\Maps`, then `<Work path>\Maps`;
- archives: the mod's archives for each family before the base game's archive
  of that family, in the same order as the game's figure and texture managers;
- database (`items.idb`): the mod's `database.res` entries, then the base
  `database.res`;
- texts: the mod's `texts.res` entries, then the base `texts.res`.

A configured archive that does not exist is skipped, as the game does.

The code contains no `MODS` folder search and no list of mods by name; a mod
is found only through the registry and `config.reg` as above.

## 3. addon.dll

`addon.dll` (the community engine extension) is optional. Without it, EID3D
uses the game's own HUD and unit appearance code (the "native" paths).

When one or more modules named `addon.dll` are loaded, EID3D recognises the
right one **by its code, not by its hash**: it looks for the addon functions
it needs by their compiled instructions. Five contracts are checked: HUD
atlas, character pane, resource cache, HUD visuals and unit visuals.

| Result | What happens |
|---|---|
| All contracts found | The addon is used fully. |
| Some contracts missing | The features that need them turn off, and a notice shows `Addon partly recognised (addon.dll <hash>) - off: <features> (see bridge.jsonl)`. |
| No contract found, or several `addon.dll` images match | The addon is not used; the notice reads `Addon not recognised ...`. |

The features that can be lost are listed in the notice: weapon/spell icons;
panel figures, point lights, grass and critters; the wide camp inventory; the
HUD layout.

Because recognition depends on the compiled code, an `addon.dll` built with a
different compiler or settings may not be recognised even if its source is
the same.

`bridge.jsonl` records the event `addon_module` with the addon's SHA-256 and
each contract's status, and `addon_features_off` or `addon_module_rejected`
when features are lost.

## 4. Mod-specific handling in the code

The renderer handles mod data by its content, not by the mod's name. The few
places where the code depends on particular mod files:

- **Neighbouring maps.** Drawing the maps around the current one needs a
  layout file `world-map-layouts.json` in the folder of the loaded
  `addon.dll`. The renderer uses its profile named `deja-vu`. It runs only
  when `databaseJmv.res` is among the active archives or sits in the `res`
  folder next to that layout file. Without these, no neighbouring maps are
  drawn. The file's format: `schemaVersion` 1 or 2, `layoutAlgorithmVersion`
  1, `coordinateSystem` `mpr-local-xy`, and `profiles` -> `allods` -> `zones`
  with `zoneId`, `mprIdentity`, `componentAnchorZoneId`, `origin` (`x`, `y`),
  `mprPath`, `mobPath`, `sectorWidth`, `sectorHeight`. Relative paths are
  relative to the layout file's folder.
- **Addon builds.** The addon recognition accepts the code shapes of the
  supported addon builds, which differ in places.
- **Generated mouth textures.** When the addon provides them, generated
  textures whose names start with `jmvatm` may be looked up through the
  addon's alias table.
- **Water.** The defaults of `water_surf_no_sea_maps` (`zone7`) and
  `water_lake_maps` (`zone18,zone19`) are map names; a mod with other lake or
  enclosed-water maps can add its own (see [data-folders.md](data-folders.md)).
- **LiA engine.** A separate site profile (see section 1).

There is no code that checks for Classic Mod or Legend of Erlang by name; they
run through the general path above.

## 5. Getting support for a new mod

If a mod does not work, or shows one of the notices above, open a public issue
at <https://github.com/Ilufus/eid3d-public/issues> with:

- the mod's name, version and where it can be downloaded;
- how the game is started (stock executable, EI Starter, the mod's own
  launcher);
- the notice shown on screen, if any;
- the `game_image_sites` and `addon_module` lines from `bridge.jsonl`
  (`%LOCALAPPDATA%\EID3D11\bridge.jsonl`): they hold the SHA-256 of
  `game.exe` and `addon.dll` and which checks failed;
- the mod's `config.reg` `[RES]` lists, if the mod has its own archives;
- a Shift+F11 diagnostics package (see [settings.md](settings.md)), which
  collects the logs, the settings and a capture into one zip.

Do not attach game or mod files you do not have the right to share; the
hashes and lists above are enough to identify them.
