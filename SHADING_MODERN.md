# Современная физическая модель затенения (PBR / BSDF) в CERT для Skyrim SE

Документ описывает перевод ванильных шейдеров и материалов Skyrim (`BSLightingShader`, `BSEffectShader`,
`BSWaterShader`, `BSGrassShader`, `BSDistantTreeShader`) на физически корректные модели отражения и
рассеивания (GGX microfacet, OpenPBR Coat/Fuzz, Burley BSSRDF, Chiang/Far-Field Hair BCSDF) в path
tracer'е CERT — в том числе **без Community Shaders** (режим `Bootstrap=1`, который используется в этом
проекте).

## 1. Инвентаризация техник Skyrim в сцене

| Техника / Feature движка | Класс материала C++ | Ветка HLSL (`SurfaceMaker` / Skyrim materials) | Модель BSDF в path tracer'е |
|---|---|---|---|
| `Default` / `Specular` | `LightingMaterial` | `LightingMaterial.hlsli` (`Type::Lighting`) | `DefaultBSDF` (Chan diffuse + GGX VNDF + multi-scatter) |
| `EnvironmentMap` | `EnvmapMaterial` | `LightingMaterial.hlsli` (`kEnvMap`) | `DefaultBSDF`, metallic/F0 из envMask/cubemap |
| `GlowMap` / окна | `GlowmapMaterial` | `LightingMaterial.hlsli` (`kGlowMap`) | `DefaultBSDF` + `Emissive` (+ `SpecTrans` для окон) |
| `Parallax` / `ParallaxOcc` | `ParallaxMaterial` / `ParallaxOccMaterial` | `LightingMaterial.hlsli` (`ExtendedMaterials::GetParallaxCoords`) | смещение UV только на первичных лучах |
| `MultiLayerParallax` | `MultiLayerParallaxMaterial` | `LightingMaterial.hlsli` (`kMultilayerParallax`) | двухслойное преломление UV + `DefaultBSDF` |
| `FaceGen` / `FaceGenRGBTint` | `FacegenMaterial` / `FacegenTintMaterial` | `LightingMaterial.hlsli` (`kFaceGen` / `kSkinTint`) | `DefaultBSDF` + `Coat` (липидный слой) + Burley SSS |
| `HairTint` | `HairTintMaterial` | `LightingMaterial.hlsli` (`kHairTint`) | `HairChiangBSDF` / `HairFarFieldBCSDF` |
| `Eye` | `EyeMaterial` | `LightingMaterial.hlsli` (`kEye`) | `DefaultBSDF` + зеркальная роговица (`CoatRoughness = 0`) + SSS |
| `Refraction` / `AlphaFlags::Transmission` | `LightingMaterial` | `LightingMaterial.hlsli` + `MaterialAlpha` | GGX BTDF (specular reflection/transmission) |
| `MultiTexLand` / `LODLand` | `LandscapeMaterial` / `LODLandscapeMaterial` | `LandMaterial.hlsli` | 6-слойный блендинг + `DefaultBSDF` + wetness |
| `BSGrassShaderProperty` | `GrassMaterial` | `GrassMaterial.hlsli` (`Type::Grass`) | `DefaultBSDF` (`IsThinSurface`, diffuse transmission) |
| `BSDistantTreeShaderProperty` | `DistantTreeMaterial` | `DistantTreeMaterial.hlsli` (`Type::DistantTree`) | `DefaultBSDF` (`IsThinSurface`, diffuse transmission) |
| `BSEffectShader` | `EffectMaterial` | `EffectMaterial.hlsli` (`Type::Effect`) | чистая эмиссия, passthrough на первичных/вторичных лучах |
| `BSWaterShader` | `WaterMaterial` | `WaterMaterial.hlsli` (`Type::Water`) | диэлектрический GGX (IOR 1.33) + поглощение Бера–Ламберта |
| `TruePBR` (CS PBR) | `PBRMaterial` / `PBRLandscapeMaterial` | `LightingMaterial.hlsli` / `LandMaterial.hlsli` | полный OpenPBR (RMAOS, coat, fuzz, glint, subsurface) |

## 2. Таблица маппинга «ванильный параметр → современная модель»

