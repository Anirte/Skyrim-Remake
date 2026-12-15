# Баг RTXMG (Stage G2): парадокс трансформов между дырой в земле (`Block (3, 0)`) и летающим камнем (`RockCliff04:1`)

## Текущее состояние и парадокс
Мы проверили три варианта матрицы `InstanceDesc.transform` в [TopLevelAS.h](file:///e:/Dev/skyrim_pt/CreationEngineRaytracing/src/Types/TopLevelAS.h#L79-L88) для `ClusterBLAS` (`m_Members.size() == 1`, `BaseMesh::Type::Default`):

1. **`dst = BLASCluster::m_Transform` (`src`)** (`skyrim_20261213_192117.png`):
   - **Дыра в земле есть** (луч проходит сквозь `Block (3, 0)` и попадает в `LandLODMesh` на `z = -5905.1`).
   - Летающих камней нет.
2. **`dst = src * mesh->GetTransform()`** (`skyrim_20261213_193323.png`, `skyrim_20261213_193428.png`):
   - **Дыра в земле полностью исчезает!** Все стыки `Block (x, y)` ровные.
   - Но **появляются летающие камни в небе** (`RockCliff04:1`, `owner = 0x000C8BED`).
   - `[Probe]` на летающем камне: `viewZ = 2285.71` (аппаратный TLAS), но `RemakeGeometry` даёт `hitT = 25022.77`, `pos = (11720.8, -19657.7, -4011.2)`.
3. **`dst = mesh->GetTransform()` (`meshXf`)** (`skyrim_20261213_193836.png`, `skyrim_20261213_193844.png`):
   - **Летающие камни исчезают** (`193844`).
   - Но **дыра в земле возвращается** (`193836`, точно тот же полигон!).

## Что мы уже выяснили по коду (`BLASCluster.cpp:92-138, 450-468`, `BaseMesh.cpp:325-357`)
- **`BaseMesh::m_Transform`** — это всегда полный `m_BSTriShape->world` (`BaseMesh.cpp:325, 338`).
- **`BLASCluster::m_Transform`**:
  - Если `m_Owner != nullptr` (например, `RockCliff04:1`): `BLASCluster::m_Transform = owner->Get3D(false)->world`, а в стандартный BLAS запекается `relTransform = ComputeLocalToRoot(ownerWorldInv, meshWorld)` (`BLASCluster.cpp:466`). То есть `ownerWorld * relTransform == meshWorld`. Поэтому `src * meshXf` давало `ownerWorld * meshWorld` (двойной мировой трансформ → камень в небе).
  - Если `m_Owner == nullptr` (`<orphan>`, как `Block (3, 0)`): `BLASCluster::m_Transform = mesh->GetTransform()` (`BLASCluster.cpp:128`), `relTransform = Identity` (`BLASCluster.cpp:462`).
- **Главный вопрос (парадокс):** если для `<orphan>` (`Block (3, 0)`) оба матрицы `src` и `meshXf` равны `mesh->GetTransform()`, почему:
  - при `dst = src` дыра есть,
  - при `dst = meshXf` дыра есть,
  - а при `dst = src * meshXf` дыра **исчезает**, причём остальная земля под камерой остаётся на том же месте (значит `Block (3, 0)` не улетел в `(16384, -32768)`)?

## Что ещё проверено и исключено
- `meshopt_buildMeshlets` исключён: тест с `kBypassMeshopt = true` (линейные чанки по 64 треугольника) дал **ту же самую дыру** до пикселя (`skyrim_20261213_192409.png`). Сейчас `kBypassMeshopt` убран, `meshopt_buildMeshlets` включён.
- Ремаппинг индексов (`ClusterTriOffsets` / `ClusterTriMap` на `t16`/`t17`) работает; `zeroClas = 0/14134`, `sumTris == triangleCount`, `meshes = 4286/4286`.
- `isOpaque` в `Mesh.cpp` уже исправлен через `m_Properties.Update(...)` и `!m_Properties.IsAlpha()`.

## Файлы для анализа
1. `CreationEngineRaytracing/src/Types/TopLevelAS.h` (строки 57–95)
2. `CreationEngineRaytracing/src/Core/BLASCluster.cpp` (строки 90–140, 450–490, 677–705)
3. `CreationEngineRaytracing/src/Core/Mesh/BaseMesh.cpp` (строки 316–430, 539–544)
4. `CreationEngineRaytracing/src/Core/Mesh/Mesh.cpp` (строки 1–85)
5. `CreationEngineRaytracing/src/Core/ClusterManager.cpp` (весь файл)
6. `CreationEngineRaytracing/shaders/pathtracer/RemakeGeometry.hlsli` (строки 234–275, 350–360)
