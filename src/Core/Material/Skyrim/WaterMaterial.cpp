#include "Core/Material/Skyrim/WaterMaterial.h"

#include "Core/MaterialManager.h"
#include "Renderer.h"
#include "Scene.h"
#include "Util.h"

WaterMaterial::WaterMaterial(RE::BSShaderMaterial* shaderMaterial, uint64_t offset)
{
	m_Offset = offset;
	m_HashKey = shaderMaterial->hashKey;

	m_Data = eastl::make_unique<Data>();

	// [remake] Mark all normal slots "no texture" at construction so a failed update never leaves an
	// uninitialized bindless index behind (shaders check for 0xFFFF).
	auto waterDataInit = reinterpret_cast<Data*>(m_Data.get());
	waterDataInit->NormalsTexture1 = 0xFFFFu;
	waterDataInit->NormalsTexture2 = 0xFFFFu;
	waterDataInit->NormalsTexture3 = 0xFFFFu;
	waterDataInit->NormalsTexture4 = 0xFFFFu;

	UpdateData(shaderMaterial);

	UpdateTextures(shaderMaterial);
}

void WaterMaterial::UpdateData(RE::BSShaderMaterial* shaderMaterial)
{
	auto waterData = reinterpret_cast<Data*>(m_Data.get());

	waterData->Type = MaterialBase::Type::Water;
	waterData->Feature = static_cast<uint16_t>(shaderMaterial->GetFeature());

	waterData->TexCoordOffset = Util::Math::Float2(shaderMaterial->texCoordOffset[0]);
	waterData->TexCoordScale = Util::Math::Float2(shaderMaterial->texCoordScale[0]);

	auto waterMaterial = reinterpret_cast<RE::BSWaterShaderMaterial*>(shaderMaterial);

	waterData->ShallowColor = Util::Math::Float3(waterMaterial->shallowWaterColor);

	waterData->NormalScroll1 = Util::Math::Float2(waterMaterial->normalScroll1);
	waterData->NormalScroll2 = Util::Math::Float2(waterMaterial->normalScroll2);
	waterData->NormalScroll3 = Util::Math::Float2(waterMaterial->normalScroll3);

	waterData->UVScale1 = waterMaterial->uvScaleA[0];
	waterData->UVScale2 = waterMaterial->uvScaleA[1];
	waterData->UVScale3 = waterMaterial->uvScaleA[2];

	waterData->Amplitude1 = waterMaterial->amplitudeA[0];
	waterData->Amplitude2 = waterMaterial->amplitudeA[1];
	waterData->Amplitude3 = waterMaterial->amplitudeA[2];
	waterData->Amplitude4 = waterMaterial->displacementDampener;
}

void WaterMaterial::UpdateTextures(RE::BSShaderMaterial* shaderMaterial)
{
	auto renderer = Renderer::GetSingleton();
	auto& defaultNormal = renderer->GetNormalTextureDescriptor();

	auto waterMaterial = reinterpret_cast<RE::BSWaterShaderMaterial*>(shaderMaterial);
	auto waterData = reinterpret_cast<Data*>(m_Data.get());

	// [remake] Do NOT reset the normal slots every frame: Update() only returns true on the frame the
	// source texture changes, so a persistent index survives subsequent frames. Only reset a slot back
	// to "no texture" when the engine-side source texture actually became null.
	if (waterMaterial->normalTexture1 == nullptr) {
		waterData->NormalsTexture1 = 0xFFFFu;
		m_NormalTexture1.sourceTexture = nullptr;
	} else if (m_NormalTexture1.Update(waterMaterial->normalTexture1, defaultNormal)) {
		waterData->NormalsTexture1 = m_NormalTexture1.texture.GetDescriptorIndex();
		waterData->TexLODBias = m_NormalTexture1.texture.GetLODBias();
	}

	if (waterMaterial->normalTexture2 == nullptr) {
		waterData->NormalsTexture2 = 0xFFFFu;
		m_NormalTexture2.sourceTexture = nullptr;
	} else if (m_NormalTexture2.Update(waterMaterial->normalTexture2, defaultNormal)) {
		waterData->NormalsTexture2 = m_NormalTexture2.texture.GetDescriptorIndex();
	}

	if (waterMaterial->normalTexture3 == nullptr) {
		waterData->NormalsTexture3 = 0xFFFFu;
		m_NormalTexture3.sourceTexture = nullptr;
	} else if (m_NormalTexture3.Update(waterMaterial->normalTexture3, defaultNormal)) {
		waterData->NormalsTexture3 = m_NormalTexture3.texture.GetDescriptorIndex();
	}

	if (waterMaterial->normalTexture4 == nullptr) {
		waterData->NormalsTexture4 = 0xFFFFu;
		m_NormalTexture4.sourceTexture = nullptr;
	} else if (m_NormalTexture4.Update(waterMaterial->normalTexture4, defaultNormal)) {
		waterData->NormalsTexture4 = m_NormalTexture4.texture.GetDescriptorIndex();
	}

	// [remake] One snapshot per material, after the descriptor indices have been updated.
	if (!m_WaterDiagLogged) {
		logger::info("WaterDiag material={} hash=0x{:08x} textures=[{},{},{},{}] scrolls=[({},{}) ,({},{}) ,({},{})] scales=[{},{},{}] amplitudes=[{},{},{},{}]",
			static_cast<const void*>(shaderMaterial), m_HashKey,
			waterData->NormalsTexture1, waterData->NormalsTexture2, waterData->NormalsTexture3, waterData->NormalsTexture4,
			static_cast<float>(waterData->NormalScroll1.x), static_cast<float>(waterData->NormalScroll1.y), static_cast<float>(waterData->NormalScroll2.x), static_cast<float>(waterData->NormalScroll2.y),
			static_cast<float>(waterData->NormalScroll3.x), static_cast<float>(waterData->NormalScroll3.y),
			static_cast<float>(waterData->UVScale1), static_cast<float>(waterData->UVScale2), static_cast<float>(waterData->UVScale3),
			static_cast<float>(waterData->Amplitude1), static_cast<float>(waterData->Amplitude2), static_cast<float>(waterData->Amplitude3), static_cast<float>(waterData->Amplitude4));
		m_WaterDiagLogged = true;
	}
}
