#pragma once

#include "Light/SceneLightTypes.h"

#include <string>

// Classifies one light source. Pure function of record data: no engine access, so it can be
// tested without Skyrim. Ported (and reduced to keep/drop decisions) from the Lux rule engine
// in mod-conflict-lens/crates/mcl-core/src/lux_patcher.rs (classify_ligh).
LightVerdict ClassifyLight(const LightClassifyInput& a_input);

// Runs a table of representative cases and compares them against the expected verdicts.
// Returns true when every case matches; on failure a_errors lists the mismatches.
bool RunLightRuleSelfTest(std::string& a_errors);
