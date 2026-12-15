#pragma once

#include "PCH.h"

// Per-mesh vanilla TREE_ANIM state: decides when the VertexAnimation pass needs to re-evaluate it. Shared by static, skinned and dynamic meshes.
class TreeAnimState
{
	float4 m_LastParams = float4(0.0f, 0.0f, 0.0f, 0.0f);
	bool m_Initialized = false;

	// One extra evaluation after the params stop changing so prev positions catch up with live ones.
	bool m_NeedsSettle = false;

public:
	// Fills outParams = (frequency * wind magnitude, amplitude, timer, 0) for VertexAnimationData::Params.
	// Returns true when the GPU must re-evaluate the animation this frame.
	bool Update(RE::BSShaderProperty* shaderProperty, float4& outParams);
};
