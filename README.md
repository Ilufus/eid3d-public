<p align="center"><img src="docs/media/brand/eid3d-logo-800.png" width="700" alt="EID3D"></p>

<p align="center">English | <a href="README.ru.md">Русский</a></p>

# EID3D: a modern renderer for Evil Islands

<p align="center"><a href="docs/media/full/title-gipat-village.jpg"><img src="docs/media/thumb/title-gipat-village.jpg" width="100%" alt="Gipat village in the morning haze"></a></p>

EID3D replaces the renderer of *Evil Islands: Curse of the Lost Soul*
(«Проклятые земли», Nival, 2000). It installs as a drop-in replacement for the
game's DirectDraw library (`ddraw.dll`): copy it into the game folder, with no
changes to the game itself. A separate 64-bit render host runs alongside for
Direct3D 12 and the 64-bit Direct3D 11 mode. The game keeps running its own
gameplay, AI and animation, and the renderer draws the whole picture itself. The islands keep their
original art and colours; light, shadow, water, plants, weather and the
interface are drawn new. The whole game has been played through from start
to finish with it on the Dejavu mod, for which it was first developed.

You need a copy of the game you own; this repository contains no game files.
Every feature is listed in [FEATURES.md](FEATURES.md).

**Download:** [latest release](https://github.com/Ilufus/eid3d-public/releases/latest).

## Original game and mod support

EID3D is a renderer replacement, not a rebuild: the original game and its
existing mods run unchanged, with their own maps, models, scripts and
interface, and the renderer draws them. Support confirmed for:

- **The original game**, with or without addon.dll, the community engine
  extension.
- **Dejavu** («Дежавю»): the mod the renderer was first developed for. The
  whole game has been played through on it from start to finish.
- **Lost in Astral** («Затерянные в Астрале»), on its own game executable.
- **XXX-MOD** (10.8.1 HARD), on its own `XXXM.exe`.
- **Legend of Erlang** («Легенда об Эрланге»).
- **Through Darkness** («Сквозь Темноту»), tested on its alpha/demo build.
- **Classic Mod**.
- **Universal Mod**.

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/vanilla-start-village.jpg"><img src="docs/media/thumb/vanilla-start-village.jpg" width="400" alt="The original game"></a><br><sub>Original game.</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/vanilla-suslanger.jpg"><img src="docs/media/thumb/vanilla-suslanger.jpg" width="400" alt="Suslanger, original game"></a><br><sub>Original game.</sub></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/vanilla-ingos-snow.jpg"><img src="docs/media/thumb/vanilla-ingos-snow.jpg" width="400" alt="Ingos in snow, original game"></a><br><sub>Original game.</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/vanilla-lava-temple.jpg"><img src="docs/media/thumb/vanilla-lava-temple.jpg" width="400" alt="The lava temple, lit by its lava"></a><br><sub>Original game.</sub></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/main-menu-rain.jpg"><img src="docs/media/thumb/main-menu-rain.jpg" width="400" alt="The main menu in the rain"></a><br><sub>Original game.</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/lost-in-astral-jigran.jpg"><img src="docs/media/thumb/lost-in-astral-jigran.jpg" width="400" alt="Lost in Astral"></a><br><sub>Lost in Astral.</sub></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/legend-of-erlang-gipat-city.jpg"><img src="docs/media/thumb/legend-of-erlang-gipat-city.jpg" width="400" alt="Legend of Erlang"></a><br><sub>Legend of Erlang.</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/through-darkness-gz1n.jpg"><img src="docs/media/thumb/through-darkness-gz1n.jpg" width="400" alt="Through Darkness"></a><br><sub>Through Darkness (alpha/demo).</sub></td>
</tr></table>

**For modders.** A mod can give its own models material maps (roughness,
metal, fur and more) as region maps with a small JSON file next to them, and
supply its own data for the renderer's other features, with no code changes.
Support for further mods can be extended at a modder's request: open an
issue on this repository. See [docs/modding](docs/modding/README.md) for
material maps (English and Russian), the renderer's data folders, how mods
are recognised and how to ask for a new mod, ini settings for testing, and
the authoring scripts.

## Lighting and shadows

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/suslanger-oasis.jpg"><img src="docs/media/thumb/suslanger-oasis.jpg" width="400" alt="Suslanger oasis"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/suslanger-walled-city.jpg"><img src="docs/media/thumb/suslanger-walled-city.jpg" width="400" alt="Suslanger walled city"></a></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/swamp-camp-fire.jpg"><img src="docs/media/thumb/swamp-camp-fire.jpg" width="400" alt="A swamp camp by the fire in the fog"></a></td>
</tr></table>

The sun and moon cast soft shadows from buildings, trees, grass and
characters, near and far, and the light changes through the day. Corners and
creases darken where light can't reach, and the land fades into haze in the
distance instead of ending at a hard edge.

## Ray traced light and reflections

<table><tr>
<td width="410" valign="top" align="center"><img src="docs/media/rt-on-off-river.gif" width="400" alt="Ray tracing off and on at the Gipat river"></td>
<td width="410" valign="top" align="center"><img src="docs/media/rt-on-off-refuge.gif" width="400" alt="Ray tracing off and on in the Last Refuge camp"></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/rt-reflections-river.jpg"><img src="docs/media/thumb/rt-reflections-river.jpg" width="400" alt="River and bridge reflected in the water"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/ingos-village-lake.jpg"><img src="docs/media/thumb/ingos-village-lake.jpg" width="400" alt="Ingos village by the lake"></a></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/refuge-armour-campfire.jpg"><img src="docs/media/thumb/refuge-armour-campfire.jpg" width="400" alt="Armour reflecting a campfire and lava"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/refuge-armour-campfire-crop.jpg"><img src="docs/media/thumb/refuge-armour-campfire-crop.jpg" width="400" alt="Close-up: the armour catching the campfire"></a></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/ingos-soldier-armour.jpg"><img src="docs/media/thumb/ingos-soldier-armour.jpg" width="400" alt="An Ingos soldier's armour reflecting the snow"></a></td>
</tr></table>

On a ray tracing graphics card the Direct3D 12 renderer can trace sun shadows,
bounce light, lamp and torch light, ambient occlusion and reflections. Water
reflects the banks, bridges and sky, and torches, campfires, lava and magic
light the world around them. NVIDIA DLSS Ray Reconstruction keeps the traced
light clean.

## Water

<table><tr>
<td width="410" valign="top" align="center"><img src="docs/media/fish-gipat-river-rain.gif" width="400" alt="Fish in the Gipat river, in the rain"></td>
<td width="410" valign="top" align="center"><img src="docs/media/sea-coast-start-island.gif" width="400" alt="Waves on the start island coast"></td>
</tr></table>

Water refracts what lies under it, darkens with depth and catches the sun.
The sea has waves, surf and foam on open coasts; rivers flow, waterfalls spray
and mist, and rain rings the surface. Fish school in rivers and lakes and
scatter from the party.

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/gipat-stream.jpg"><img src="docs/media/thumb/gipat-stream.jpg" width="400" alt="A Gipat stream"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/gipat-falls.jpg"><img src="docs/media/thumb/gipat-falls.jpg" width="400" alt="Rapids in the Gipat hills"></a></td>
</tr></table>

## Foliage, grass and terrain

<table><tr>
<td width="410" valign="top" align="center"><img src="docs/media/wind-sway-gipat-spruces.gif" width="400" alt="Wind in the Gipat spruces"></td>
</tr></table>

Trees and bushes sway in a wind that changes with the weather, and grass,
flowers, reeds and stones grow over the ground and bend where characters
walk. Ground materials blend into each other naturally instead of in square
tiles, cliffs keep the map's own rock art, and neighbouring maps are drawn
beyond the map edge.

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/ingos-snowy-pines.jpg"><img src="docs/media/thumb/ingos-snowy-pines.jpg" width="400" alt="Snowy pines in Ingos"></a></td>
</tr></table>

## Fur and hair

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/tiger-fur.jpg"><img src="docs/media/thumb/tiger-fur.jpg" width="400" alt="Tiger in the Suslanger desert"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/boar-fur.jpg"><img src="docs/media/thumb/boar-fur.jpg" width="400" alt="Boar in the Gipat forest"></a></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/gipat-village.jpg"><img src="docs/media/thumb/gipat-village.jpg" width="400" alt="Gipat village: villagers and party"></a></td>
</tr></table>

Creatures and fur armour grow layered fur, and characters grow hair strands
from the scalp instead of flat hair meshes, fitted under helmets. Party
portraits are drawn from each member's real head and hair.

## Fire, weather and effects

<table><tr>
<td width="410" valign="top" align="center"><img src="docs/media/fire-burn-gipat-spruces.gif" width="400" alt="Fire burning the Gipat spruces"></td>
<td width="410" valign="top" align="center"><img src="docs/media/snow-trail-ingos.gif" width="400" alt="Footprints in the Ingos snow"></td>
</tr></table>

Fire spells set grass and trees alight: the crowns burn away, the trunks and
ground char, and huts and fences burn black (Direct3D 12). Rain and snow fall
with the weather, snow settles on the ground and roofs and takes footprints,
and sand storms, dune tendrils and tumbleweeds cross the desert.

<table><tr>
<td width="410" valign="top" align="center"><img src="docs/media/snow-piling-up-timelapse.gif" width="400" alt="Snow settling over Ingos, time-lapse"></td>
<td width="410" valign="top" align="center"><img src="docs/media/tumbleweeds-suslanger.gif" width="400" alt="Tumbleweeds in Suslanger"></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/rain-river.jpg"><img src="docs/media/thumb/rain-river.jpg" width="400" alt="Rain over a Gipat river"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/suslanger-sandstorm.jpg"><img src="docs/media/thumb/suslanger-sandstorm.jpg" width="400" alt="A sandstorm in Suslanger"></a></td>
</tr></table>

## Materials

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/dragon-ingos.jpg"><img src="docs/media/thumb/dragon-ingos.jpg" width="400" alt="A dragon over Ingos"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/gipat-stone-face.jpg"><img src="docs/media/thumb/gipat-stone-face.jpg" width="400" alt="A Gipat rock face"></a></td>
</tr></table>

Metal, leather, cloth, bone, scales, stone, wood and plaster each react to
sun, sky and lamps in their own way, while keeping the game's painted colours.
World objects and the ground get surface relief, and surfaces look wet after
rain and dry again over time.

## Interface and widescreen

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/hud-buffs.jpg"><img src="docs/media/thumb/hud-buffs.jpg" width="400" alt="The HUD with buffs over the portrait"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/equipment-ultrawide.jpg"><img src="docs/media/thumb/equipment-ultrawide.jpg" width="400" alt="The equipment screen at 3440x1440"></a></td>
</tr></table>

The game runs natively in widescreen with a wider view, from 4:3 up to 32:9,
not stretched. The HUD can be rescaled and rearranged panel by panel and
saved as a profile to share, and healthplates and portraits show buffs and
debuffs. The camp, trade and equipment screens are redrawn for wide displays.

## Three ways to run, upscaling and frame generation

The renderer runs in one of three ways, chosen in the settings:

| | Direct3D 11 in the game | Direct3D 11 in the 64-bit render host | Direct3D 12 in the 64-bit render host |
|---|---|---|---|
| Where it runs | inside the 32-bit game | a separate 64-bit process: the game keeps much more memory | a separate 64-bit process |
| Upscaling | AMD FSR 2 | NVIDIA DLSS and DLAA (RTX), AMD FSR 2 | NVIDIA DLSS and DLAA (RTX), AMD FSR 3.1 |
| Frame generation | – | – | NVIDIA DLSS Frame Generation (RTX 40 and 50), AMD FSR 3.1 frame generation |
| Latency | – | – | NVIDIA Reflex, latency pacing |
| Ray tracing | – | – | sun shadows, bounce light, lamp light, ambient occlusion, reflections, DLSS Ray Reconstruction |

All three have SMAA, sharpening after upscaling, and a render scale for the
world with the interface kept at full resolution. A card that can't start
Direct3D 12 stays on Direct3D 11.

## Installing

See [System requirements and performance](#system-requirements-and-performance)
for what your PC needs.

1. Download the zip from the
   [latest release](https://github.com/Ilufus/eid3d-public/releases/latest).
2. Find the folder that holds the game's `game.exe`. In the standard
   installation (GOG among them) that is the game's main folder; some mod
   builds (Dejavu among them) keep `game.exe` in an `Engine` folder inside it.
   XXX-MOD: use the folder that holds `XXXM.exe`, keep `XXX-MOD.asi` there,
   and start the game with `XXXM.exe` (starting it through `XXX-MOD.exe` has
   not been tested).
3. Copy everything from the zip into that folder (back up any `ddraw.dll`
   already there):
   - `ddraw.dll`;
   - the 64-bit render host: `eid3d11_x64_host.exe`, its DLLs, the `D3D12`
     folder and the licence texts;
   - the folders `eid3d11_shader_cache`, `eid3d_materials` and
     `eid3d_hosted`, directly next to `game.exe` (when updating, delete the
     old folders first).
4. Full-size textures (recommended, once): the game loads every texture at
   half size (a 512×512 texture as 256×256) unless its own `TextureQuality`
   setting is 0, and no menu in the game changes it. Close the game, then run
   this line once in a Command Prompt (it changes only that setting):

   ```
   reg add "HKCU\Software\Nival Interactive\EvilIslands\General Settings" /v TextureQuality /t REG_DWORD /d 0 /f
   ```

   Lost in Astral keeps its settings under its own name: there use
   `EITESTTEST2` in place of `EvilIslands`. XXX-MOD keeps them under
   `EvilIslands Add-on`:

   ```
   reg add "HKCU\Software\Nival Interactive\EvilIslands Add-on\General Settings" /v TextureQuality /t REG_DWORD /d 0 /f
   ```

Start the game and press F10 for the settings. The first start suggests a
preset for your graphics card and explains the main choices. To build it
yourself, see [BUILDING.md](BUILDING.md).

## System requirements and performance

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-lowest.jpg"><img src="docs/media/thumb/preset-lowest.jpg" width="400" alt="Preset Lowest"></a><br><sub>Lowest</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-low.jpg"><img src="docs/media/thumb/preset-low.jpg" width="400" alt="Preset Low"></a><br><sub>Low</sub></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-medium.jpg"><img src="docs/media/thumb/preset-medium.jpg" width="400" alt="Preset Medium"></a><br><sub>Medium</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-high.jpg"><img src="docs/media/thumb/preset-high.jpg" width="400" alt="Preset High"></a><br><sub>High</sub></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-ultra.jpg"><img src="docs/media/thumb/preset-ultra.jpg" width="400" alt="Preset Ultra"></a><br><sub>Ultra</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-ultra-rt.jpg"><img src="docs/media/thumb/preset-ultra-rt.jpg" width="400" alt="Preset Ultra + RT"></a><br><sub>Ultra + RT</sub></td>
</tr></table>

Everything is modular: every feature has its own setting in F10, and the
presets are only starting points. On the first start the renderer picks a
preset and a backend from your graphics card:

The start preset is picked from the card type (integrated, older, or a
current card with DirectX 12 Ultimate-class features) and its video memory;
system RAM and the CPU aren't used. Everything can be changed in the settings.

| Preset | Card | Video memory (VRAM) | Backend picked |
|---|---|---|---|
| Lowest | integrated graphics (Intel, AMD) | any | Direct3D 11 (64-bit host) |
| Low | older cards: GeForce GTX 10 and 16, Radeon before RX 6000 | any | Direct3D 11 (64-bit host) |
| Low | current cards | under 1.8 GB | Direct3D 12* |
| Medium | current cards | 1.8 to 6 GB | Direct3D 12* |
| High | current cards | 6 to 13.5 GB | Direct3D 12* |
| Ultra | current cards | 13.5 GB or more | Direct3D 12* |

Video memory here is the budget Windows reports for the card, a little under
its total.

\* A current card is a dedicated card that reports DirectX ray tracing tier 1.1.
Direct3D 12 is chosen on it, and
it needs shader model 6.6 and resource binding tier 3; integrated graphics
and older cards start on Direct3D 11, and so does any card where Direct3D 12
can't start (the settings window says why). Ray tracing is off by default on
every preset and is turned on in the settings.

Measured examples (in play, not paused; the GeForce RTX 5090 rows on this release, the others on earlier builds):

| Card | Resolution | Preset | Ray tracing | Upscaling / frame generation | Renderer | Scene | Speed |
|---|---|---|---|---|---|---|---|
| GeForce RTX 5090 | 3840x2160 | Ultra | off | DLAA (native resolution), no frame generation | Direct3D 12 | Suslanger, open map | about 99 fps |
| GeForce RTX 5090 | 3840x2160 | Ultra | High + DLSS Ray Reconstruction | DLAA (native resolution), no frame generation | Direct3D 12 | Suslanger, open map | about 54 fps |
| GeForce RTX 5090 | 3840x2160 | Ultra | off | DLAA (native resolution), no frame generation | Direct3D 12 | Gipat village vista | about 83 fps |
| GeForce RTX 5090 | 3840x2160 | Ultra | High + DLSS Ray Reconstruction | DLAA (native resolution), no frame generation | Direct3D 12 | Gipat village vista | about 45 fps |
| GeForce RTX 3070 Laptop | 2560x1600 | High | off | off (native), no frame generation | Direct3D 12 | Suslanger, open map | about 65 fps |
| GeForce RTX 3070 Laptop | 2560x1600 | High | off | off (native), no frame generation | Direct3D 11 in the game | Ingos with the party | about 52 fps |
| Intel Iris Xe (laptop) | 2560x1600 | Lowest | off | off (native), no frame generation | Direct3D 11, 64-bit host | Suslanger, open map | about 84 fps |
| AMD Radeon integrated (2 CUs) | 1920x1080 | Lowest | off | native resolution, no frame generation | Direct3D 11, 64-bit host | in play | about 60 fps (a tester's report) |

Tested so far: integrated Intel Iris Xe and AMD Radeon graphics, Radeon
RX 580 and RX 6800 XT, GeForce GTX 1070 Ti, and GeForce RTX 2080 Ti, 3060 Ti,
3070 laptop, 4070, 5060 laptop, 5070 Ti and 5090.

**Windows and graphics API**

- Windows 10 or 11, 64-bit, for the 64-bit render host. On Linux it runs
  through Proton.
- Windows 7 SP1: not tested. It needs a Direct3D 11 card (feature level
  11_0), and the 64-bit host needs 64-bit Windows. The one Windows 7 report
  so far had a card below feature level 11_0.
- A Direct3D 11 graphics card at feature level 11_0. Below that the renderer
  shows a notice and draws no world.
- Direct3D 12: shader model 6.6 and resource binding tier 3. The Direct3D 12
  runtime it needs (Agility SDK 1.620) ships in the `D3D12` folder. If
  Direct3D 12 can't start, Direct3D 11 runs and the settings window says why.
- Ray tracing: DXR tier 1.1.
- No Visual C++ redistributable or DirectX June 2010 runtime is needed.

**Drivers**

We recommend updating to the latest driver for your graphics card. There have been known cases of crashes with the renderer that were resolved by
updating to the latest GPU driver.

## Layout

| Folder | What |
|---|---|
| `Source/` | the renderer: the `ddraw.dll` entry points, the owned scene, shaders |
| `Host/` | the 64-bit render host (Direct3D 11 and Direct3D 12, DLSS, FSR 3, Reflex) |
| `Data/` | material maps and generated plant data the renderer loads at runtime |
| `Assets/` | interface art and terrain blend masks built into the DLL |
| `ThirdParty/` | Dear ImGui, meshoptimizer, SMAA and FSR 2 shaders |
| `Tools/` | build helpers and source generators |
| `docs/media/` | the pictures on this page |

[ARCHITECTURE.md](ARCHITECTURE.md) is a short tour of the source.

## Credits

- [GD3D11](https://github.com/kirides/GD3D11): the Direct3D 11 renderer for
  Gothic, whose design showed how to take over an old game's renderer.
- [EI-HD-tiles](https://github.com/aspadm/EI-HD-tiles) by aspadm: tile atlas work
  for Evil Islands.
- [Demoth](https://github.com/koteyur), author of addon.dll, the Evil Islands
  engine extension, for permission to adapt parts of its graphics code.
- [Samolleg](https://github.com/Samolleg), for help with the Russian interface text.
- [LostSoulOne](https://github.com/LostSoulOne), for the town cat model, based on
  the game's tiger.

Special thanks to [Cursed Lands](https://github.com/TheWWWorm/CursedLands).

## Licence

The renderer's own code is licensed under the PolyForm Noncommercial
License 1.0.0: free for any noncommercial use, with credit (see
[LICENSE.md](LICENSE.md) and [NOTICE.md](NOTICE.md)). See
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the components it uses.
The game's art in the pictures belongs to its owners.
