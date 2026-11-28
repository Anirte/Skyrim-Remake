#include "Light/FakeLightRules.h"

#include <array>
#include <cctype>
#include <cstring>
#include <string_view>

namespace
{
	std::string ToLower(std::string_view a_text)
	{
		std::string result;
		result.reserve(a_text.size());
		for (const char c : a_text) {
			result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
		}
		return result;
	}

	bool Contains(const std::string& a_haystack, std::string_view a_needle)
	{
		return a_haystack.find(a_needle) != std::string::npos;
	}

	bool StartsWith(const std::string& a_text, std::string_view a_prefix)
	{
		return a_text.rfind(a_prefix, 0) == 0;
	}

	bool EndsWith(const std::string& a_text, std::string_view a_suffix)
	{
		return a_text.size() >= a_suffix.size() &&
		       a_text.compare(a_text.size() - a_suffix.size(), a_suffix.size(), a_suffix) == 0;
	}

	// Vanilla ambient/bounce fills that the Lux rule engine drops in 90%+ of cases
	// (lux_patcher.rs:731-744). Exact editor ID match, and only for lights that are not
	// script-driven / dynamic (checked before this table is consulted).
	constexpr std::array<std::string_view, 10> kVanillaFillEditorIDs{
		"dwarvenomnilight",
		"dwarvenomnilight_desat",
		"defaultcandlelight01ns",
		"defaultcandlelight01nsdesat",
		"bleakfallscandlelight01ns",
		"bleakfallsdraugrtorch01ns",
		"defaulttorch01ns",
		"falmerbluelightsupersaturate01ns",
		"defaultgreen01ns",
		"fxlightwhitebasicshadow",
	};

	bool IsFakeFillLuxID(const std::string& a_editorID)
	{
		for (const auto& entry : kVanillaFillEditorIDs) {
			if (a_editorID == entry) {
				return true;
			}
		}
		return false;
	}
}

LightVerdict ClassifyLight(const LightClassifyInput& a_input)
{
	const std::string editorID = ToLower(a_input.editorID ? a_input.editorID : "");
	const std::string model = ToLower(a_input.model ? a_input.model : "");
	const std::uint32_t flags = a_input.lightFlags;

	LightVerdict verdict;

	// 1. Lights installed by Lux are authoritative: keep them untouched, except for the
	//    families that are explicitly fake fills for the raster renderer. The path tracer
	//    computes bounced light itself, so keeping these would double-count it.
	if (StartsWith(editorID, "lux_")) {
		const bool bounceFill = Contains(editorID, "sunbounce") || Contains(editorID, "waterbounce") ||
		                        Contains(editorID, "blackreachsun");
		if (bounceFill) {
			verdict.category = LightCategory::BounceFill;
			verdict.keep = false;
			verdict.fadeScale = 0.0f;
			verdict.rule = "lux-bounce";
			return verdict;
		}

		const bool fakeFill = Contains(editorID, "fakeflicker") || Contains(editorID, "fakewindow") ||
		                      Contains(editorID, "fakesoul");
		if (fakeFill) {
			verdict.category = LightCategory::FakeAmbient;
			verdict.keep = false;
			verdict.fadeScale = 0.0f;
			verdict.rule = "lux-fake";
			return verdict;
		}

		verdict.category = LightCategory::RealEmitter;
		verdict.keep = true;
		verdict.rule = "lux-source";
		return verdict;
	}

	// 2. Carried / hand-held sources are always dynamic and always kept.
	if (editorID == "torch01" || Contains(editorID, "movinglight")) {
		verdict.category = LightCategory::CarryLight;
		verdict.keep = true;
		verdict.rule = "carried-torch";
		return verdict;
	}
	if ((flags & LightFlag::CanCarry) != 0) {
		verdict.category = LightCategory::CarryLight;
		verdict.keep = true;
		verdict.rule = "can-carry";
		return verdict;
	}

	// 3. Script-driven / runtime-created sources are never filtered: mods and quests own them.
	if (a_input.dynamicForm || a_input.isScripted ||
		(flags & LightFlag::Dynamic) != 0 || a_input.hasEnableParent) {
		verdict.category = LightCategory::DynamicLight;
		verdict.keep = true;
		verdict.rule = a_input.dynamicForm ? "dynamic-form" :
		                                      (a_input.hasEnableParent ? "xesp" : "dynamic-flag");
		return verdict;
	}

	// 4. Known vanilla ambient/bounce fills (the same list Lux turns off).
	if (IsFakeFillLuxID(editorID)) {
		verdict.category = LightCategory::FakeAmbient;
		verdict.keep = false;
		verdict.fadeScale = 0.0f;
		verdict.rule = "vanilla-fill";
		return verdict;
	}

	// 5. Fake bounced light: path tracing gets this from GI and SHaRC instead.
	if (Contains(editorID, "sunbounce") || Contains(editorID, "waterbounce") ||
		Contains(editorID, "blackreachsun")) {
		verdict.category = LightCategory::BounceFill;
		verdict.keep = false;
		verdict.fadeScale = 0.0f;
		verdict.rule = "bounce-fill";
		return verdict;
	}
	if (StartsWith(editorID, "doorbleed_") || StartsWith(editorID, "zone_")) {
		verdict.category = LightCategory::BounceFill;
		verdict.keep = false;
		verdict.fadeScale = 0.0f;
		verdict.rule = "zone-fill";
		return verdict;
	}

	// 6. Windows and light beams: later these become area/portal lights, for now only mark them.
	if (Contains(editorID, "fxambbeam") || Contains(editorID, "fakewindow")) {
		verdict.category = LightCategory::PortalWindow;
		verdict.keep = true;
		verdict.rule = "portal-window";
		return verdict;
	}

	// 7. Spot lights are real emitters with a direction; the shape is handled downstream.
	if ((flags & (LightFlag::Spotlight | LightFlag::SpotShadow)) != 0) {
		verdict.category = LightCategory::RealEmitter;
		verdict.keep = true;
		verdict.rule = "spot";
		return verdict;
	}

	// 8. Anything that smells like a big "no shadow" fill is only *marked* in iteration 1:
	//    dropping it before emissive materials exist would make interiors too dark.
	if (EndsWith(editorID, "ns") && a_input.radius >= 400 && a_input.fade <= 0.3f) {
		verdict.category = LightCategory::FakeAmbient;
		verdict.keep = true;
		verdict.fadeScale = 1.0f;
		verdict.rule = "ns-suspect";
		return verdict;
	}

	// 9. Unknown light from a mod: never drop it.
	verdict.category = LightCategory::RealEmitter;
	verdict.keep = true;
	verdict.rule = model.empty() ? "real" : "real-mesh";
	return verdict;
}

