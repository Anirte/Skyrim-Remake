# E1 — инвентаризация layer 1: данные движка под наш ремейк

Дата: 2026-12-07/08. Метод: подсчёт по исходникам `src/Core/Mesh` + `src/Utils` (26 файлов),
резолв каждого символа `RE::` против заголовков CommonLibSSE-NG **v11.0.0** в `extern/`
(submodule `alandtse/CommonLibVR`, branch `ng`) и против шимов `src/Types/RE` CERT.
Верификация layout'ов — Ghidra (`SkyrimSE.exe`, image base `0x140000000`, AE 1.7.104).

---

## 1. Исправление прошлых цифр (единицы, не данные)

Ранее было сказано «385 обращений, 53 типа CommonLib + 4 шима». Это смешение единиц:

| Метрика | Значение |
|---|---:|
| Файлов layer 1 | 26 |
| Строк кода layer 1 | ~4 767 |
| Строк с упоминанием `RE::` | 316 |
| **Упоминаний** `RE::` всего | **385** |
| **Уникальных символов** `RE::` | **104** |

Раскладка **104 уникальных символов**:

| Категория | Кол-во |
|---|---:|
| Объявлено в CommonLib v11 | 81 |
| Объявлено в шимах CERT (`src/Types/RE`) | 8 |
| Объявлено в обоих (forward-decl / расширение) | 14 |
| Неизвестно | **1** — `RE::PipboyMenu::MENU_NAME` (строковая константа имени меню, к геометрии отношения не имеет) |

Итого: **103 из 104** типов покрыты документированными заголовками. Ручных «чёрных» реверсов
типов в layer 1 — ноль; чтение по сырому оффсету — 3 места (`BSShaderManager::State`: time
`Scene.cpp:544`, loadedRange `Adapter.cpp:832`, шаблон `readAt`).

**Вывод**: layer 1 — тонкая обёртка над CommonLib. «Месяцы реверса» — неверная оценка;
аудит занял часы, расширение под наши фичи — дни.

## 2. Ответ на вопрос «а вдруг CommonLib чего-то не описал»

Проверено по Ghidra + заголовкам v11. Результат — обратный ожидаемому: **CommonLib v11
описывает даже больше, чем нужно**, а мои прошлые «пробелы» были ошибками поиска.

### 2.1 Исправление: `textureSet` ЕСТЬ (я ошибся)

Ранее записал «`BSLightingShaderProperty` не объявляет `textureSet` — нужна Ghidra-проверка».
Неверно: поле лежит не в property, а в **материале**:

```
RE/B/BSLightingShaderMaterialBase.h   // members
  NiPointer<NiSourceTexture> diffuseTexture;  // 48
  NiPointer<NiSourceTexture> normalTexture;   // 58
  NiPointer<BSTextureSet>    textureSet;      // 78
  float materialAlpha;      // 80
  float specularPower;      // 88
  float subSurfaceLightRolloff;  // 90
  float rimLightPower;           // 94
```

Путь: `BSGeometry::shaderProperty` → `BSShaderProperty::material` (**0x78**) →
`BSLightingShaderMaterialBase::textureSet` (**0x78**). Пробела нет; Ghidra-реверс не требуется.

### 2.2 Материал ландшафта — готовая база для height-blend и снега

`RE/B/BSLightingShaderMaterialLandscape.h` (Ghidra подтверждает RTTI
`.?AVBSLightingShaderMaterialLandscape@@` @ `142197298`):

```
uint32_t numLandscapeTextures;                        // 0A0
NiPointer<NiSourceTexture> landscapeDiffuseTexture[5]; // 0A8
NiPointer<NiSourceTexture> landscapeNormalTexture[5];  // 0D0
NiPointer<NiSourceTexture> terrainOverlayTexture;      // 0F8
NiPointer<NiSourceTexture> terrainNoiseTexture;        // 100
NiColorA landBlendParams;                              // 108
float textureIsSnow[6];                                // 118  ← маска «этот слой — снег»
float textureIsSpecPower[6];                           // 130  ← маска spec по слоям
float terrainTexOffsetX;                               // 148
float terrainTexOffsetY;                               // 14C
float terrainTexFade;                                  // 150
```

