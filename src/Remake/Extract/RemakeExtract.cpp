// [remake] Э1 — реализация собственного слоя решений. См. RemakeExtract.h.

#include "Remake/Extract/RemakeExtract.h"

#include "Utils/Adapter.h"

#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSShaderMaterial.h"
#include "RE/B/BGSTextureSet.h"

#include <cstring>

namespace Remake
{
	namespace
	{
		VertexAttrib MapAttributes(const RE::BSGraphics::VertexDesc& desc)
		{
			using F = RE::BSGraphics::Vertex::Flags;

			VertexAttrib result = VertexAttrib::None;
			if (desc.HasFlag(F::VF_VERTEX))       result |= VertexAttrib::Position;
			if (desc.HasFlag(F::VF_UV))           result |= VertexAttrib::UV0;
			if (desc.HasFlag(F::VF_UV_2))         result |= VertexAttrib::UV1;
			if (desc.HasFlag(F::VF_NORMAL))       result |= VertexAttrib::Normal;
			if (desc.HasFlag(F::VF_TANGENT))      result |= VertexAttrib::Tangent;
			if (desc.HasFlag(F::VF_COLORS))       result |= VertexAttrib::Color;
			if (desc.HasFlag(F::VF_SKINNED))      result |= VertexAttrib::Skinned;
			if (desc.HasFlag(F::VF_LANDDATA))     result |= VertexAttrib::LandData;
			if (desc.HasFlag(F::VF_EYEDATA))      result |= VertexAttrib::EyeData;
			if (desc.HasFlag(F::VF_INSTANCEDATA)) result |= VertexAttrib::Instance;
			return result;
		}

		bool Has(VertexAttrib value, VertexAttrib flag)
		{
			return (static_cast<uint32_t>(value) & static_cast<uint32_t>(flag)) != 0;
		}
	}

	SurfaceProbe ProbeSurface(RE::BSTriShape* triShape)
	{
		SurfaceProbe probe{};
		if (!triShape)
			return probe;

		// Layer 1: только факты движка (CommonLib v11 + Adapter). Никакой интерпретации CERT.
		probe.attribs = MapAttributes(triShape->vertexDesc);

		const auto counts = Util::Adapter::GetTrishapeRuntimeData(triShape);
		probe.vertexCount = counts.vertexCount;
		probe.triangleCount = counts.triangleCount;

		// BSShaderProperty — ветка NiRefObject без NiRTTI, поэтому netimmerse_cast
		// неприменим. Используем тот же приём, что CERT (Properties.cpp:78):
		// reinterpret_cast, но только если тип материала — Lighting (проверка RTTI формы
		// здесь избыточна: layer 1 уже гарантирует BSLightingShaderProperty для освещения).
		// [remake] The BSLightingShaderProperty / BSLightingShaderMaterialBase casts below are only
		// valid for lighting materials; water / effect / sky properties share the BSShaderProperty
		// base but have a different layout behind the same pointer.
		auto* baseProperty = triShape->shaderProperty.get();
		if (!baseProperty || baseProperty->GetMaterialType() != RE::BSShaderMaterial::Type::kLighting)
			return probe;

		auto* shaderProperty = static_cast<RE::BSLightingShaderProperty*>(baseProperty);

		probe.shaderFlags = shaderProperty->flags.underlying();
		probe.materialAlpha = shaderProperty->alpha;

		// Путь к текстурному набору: shaderProperty->material (BSShaderProperty::material @ 0x78)
		// -> BSLightingShaderMaterialBase::textureSet (@ 0x78). Подтверждено в
		// docs/E1-layer1-inventory.md §2.1 (CommonLib v11, RE/B/BSLightingShaderMaterialBase.h).
		// Материал BSLightingShaderProperty всегда наследует BSLightingShaderMaterialBase
		// (CommonLib v11, RE/B/BSLightingShaderMaterialBase.h: diffuse @48, normal @58, textureSet @78).
		auto* materialBase = static_cast<RE::BSLightingShaderMaterialBase*>(shaderProperty->material);
		if (materialBase) {
			probe.textureSet = materialBase->textureSet.get();
			probe.diffuse = materialBase->diffuseTexture.get();
			probe.normal = materialBase->normalTexture.get();
		}

		return probe;
	}

	uint32_t PorosityKey(const SurfaceProbe& probe)
	{
		// Пористости в движке нет (Lagarde-параметр) — это наша контентная таблица.
		// Ключ: formID TextureSet. 0 = «материал без таблицы», потребитель решает сам.
		// BSTextureSet — базовый NiObject без formID; конкретная форма BGSTextureSet
		// (FORMTYPE TextureSet) multiple-inherits BSTextureSet + TESBoundObject.
		// Ni_RTTI у BGSTextureSet нет, поэтому dynamic/netimmerse_cast неприменим;
		// static_cast вниз безопасен (BGSTextureSet — единственная реализация BSTextureSet
		// как формы), он корректно скорректирует смещение базового указателя.
		if (probe.textureSet) {
			// [remake] Only BGSTextureSet carries a form ID. Engine-side BSShaderTextureSet is a plain
			// NiObject that shares the BSTextureSet base, so the previous unconditional
			// static_cast was undefined behaviour for it - gate the cast on the RTTI name.
			const auto* rtti = probe.textureSet->GetRTTI();
			const char* rttiName = rtti ? rtti->GetName() : nullptr;
			if (rttiName && std::strcmp(rttiName, "BGSTextureSet") == 0)
				return static_cast<RE::BGSTextureSet*>(probe.textureSet)->GetFormID();

			// Fallback for BSShaderTextureSet / unknown implementations: FNV-1a over the diffuse
			// path. Stable per material; never 0 so it can't collide with "no texture set".
			if (const char* path = probe.textureSet->GetTexturePath(RE::BSTextureSet::Textures::kDiffuse)) {
				uint32_t hash = 2166136261u;
				for (const char* c = path; *c; ++c) {
					hash ^= static_cast<uint8_t>(*c);
					hash *= 16777619u;
				}
				return hash != 0u ? hash : 1u;
			}
		}

		return 0;
	}

	bool SurfaceProbe::IsMeshletReady() const
	{
		return Has(attribs, VertexAttrib::Position) && triangleCount > 0 && vertexCount > 0;
	}

	bool SurfaceProbe::HasVertexPaint() const
	{
		return Has(attribs, VertexAttrib::Color);
	}
}