namespace
{
	struct SelfTestCase
	{
		const char* editorID;
		std::uint32_t flags;
		std::int32_t radius;
		float fade;
		bool dynamicForm;
		bool hasEnableParent;
		LightCategory expectedCategory;
		bool expectedKeep;
		const char* expectedRule;
	};

	constexpr std::array<SelfTestCase, 23> kSelfTestCases{ {
		{ "Lux_RuinsEmberFireOmni", 0, 300, 1.0f, false, false, LightCategory::RealEmitter, true, "lux-source" },
		{ "Lux_DwemerRuinsSunBounceNS", 0, 500, 1.0f, false, false, LightCategory::BounceFill, false, "lux-bounce" },
		{ "Lux_DwemerRuinsFakeFlickerNS", 0, 250, 0.7f, false, false, LightCategory::FakeAmbient, false, "lux-fake" },
		{ "Lux_DwemerRuinsBazierFlickerNS", 0, 425, 1.0f, false, false, LightCategory::RealEmitter, true, "lux-source" },
		{ "torch01", 0, 256, 1.0f, false, false, LightCategory::CarryLight, true, "carried-torch" },
		{ "MovingLight01", 0, 128, 1.0f, false, false, LightCategory::CarryLight, true, "carried-torch" },
		{ "MyMod_Lantern", LightFlag::CanCarry, 200, 1.0f, false, false, LightCategory::CarryLight, true, "can-carry" },
		{ "DefaultTorch01NS", 0, 300, 1.0f, false, false, LightCategory::FakeAmbient, false, "vanilla-fill" },
		{ "dwarvenomnilight", 0, 512, 1.0f, false, false, LightCategory::FakeAmbient, false, "vanilla-fill" },
		{ "DwarvenOmniLight_Desat", 0, 512, 1.0f, false, false, LightCategory::FakeAmbient, false, "vanilla-fill" },
		{ "BleakFallsCandlelight01NS", 0, 300, 1.0f, false, false, LightCategory::FakeAmbient, false, "vanilla-fill" },
		{ "FXLightWhiteBasicShadow", 0, 400, 1.0f, false, false, LightCategory::FakeAmbient, false, "vanilla-fill" },
		{ "SunBounceNS", 0, 400, 1.0f, false, false, LightCategory::BounceFill, false, "bounce-fill" },
		{ "WaterBounceNS", 0, 400, 1.0f, false, false, LightCategory::BounceFill, false, "bounce-fill" },
		{ "zone_MainHall", 0, 400, 1.0f, false, false, LightCategory::BounceFill, false, "zone-fill" },
		{ "doorbleed_01", 0, 400, 1.0f, false, false, LightCategory::BounceFill, false, "zone-fill" },
		{ "FXAmbBeamDust", 0, 400, 1.0f, false, false, LightCategory::PortalWindow, true, "portal-window" },
		{ "DefaultCandleLight01", LightFlag::Spotlight, 300, 1.0f, false, false, LightCategory::RealEmitter, true, "spot" },
		{ "SomeCandleNS", 0, 500, 0.2f, false, false, LightCategory::FakeAmbient, true, "ns-suspect" },
		{ "RiftenCandle", 0, 250, 1.0f, false, false, LightCategory::RealEmitter, true, "real" },
		{ "DefaultTorch01NS", LightFlag::Dynamic, 300, 1.0f, false, false, LightCategory::DynamicLight, true, "dynamic-flag" },
		{ "DefaultTorch01NS", 0, 300, 1.0f, false, true, LightCategory::DynamicLight, true, "xesp" },
		{ "MyMod_SpellLight", 0, 300, 1.0f, true, false, LightCategory::DynamicLight, true, "dynamic-form" },
	} };
}

bool RunLightRuleSelfTest(std::string& a_errors)
{
	a_errors.clear();
	std::uint32_t failures = 0;

	for (const auto& test : kSelfTestCases) {
		LightClassifyInput input;
		input.editorID = test.editorID;
		input.model = "";
		input.lightFlags = test.flags;
		input.radius = test.radius;
		input.fade = test.fade;
		input.dynamicForm = test.dynamicForm;
		input.hasEnableParent = test.hasEnableParent;

		const LightVerdict verdict = ClassifyLight(input);
		if (verdict.category != test.expectedCategory || verdict.keep != test.expectedKeep ||
			std::strcmp(verdict.rule, test.expectedRule) != 0) {
			++failures;
			a_errors += std::string("  ") + test.editorID + " -> got " + ToString(verdict.category) +
			            (verdict.keep ? " keep " : " drop ") + verdict.rule + ", expected " +
			            ToString(test.expectedCategory) + (test.expectedKeep ? " keep " : " drop ") +
			            test.expectedRule + "\n";
		}
	}

	return failures == 0;
}
