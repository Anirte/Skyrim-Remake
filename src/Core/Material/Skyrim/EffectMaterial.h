#pragma once

#include "Core/Material/MaterialBase.h"
#include "Core/MaterialTexture.h"
#include "Interop/Material/Skyrim/EffectMaterialData.hlsli"

struct EffectMaterial : public MaterialBase
{
	using Data = EffectMaterialData;

	EffectMaterial() = default;

	EffectMaterial(RE::BSShaderMaterial* shaderMaterial, uint64_t offset);

	void UpdateData(RE::BSShaderMaterial* shaderMaterial) override;

	void UpdateTextures(RE::BSShaderMaterial* shaderMaterial) override;

	virtual MaterialBase::Data* GetData() override { return m_Data.get(); }

	virtual size_t GetDataSize() override { return sizeof(Data); }

	// [remake] Effect materials take their cutout mask from the source texture.
	const MaterialTexture* GetPrimaryAlphaTexture() const override { return &m_SourceTexture; }

	MaterialTexture m_SourceTexture;
	MaterialTexture m_EffectTexture;
};