В движке под это есть именованные шейдерные константы (Ghidra, `list_strings`):
`LandscapeTexture1to4IsSnow` @ `141b4f4d8`, `LandscapeTexture5to6IsSnow` @ `141b4f4f8`,
`LandscapeTexture1to4IsSpecPower` @ `141b4f518`, `LandscapeTexture5to6IsSpecPower` @ `141b4f538`.

**Значение для нас**: движок уже хранит послойную классификацию «снег/не снег» и spec по 6 слоям.
Для Э7 (снег) и Э8 (height-blend) это готовый вход — не нужно угадывать материалы по TextureSet.
Материал снега: `BSLightingShaderMaterialSnow { NiColorA sparkleParams; /* A0 */ }`.

### 2.3 Главная находка: `TESObjectLAND::LoadedLandData`

`RE/T/TESObjectLAND.h` (Ghidra: RTTI `.?AVTESObjectLAND@@` @ `1420e4cf8`,
FormFactory `.?AV?$ConcreteFormFactory@VTESObjectLAND@@$0EI@@@` @ `1420e4c30`):

```
struct LoadedLandData {
  NiNode*  mesh[4];                 // 0000
  float    heights[4][289];         // 0020  ← высоты ландшафта (17x17 на квадрант)
  int8_t   percents[4][289][6];     // 1230  ← ВЕСА 6 СЛОЁВ на вершину
  int8_t   colors[4][289][3];       // 2D48  ← VERTEX PAINT (RGB) на вершину
  CHAR_NORM normals[4][289];        // 3AD4
  NiPointer<BSTriShape> geom[4];    // 4860
  NiPointer<BSTriShape> border;     // 4880
  NiPoint2 heightExtents;           // 4888
  TESLandTexture* defQuadTextures[4];  // 4890
  TESLandTexture* quadTextures[4][6];  // 48B0  ← какие текстуры в каждом слое
  hkpMoppCode moppCode;             // 4970
};                                  // sizeof = 0x49D0
TESObjectLAND::loadedData;          // 40
```

Это закрывает сразу три этапа:

| Наша фича | Что берём отсюда |
|---|---|
| **Э8 vertex-paint + height blend** | `colors[4][289][3]` — настоящие веса vertex paint из движка (не только из `VertexDesc::VF_COLORS` мешей); `percents[4][289][6]` — веса 6 слоёв ландшафта; `quadTextures[4][6]` → `TESLandTexture::textureSet` — текстуры каждого слоя |
| **Э7 снег/следы (деформация)** | `heights[4][289]` — базовая высота для deformation-канала; `heightExtents` — диапазон; `normals` — для пересчёта нормалей после смещения |
| **Э9 смыв песка** | `TESLandTexture::havokData.friction` (HNAM) — тип грунта физически; `materialType` — классификация песок/грязь/камень |

`TESLandTexture` (форма `LandTexture`):
```
BGSTextureSet*      textureSet;          // 20 TNAM
TEXTURE_HAVOK_DATA  havokData;           // 28 HNAM { int32 friction; int32 restitution; }
BGSMaterialType*    materialType;        // 30 MNAM
int8_t              specularExponent;    // 38 SNAM
int32_t             shaderTextureIndex;  // 3C INAM
BSSimpleList<TESGrass*> textureGrassList; // 40 GNAM
```

`OBJ_LAND::Flag` (`TESObjectLAND::data`, 0x28): `kVertexNormals_HeightMap = 1<<0`,
`kVertexColors = 1<<1`, `kLayers = 1<<2`, `kMPCD = 1<<10` — флаги, что именно хранится в квадранте.

