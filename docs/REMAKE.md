# Remake — собственный шейдерный стек Skyrim PT

Решение от 2026-12-08: проект — **форк-ремейк**, ребейз на upstream CERT больше не приоритет
(старое правило «не трогать чужие файлы» из UPSTREAM_FILES.md отменено этим решением).

## Раскладка (каноническая)

```
CreationEngineRaytracing/
  shaders/
    old/            ← ВЕСЬ upstream CERT (Gistix/Jiaye/merge): include/, raytracing/, *.hlsl
    surface/        ← НАШ Э1: RemakeSurface.hlsli (контракт), RemakeSurfaceAdapter.hlsli (мост)
    pathtracer/     ← НАШ Э2: RemakePathTracing.hlsl + BSDF/Geometry/Material/Sampling
    atmosphere/     ← НАША атмосфера Hillaire: LUT-пассы, облака, SkyHemisphere (21 файл)
    weather/        ← НАША локальная погода (3 файла)
    include/        ← НАШ RemakeConfig.hlsli
    Tonemap.hlsl, PreviewComposite.hlsl  ← НАШИ пост-шейдеры (корень)
  docs/             ← документация ремейка (TECH-2026, Base Fixes, WEATHER_SYSTEM_PLAN, GEOMETRY_VOXEL_NANITE_PLAN, этот файл)
  src/Remake/       ← НАШ C++: Extract (слой решений поверх CommonLib)
  src/Weather/      ← НАШ C++: WeatherField, LocalWeather, LocalState
  src/Core, src/Pass, src/Host, ... ← C++ CERT: extraction-слой оставляем и наращиваем
```

## Правила

1. **Не копировать** код из `shaders/old/` и CS — свои шейдеры пишутся с нуля.
   Из old/ разрешены только *контракты данных* (`interop/*.hlsli`) и форматы буферов.
2. Каждый наш файл: шапка `// [remake] <этап>`. Правки в C++ CERT — с тегом `// [remake]`.
3. Include-корни DXC (`ShaderUtils.cpp`): `Data/shaders` + `Data/shaders/old` —
   внутренние include upstream (`include/...`, `raytracing/...`) работают без правок.
   Наши шейдеры включают друг друга от корня: `pathtracer/...`, `surface/...`, `include/RemakeConfig.hlsli`.
4. Загрузка: пути `data/shaders/old/...` (upstream), `data/shaders/<наши>/...`.
   Кэш шейдеров хэширует путь+контент — после переноса ключи сменились, кэш пересоберётся сам.
5. Деплой: `deploy_cert.ps1` зеркалит `shaders\*` в мод — раскладка повторяется в `Data/Shaders`.

## Когда отказываемся от CERT (рендер-части)

- **Конец Э2**: наш pathtracer+composite дают паритет (±5% luma/G-R) и FPS ≥ 70 на эталонных
  ракурсах → `shaders/old/` перестаёт использоваться рантаймом (кроме утилит Skinning/VertexAnimation).
- **Э3/Э4** (meshlets/воксели): наши источники геометрии; утилиты скининга переписываются.
- **Э5**: физическое удаление `shaders/old/` и мёртвых пассов из C++.
- C++ extraction (`src/Core`, `Scene`, `Hooks`, `Host`) **не удаляется** — это мост к движку,
  аудируется и наращивается (см. src/Remake/Extract/RemakeExtract.*).

## Статус (17.12.2026)

- Э0 ✅ каркас, аудиты, флаг `RemakePipeline` (`src/Types/Settings.h`, чекбокс в `src/Host/PerfMenu.cpp`).
- Э1 ✅ контракт поверхности + адаптер + C++ `src/Remake/Extract` (собран в DLL).
- Э2 ✅ свой трейсер работает: `shaders/pathtracer/RemakePathTracing.hlsl` (compute + inline RayQuery,
  GGX/Kulla-Conty, небо из SkyView LUT) + `shaders/pathtracer/RemakeSharc.hlsli` (кэш-вид SHaRC,
  `SharcGetCachedRadiance`). C++-диспатч и переключение — `src/Pass/Raytracing/PathTracing.cpp` по
  `GeneralSettings.RemakePipeline`, чекбокс «Remake PT (own pipeline)» в `src/Host/PerfMenu.cpp`.
  Зонд центрального пикселя работает только при `RemakePipeline=1` (`PathTracing.cpp:651-665`).
  Осталось: паритетный прогон против `old/` (luma/G-R/FPS) и отказ от old-ветки (Э5).
- Атмосфера 🟡: `shaders/atmosphere/` (LUT, облака, SDF, `SkyHemisphere.hlsl`), `src/Pass/Utility/Atmosphere.cpp`.
- Погода 🟡 прототип: `src/Weather/`, `shaders/weather/`, `interop/AtmosphereData.hlsli`; собрано, но
  поведение и цена кадра в игре не измерялись (`WEATHER_SYSTEM_PLAN.md`, §1).
- Э3 (meshlet DAG), Э4 (voxel/HLOD), Э8 (sidecar/OpenPBR/NTC) ⬜ не начато — см. `Base Fixes.md` §5.
- Ускорение непрямого света («свет навстречу» + фокальные авто-порталы) ⬜ не начато — `Base Fixes.md` §5, `TECH-2026.md` §5.
- Сверка пунктов аудита `Base Fixes.md` — `Base Fixes.md` §6.