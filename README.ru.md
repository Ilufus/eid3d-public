<p align="center"><img src="docs/media/brand/eid3d-logo-800.png" width="700" alt="EID3D"></p>

<p align="center"><a href="README.md">English</a> | Русский</p>

# EID3D: современный рендер для «Проклятых земель»

<p align="center"><a href="docs/media/full/title-gipat-village.jpg"><img src="docs/media/thumb/title-gipat-village.jpg" width="100%" alt="Деревня на Гипате в утренней дымке"></a></p>

EID3D заменяет графический движок игры «Проклятые земли» (*Evil Islands:
Curse of the Lost Soul*, Nival, 2000). Он заменяет библиотеку DirectDraw игры
(`ddraw.dll`): достаточно скопировать его в папку с игрой, саму игру менять
не нужно. Для Direct3D 12 и 64-битного режима Direct3D 11 рядом запускается
отдельный 64-битный хост рендера. Игровая логика, ИИ и анимация остаются
оригинальными, а всю картинку рисует рендер. Острова сохраняют свои оригинальные текстуры и цвета, а свет,
тени, вода, растительность, погода и интерфейс нарисованы заново. Вся игра
целиком пройдена с ним на моде «Дежавю», для которого рендер изначально и
создавался.

Нужна ваша собственная копия игры: в этом репозитории нет игровых файлов.
Полный список возможностей — в [FEATURES.ru.md](FEATURES.ru.md).