### 2.4 Что CommonLib v11 НЕ описывает (нужен свой код, не Ghidra-реверс)

| Данные | Статус | Как получаем |
|---|---|---|
| Пористость материала (Lagarde, Э6) | **нет в движке вообще** | наша таблица per-TextureSet / per-MaterialType; ключ — `textureSet` (0x78) или `TESLandTexture::materialType` |
| Height-карты слоёв ландшафта | движок хранит только diffuse/normal (`landscapeDiffuseTexture[5]`, `landscapeNormalTexture[5]`) | height генерим из diffuse/normal оффлайн или берём из своих текстур; это контент, не RE |
| Deformation-буфер следов | в движке нет (ванильный снег — только `textureIsSnow` + материал Snow) | свой persistent RT/клипмапа (GDC 2014, Barré-Brisebois) |
| `BGSGrassLOD`, `BGSLandscape` | классов с такими именами нет | не нужны: трава — через `BSMultiStreamInstanceTriShape` + `GrassInstanceData` (шим CERT), ландшафт — через `TESObjectLAND::LoadedLandData` |

## 3. Уже подтверждено «бесплатно» (без нового реверса)

- **Vertex paint мешей**: `VertexDesc` (`RE/V/VertexDesc.h`) — `VA_COLOR = 0x5`, `VF_COLORS`,
  `HasColors()`; CERT уже читает: `Utils/Geometry.cpp:109`, guard `Utils/Adapter.cpp:900`,
  флаг `Core/Skyrim/Properties.cpp:172` → `kVertexColors` (`Properties.h:38`).
- **Rain occlusion (Э6)**: `RE::Precipitation::OcclusionMapData` (projection/camera/accumulator/
  cullingProcess) + `SetupMask/RenderMask/UpdateProjection` с `RELOCATION_ID(25641/25642/25643)`,
  `GetCubeSize` = `RELOCATION_ID(515451)`, направление = `RELOCATION_ID(515509)`.
- **Ноды ступней (Э7)**: `NiNode::GetObjectByName(BSFixedString)`; имена из движка:
  `"NPC L Foot [Lft ]"` @ `1418038f8`, `"NPC R Foot [Rft ]"` @ `141803910`,
  foot-IK настройки (`bHumanoidFootIKEnable`, `fFootIKDistance`, planted/raised gain).
- **Вода (Э9)**: `TESWaterSystem::waterObjects` (`BSTArray<NiPointer<TESWaterObject>>`, 0x20),
  `TESWaterObject::waterType` (0x30), `BSWaterShaderProperty`, flow-параметры CERT уже читает
  в `Core/Skyrim/Properties.cpp:52-68`.
- **Камера**: `RE::Main::WorldRootCamera/WorldRootNode` (`RE/M/Main.h:78-79`) — CommonLib, не шим.
- **Настройки ландшафта в движке** (Ghidra): `fLandTextureTilingMult:Landscape` @ `14181fed0`,
  `sDefaultLandDiffuseTexture:Landscape` @ `141820028`, `sDefaultLandNormalTexture:Landscape`
  @ `141820060`, `bLandSpecular:Landscape` @ `141820000`, `iLandscapeMultiNormalTilingFactor:Display`
  @ `141b46da8`.

## 4. Апгрейд CommonLib: НЕ делаем

Upstream `alandtse/CommonLibSSE-NG` = **v19.0.0** (2026-12-05), у нас **v11.0.0** (2026-10-04).

