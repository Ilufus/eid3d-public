# EID3D feature list

English | [Русский](FEATURES.ru.md)

The full list of what the renderer does, from the release code. Items marked **(D3D12)** need the Direct3D 12 renderer. Items marked **(optional)** are off by default and can be turned on in the settings window (F10).

## Display & upscaling

- Three ways to run, chosen in the settings window: Direct3D 11 inside the game, Direct3D 11 in the 64-bit render host, or Direct3D 12 in the 64-bit render host.
- Native widescreen with a wider field of view (not stretched), from 4:3 up to 32:9 super-ultrawide.
- Borderless fullscreen or a resizable window at any size; display changes apply without restarting.
- NVIDIA DLSS upscaling and DLAA (RTX cards).
- AMD FSR upscaling and Native AA on most graphics cards (FSR 3.1 on Direct3D 12, FSR 2 on Direct3D 11).
- Adjustable sharpening after upscaling.
- Render scale for the 3D world when upscaling is off; interface, text and cursor stay at full resolution.
- Frame generation: NVIDIA DLSS Frame Generation (RTX 40/50) or AMD FSR frame generation, with a minimum-FPS threshold (D3D12) (optional).
- NVIDIA Reflex low-latency mode, with Boost (D3D12) (optional).
- Latency pacing for lower input delay without capping the frame rate (D3D12) (optional).
- SMAA anti-aliasing.
- Up to 16x anisotropic texture filtering, including the interface and character previews.
- VSync, frame rate limit, and a separate frame rate limit while the game is in the background.
- Choose whether the game keeps running or pauses while another window is in front.
- Loading screens and movies keep their shape on wide screens, with black or soft blurred side bars.

## Interface

- Full gameplay HUD on wide screens, kept within a 16:9 or 21:9 area or spread across the full width.
- HUD scale from 50% to 120%, with matching click areas.
- HUD editor: unlock the layout, then drag and resize panels on screen.
- Per-panel scale, layout direction (spell bar, ability bar, portraits, weapons, quick items) and border size and transparency.
- Panels can fade out when idle and fade back in on hover or new information, each with its own transparency.
- Shareable interface profiles: save HUD layouts as files and load ones from other players.
- Camp, trade and equipment screens redrawn for wide displays up to 32:9, with a wide inventory grid; switchable back to the original layout.
- Adjustable size for loot and quest messages and for floating combat text.
- Combat healthplates above characters, with HP values, buff and debuff icons and remaining durations, all configurable.
- Buffs and debuffs shown on the party portraits.
- Party portraits drawn from each member's real head and hair, with an optional helmet.
- Glow highlight on the character or object under the cursor; optional glow on selected characters and on characters with something to say at the base (optional).
- World map with miniature previews of each section's terrain and scenery (optional).
- Smoothed cursor at any resolution, with adjustable size and an option to keep it inside the game window.
- Camera pan smoothing (experimental, optional).
- Renderer menus in English or Russian, chosen automatically from the Windows language or by hand.

## World & terrain

- Natural, irregular blending between ground materials instead of repeating tile edges.
- Reduced visible tiling and sharper ground detail.
- Cliffs textured with the map's own ground art without stretching, and optionally rounded cliff shapes.
- Buildings, rocks and fences blend into the ground they stand on.
- Neighbouring maps drawn beyond the map edge, with adjustable draw distance and haze.
- Distant land fades into the sky or fog instead of cutting off.
- Distant objects and tree crowns use simplified versions to stay fast, with adjustable tree detail distance.
- Procedural grass, flowers, leaves, stones, reeds and desert plants, with adjustable density and distance.
- Grass bends where characters walk.
- Characters leave trails in snow that slowly fill back in.
- Tree and bush leaves sway in the wind.
- Wind that changes over time and with the weather.

## Lighting & shadows

- Sun and moon shadows with adjustable resolution, near and distant layers, and soft edges.
- Shadows from neighbouring-map trees and objects.
- Shadows from grass and ground cover.
- Lamp, torch and fire shadows.
- Ambient occlusion in corners, creases and where objects meet the ground.
- Bounce light from torches, campfires, lamps, lava and the sun.
- Lava and other glowing surfaces light their surroundings.
- Magic and fire particles light the world around them.
- Adjustable cave brightness and darkness.
- Light following each player-controlled hero (optional).
- Ray tracing presets (experimental, D3D12, ray tracing graphics card required) (optional):
  - ray traced sun shadows;
  - ray traced ambient occlusion;
  - ray traced bounce light;
  - ray traced lamp, torch and fire light;
  - ray traced reflections on water and on smooth metal, crystal, glass and wet surfaces;
  - NVIDIA DLSS Ray Reconstruction (optional).

## Materials & characters

- Metal, leather, cloth and bone on characters, and stone, wood and plaster on buildings, react differently to sun, sky and lamps, keeping the original painted colours.
- Surface relief on world objects and ground.
- Layered fur on creatures and fur armour.
- Hair strands grown from the scalp instead of flat hair meshes, with hair fitted under helmets.
- Surfaces look wet after rain and dry again over time.

## Water

- Water reflections of the world and the sky, with adjustable quality.
- Realistic water with refraction, depth colour and sun glints.
- Sea waves, breaking surf and foam on open coasts.
- Flowing rivers and redrawn waterfalls with spray and mist.
- Wakes and foam around characters moving through water.
- Raindrop rings on water while it rains.

## Weather & effects

- Animated sky with clouds, sun, moon, stars and moving cloud shadows.
- Storm clouds with distant lightning.
- Atmospheric haze and morning ground fog by time and weather, or volumetric fog with swamp mist.
- Sun shafts through trees, fog and mist.
- Rain and snow with adjustable density and strength.
- Sand storms in the desert.
- Sand tendrils blowing off dune crests.
- Wind streaks that trace strong gusts.
- Fire burns the land: spells ignite grass and trees, foliage burns away and the ground chars (D3D12).
- Fire chars structures: huts, tents and fences burn black, buildings char (D3D12).
- Ambient particles: pollen, falling leaves, dust, embers and fireflies.
- Bloom around bright light, lava, fire and magic.
- Depth of field when the camera tilts toward the horizon (optional).
- Adjustable effect distance for campfires, torches, particles and lights.
- Critters: small animals and birds that react to your party, including rats, spiders, frogs, lizards, snakes, crabs, birds, bats, fish, squirrels and cats, each type switchable with its own spawn weight.
- Tumbleweeds rolling with the wind over the desert.

## Performance & stability

- 64-bit render host: the renderer and graphics driver run in a separate 64-bit process, leaving the 32-bit game much more memory (required for DLSS and Direct3D 12).
- One-click 4 GB memory mode for the game executable.
- Automatically lowers texture and shadow resolution when settings need more video memory than the card has, with a warning before saving such settings.
- Shaders, textures, characters and grass prepared under the loading screen, which stays until the world is ready.

## Settings & diagnostics

- F10 settings window with search, tooltips and immediate preview; OK saves, Cancel reverts.
- Low, Medium, High and Ultra presets, with a suggestion based on your graphics card on first start.
- Welcome window on first start explaining the main choices.
- Video memory and game memory use shown in the settings window, per feature.
- F11 saves a frame capture; Shift+F11 also packs a diagnostics archive for problem reports.