**Скачать:** [последний выпуск](https://github.com/Ilufus/eid3d-public/releases/latest).

## Поддержка оригинальной игры и модов

EID3D — это замена рендера, а не переделка игры: оригинальная игра и её моды
работают как есть, со своими картами, моделями, скриптами и интерфейсом, а
рендер их рисует. Поддержка подтверждена для:

- **Оригинальной игры** — с addon.dll (расширением движка от сообщества) или
  без него.
- **«Дежавю»** — мода, под который рендер изначально создавался. Вся игра
  пройдена на нём от начала до конца.
- **«Затерянные в Астрале»** — со своим исполняемым файлом игры.
- **XXX-MOD** (10.8.1 HARD) — со своим `XXXM.exe`.
- **«Легенда об Эрланге»**.
- **«Сквозь Темноту»** — проверено на альфа-/демоверсии.
- **Classic Mod**.
- **Universal Mod**.

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/vanilla-start-village.jpg"><img src="docs/media/thumb/vanilla-start-village.jpg" width="400" alt="Оригинальная игра"></a><br><sub>Оригинальная игра.</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/vanilla-suslanger.jpg"><img src="docs/media/thumb/vanilla-suslanger.jpg" width="400" alt="Суслангер, оригинальная игра"></a><br><sub>Оригинальная игра.</sub></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/vanilla-ingos-snow.jpg"><img src="docs/media/thumb/vanilla-ingos-snow.jpg" width="400" alt="Ингос в снегу, оригинальная игра"></a><br><sub>Оригинальная игра.</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/vanilla-lava-temple.jpg"><img src="docs/media/thumb/vanilla-lava-temple.jpg" width="400" alt="Храм в лаве, освещённый лавой"></a><br><sub>Оригинальная игра.</sub></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/main-menu-rain.jpg"><img src="docs/media/thumb/main-menu-rain.jpg" width="400" alt="Главное меню под дождём"></a><br><sub>Оригинальная игра.</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/lost-in-astral-jigran.jpg"><img src="docs/media/thumb/lost-in-astral-jigran.jpg" width="400" alt="«Затерянные в Астрале»"></a><br><sub>«Затерянные в Астрале».</sub></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/legend-of-erlang-gipat-city.jpg"><img src="docs/media/thumb/legend-of-erlang-gipat-city.jpg" width="400" alt="«Легенда об Эрланге»"></a><br><sub>«Легенда об Эрланге».</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/through-darkness-gz1n.jpg"><img src="docs/media/thumb/through-darkness-gz1n.jpg" width="400" alt="«Сквозь Темноту»"></a><br><sub>«Сквозь Темноту» (альфа/демо).</sub></td>
</tr></table>

**Мододелам.** Мод может задать своим моделям карты материалов (шероховатость,
металл, мех и другое) — карты областей с небольшим JSON-файлом рядом — и
предоставить свои данные для других возможностей рендера, без изменений в
коде. Поддержку новых модов можно добавить по просьбе их авторов: откройте
issue в этом репозитории. В [docs/modding](docs/modding/README.ru.md) описаны
карты материалов (на английском и русском), папки с данными рендера, как
распознаются моды и как попросить поддержку нового мода, настройки ini для
тестов и скрипты для подготовки данных.

## Освещение и тени

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/suslanger-oasis.jpg"><img src="docs/media/thumb/suslanger-oasis.jpg" width="400" alt="Оазис на Суслангере"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/suslanger-walled-city.jpg"><img src="docs/media/thumb/suslanger-walled-city.jpg" width="400" alt="Город за стенами на Суслангере"></a></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/swamp-camp-fire.jpg"><img src="docs/media/thumb/swamp-camp-fire.jpg" width="400" alt="Лагерь на болоте у костра в тумане"></a></td>
</tr></table>

Солнце и луна отбрасывают мягкие тени от зданий, деревьев, травы и
персонажей — вблизи и вдали, а свет меняется в течение дня. Углы и складки
рельефа темнеют там, куда свет не доходит, а земля вдали растворяется в
дымке, а не обрывается.

## Трассировка лучей: свет и отражения

<table><tr>
<td width="410" valign="top" align="center"><img src="docs/media/rt-on-off-river.gif" width="400" alt="Трассировка лучей выкл. и вкл. у реки на Гипате"></td>
<td width="410" valign="top" align="center"><img src="docs/media/rt-on-off-refuge.gif" width="400" alt="Трассировка лучей выкл. и вкл. в лагере Последнего Укрытия"></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/rt-reflections-river.jpg"><img src="docs/media/thumb/rt-reflections-river.jpg" width="400" alt="Река и мост отражаются в воде"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/ingos-village-lake.jpg"><img src="docs/media/thumb/ingos-village-lake.jpg" width="400" alt="Деревня на Ингосе у озера"></a></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/refuge-armour-campfire.jpg"><img src="docs/media/thumb/refuge-armour-campfire.jpg" width="400" alt="Доспех отражает костёр и лаву"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/refuge-armour-campfire-crop.jpg"><img src="docs/media/thumb/refuge-armour-campfire-crop.jpg" width="400" alt="Крупно: доспех отражает костёр"></a></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/ingos-soldier-armour.jpg"><img src="docs/media/thumb/ingos-soldier-armour.jpg" width="400" alt="Доспех ингосского солдата отражает снег"></a></td>
</tr></table>

На видеокарте с аппаратной трассировкой лучей рендер на Direct3D 12 может
трассировать солнечные тени, переотражённый свет, свет ламп и факелов,
затенение (ambient occlusion) и отражения. Вода отражает берега, мосты и
небо, а факелы, костры, лава и магия освещают всё вокруг. NVIDIA DLSS Ray
Reconstruction убирает шум с трассированного света.

## Вода

<table><tr>
<td width="410" valign="top" align="center"><img src="docs/media/fish-gipat-river-rain.gif" width="400" alt="Рыба в реке на Гипате под дождём"></td>
<td width="410" valign="top" align="center"><img src="docs/media/sea-coast-start-island.gif" width="400" alt="Волны у берега стартового острова"></td>
</tr></table>

Вода преломляет то, что под ней, темнеет с глубиной и бликует на солнце. На
открытых берегах моря — волны, прибой и пена; реки текут, водопады
разбрасывают брызги и туман, а дождь оставляет на воде круги. В реках и
озёрах плавают косяки рыб, которые разбегаются от отряда.

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/gipat-stream.jpg"><img src="docs/media/thumb/gipat-stream.jpg" width="400" alt="Ручей на Гипате"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/gipat-falls.jpg"><img src="docs/media/thumb/gipat-falls.jpg" width="400" alt="Пороги в холмах Гипата"></a></td>
</tr></table>

## Растительность, трава и рельеф

<table><tr>
<td width="410" valign="top" align="center"><img src="docs/media/wind-sway-gipat-spruces.gif" width="400" alt="Ветер в ельнике на Гипате"></td>
</tr></table>

Деревья и кусты качаются на ветру, который меняется вместе с погодой; трава,
цветы, камыш и камни покрывают землю и приминаются там, где проходят
персонажи. Типы почвы плавно переходят друг в друга вместо квадратных
тайлов, скалы сохраняют свою родную текстуру с карты, а соседние карты
видны за краем текущей.

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/ingos-snowy-pines.jpg"><img src="docs/media/thumb/ingos-snowy-pines.jpg" width="400" alt="Заснеженные сосны на Ингосе"></a></td>
</tr></table>

## Мех и волосы

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/tiger-fur.jpg"><img src="docs/media/thumb/tiger-fur.jpg" width="400" alt="Тигр в пустыне Суслангера"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/boar-fur.jpg"><img src="docs/media/thumb/boar-fur.jpg" width="400" alt="Кабан в лесу на Гипате"></a></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/gipat-village.jpg"><img src="docs/media/thumb/gipat-village.jpg" width="400" alt="Деревня на Гипате: жители и отряд"></a></td>
</tr></table>

У зверей и меховых доспехов растёт многослойный мех, а у персонажей —
настоящие пряди волос, растущие из кожи головы, вместо плоских моделей
причёсок; под шлемами волосы подогнаны по форме. Портреты отряда рисуются по
настоящим головам и причёскам героев.

## Огонь, погода и эффекты

<table><tr>
<td width="410" valign="top" align="center"><img src="docs/media/fire-burn-gipat-spruces.gif" width="400" alt="Огонь охватывает ельник на Гипате"></td>
<td width="410" valign="top" align="center"><img src="docs/media/snow-trail-ingos.gif" width="400" alt="Следы в снегу Ингоса"></td>
</tr></table>

Огненные заклинания поджигают траву и деревья: кроны сгорают, стволы и
земля обугливаются, хижины и заборы чернеют (Direct3D 12). Дождь и снег
идут по погоде, снег ложится на землю и крыши и сохраняет следы, а по
пустыне проходят песчаные бури, с гребней дюн срывается песок и катится
перекати-поле.

<table><tr>
<td width="410" valign="top" align="center"><img src="docs/media/snow-piling-up-timelapse.gif" width="400" alt="Снег засыпает Ингос, ускоренная съёмка"></td>
<td width="410" valign="top" align="center"><img src="docs/media/tumbleweeds-suslanger.gif" width="400" alt="Перекати-поле на Суслангере"></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/rain-river.jpg"><img src="docs/media/thumb/rain-river.jpg" width="400" alt="Дождь над рекой на Гипате"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/suslanger-sandstorm.jpg"><img src="docs/media/thumb/suslanger-sandstorm.jpg" width="400" alt="Песчаная буря на Суслангере"></a></td>
</tr></table>

## Материалы

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/dragon-ingos.jpg"><img src="docs/media/thumb/dragon-ingos.jpg" width="400" alt="Дракон над Ингосом"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/gipat-stone-face.jpg"><img src="docs/media/thumb/gipat-stone-face.jpg" width="400" alt="Скала на Гипате"></a></td>
</tr></table>

Металл, кожа, ткань, кость, чешуя, камень, дерево и штукатурка по-своему
реагируют на солнце, небо и лампы, сохраняя рисованные цвета игры. Объекты
и земля получают рельеф поверхности, а после дождя всё выглядит мокрым и
со временем высыхает.

## Интерфейс и широкие экраны

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/hud-buffs.jpg"><img src="docs/media/thumb/hud-buffs.jpg" width="400" alt="Интерфейс с эффектами над портретом"></a></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/equipment-ultrawide.jpg"><img src="docs/media/thumb/equipment-ultrawide.jpg" width="400" alt="Экран снаряжения в 3440x1440"></a></td>
</tr></table>

Игра работает в широкоформатном режиме нативно — с более широким обзором,
от 4:3 до 32:9, без растягивания. Интерфейс можно масштабировать и
перестраивать по панелям и сохранять как профиль, чтобы делиться им;
полоски здоровья и портреты показывают положительные и отрицательные
эффекты. Экраны лагеря, торговли и снаряжения перерисованы под широкие
мониторы.

## Три режима работы, масштабирование и генерация кадров

Рендер работает в одном из трёх режимов, который выбирается в настройках:

| | Direct3D 11 в игре | Direct3D 11 в 64-битном хосте | Direct3D 12 в 64-битном хосте |
|---|---|---|---|
| Где работает | внутри 32-битной игры | отдельный 64-битный процесс: у игры остаётся гораздо больше памяти | отдельный 64-битный процесс |
| Масштабирование | AMD FSR 2 | NVIDIA DLSS и DLAA (RTX), AMD FSR 2 | NVIDIA DLSS и DLAA (RTX), AMD FSR 3.1 |
| Генерация кадров | – | – | NVIDIA DLSS Frame Generation (RTX 40 и 50), генерация кадров AMD FSR 3.1 |
| Задержка | – | – | NVIDIA Reflex, сдвиг кадра (latency pacing) |
| Трассировка лучей | – | – | солнечные тени, переотражённый свет, свет ламп, затенение, отражения, DLSS Ray Reconstruction |

Во всех трёх режимах есть SMAA, повышение резкости после масштабирования и
масштаб рендеринга мира при интерфейсе в полном разрешении. Если видеокарта
не может запустить Direct3D 12, рендер остаётся на Direct3D 11.

## Установка

Что нужно компьютеру — в разделе
[Системные требования и производительность](#системные-требования-и-производительность).

1. Скачайте архив из
   [последнего выпуска](https://github.com/Ilufus/eid3d-public/releases/latest).
2. Найдите папку, где лежит `game.exe` игры. В обычной установке (в том числе
   GOG) это главная папка игры; некоторые сборки модов (в том числе «Дежавю»)
   держат `game.exe` в папке `Engine` внутри неё. XXX-MOD: папка, где лежит
   `XXXM.exe`; `XXX-MOD.asi` оставьте там и запускайте игру через `XXXM.exe`
   (запуск через `XXX-MOD.exe` не проверялся).
3. Скопируйте в эту папку всё содержимое архива (имеющийся `ddraw.dll`
   сохраните):
   - `ddraw.dll`;
   - 64-битный хост рендера: `eid3d11_x64_host.exe`, его DLL, папку `D3D12` и
     тексты лицензий;
   - папки `eid3d11_shader_cache`, `eid3d_materials` и `eid3d_hosted` — прямо
     рядом с `game.exe` (при обновлении сначала удалите старые папки).
4. Полноразмерные текстуры (рекомендуется, один раз): игра загружает все
   текстуры в половинном размере (текстуру 512×512 как 256×256), если её
   собственная настройка `TextureQuality` не равна 0, а в меню игры эта
   настройка не меняется. Закройте игру и один раз выполните эту строку в
   командной строке (она меняет только эту настройку):

   ```
   reg add "HKCU\Software\Nival Interactive\EvilIslands\General Settings" /v TextureQuality /t REG_DWORD /d 0 /f
   ```

   «Затерянные в Астрале» хранят настройки под своим именем: там вместо
   `EvilIslands` укажите `EITESTTEST2`. XXX-MOD хранит их в
   `EvilIslands Add-on`:

   ```
   reg add "HKCU\Software\Nival Interactive\EvilIslands Add-on\General Settings" /v TextureQuality /t REG_DWORD /d 0 /f
   ```

Запустите игру и нажмите F10, чтобы открыть настройки. При первом запуске
рендер предложит пресет для вашей видеокарты и объяснит основные варианты.
Как собрать рендер самостоятельно, описано в [BUILDING.md](BUILDING.md)
(на английском).

## Системные требования и производительность

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-lowest.jpg"><img src="docs/media/thumb/preset-lowest.jpg" width="400" alt="Пресет Lowest"></a><br><sub>Lowest</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-low.jpg"><img src="docs/media/thumb/preset-low.jpg" width="400" alt="Пресет Low"></a><br><sub>Low</sub></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-medium.jpg"><img src="docs/media/thumb/preset-medium.jpg" width="400" alt="Пресет Medium"></a><br><sub>Medium</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-high.jpg"><img src="docs/media/thumb/preset-high.jpg" width="400" alt="Пресет High"></a><br><sub>High</sub></td>
</tr></table>

<table><tr>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-ultra.jpg"><img src="docs/media/thumb/preset-ultra.jpg" width="400" alt="Пресет Ultra"></a><br><sub>Ultra</sub></td>
<td width="410" valign="top" align="center"><a href="docs/media/full/preset-ultra-rt.jpg"><img src="docs/media/thumb/preset-ultra-rt.jpg" width="400" alt="Пресет Ultra + RT"></a><br><sub>Ultra + RT</sub></td>
</tr></table>

Всё настраивается по отдельности: у каждой возможности есть своя настройка
в F10, а пресеты — лишь отправная точка. При первом запуске рендер выбирает
пресет и режим работы по вашей видеокарте.

Стартовый пресет выбирается по типу видеокарты (встроенная, старая или
современная — с возможностями уровня DirectX 12 Ultimate) и объёму её
видеопамяти; оперативная память и процессор не учитываются. Всё можно
изменить в настройках.

| Пресет | Видеокарта | Видеопамять (VRAM) | Режим |
|---|---|---|---|
| Минимальный (Lowest) | встроенная графика (Intel, AMD) | любая | Direct3D 11 (64-битный хост) |
| Низкий (Low) | старые карты: GeForce GTX 10 и 16, Radeon до RX 6000 | любая | Direct3D 11 (64-битный хост) |
| Низкий (Low) | современные карты | меньше 1,8 ГБ | Direct3D 12* |
| Средний (Medium) | современные карты | от 1,8 до 6 ГБ | Direct3D 12* |
| Высокий (High) | современные карты | от 6 до 13,5 ГБ | Direct3D 12* |
| Ультра (Ultra) | современные карты | 13,5 ГБ и больше | Direct3D 12* |

Здесь видеопамять — это объём, который Windows выделяет для карты; он
немного меньше полного.

\* Современная карта — это дискретная видеокарта с поддержкой трассировки
лучей DirectX уровня 1.1. На ней выбирается Direct3D 12, которому нужны
shader model 6.6 и resource binding tier 3; встроенная графика и старые
карты стартуют на Direct3D 11, как и любая карта, на которой Direct3D 12 не
запускается (окно настроек объясняет почему). Трассировка лучей по умолчанию
выключена на всех пресетах и включается в настройках.

Примеры замеров (в игре, без паузы; строки GeForce RTX 5090 — на этом релизе, остальные — на более ранних сборках):

| Видеокарта | Разрешение | Пресет | Трассировка | Масштабирование / генерация кадров | Режим | Сцена | Скорость |
|---|---|---|---|---|---|---|---|
| GeForce RTX 5090 | 3840x2160 | Ultra | выкл. | DLAA (нативное разрешение), без генерации кадров | Direct3D 12 | Суслангер, открытая карта | около 99 fps |
| GeForce RTX 5090 | 3840x2160 | Ultra | High + DLSS Ray Reconstruction | DLAA (нативное разрешение), без генерации кадров | Direct3D 12 | Суслангер, открытая карта | около 54 fps |
| GeForce RTX 5090 | 3840x2160 | Ultra | выкл. | DLAA (нативное разрешение), без генерации кадров | Direct3D 12 | вид на деревню на Гипате | около 83 fps |
| GeForce RTX 5090 | 3840x2160 | Ultra | High + DLSS Ray Reconstruction | DLAA (нативное разрешение), без генерации кадров | Direct3D 12 | вид на деревню на Гипате | около 45 fps |
| GeForce RTX 3070 Laptop | 2560x1600 | High | выкл. | выкл. (нативное), без генерации кадров | Direct3D 12 | Суслангер, открытая карта | около 65 fps |
| GeForce RTX 3070 Laptop | 2560x1600 | High | выкл. | выкл. (нативное), без генерации кадров | Direct3D 11 в игре | Ингос, с отрядом | около 52 fps |
| Intel Iris Xe (ноутбук) | 2560x1600 | Lowest | выкл. | выкл. (нативное), без генерации кадров | Direct3D 11, 64-битный хост | Суслангер, открытая карта | около 84 fps |
| AMD Radeon, встроенная (2 CU) | 1920x1080 | Lowest | выкл. | нативное разрешение, без генерации кадров | Direct3D 11, 64-битный хост | в игре | около 60 fps (по словам тестера) |

Уже проверено на: встроенной графике Intel Iris Xe и AMD Radeon, Radeon
RX 580 и RX 6800 XT, GeForce GTX 1070 Ti, а также GeForce RTX 2080 Ti,
3060 Ti, 3070 (ноутбук), 4070, 5060 (ноутбук), 5070 Ti и 5090.

**Windows и графический API**

- Windows 10 или 11, 64-битная, для 64-битного хоста рендера. В Linux
  работает через Proton.
- Windows 7 SP1: не проверялось. Нужна видеокарта с Direct3D 11 (feature
  level 11_0), а 64-битному хосту — 64-битная Windows. Единственный отчёт с
  Windows 7 пока был с видеокартой ниже feature level 11_0.
- Видеокарта с Direct3D 11 уровня feature level 11_0. Ниже этого рендер
  показывает сообщение и не рисует мир.
- Direct3D 12: shader model 6.6 и resource binding tier 3. Нужная среда
  Direct3D 12 (Agility SDK 1.620) поставляется в папке `D3D12`. Если
  Direct3D 12 не запускается, работает Direct3D 11, а окно настроек
  объясняет почему.
- Трассировка лучей: DXR tier 1.1.
- Visual C++ Redistributable и DirectX June 2010 не нужны.

**Драйверы**

Рекомендуем обновить драйвер видеокарты до последней версии. Были известные случаи вылетов с рендерером, которые устранялись обновлением
драйвера видеокарты до последней версии.

## Структура репозитория

| Папка | Что внутри |
|---|---|
| `Source/` | рендер: точки входа `ddraw.dll`, собственная сцена, шейдеры |
| `Host/` | 64-битный хост рендера (Direct3D 11 и Direct3D 12, DLSS, FSR 3, Reflex) |
| `Data/` | карты материалов и сгенерированные данные растений, которые рендер загружает при запуске |
| `Assets/` | графика интерфейса и маски смешивания рельефа, встроенные в DLL |
| `ThirdParty/` | шейдеры Dear ImGui, meshoptimizer, SMAA и FSR 2 |
| `Tools/` | вспомогательные скрипты сборки и генераторы кода |
| `docs/media/` | картинки с этой страницы |

[ARCHITECTURE.md](ARCHITECTURE.md) — краткий обзор исходного кода (на
английском).

## Благодарности

- [GD3D11](https://github.com/kirides/GD3D11) — рендер на Direct3D 11 для
  Gothic, на примере которого стало понятно, как заменить рендер старой игры.
- [EI-HD-tiles](https://github.com/aspadm/EI-HD-tiles) от aspadm — работа над
  атласами тайлов «Проклятых земель».
- [Demoth](https://github.com/koteyur), автор addon.dll — расширения движка
  «Проклятых земель», — за разрешение адаптировать части его графического кода.
- [Samolleg](https://github.com/Samolleg) — за помощь с русским текстом
  интерфейса.
- [LostSoulOne](https://github.com/LostSoulOne) — за модель городской кошки
  на основе игрового тигра.

Отдельное спасибо [Cursed Lands](https://github.com/TheWWWorm/CursedLands).

## Лицензия

Собственный код рендера распространяется по лицензии PolyForm Noncommercial
License 1.0.0: бесплатно для любого некоммерческого использования с
указанием авторства (см. [LICENSE.md](LICENSE.md) и [NOTICE.md](NOTICE.md)).
Используемые компоненты перечислены в
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Игровая графика на
картинках принадлежит её правообладателям.
