#pragma once

#include <cstdint>

// Categories produced by the light classifier (iteration 1: diagnostics only, no filtering yet).
enum class LightCategory : std::uint8_t
{
	Unknown = 0,
	RealEmitter,     // candle / torch / brazier / chandelier / crystal - physically meaningful light
	FakeAmbient,     // vanilla ambient fill with no visible carrier
	BounceFill,      // fake bounced light (sun/water/zone/door fills) - path tracing computes this itself
	PortalWindow,    // window / light beam / doorway - later becomes an area or portal light
	DynamicLight,    // script-driven / dynamically created light - always keep
	CarryLight,      // torch held in hand, moving lights, carryable lights - always keep
	EngineDisabled,  // engine already turned it off (hidden / disabled / zero colour)
	Count
};

inline const char* ToString(LightCategory a_category)
{
	switch (a_category) {
	case LightCategory::RealEmitter:
		return "RealEmitter";
	case LightCategory::FakeAmbient:
		return "FakeAmbient";
	case LightCategory::BounceFill:
		return "BounceFill";
	case LightCategory::PortalWindow:
		return "PortalWindow";
	case LightCategory::DynamicLight:
		return "DynamicLight";
	case LightCategory::CarryLight:
		return "CarryLight";
	case LightCategory::EngineDisabled:
		return "EngineDisabled";
	default:
		return "Unknown";
	}
}

// Raw bits of RE::TES_LIGHT_FLAGS. Kept as plain integers so the rules stay engine-independent
// (and therefore unit-testable without Skyrim running).
namespace LightFlag
{
	constexpr std::uint32_t Dynamic = 1u << 0;
	constexpr std::uint32_t CanCarry = 1u << 1;
	constexpr std::uint32_t Negative = 1u << 2;
	constexpr std::uint32_t Flicker = 1u << 3;
	constexpr std::uint32_t DeepCopy = 1u << 4;
	constexpr std::uint32_t OffByDefault = 1u << 5;
	constexpr std::uint32_t FlickerSlow = 1u << 6;
	constexpr std::uint32_t Pulse = 1u << 7;
	constexpr std::uint32_t PulseSlow = 1u << 8;
	constexpr std::uint32_t Spotlight = 1u << 9;
	constexpr std::uint32_t SpotShadow = 1u << 10;
	constexpr std::uint32_t HemiShadow = 1u << 11;
	constexpr std::uint32_t OmniShadow = 1u << 12;
	constexpr std::uint32_t PortalStrict = 1u << 13;
}

struct LightClassifyInput
{
	const char* editorID = "";
	const char* model = "";
	std::uint32_t lightFlags = 0;  // LightFlag bits
	std::int32_t radius = 0;       // DATA radius, game units
	float fade = 1.0f;             // FNAM
	std::uint8_t rgb[3] = { 255, 255, 255 };
	bool dynamicForm = false;      // formID >= 0xFF000000 (created at runtime)
	bool hasEnableParent = false;  // REFR has XESP (enabled/disabled by a parent or quest)
	bool isScripted = false;       // known script-driven light (filled by later iterations)
};

struct LightVerdict
{
	LightCategory category = LightCategory::Unknown;
	bool keep = true;         // false = this light must not reach the path tracer
	float fadeScale = 1.0f;   // reserved for the "keep but attenuate" fill policy
	const char* rule = "real";  // which rule fired, for logs and the inspector
};
