# Modding EID3D

English | [Русский](README.ru.md)

Documentation for modders who add creatures, equipment, maps or whole mods to
Evil Islands and want them to look right under EID3D. Everything here is taken
from the renderer's code and shipped data.

| Page | What it covers |
|---|---|
| [materials.md](materials.md) | The material guide (English and Russian): classes, `units.json`, region maps, fur, adding a class, testing. |
| [data-folders.md](data-folders.md) | Every data folder and file EID3D reads, its format, whether you can add or override entries, and where it must sit relative to `game.exe`. |
| [mod-support.md](mod-support.md) | How EID3D recognises `game.exe`, finds the active mod's data through the registry and `config.reg`, detects `addon.dll`, and what is handled per mod. How to ask for support for a new mod. |
| [settings.md](settings.md) | The `eid3d11.ini` keys useful for testing, the F10 window, the developer views, the material view, F11 captures and the Shift+F11 diagnostics package. |
| [authoring-tools.md](authoring-tools.md) | The scripts that produced the shipped data, their inputs and outputs, and whether each is ready to publish. |

Problems and requests for new mods go to
<https://github.com/Ilufus/eid3d-public/issues>.