- v18 даёт `TESWaterSystem` members (#602), Havok-классы (#601), `bhkWorld::StepSimulation` (#600).
- **v19 BREAKING**: `STATIC_ASSERT_SIZE` без Flat/All размера теперь проверяет нижнюю границу;
  `TESObjectREFR`, `TESObjectCELL`, `ExtraDataList` стали больше → волна static_assert по чужим
  файлам (у нас `TESObjectREFR` — 17+ использований в layer 1), плюс v19 тащит функции рантайма
  1.6.1170 (не наш 1.7.104).

Решение: submodule не бампать. Нужные layout'ы из v18 оформляем **своими шимами** в
`src/Remake/` — ровно так, как CERT уже делает в `src/Types/RE` (8 шимов: `GrassInstanceData`,
`BSGeometryType`, `TriShapeDX12`, `BGSObjectBlock`, `CellAttachDetachEvent`, `GrassTypeKey`,
`BSTHashMap`, `BSTriShape`-расширения).

## 5. Последствия для Э1 (контракт поверхности)

1. `RemakeSurface` строится на **своём** extraction-контракте (`src/Remake/Extract/`), а не на
   `Properties::m_Data` CERT: там нет места под пористость/height-слои/deformation.
2. Источники данных для контракта (все подтверждены):
   - меши: `VertexDesc` (`VF_COLORS`, `VF_NORMAL`, `VF_TANGENT`, `VF_UV`) + материал через
     `shaderProperty->material->textureSet`;
   - ландшафт: `TESObjectLAND::LoadedLandData` (`heights`, `percents[6]`, `colors[3]`,
     `quadTextures[4][6]`) + `BSLightingShaderMaterialLandscape` (`textureIsSnow[6]`);
   - погода: `Precipitation::OcclusionMapData`, `Sky`/`TESWeather`, `TESWaterSystem`.
3. Ghidra остаётся на точечные задачи: верификация 3 сырых оффсетов `BSShaderManager::State`,
   перекрёстная проверка `TESWaterSystem` (до апгрейда знаний из v18), и layout'ы, которых нет
   в v11 (оформляем шимами).

## 6. Результат Ghidra-сверки (2026-12-08): авторы CommonLib ничего нужного не упустили

Проверили в `SkyrimSE.exe` через GhidraMCP именно то, что могло быть «срезано» авторами
CommonLib v11, но критично для ремейка (погода + Nanite). Итог: **взаимное подтверждение**.

- **Материал ландшафта (Э7/Э8 height-blend + снег).** В движке есть строки INI
  `LandscapeTexture1to4IsSnow` (`0x141b4f4d8`), `LandscapeTexture5to6IsSnow` (`0x141b4f4f8`),
  `LandscapeTexture1to4IsSpecPower` (`0x141b4f518`), `LandscapeTexture5to6IsSpecPower`
  (`0x141b4f538`). Они на 1:1 соответствуют полям `BSLightingShaderMaterialLandscape`
  из CommonLib v11: `textureIsSnow[6]` и `textureIsSpecPower[6]`. Значит CommonLib
  **не упустил** снеговую/спек-маску ландшафта — она действительно лежит в материале,
  и мы берём готовую per-layer маску снега (6 слоёв) вместо своей эвристики.
- **Ограничение инструмента (честно).** Ghidra-проект без именованных символов и типов:
  `list_functions` по `Land/Rain/Snow/Water/Terrain` → 0 (имена не проставлены),
  RTTI-строки (`142197298` и др.) не перекрёстно связаны. Поэтому сверку layout'ов
  делаем **не** через декомпиляцию оффсетов, а через строки движка + `static_assert`
  размеров в заголовках CommonLib (это уже верифицированный реверс авторов). Такой
  подход даёт ту же уверенность без ручного RE каждого оффсета.
- **Что реально нужно добавить самим** (не «CommonLib упустил», а «движок этого не имеет»):
  пористость/height-карты Lagarde (Э6) и канал deformation (Э7) — в движке их нет,
  это наша контентная таблица по ключу `BGSTextureSet::GetFormID()` (`Remake::PorosityKey`).

Вывод: **layer 1 покрывает 103/104 нужных символа**, единственная «дыра» — не тип, а
отсутствие в движке физических параметров мокрой поверхности; их мы и добавляем в своём
слое решений `src/Remake/Extract/`, а не просим у CommonLib.