| Ванильный параметр / флаг | Параметр `Surface` | Правило маппинга | Обоснование / ограничения |
|---|---|---|---|
| `DiffuseTexture.rgb` × vertex color | `Albedo`, `DiffuseAlbedo` | `VanillaDiffuseColor(rgb) * workingVertexColor`; `DiffuseAlbedo = Albedo * (1 - Metallic)` | sRGB→linear с сохранением энергии при росте металличности |
| `SpecularPower` (shininess) + `Normal.a` | `Roughness` | `lerp((1 - specStrength)^2, ShininessToRoughness(SpecularPower), specStrength)`, clamp `[0.04, 1.0]` | объединяет гладкость из SpecularPower и маску в альфе нормали; нижний порог 0.04 убирает сингулярность GGX |
| `SpecularColor` × `SpecularColorScale` × `Normal.a` | `F0`, `Metallic` | диэлектрики (кожа/волосы/глаза/`kSoftLighting`/`kBackLighting`, либо `specIntensity <= 1.15`): `F0 = clamp(0.08*specColor*scale, 0.02, 0.08)`, `Metallic = 0`; металлы (`specIntensity > 1.15`): плавный рост `Metallic` до 0.85 | в ванили нет карт металличности; плавный переход возвращает металлический блеск двемерской бронзе/оружию без нарушения энергосбережения |
| `EnvMask.rgba` + `EnvCubemap` (`kEnvMap`) | `Roughness`, `Metallic`, `F0` | с Complex Material: `Roughness = 1 - envMask.g`, `Metallic = envMask.b`; иначе из cubemap mip 15 и `envMask.r` | поддержка и Complex Material-текстур, и классических кубмапов |
| `EmissiveColor` × `EmissiveMult` + glow | `Emissive` | `GlowToLinear(glow) * EmitColorToLinear(color) * EmissiveMult`; для окон (`isWindows`) — множитель 0.35 и `SpecTrans = 1` | окна сохраняют тёплое свечение и одновременно пропускают свет |
| `kFaceGen` / `kSkinTint` | `Roughness`, `Coat*`, `F0` | `F0 = 0.028`, `Roughness` clamp `[0.38, 0.62]`, `CoatStrength = 0.35`, `CoatRoughness = 0.35`, Burley BSSRDF | двухслойная модель кожи убирает «меловой» вид лиц без CS |
| `kHairTint` + `SpecularBackLightingTexture` | `HairChiangBSDF` | `Roughness = 0.35` (без CS), `F0 = 0.046` (IOR 1.55), направление прядей из flow-карты | анизотропные блики R/TT/TRT работают автономно |
| `kSoftLighting` / `kBackLighting` / трава / дальние деревья | `IsThinSurface`, `DiffTrans`, `TransmissionColor` | `IsThinSurface = true`, `DiffTrans = 0.35..0.45`, `TransmissionColor = Albedo * DiffTrans` | ткань, листва, трава и дальние кроны пропускают рассеянный свет на просвет |
| `kRefraction` / transmission | `SpecTrans`, `IOR`, `IsThinSurface` | `SpecTrans = 1`, `IOR = F0toIOR(F0)`, GGX BTDF | физическое стекло по Френелю + преломление |
| `Parallax` / `MultiLayerParallax` | смещённые UV | raymarch по height-текстуре только для `surface.Primary` | экономия на вторичных лучах |
| `NormalTexture` (model-space / tangent-space) | `Normal`, `Tangent`, `Bitangent` | tangent-space (`NormalMap`), model-space (`normal.xzy*2-1` + quaternion кости) + `AdjustShadingNormal` | убирает чёрные артефакты на скользящих углах |

## 3. Что изменено для работы без Community Shaders (этот патч)

До патча часть современных моделей включалась только при загруженном CS (флаги `HAIRSETTINGS.Enabled`,
`skinEnabled` и т.п.), поэтому в bootstrap-режиме материалы «откатывались» к ванильному виду. Изменения:

1. **Металлы/камень** (`LightingMaterial.hlsli`): вместо жёсткого потолка `F0 ∈ [0.02, 0.08]` — плавный
   переход в полуметалл/металл по `SpecularColorScale` (`Metallic` до 0.85 при `specIntensity > 1.15`);
   кожа, волосы, глаза и ткань (`kSoftLighting`/`kBackLighting`) принудительно остаются диэлектриками.
2. **Кожа**: без CS вместо `Roughness *= 2/π` — физическая шероховатость `clamp(r * 0.65, 0.38, 0.62)` и
   липидный Coat-слой (`CoatStrength 0.35`, `CoatRoughness 0.35`, `CoatF0 0.028`).
3. **Волосы**: физическая шероховатость (`0.35`) и `F0 = 0.046`, а чтение flow-карты направления прядей
   (`SpecularBackLightingTexture`) теперь работает **всегда**, а не только при CS.
4. **Окна/витражи**: `surface.Emissive *= 0.35` вместо `* 0` — сохраняют мягкое собственное свечение,
   продолжая пропускать свет (`SpecTrans`).
5. **Трава** (`GrassMaterial.hlsli`): диэлектрический `F0 = 0.04` (восковая кутикула), `DiffTrans = 0.45`.
6. **Дальние деревья** (`DistantTreeMaterial.hlsli`): `IsThinSurface`, `DiffTrans = 0.35`, `Roughness = 0.65`,
   `F0 = 0.04` — переход ближние↔дальние кроны без «картонного» вида.

## 4. Как проверить

Тестовый сейв: интерьер `_TU_Int` («Dwarven Tower»), MO2 профиль `Test`.
Фиксировать ракурс: `player.setangle x 25` (градусы, положительный X — вниз).

- двемерский металл, люстра, оружие/доспехи: металлические блики без потери базового цвета;
- окна/витражи: пропускают свет и мягко светятся;
- лица/кожа: нет «мелового» вида, есть мягкий блик;
- волосы: анизотропный блик и направление прядей;
- трава/дальние деревья: кроны не плоские, есть просвечивание;
- стабильность: без мерцаний, чёрных пятен, NaN-вспышек; огонь/партиклы не поехали.

## 5. Известные ограничения

- В ванили нет metallic/roughness-карт: металличность выводится эвристикой из `SpecularColorScale`, поэтому
  часть поверхностей может требовать подстройки коэффициентов (`specIntensity > 1.15`, `metalFactor` до 0.85).
- Параллакс считается только на первичных лучах (компромисс по производительности в path tracing).
- SSS/hair/coat включаются независимо от CS, но параметры подобраны как «разумные дефолты», а не
  откалиброваны по эталону — их стоит подкрутить под вкус после визуальной проверки.
