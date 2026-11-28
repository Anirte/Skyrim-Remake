#pragma once

#include "Light/SceneLightTypes.h"

#include <cstdint>
#include <string>
#include <vector>

// Per-frame light pipeline counters (iteration 1 instrumentation).
struct LightFrameStats
{
	std::uint32_t activeLights = 0;        // ShadowSceneNode::activeLights size
	std::uint32_t activeShadowLights = 0;  // ShadowSceneNode::activeShadowLights size
	std::uint32_t trackedLights = 0;       // SceneGraph::m_Lights size
	std::uint32_t written = 0;             // lights written to the GPU buffer
	std::uint32_t active = 0;              // entries with LightFlags::Active
	std::uint32_t slotlessShadow = 0;      // shadow lights with maskIndex == 255 (no shadow map slot)
	std::uint32_t maskIndexHistogram[5] = {};  // slots 0..3, index 4 = no slot / other
	std::uint32_t wouldFilter = 0;         // classified as drop (diagnostic in iteration 1)
	std::uint32_t dynamicLights = 0;       // classified as DynamicLight or CarryLight
	std::uint32_t truncated = 0;           // entries lost to the LIGHTS_MAX overflow
	float updateLightsMs = 0.0f;
	std::uint32_t cellFormID = 0;

	// Light data that the path tracer actually receives. Comparing these numbers with and without
	// Community Shaders shows whether a missing data provider is what makes the frame dark.
	float intensityAvg = 0.0f;      // mean of max(r,g,b) * fade over active lights
	float intensityMax = 0.0f;
	float radiusAvg = 0.0f;
	std::uint32_t intensitySamples = 0;  // active lights the averages were computed over
};

// One row of the light dump CSV: everything needed to review a light by hand.
struct LightDumpRow
{
	std::uintptr_t bsLight = 0;
	std::uint32_t formID = 0;
	std::string editorID;
	std::string model;
	std::uint32_t lightFlags = 0;
	std::int32_t radius = 0;
	float fade = 1.0f;
	std::uint8_t rgb[3] = { 255, 255, 255 };
	std::int32_t maskIndex = -1;  // -1 = not a shadow light
	bool shadowLight = false;
	bool spot = false;
	bool active = false;
	LightCategory category = LightCategory::Unknown;
	bool keep = true;
	const char* rule = "real";
	float position[3] = { 0.0f, 0.0f, 0.0f };
};
