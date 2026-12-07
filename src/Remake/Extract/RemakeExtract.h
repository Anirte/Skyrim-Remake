#pragma once

// [remake] Э1 — собственный слой решений (extraction) для ремейка.
//
// Назначение: читать ДАННЫЕ ДВИЖКА напрямую (layer 1: CommonLib v11 + Util::Adapter),
// не наследуя интерпретацию CERT (layer 2: Core/Skyrim/Properties, Core/Mesh/*).
// CERT остаётся «лесами» для сравнения; наш стек от его решений не зависит.
//
// Правила:
//  - include только CommonLib (RE/*), Util/Adapter, PCH. НИКАКИХ Core/Mesh, Core/Skyrim/Properties.
//  - каждое поле — факт из движка с подтверждённым оффсетом (см. docs/E1-layer1-inventory.md).
//  - решения (какой материал, есть ли vertex paint, ключ пористости) принимаем ЗДЕСЬ.

#include "PCH.h"

namespace Remake
{
	// Маска атрибутов вершины, реально присутствующих в BSGraphics::VertexDesc.
	// Источник истины: RE::BSGraphics::Vertex::Flags (CommonLib v11, RE/V/VertexDesc.h).
	enum class VertexAttrib : uint32_t
	{
		None     = 0,
		Position = 1 << 0,  // VF_VERTEX
		UV0      = 1 << 1,  // VF_UV
		UV1      = 1 << 2,  // VF_UV_2
		Normal   = 1 << 3,  // VF_NORMAL
		Tangent  = 1 << 4,  // VF_TANGENT
		Color    = 1 << 5,  // VF_COLORS  ← vertex paint (Э8)
		Skinned  = 1 << 6,  // VF_SKINNED
		LandData = 1 << 7,  // VF_LANDDATA
		EyeData  = 1 << 8,  // VF_EYEDATA
		Instance = 1 << 9,  // VF_INSTANCEDATA
	};

	inline constexpr VertexAttrib operator|(VertexAttrib a, VertexAttrib b)
	{
		return static_cast<VertexAttrib>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
	}

	inline constexpr VertexAttrib& operator|=(VertexAttrib& a, VertexAttrib b)
	{
		a = a | b;
		return a;
	}

	// Что layer 1 отдаёт наружу: сырые, проверенные факты о геометрии + материале.
	struct SurfaceProbe
	{
		VertexAttrib            attribs = VertexAttrib::None;
		uint32_t                vertexCount = 0;
		uint32_t                triangleCount = 0;

		// Материал (путь: shaderProperty->material, BSShaderProperty::material @ 0x78).
		// BSTextureSet — базовый NiObject; конкретная форма — BGSTextureSet (FORMTYPE TextureSet).
		RE::BSTextureSet*       textureSet = nullptr;   // BSLightingShaderMaterialBase::textureSet @ 0x78
		RE::NiSourceTexture*    diffuse = nullptr;      // BSLightingShaderMaterialBase::diffuseTexture @ 0x48
		RE::NiSourceTexture*    normal = nullptr;       // BSLightingShaderMaterialBase::normalTexture @ 0x58
		uint64_t                shaderFlags = 0;        // BSShaderProperty::flags @ 0x38
		float                   materialAlpha = 1.0f;   // BSShaderProperty::alpha @ 0x30

		// Готовность к meshlet-конвертеру (Э3): нужны позиция + индексы. Определение в .cpp.
		[[nodiscard]] bool IsMeshletReady() const;

		// Есть ли vertex paint для height-blend (Э8). Определение в .cpp.
		[[nodiscard]] bool HasVertexPaint() const;
	};

	// Заполняет SurfaceProbe из BSTriShape движка. Только layer 1, без решений CERT.
	SurfaceProbe ProbeSurface(RE::BSTriShape* triShape);

	// Ключ таблицы пористости/height-слоёв (Э6/Э8): formID TextureSet, если есть.
	// Пористости в движке нет — это наша контентная таблица; ключ берём из textureSet.
	uint32_t PorosityKey(const SurfaceProbe& probe);
}
