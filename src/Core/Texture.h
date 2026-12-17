#pragma once

#include <PCH.h>
#include "Framework/DescriptorTableManager.h"

struct Texture
{
	eastl::weak_ptr<DescriptorHandle> texture;
	DescriptorHandle* defaultTexture = nullptr;
	uint32_t width = 1;
	uint32_t height = 1;
	float lodBias = 0.0f;

	Texture() = default;

	Texture(const eastl::shared_ptr<DescriptorHandle>& a_texture, DescriptorHandle* a_defaultTexture, uint32_t a_width = 1, uint32_t a_height = 1)
		: texture(a_texture), defaultTexture(a_defaultTexture), width(a_width), height(a_height)
	{
		lodBias = 0.5f * std::log2(std::max(1.0f, static_cast<float>(width) * static_cast<float>(height)));
	}

	uint16_t GetDescriptorIndex() const
	{
		auto locked = texture.lock();
		const DescriptorIndex index = locked ? locked->Get()
			: (defaultTexture != nullptr ? defaultTexture->Get() : -1);
		// [remake] Never truncate an invalid/out-of-range descriptor index (e.g. -1 from a moved-from
		// handle) to a bogus slot: return the explicit invalid sentinel instead.
		if (index < 0 || index >= static_cast<DescriptorIndex>(UINT16_MAX))
			return UINT16_MAX;
		return static_cast<uint16_t>(index);
	}

	float GetLODBias() const
	{
		return lodBias;
	}
};
