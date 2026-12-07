// [remake] Э0 — конфигурация собственного шейдерного стека Remake.
// Единственный файл, который upstream-шейдерам знать не нужно; всё наше
// включает его первым. Написан с нуля, ничего не копирует.
#ifndef REMAKE_CONFIG_HLSLI
#define REMAKE_CONFIG_HLSLI

// Версия формата стека. Поднимать при любом изменении interop-контрактов Remake
// (SurfaceState, RemakeSurface), чтобы кэш шейдеров и C++-сторона расходились явно.
#define REMAKE_STACK_VERSION 1u

// Этапы (переключаются C++-стороной через defines при компиляции):
//   REMAKE_SURFACE   — Э1: свой декодер материала активен
//   REMAKE_PATHTRACE — Э2: свой path tracer вместо upstream RayGeneration
//   REMAKE_WEATHER   — Э6+: Surface State System (лужи/снег/следы/песок)
#ifdef REMAKE_SURFACE
#define REMAKE_HAS_SURFACE 1
#else
#define REMAKE_HAS_SURFACE 0
#endif

#ifdef REMAKE_PATHTRACE
#define REMAKE_HAS_PATHTRACE 1
#else
#define REMAKE_HAS_PATHTRACE 0
#endif

#ifdef REMAKE_WEATHER
#define REMAKE_HAS_WEATHER 1
#else
#define REMAKE_HAS_WEATHER 0
#endif

#endif // REMAKE_CONFIG_HLSLI
