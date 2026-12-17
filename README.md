<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/Logo_DarkMode.png">
  <source media="(prefers-color-scheme: light)" srcset="assets/Logo_LightMode.png">
  <img alt="Creation Engine Raytracing" src="assets/Logo_DarkMode.png">
</picture>

# Skyrim Remake

Экспериментальный path-tracing рендерер для Skyrim SE/AE — форк
[Creation Engine Raytracing](https://github.com/Gistix/CreationEngineRaytracing).
Плагин встраивается в движок через SKSE и D3D11On12, сам инициализирует D3D12-рендерер
и не требует Community Shaders. Цель — собственный шейдерный стек, физически корректный
свет, атмосфера и современная геометрия.

> **Статус: ранняя разработка.** Готового мода и стабильных релизов нет; API и настройки
> меняются, часть возможностей — прототипы. Проверенная конфигурация: Skyrim SE/AE 1.7.104,
> NVIDIA RTX 4090, 3440×1440.

## Что уже работает

- **Кадр.** D3D12 path tracing → композит в основной render target движка через D3D11On12.
  HUD рисует сам движок, огонь и партиклы перекрываются глубиной PT.
- **Освещение.** Linear Lighting + ACEScg: физические профили источников, синтетические
  свечи, сезонное солнце, фазы двух лун, фильтрация фейковых заливок, sky hemisphere.
- **Тонемап и экспозиция.** Один tone mapping в D3D11On12: ACES, AgX, Reinhard, Raw;
  автоэкспозиция; AP1→sRGB; опциональная гамма.
- **Денойзинг.** NVIDIA NRD ReBLUR и Relax.
- **Отладка.** Меню по `End` (пресеты, дебаг-виды, Frame Inspector, оверлей производительности),
  файловый MCP-мост CERT и зонд центрального пикселя.

## Собственная ветка Remake

Форк постепенно уходит от upstream-шейдеров `shaders/old/` к своему стеку:

- **Path tracing** — `shaders/pathtracer/RemakePathTracing.hlsl`: compute + inline RayQuery,
  GGX/Kulla-Conty, SHaRC-кэш, небо из SkyView LUT. Включается флагом `RemakePipeline`;
  по умолчанию пока используется legacy-ветка, паритет с ней ещё не закрыт.
- **Атмосфера и погода** — LUT-атмосфера, объёмные облака, прототип локальной погоды
  (зоны ветра и осадков, влажность и снег). Прототип собран, но в игре не измерялся;
  Aerial Perspective LUT не реализован.
- **Геометрия** — HeightfieldClipmap для окклюзии ландшафта и GPU-спавн 3D-травы уже в коде.
  RTX Mega Geometry (CLAS) — эксперимент с известным TDR; meshlet DAG, Voxel-Nanite/HLOD
  и RTX NTC пока не реализованы и описаны только в планах.

Подробности и честные статусы: [docs/REMAKE.md](docs/REMAKE.md),
[docs/Base Fixes.md](docs/Base%20Fixes.md), [docs/TECH-2026.md](docs/TECH-2026.md).

## Требования

- Windows x64.
- Skyrim SE/AE; целевая и проверенная версия — AE **1.7.104**.
- SKSE64 для 1.7.104.
- Видеокарта с аппаратной трассировкой D3D12; разработка идёт на RTX 4090.
- Community Shaders **не нужен**.

## Сборка

Нужны Visual Studio 18 2026 (MSVC), CMake 4.1+ и vcpkg с `VCPKG_ROOT` в окружении.

```powershell
git clone --recursive https://github.com/Anirte/Skyrim-Remake.git
cd Skyrim-Remake
cmake --preset SkyrimFlat
cmake --build build/SkyrimFlat --config Release --target CreationEngineRaytracing
```

`SkyrimFlat` собирает плагин для AE/SE. Шейдеры (`shaders/`) и `interop/` нужно
разложить рядом с DLL по структуре `Data/Shaders` и `Data/Shaders/Interop`;
готового инсталлятора в репозитории нет.

## Документация

- [docs/REMAKE.md](docs/REMAKE.md) — архитектура и этапы собственного стека.
- [docs/Base Fixes.md](docs/Base%20Fixes.md) — аудит кода и состояние реализации.
- [docs/TECH-2026.md](docs/TECH-2026.md) — технологии и план развития.
- [docs/WEATHER_SYSTEM_PLAN.md](docs/WEATHER_SYSTEM_PLAN.md) — локальная погода.
- [docs/GEOMETRY_VOXEL_NANITE_PLAN.md](docs/GEOMETRY_VOXEL_NANITE_PLAN.md) — планы по геометрии и текстурам.

## Лицензия

GPLv3 с принятыми в upstream исключениями — см. [COPYING](COPYING) и [EXCEPTIONS.md](EXCEPTIONS.md).
Исходный проект: [Gistix/CreationEngineRaytracing](https://github.com/Gistix/CreationEngineRaytracing).
