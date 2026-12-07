# E1 — аудит extraction-слоя (`src/Core`, `src/Utils`): данные движка под наш стек

Дата: 2026-12-07. Инструменты: `git` (submodule), GitHub Releases API, обход `src/`,
заголовки CommonLibSSE-NG в `extern/`. Цель — решить, что читаем из движка сами, а что
наследуем от CERT, и оценить реальную стоимость «переписать слой 1».

---

## 1. Вердикт по стоимости: не месяцы, а дни

Замерено, а не прикинуто:

| Слой | Где | Файлов | Строк |
|---|---|---:|---:|
| **Layer 1 — extraction** (чтение фактов движка) | `src/Core/Mesh/` | 22 | 3 259 |
| **Layer 1** | `src/Utils/Adapter.*`, `Geometry.*` | 4 | 1 508 |
| **Layer 2 — решения CERT** (классификация, маппинг флагов) | `src/Core/Skyrim/Properties.*`, `MaterialManager.*` | 4 | 703 |

По всем `src/` (без Fallout4) найдено **1 008 обращений к `RE::`** в **280 уникальных символах**.
Из них читают по **сырому оффсету** (без типизации CommonLib) — **3 места**:

| Место | Что читает | Статус |
|---|---|---|
| `Scene.cpp:544` | `BSShaderManager::State + 0x28` → `Time` | верифицировано, ок |
| `Utils/Adapter.cpp:19` | шаблон `readAt<T>` (инструмент, не место чтения) | — |
| `Utils/Adapter.cpp:832` | `State + 0x44` → `loadedRange` | верифицировано, ок |

Вывод: **слой 1 — типизированная обёртка над CommonLibSSE-NG, а не ручной реверс.**
Оценка «месяцы RE-работы» неверна. Аудит слоя 1 = обход 26 файлов и сверка каждого чтения
с заголовками CommonLib; Ghidra нужна точечно (§5), не поголовно.

---

## 2. CommonLibSSE-NG: у нас 11.0.0, upstream v19.0.0

- Submodule `extern/CommonLibSSE-NG` → remote `https://github.com/alandtse/CommonLibVR.git`
  (тот же автор и проект, что `alandtse/CommonLibSSE-NG` — теги общие, `v19.0.0` присутствует).
- **Локально: `94faaed0c` = v11.0.0 (2026-10-04).**
- **Upstream: v19.0.0 (2026-12-05)** — 8 мажорных версий впереди.

### Что там полезного нашим этапам

