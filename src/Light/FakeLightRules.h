#pragma once

#include "Light/SceneLightTypes.h"

#include <string>

struct PhysicalLightProfile
{
	const char* name = "default";
	float fadeScale = 1.0f;          // Relative physical luminous power multiplier
	float emitterSizeMeters = 0.18f; // Physical radius of the flame/bulb in metres
	float minRadiusUnits = 560.0f;   // Minimum cutoff radius in Skyrim units (70 units = 1 metre)
};

// Classifies one light source. Pure function of record data: no engine access, so it can be
// tested without Skyrim. Ported (and reduced to keep/drop decisions) from the Lux rule engine
// in mod-conflict-lens/crates/mcl-core/src/lux_patcher.rs (classify_ligh).
LightVerdict ClassifyLight(const LightClassifyInput& a_input);

// Returns physical emitter parameters (power, size, cutoff radius) for a Skyrim light record.
PhysicalLightProfile GetPhysicalLightProfile(const LightClassifyInput& a_input, const LightVerdict& a_verdict);

// Runs a table of representative cases and compares them against the expected verdicts.
// Returns true when every case matches; on failure a_errors lists the mismatches.
bool RunLightRuleSelfTest(std::string& a_errors);
