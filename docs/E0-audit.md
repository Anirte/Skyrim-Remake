# Э0 — аудит шейдерного пайплайна CERT (для стека Remake)

Дата: 2026-12-07. Данные: код `CreationEngineRaytracing/src`, Ghidra (`SkyrimSE.exe`, base 0x140000000).

## 1. Как компилируются и грузятся шейдеры

- Единая точка: `ShaderUtils::CompileShader → ShaderCache::GetShader`
  (`src/ShaderCache.cpp:248/254`). Кэш: память + диск, ключ — хэш препроцессированного
  исходника + config-хэш; пустые блобы в диск-кэш не пишутся (защита от «чёрного пасса»).
- Include-корни DXC (`src/ShaderUtils.cpp:57-58`): `-I Data/shaders`,
  `-I extern/RTXDI-Library/Include`. Пути шейдеров в коде — `data/shaders/...`
  (относительно CWD игры = корень мода через MO2 VFS).
- **Вывод для Remake**: наши файлы лежат в `CreationEngineRaytracing\shaders\remake` внутри
  репо. Деплой уже зеркалит `shaders\*` → мод `Shaders\`, поэтому они доезжают до
  `Shaders\remake\` мода → включаются как `#include "remake/..."`, грузятся как
  `data/shaders/remake/...`. **Никаких правок include-путей в C++ и deploy_cert.ps1 не нужно.**
- Точка создания шейдеров у каждого пасса своя (`device->createShader` в
  `GBuffer.cpp`, `WaterNormals.cpp`, `NRDIntegration.cpp`, `Preview.cpp`,
  `GamePresent.cpp`, `ShaderWarmup.cpp`) — значит переключение own/upstream делается
  на уровне *пути файла* в этих вызовах (флаг `RemakePipeline`), без переделки кэша.

## 2. Полный список реально загружаемых .hlsl (поиск по `data/shaders`)

| Шейдер | Кто грузит | Статус в плане |
|---|---|---|
| `raytracing/PathTracing/RayGeneration.hlsl` | ShaderWarmup, PathTracing pass | заменяем (Э2) |
| `SharcResolve.hlsl` | ShaderWarmup | **оставляем** (NVIDIA, основа Э2 вместо ReSTIR) |
| `PostProcess.hlsl` | ShaderWarmup | аудит: вероятно мёртвый (SkipImagespace=1) |
| `PTComposite.hlsl` | ShaderWarmup, PTComposite pass | заменяем (Э2) |
| `Accumulation.hlsl` | ShaderWarmup (ветка Jiaye) | выпиливаем вместе с ReSTIR GI |
| `raytracing/RTXDI/ReSTIRGI/GI*.hlsl` (4) | ShaderWarmup (ветка Jiaye) | выпиливаем |
| `GBufferRaster.hlsl` (VS+PS) | GBuffer.cpp | заменяем (Э1) |
| `Tonemap.hlsl`, `PreviewComposite.hlsl` | GamePresent.cpp, Preview.cpp | **уже наши** |

«Мёртвый вес» подтверждается: ReSTIR GI греется, но по замерам AGENTS §3.4 в
REFERENCE-режиме только тормозит кадр (+6.9 мс PathTracing, +3.36 мс пасс).

## 3. Ghidra-находки (важно для Э6/Э7)

1. **Движок уже имеет precipitation occlusion map** — готовая маска «под крышей сухо»:
   - `bUsePrecipitationOcclusion:Display` (0x1418688c0), `bPrecipitation:Weather` (0x141868e48)
   - `PrecipitationOcclusionWorldViewProj` (0x141b51338), `PrecipitationOcclusionTexture` (0x141b51420)
   - консоль `TogglePrecipitationOcclusionMap` (0x14184bb40), `PrecipitationAccum` (0x1417f0e28)
   → для rain occlusion в Э6 **не нужно строить свой top-down depth**: читаем текстуру/матрицу
   движка через хук (адреса xref'ов найдём по `PrecipitationOcclusionTexture`).
2. **Ноды ступней humanoid**: строки `"NPC L Foot [Lft ]"` (0x1418038f8),
   `"NPC R Foot [Rft ]"` (0x141803910); xref из `FUN_140224be0` (0x140224c74) — таблица
   маппинга костей. Плюс foot-IK инфраструктура (`bHumanoidFootIKEnable`, planted/raised
   gain'ы) — «plant» состояние ноги можно брать из IK-контроллера вместо своей аним-эвристики.
3. `TESWeather` — форма подтверждена (`.?AVTESWeather@@` 0x1420e4a40), Papyrus-обвязка есть;
   CERT уже читает `sky->currentWeather` (SceneGraph.cpp:419) — достаточно для драйвера SSS.

## 4. Что создано в Э0

- `CreationEngineRaytracing\shaders\remake\` — каркас стека (внутри репо CERT, своё поддерево):
  - `README.md` — правила (пишем заново, не копируем; теги `[remake]`)
  - `include/RemakeConfig.hlsli` — флаги этапов REMAKE_SURFACE/PATHTRACE/WEATHER, версия формата
  - `docs/E0-audit.md` — этот отчёт
- Деплой: отдельного хука не нужно, `remake\` уезжает вместе с `shaders\*`.

## 5. Ответ на вопрос «копируем ли мыexisting шейдеры»

Нет. Контракты данных (`interop/*.hlsli` — структуры TLAS/поверхностей) используются как
*формат обмена* со сценой CERT, потому что extraction-слой движка (`src/Core/**`) уже
умеет их наполнять; вся shading-логика (Surface, материалы, path tracer, wetness, snow,
height-blend) пишется с нуля по первоисточникам (Karis, Lagarde, Barré-Brisebois, NVIDIA RTXPT/SHaRC).
`Wetness.hlsli` (Jiaye) не читаем как донор кода — только как подтверждение, какие хуки
материалов вызывает upstream.

## 6. Следующие шаги

- Э0 остаток: регрессионный MCP-скрипт (ракурсы + luma/G-R/FPS) в `tools/`.
- Э1: `Shaders/Remake/surface/RemakeSurface.hlsli` — свой формат поверхности и декодер
  (PBR + пористость + height-слои), источник-агностичный (DXR/meshlet/voxel).
- Э2: свой raygen (`ray_query`, 1 SPP) + NRD + SHaRC; флаг `RemakePipeline` в Settings.h.
