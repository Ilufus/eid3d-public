# EID3D materials: guide for modders

New creatures, armour and weapons. English first, then Russian.

- [English](#english)
- [Русский](#русский)

---

## English

The renderer gives every unit texture a physically based material (how rough,
how metallic, how much sheen, whether it grows fur). The data lives in this
folder (`Engine\eid3d_materials`) and is read when the game starts. After any
change, restart the game.

### Files

| File | What it holds |
|---|---|
| `classes.json` | The material classes: index number, roughness, metal, f0, relief, sheen, strands. Also `"items"`: which class each item material code gets (e.g. `"metal/mt": mithril`). |
| `units.json` | Textures that are not equipment (creatures, monsters, fixed NPC bodies): the class per texture, optionally per model part. `"skins"`: the class of a model's base skin. |
| `maps\` | Region maps: per-pixel class labels for one texture, so that one texture can be partly metal, partly leather, wood, etc. |

### How a texture gets its material

#### 1. Armour, weapons, shields (items in items.idb)

The texture name follows the game's pattern

```
<model><kind>_<NN>.<code>.<variant>     e.g. unhumapl_14.mt.0
```

(kind: `hl pl lg sh pt bt gl sw ax dg sp hm bw cb sd tp sf ts ta th tf`).

The whole texture takes the class of its material code from `classes.json`
`"items"` (`mt` = mithril, `st` = steel, ...). A new material code needs a line
in `"items"`: `"<type>/<code>": "<class>"`.

If the item mixes materials (wooden haft, cloth, straps, metal fittings), add a
region map (see below). Without one, the whole item is one material - a common
cause of "cloth that shines like metal".

#### 2. Creatures and other fixed textures

Add the texture name (lower case, without extension) to `units.json`
`"textures"`:

```json
"mywolf00": "hide"
```

or, to give model parts their own class by their texture area:

```json
"mywolf00": {"class": "hide", "model": "unmywolf",
             "parts": {"jaw": "bone", "claws": "horn"}}
```

A texture that is in neither place gets the `"skin"` class (characters) or the
fallback class - a lit unit without a material shows magenta in material view 2
(see [Testing](#testing)).

#### 3. Character base skins (`<model>skin_NN`)

`units.json` `"skins"`: `{"<model>": "<class>"}` - e.g. skeletons use bone.

### Region maps (`maps\*.png`)

- An 8-bit **indexed** (palette) PNG. Each pixel's palette index is a class
  index from `classes.json`; 0 means "the item's own class".
  Any size works: it is sampled by the texture's UV, so a 128x128 map can label
  a 1024x1024 texture. Draw it over the texture as a guide, but the saved map
  holds labels only - never copy game art into it.
- Save without antialiasing, smoothing, resampling or dithering: every pixel
  must be an exact class index. A map that is not an indexed PNG is ignored
  (logged as `region map ... ignored` in `Engine\host.log` when the 64-bit
  host draws, otherwise in `%LOCALAPPDATA%\EID3D11\bridge.jsonl`).
- File name, tried in this order (family = the texture name before the material
  code, WxH = the game texture's size in pixels):

  ```
  <family>.<code>.<variant>@WxH.png   e.g. unhumapl_14.mt.0@1024x1024.png
  <family>.<code>.<variant>.png
  <family>.<variant>@WxH.png          one map for all codes of a family
  <family>.<variant>.png
  ```

  Use the `@WxH` name when HD and low-resolution art have different layouts.
- Optional sidecar `<same name>.json` restricts a family map:

  ```json
  {"type": "metal", "codes": ["st", "mt"]}
  ```

  (a map then only applies to those material codes). Any other fields are notes.

### Fur

- Armour: texels labelled `fur` (81) or `fur_pt` (80) grow fur strands (setting
  "Fur and hair"). Label teeth, eyes, cloth and leather next to fur as their own
  classes so no fur grows there; `fur_coat` (83) looks like fur but grows no
  strands (muzzles, trims).
- Creature body coats (wolves, tigers, boars...) are set per model in the
  renderer, not in this folder. For a new furry creature, send us its model name
  and we add it.
  The coat covers the whole creature except texels of a "bare" class (horn 77,
  bone 76, eye 39, flesh_wet 68): label antlers, horns, tusks, fangs (horn) and
  mouths (flesh_wet) on the head art in its region map.

### Adding a class

Add an entry to `classes.json` `"classes"` with an unused index (1-254):

```json
"my_metal": {"index": 90, "roughness": 0.3, "metal": 1, "f0": 0.04,
             "relief": 0.4, "sheen": 0, "color": "#aabbcc"}
```

- `roughness` 0 (mirror) to 1 (matte);
- `metal` 0 or 1;
- `f0` is the reflectance of non-metals (0.04 for most);
- `relief` scales the texture's painted bumps;
- `sheen` is cloth/velvet;
- `"strands": true` makes it grow fur;
- `"bare": true` keeps creature coats off it;
- `"coat": 0.25` makes a creature coat a quarter as long on it, 3.5 three and a
  half times (a sleek hide, a mane);
- `"color"` is only the label colour in tools.
- `"gem": true` (f0 .12 to .25) shades a cut stone (diamond armour);
- `"crystal": true` (f0 exactly .10) shades a big magical crystal lit from
  inside, and world objects show the scene behind it (crystal_world: the Gipat
  crystals). f0 .09 to .11 is reserved for crystals.

### Testing

Material view (developer views: `[overlay] developer_views=true` in
`eid3d11.ini`, then Shift+F10 -> Graphics -> Materials; or `material_view`
in the ini, see [settings.md](settings.md)):

1. roughness (dark = glossy, light = rough)
2. metal (white = metal; magenta = a lit unit WITHOUT a material)
3. dielectric F0 (red), sheen (green), crevice occlusion (blue)

Look at the item up close under sun and a torch. Restart after edits.

Send finished maps and json changes to us so they ship with the renderer.

---

## Русский

EID3D материалы - руководство для моддеров (новые существа, броня, оружие).

Рендерер даёт каждой текстуре юнита физически корректный материал (насколько
шершавый, металлический, есть ли блеск ткани, растёт ли мех). Данные лежат в
этой папке (`Engine\eid3d_materials`) и читаются при запуске игры. После любых
изменений перезапустите игру.

### Файлы

| Файл | Что в нём |
|---|---|
| `classes.json` | Классы материалов: номер, roughness, metal, f0, relief, sheen, strands. Также `"items"`: какой класс у каждого кода материала предмета (например `"metal/mt": mithril`). |
| `units.json` | Текстуры, которые не являются снаряжением (существа, монстры, тела NPC): класс на текстуру, при желании на часть модели. `"skins"`: класс базовой кожи модели. |
| `maps\` | Карты областей: метки класса по пикселям одной текстуры, чтобы текстура была частично металлом, частично кожей, деревом и т. д. |

### Как текстура получает материал

#### 1. Броня, оружие, щиты (предметы из items.idb)

Имя текстуры по образцу игры:

```
<модель><вид>_<NN>.<код>.<вариант>     например unhumapl_14.mt.0
```

(вид: `hl pl lg sh pt bt gl sw ax dg sp hm bw cb sd tp sf ts ta th tf`).

Вся текстура получает класс своего кода материала из `"items"` в
`classes.json` (`mt` = мифрил, `st` = сталь, ...). Новому коду материала нужна
строка в `"items"`: `"<тип>/<код>": "<класс>"`.

Если предмет из нескольких материалов (деревянное древко, ткань, ремни,
металлическая фурнитура), добавьте карту областей (ниже). Без неё весь
предмет - один материал; частая причина "ткань блестит как металл".

#### 2. Существа и прочие фиксированные текстуры

Добавьте имя текстуры (строчными, без расширения) в `"textures"` файла
`units.json`:

```json
"mywolf00": "hide"
```

или, чтобы части модели получили свой класс по своей области текстуры:

```json
"mywolf00": {"class": "hide", "model": "unmywolf",
             "parts": {"jaw": "bone", "claws": "horn"}}
```

Текстура, которой нет ни там, ни там, получает класс `"skin"` (персонажи) или
запасной класс - освещённый юнит без материала в режиме просмотра 2
показывается пурпурным (см. [Проверка](#проверка)).

#### 3. Базовая кожа персонажей (`<модель>skin_NN`)

`"skins"` в `units.json`: `{"<модель>": "<класс>"}` - например у скелетов bone.

### Карты областей (`maps\*.png`)

- 8-битный **индексированный** (с палитрой) PNG. Индекс палитры каждого
  пикселя - номер класса из `classes.json`; 0 - "собственный класс предмета".
  Размер любой: карта читается по UV текстуры, так что карта 128x128 может
  размечать текстуру 1024x1024. Рисуйте поверх текстуры как подсказки, но в
  сохранённой карте должны быть только метки - не копируйте в неё игровую
  графику.
- Сохраняйте без сглаживания, размытия, масштабирования и дизеринга: каждый
  пиксель - точный номер класса. Карта не в индексированном PNG игнорируется
  (`region map ... ignored` в `Engine\host.log`, если рисует 64-битный
  хост, иначе в `%LOCALAPPDATA%\EID3D11\bridge.jsonl`).
- Имя файла, проверяется в таком порядке (семейство = имя текстуры до кода
  материала, WxH = размер игровой текстуры в пикселях):

  ```
  <семейство>.<код>.<вариант>@WxH.png  например unhumapl_14.mt.0@1024x1024.png
  <семейство>.<код>.<вариант>.png
  <семейство>.<вариант>@WxH.png         одна карта на все коды семейства
  <семейство>.<вариант>.png
  ```

  Используйте имя с `@WxH`, если у HD и низкого разрешения разная раскладка.
- Необязательный файл `<то же имя>.json` ограничивает карту семейства:

  ```json
  {"type": "metal", "codes": ["st", "mt"]}
  ```

  (карта применяется только к этим кодам). Прочие поля - заметки.

### Мех

- Броня: пиксели с классом `fur` (81) или `fur_pt` (80) растят пряди меха
  (настройка "Fur and hair"). Зубы, глаза, ткань и кожу рядом с мехом
  размечайте своими классами, чтобы мех там не рос; `fur_coat` (83) выглядит
  как мех, но прядей не растит (морды, оторочка).
- Мех тела существ (волки, тигры, кабаны...) задаётся по модели в самом
  рендерере, а не в этой папке. Для нового пушистого существа пришлите нам имя
  его модели - мы добавим.
  Мех покрывает всё существо, кроме пикселей "голого" класса ("bare": horn 77,
  bone 76, eye 39, flesh_wet 68): рога, бивни, клыки (horn) и пасть
  (flesh_wet) на текстуре головы размечайте в карте регионов.

### Новый класс

Добавьте запись в `"classes"` файла `classes.json` с неиспользуемым номером
(1-254):

```json
"my_metal": {"index": 90, "roughness": 0.3, "metal": 1, "f0": 0.04,
             "relief": 0.4, "sheen": 0, "color": "#aabbcc"}
```

- `roughness` от 0 (зеркало) до 1 (матовый);
- `metal` 0 или 1;
- `f0` - отражение неметаллов (обычно 0.04);
- `relief` усиливает нарисованный рельеф текстуры;
- `sheen` - блеск ткани/бархата;
- `"strands": true` - растит мех;
- `"bare": true` - мех существ здесь не растёт;
- `"coat": 0.25` - мех существа здесь вчетверо короче, 3.5 - в три с половиной
  раза длиннее (гладкая шкура, грива);
- `"color"` - только цвет метки в инструментах.

### Проверка

Material view (developer views: `[overlay] developer_views=true` in
`eid3d11.ini`, then Shift+F10 -> Graphics -> Materials; or `material_view`
in the ini, see [settings.md](settings.md)):

1. шероховатость (тёмное = глянец, светлое = матовое)
2. металл (белое = металл; пурпурное = освещённый юнит БЕЗ материала)
3. f0 неметаллов (красный), блеск ткани (зелёный), затенение щелей (синий)

Смотрите предмет вблизи при солнце и факеле. После изменений перезапуск.

Готовые карты и изменения json присылайте нам, чтобы они вошли в рендерер.
