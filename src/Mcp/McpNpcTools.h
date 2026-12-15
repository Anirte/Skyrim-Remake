#pragma once

// [remake] NPC appearance / camera tooling, extracted from McpBridge so the bridge stays a thin
// command router. Everything the bridge itself still needs (camera aiming, Havok segment tests,
// visibility) is exported here as a plain function, and the npc_* commands are reached through
// HandleNpcCommand().
//
// The key=value output lines are an external contract: skyrim_mcp/server.py parses them by name,
// so the keys, their spelling and their meaning must stay stable across refactors.

#include <string>
#include <string_view>
#include <vector>

#include "Types/RE/RE.h"

#if defined(SKYRIM)

namespace McpNpc
{
	constexpr float kPi = 3.14159265358979f;

	// --- shared Skyrim helpers -------------------------------------------------
	std::string SafeCString(const char* a_text);
	std::string ToLowerCopy(std::string_view a_text);
	float WrapDeg180(float a_deg);
	RE::NiPoint3 CameraForward();
	RE::NiPoint3 CameraPosition();
	void AimAngles(const RE::NiPoint3& a_from, const RE::NiPoint3& a_to, float& a_yawDeg, float& a_pitchDeg);

	// Terrain height + Havok pick helpers used by scan_refs / scan_water / look_at.
	bool IsUnderground(const RE::NiPoint3& a_point);
	bool HasLineOfSightFromCamera(const RE::NiPoint3& a_camPos, const RE::NiPoint3& a_target);
	float SegmentHitFraction(const RE::NiPoint3& a_from, const RE::NiPoint3& a_to);
	bool SegmentClear(const RE::NiPoint3& a_from, const RE::NiPoint3& a_to, float a_skipFraction = 0.92f);

	void ResetIdleCameraTimer();

	// [remake] The first-person camera snaps to a teleported player one frame later, so an aim
	// computed in the same tick is pitched from a stale origin (that is what made a hand shot
	// pass under the fist and hit the sleeve). Queue the target and re-aim from the live camera.
	void QueueDeferredAim(const RE::NiPoint3& a_target);
	void CancelDeferredAim();
	void TickDeferredAim();
	std::vector<std::string> LookAt(float a_yawDeg, float a_pitchDeg);

	// Global "tai" state as driven by the bridge, so the npc_face rotation burst can unfreeze the AI,
	// rotate the actor and freeze it again inside a single command.
	bool IsAiFrozen();
	void SetAiFrozen(bool a_frozen);

	// [remake] Entry point for every npc_* bridge command. Returns false when a_name is not one of
	// them, so the caller can continue with its own dispatcher.
	bool HandleNpcCommand(const std::string& a_name,
		const std::vector<std::string>& a_args,
		bool& a_outOk,
		std::vector<std::string>& a_outLines);
}

#endif
