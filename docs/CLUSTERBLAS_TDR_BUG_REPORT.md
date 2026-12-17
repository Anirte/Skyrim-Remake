# Отчёт о расследовании GPU TDR (`0x887A0006`) при использовании `ClusterBLAS`

## 1. Симптомы и воспроизведение

- **Симптом:** при движении по экстерьеру (дорога от башни Вайтрана к ферме, `WhiterunWatchtowerExterior02` → `WhiterunExterior15`, район `x ≈ 14332..14595`) игра намертво зависает, в логе фиксируется потеря устройства D3D12 (`0x887A0006`, `DXGI_ERROR_DEVICE_HUNG`).
- **Надёжное воспроизведение:** загрузка `Autosave2` → запуск движения по навмешу `nav_move_to x=16000 y=-14000 speed=sprint face=1` с включённым `clusterblas=1`.

---

## 2. Изоляция причины

| Конфигурация | Результат прогона (`234 м` до `x=16000, y=-14000`) |
|---|---|
| `clusterblas=1`, `grasscover=1` | Зависание (TDR `0x887A0006`) в районе `x ≈ 14332..14595` |
| `clusterblas=1`, `grasscover=0` | Зависание (TDR `0x887A0006`) на `x ≈ 14339` |
| `clusterblas=0`, `grasscover=1` | Полный пробег до цели (`state=arrived`, `68.14s`), без зависаний |

**Вывод:** `GrassCover` не является причиной зависания. Триггер — включённый `ClusterManager` (`clusterblas=1`).

---

## 3. Данные из логов (`CreationEngineRaytracing.log`)

### Предыдущие прогоны (до исключения `!isOpaque`)
- Каждый раз непосредственно перед зависанием ставился в очередь батч:
  `[RTXMG] queued batch: meshes=35 clusters=68 clasMB=0.80 blasMB=0.04`
  без последующего `[RTXMG] batch complete`.
- DRED показывал `PageFaultVA=0x0` и пустые списки `Existing/RecentFreed` — обращения к невалидному виртуальному адресу нет, GPU не уложился в TDR-таймаут.
- В дампе всех 35 мешей этого батча (`[RTXMG] batch35[0..34]`) все меши имели `deg=0`, `fmt=46` и валидные счётчики вершин/треугольников/кластеров.

### Последний прогон (`20:19:10.955`, после исключения `!isOpaque` и фикса `UnregisterStaticMesh`)
- Инициализация: `[RTXMG] RayTracingClusters supported=1 api=1 (meshoptimizer linked)`.
- До проблемной зоны успешно завершились 10 батчей (включая стартовый `meshes=2255 clusters=6920`, далее `40`, `57`, `340`, `444`, `103`, `18`, `1`, `1`, `1`), все с `zeroClas=0`.
- Последний батч перед зависанием:
  ```text
  [20:19:05.769] [4828 ] [I] [RTXMG] queued batch: meshes=26 clusters=49 clasMB=0.57 blasMB=0.03 maxClas=(256v,256t) maxPerBlas=4 scratchMB=(0.01,0.01) baseCluster=8934
  [20:19:10.955] [4828 ] [E] [Host] D3D12 device lost (0x887A0006), stopping CERT until restart; frame=2526 lastPass='PT Composite' lastPassFrame=2526
  [20:19:10.955] [4828 ] [E] [DRED] PageFaultVA=0x0
  ```
- Хлебные крошки DRED в основном списке команд на момент TDR:
  ```text
  [DRED]   breadcrumb[1433] op=45
  [DRED]   breadcrumb[1434] op=31 <-- last completed
  [DRED]   breadcrumb[1435] op=1
  [DRED]   breadcrumb[1436] op=45
  [DRED]   breadcrumb[1437] op=6
  ```
- После срабатывания TDR следуют каскадные ошибки `0x887A0005` (`CreateBuffer`, `CreateTexture2D`, `CreateSharedBuffer`).

---

## 4. Предпринятые попытки фикса

1. **Починка флага `clusterblas=0`** (`src/Core/ClusterManager.cpp`):
   - Добавлены проверки `IsEnabled()` в `QueueStaticMesh` и `Flush`, которые ранее игнорировали отключение `ClusterManager`.
2. **Валидация входной геометрии** (`src/Core/ClusterManager.cpp`):
   - Добавлена проверка вершин, индексов, stride и подсчёт вырожденных треугольников в `QueueStaticMesh`. Все 35 мешей проблемного батча оказались валидными (`deg=0`), зависание сохранилось.
3. **Явные барьеры состояний буферов перед `executeMultiIndirectClusterOperation`** (`src/Core/ClusterManager.cpp`):
   - Добавлены `setBufferState(..., ResourceStates::ShaderResource)` для `clasArgsBuf`, `clasCountBuf`, `blasArgsBuf`, `blasCountBuf`, `m_ClusterTriOffsetsBuf`, `m_ClusterTriMapBuf`. Зависание сохранилось.
4. **Исключение `!isOpaque`-мешей и защита от гонки `UnregisterStaticMesh` / `m_InFlight`**:
   - В `src/Core/Mesh/Mesh.cpp` (`!isOpaque` / `opq=0`) меши исключены из `ClusterManager::QueueStaticMesh`, чтобы для `ClusterBLAS` не использовался путь candidate alpha-test.
   - В `src/Core/ClusterManager.h` и `src/Core/ClusterManager.cpp` убрано обнуление `b.clusterCount = 0` в `UnregisterStaticMesh` (чтобы в `BlasBuild` не уходил нулевой `clusterCount`) и добавлен счётчик поколений `m_MeshGenerations` для проверки при сборе результатов из `m_InFlight`.
   - Зависание всё равно воспроизвелось на батче `meshes=26 clusters=49 baseCluster=8934`.

---

## 5. Попутные правки по траве (`GrassCoverSpawn.cs.hlsl`)

В `shaders/pathtracer/GrassCoverSpawn.cs.hlsl` внесены правки против мерцания и исчезновения травы при движении (не проверялись отдельно на полном забеге при `clusterblas=0` после последнего изменения):
- `ProbeHeight` и точный вертикальный луч в `Main` пропускают не-ландшафтные / динамические меши (до 4 попыток со сдвигом `TMin`).
- `BlockedAbove` и `ComputeRockClearance` пропускают `MeshType::Skinned`, `MeshType::Dynamic` и `MeshType::TreeAnim`.

---

## 6. Текущий статус

- Временный обход для тестирования остальной функциональности: **`clusterblas=0`**.
- Затронутые файлы в рабочем дереве:
  - `CreationEngineRaytracing/src/Core/Mesh/Mesh.cpp`
  - `CreationEngineRaytracing/src/Core/ClusterManager.h`
  - `CreationEngineRaytracing/src/Core/ClusterManager.cpp`
  - `CreationEngineRaytracing/src/Core/Mesh/BaseMesh.cpp`
  - `CreationEngineRaytracing/shaders/pathtracer/GrassCoverSpawn.cs.hlsl`