| Версия | Изменение | Кому нужно |
|---|---|---|
| v18 | `name TESWaterSystem members` (#602) | **Э9 смыв песка** — кромка воды; в 11.0.0 система безымянная |
| v18 | Havok simulation classes (#601), `bhkWorld::StepSimulation` (#600) | **Э7 следы/снег** — контакт ступни с рельефом вместо капсулы-фоллбэка |
| v18 | `BSTSmartPointer` hashing (#605) | удобство в `src/Remake/Extract/` |
| v19 | `port 1.6.1170 functions from powerof3` (#616) | **нам не нужно** — у нас AE 1.7.104 |
| v19 | **BREAKING**: `STATIC_ASSERT_SIZE` без Flat/All теперь проверяет нижнюю границу в flatrim/all-runtime; `ExtraDataList`, `TESObjectREFR`, `TESObjectCELL` и наследники стали больше | **риск**: `TESObjectREFR` — 51 использование в нашем коде, `TESObjectCELL` — 7 |

### Решение: submodule НЕ бампать

1. v19 меняет размеры `TESObjectREFR`/`TESObjectCELL` — ядро `SceneGraph`/`Hooks`;
   апгрейд = волна `static_assert` по 483 чужим файлам, которых мы по плану не касаемся.
2. v19 тащит функции под 1.6.1170 — чужой для нас рантайм.
3. Submodule принадлежит upstream CERT; его движение = вечный конфликт при ребейзе.

**Вместо этого**: из v18/v19 берём только *знание layout'ов* и кладём нужные структуры
в **свой** `src/Remake/` shim — приём, которым CERT уже держит 8 шимов в `src/Types/RE/` (§3).
Так получаем `TESWaterSystem` и Havok для Э7/Э9, не трогая чужой submodule и не ломая сборку.

---

## 3. Шимы, которые CERT держит сам (прецедент для нашего подхода)

`src/Types/RE/` в SKYRIM-сборке = **8 файлов, ~5 КБ**; всё остальное — из `extern/`.
(`src/Types/RE/FO4/` — 19 файлов, отсечено CMake при выключенном `BUILD_FALLOUT4`.)

| Файл | Что добавляет | Нам нужно? |
|---|---|---|
| `TriShapeDX12.h` | `BSGraphics::TriShapeDX12 : TriShape` + `ID3D12Resource* vertexBufferDX12/indexBufferDX12`, `sizeof == 0x48` | да — D3D12-буферы |
| `BSTriShape.h` | 6 пустых наследников: `BSLODTriShape`, `BSSegmentedTriShape`, `BSSubIndexLandTriShape`, `BSMeshLODTriShape`, `BSLODMultiIndexTriShape`, `BSSkinnedDecalTriShape` | да — RTTI-дискриминация типов |
| `CellAttachDetachEvent.h` | `TESObjectCELL* cell; Status{StartAttach=0, FinishAttach=1, StartDetach=2, FinishDetach=3}` | **да, критично для Э3/Э4** — инкрементальное обновление кластеров/brickmap |
| `BGSObjectBlock.h` | `BGSTerrainNode* node; BSMultiBoundNode* chunk; bool loaded, attached` | да — ландшафт (Э9) |
| `GrassInstanceData.h` | CPU-запись инстанса травы, 4×half4, `sizeof == 0x20` | да — трава (Э3: её не «нанитим») |
| `GrassTypeKey.h` | ключ `FormID + cellX/cellY` + `BSCRC32_` / `eastl::hash` | да |
| `BSTHashMap.h`, `RE.h` | контейнер; агрегирующий инклюд | да |

**Паттерн для `src/Remake/Extract/`**: не форкать CommonLib, а добавлять такие же маленькие
шимы под то, чего в 11.0.0 нет (porosity/height-слои, layout `TESWaterSystem`, Havok-контакт ступни).

---

## 4. Что CommonLib 11.0.0 уже отдаёт — Ghidra НЕ нужен

| Технология | Что нужно | Где уже есть | Статус |
|---|---|---|---|
| **Э8 vertex-paint** | канал цвета вершины | `RE/V/VertexDesc.h`: `VA_COLOR = 0x5`, `VF_COLORS = 1 << VA_COLOR`, `HasColors()` | **готово.** CERT уже читает: `Geometry.cpp:109` (`flags & VF_COLORS`), guard в `Adapter.cpp:900`, флаг `kVertexColors` в `Properties.cpp:172` |
| **Э6 rain occlusion** | движковая маска осадков | `RE/P/Precipitation.h`: `OcclusionMapData{projection, camera, accumulator, cullingProcess}` (`sizeof == 0x60`), `SetupMask`/`RenderMask`/`UpdateProjection` = `RELOCATION_ID(25641..25643)`, `GetDirection()` = `RELOCATION_ID(515509)`, `GetCubeSize()` = `RELOCATION_ID(515451)`, `currentParticleDensity` | **готово** — брать напрямую |
| **Э7 foot nodes** | нода ступни по имени | `NiNode::GetObjectByName(const BSFixedString&)` → `NPC L Foot` / `NPC R Foot` | **готово** |
| **геометрия** | поля `BSGeometry` | `alphaProperty` 0x00, `shaderProperty` 0x08, `skinInstance` 0x10, `rendererData` 0x18, `vertexDesc` 0x28; `GetGeometryRuntimeData` accessor 0x120/0x160 | готово |
| **треугольники** | счётчики | `BSTriShape::TRISHAPE_RUNTIME_DATA{triangleCount, vertexCount}` @0x158/0x198, `sizeof == 0x8` | готово |
| **атрибуты вершин** | полный набор | `VA_POSITION/TEXCOORD0/TEXCOORD1/NORMAL/BINORMAL/COLOR/SKINNING/LANDDATA/EYEDATA/INSTANCEDATA` | готово |

Также типизированы (не «на глазок»): `BSShaderProperty.h`, `BSLightingShaderProperty.h`,
`BSWaterShaderProperty.h`, `BSOcclusion{Box,Plane,Shape}.h`, `Sky.h`, `TESWeather.h`, `Sun.h`.

Прочие точки слоя 1, уже покрытые CommonLib: `BSMultiStreamInstanceTriShape` (+`InstanceGroup`, трава),
`BSDynamicTriShape`, `BSSubIndexTriShape`, `BSLightingShaderMaterialLandscape`, `BSLight`, `NiLight`,
`TESObjectLIGH`, `BIPOBJECT`, `ShadowSceneNode`, `BSMultiBoundNode/AABB`, `NiCamera`, `PlayerCamera`.

---

## 5. Где Ghidra всё-таки нужен (точечно)

Только там, где CommonLib **не покрывает то, что нужно нам сверх CERT**:

1. **Porosity / height-слои (Э6, Э8).** В движке их **нет** — это наша таблица по `TextureSet`.
   Узкая Ghidra-задача: подтвердить, **как движок биндит текстурные сеты** в
   `BSLightingShaderMaterial*`, чтобы наша таблица легла на те же индексы слотов, а не на
   догадки CERT. Материал целиком не реверсим.
2. **Deformation-кромка / смыв песка (Э9).** Проверить хранение данных ландшафта для
   `LandLODMesh` и его UV-развёртку, чтобы deformation-канал лёг на те же UV, что и вода.
3. **Верификация 3 сырых оффсетов из §1** (`BSShaderManager::State + 0x28 / + 0x44`) —
   сверить с декомпиляцией, раз строим на них свой контракт данных.
4. **Layout `TESWaterSystem`** для Э9 — как перекрёстная проверка шима, не первоисточник.

Всё остальное (материалы, погода, небо, окклюдеры, скининг) типизировано в 11.0.0 — Ghidra не нужна.

---

## 6. Что это меняет в плане

### Э1 — контракт данных

`RemakeSurface.hlsli` строим **не** на выводе `Properties::m_Data` (layer 2 CERT: 703 строки
решений — `ShaderFlags / AlphaFlags / WaterFlags / Feature::kDefault`, плюс чужая эмпирика
projected-UV «yoinked from Nukem» в `Properties.cpp:105-106`).

Строим на **своём `src/Remake/Extract/`**, который:
- потребляет layer 1 напрямую (`BSGeometry` → `VertexDesc` → буферы) через CommonLib 11.0.0;
- принимает решения сам: своя классификация материалов **с каналами porosity/height** —
  в формате CERT их физически некуда положить, поэтому Lagarde-вода и height-blend в него не встанут;
- экспортирует геометрию для meshletizer Э3 (треугольники + UV + **vertex color**:
  CERT его читает, но в свой Surface не несёт).

### `src/Core` — не переписываем, наращиваем

Layer 1 (~4 800 строк) остаётся: это уже верифицированный парсинг движка, и для Э3 он —
прямой предшественник офлайн-конвертера (`BaseMesh`/`Mesh` отдают треугольники и UV в CPU-виде,
meshletizer потребляет ровно этот поток). Изолируемся только от layer 2.

### Мёртвый код

В `src/Core` его **нет**: все 61 заголовок инклюдятся извне; все типы мешей достижимы через
фабрику `BaseMesh::Create` (`BaseMesh.cpp:30-88`); `MergedInstanceMesh` создаётся в
`SceneGraph.cpp:2185` для травы. Fallout4-поддерево не мёртвое, а **отсечённое**:
`cmake/AddCXXFiles.cmake:57-60` исключает `src/Core/Fallout4/` и `src/Core/Material/Fallout4/`
при выключенном `BUILD_FALLOUT4` (у нас выключен) + guards `#if defined(FALLOUT4)`.
Удалять не надо (чужой upstream → вечный конфликт); реально лишнее лежит в `src/Types/RE/FO4/`
и `extern/CommonLibF4` — это Э5.

Единственная косметика: комментарий `BaseMesh.h:69` обещал несуществующий `DismemberMesh` —
исправлен (dismemberment реализован внутри `SkinnedMesh` через флаг `DismemberSkinInstance`,
`SkinnedMesh.cpp:137-148`).
