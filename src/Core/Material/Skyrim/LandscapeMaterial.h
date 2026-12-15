#pragma once

#include "Core/Material/Skyrim/LightingMaterial.h"
#include "Interop/Material/Skyrim/LandscapeMaterialData.hlsli"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <string>
#include <unordered_map>

inline std::string NormalizeLandTexKey(const char* a_path)
{
	if (!a_path || !a_path[0])
		return {};
	std::string s(a_path);
	for (auto& c : s) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (c == '/')
			c = '\\';
	}
	if (s.rfind("data\\", 0) == 0)
		s.erase(0, 5);
	if (s.rfind("textures\\", 0) == 0)
		s.erase(0, 9);
	return s;
}

inline bool IsLandTextureEmptyGrassList(const std::string& a_normKey)
{
	if (a_normKey.empty())
		return false;

	static std::mutex s_mutex;
	static std::unordered_map<std::string, bool> s_cache;

	std::scoped_lock lock(s_mutex);
	if (auto it = s_cache.find(a_normKey); it != s_cache.end())
		return it->second;

	auto* handler = RE::TESDataHandler::GetSingleton();
	if (!handler)
		return false;

	const auto& landTexes = handler->GetFormArray<RE::TESLandTexture>();
	if (landTexes.empty())
		return false;

	bool foundAny = false;
	bool anyHasGrass = false;
	for (auto* lt : landTexes) {
		if (!lt || !lt->textureSet)
			continue;
		const char* diffPath = lt->textureSet->textures[RE::BSTextureSet::Texture::kDiffuse].textureName.c_str();
		if (NormalizeLandTexKey(diffPath) != a_normKey)
			continue;
		foundAny = true;
		if (!lt->textureGrassList.empty()) {
			anyHasGrass = true;
			break;
		}
	}
	const bool block = foundAny && !anyHasGrass;
	s_cache[a_normKey] = block;
	return block;
}

// [remake][grasscover] Build 6-bit mask of landscape layers (roads, cobble, cliff, ice, etc.)
// where 3D grass cover should not spawn. Avoid broad words like "rock"/"stone"/"dirt" that match tundra ground.
inline uint16_t ComputeNoGrassLayerMask(const RE::NiPointer<RE::NiSourceTexture>* a_textures, size_t a_count)
{
	static constexpr const char* kRoadSubstrings[] = {
		"road", "cobble", "pavement", "flagstone", "brick", "path", "farm"
	};
	static constexpr const char* kBlockedSubstrings[] = {
		"gravel", "cliff", "glacier", "ice", "volcanic"
	};
	uint16_t mask = 0;
	const size_t n = std::min<size_t>(a_count, 6);
	for (size_t i = 0; i < n; ++i) {
		const auto& tex = a_textures[i];
		if (!tex || tex->name.empty())
			continue;
		std::string lower(tex->name.c_str());
		for (auto& c : lower)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

		bool blocked = false;
		bool blockedByGrassList = false;
		for (const char* sub : kRoadSubstrings) {
			if (lower.find(sub) != std::string::npos) {
				blocked = true;
				break;
			}
		}
		if (!blocked) {
			const bool hasFoliageHint =
				lower.find("grass") != std::string::npos ||
				lower.find("moss") != std::string::npos ||
				lower.find("tundra") != std::string::npos;
			if (!hasFoliageHint) {
				for (const char* sub : kBlockedSubstrings) {
					if (lower.find(sub) != std::string::npos) {
						blocked = true;
						break;
					}
				}
			}
		}
		if (!blocked) {
			const bool isNaturalGround =
				lower.find("dirt") != std::string::npos ||
				lower.find("tundra") != std::string::npos ||
				lower.find("grass") != std::string::npos ||
				lower.find("moss") != std::string::npos ||
				lower.find("field") != std::string::npos ||
				lower.find("forest") != std::string::npos;
			if (!isNaturalGround) {
				const std::string normKey = NormalizeLandTexKey(tex->name.c_str());
				if (IsLandTextureEmptyGrassList(normKey)) {
					blocked = true;
					blockedByGrassList = true;
				}
			}
		}
		if (blocked) {
			mask |= static_cast<uint16_t>(1u << i);
			if (blockedByGrassList) {
				static uint32_t s_grassListLogs = 0;
				if (s_grassListLogs < 5) {
					++s_grassListLogs;
					logger::info("[grasscover] TESLandTexture empty grassList -> block layer {} ('{}')", i, tex->name.c_str());
				}
			}
		}
	}

	static uint32_t s_diagLogged = 0;
	if (s_diagLogged < 10) {
		++s_diagLogged;
		logger::info("[grasscover] LandMat[{}] NoGrassLayerMask=0x{:02X} | L0='{}' L1='{}' L2='{}' L3='{}' L4='{}' L5='{}'",
			s_diagLogged, mask,
			(n > 0 && a_textures[0]) ? a_textures[0]->name.c_str() : "",
			(n > 1 && a_textures[1]) ? a_textures[1]->name.c_str() : "",
			(n > 2 && a_textures[2]) ? a_textures[2]->name.c_str() : "",
			(n > 3 && a_textures[3]) ? a_textures[3]->name.c_str() : "",
			(n > 4 && a_textures[4]) ? a_textures[4]->name.c_str() : "",
			(n > 5 && a_textures[5]) ? a_textures[5]->name.c_str() : "");
	}
	return mask;
}

struct LandscapeMaterial : public LightingMaterial
{
	using Data = LandscapeMaterialData;

	LandscapeMaterial() = default;

	LandscapeMaterial(RE::BSShaderMaterial* shaderMaterial, uint64_t offset);

	void UpdateData(RE::BSShaderMaterial* shaderMaterial) override;

	void UpdateTextures(RE::BSShaderMaterial* shaderMaterial) override;

	virtual size_t GetDataSize() override { return sizeof(Data); }

	// Layer 0 lives in the inherited LightingMaterial diffuse/normal; these are layers 1-5.
	MaterialTexture m_DiffuseTextures[5];
	MaterialTexture m_NormalTextures[5];
	MaterialTexture m_OverlayTexture;
	MaterialTexture m_NoiseTexture;
};
