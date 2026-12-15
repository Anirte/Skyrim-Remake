#include "Mcp/McpNpcTools.h"

#if defined(SKYRIM)

#include "Scene.h"
#include "SceneGraph.h"
#include "Core/Mesh/BaseMesh.h"
#include "Core/Material/Skyrim/LightingMaterial.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>

namespace McpNpc
{
	namespace
	{
		// [remake] Single source of truth for every tunable the appearance tools use. These names
		// replace the magic numbers that appeared while the tool was tuned in game, so a change is made
		// in one place and both the aimed path and the sweep see it.
		constexpr float kBusyFurnitureDist = 40.0f;
		constexpr float kDefaultClearance = 50.0f;
		constexpr float kMinClearance = 0.0f;
		constexpr float kMaxClearance = 200.0f;
		// [remake] Distance past the forearm bone where the wrist/fist sits. The old code used 8 units in
		// the initial scan and 16 in the closed-loop probe, so the aim jumped between the two passes.
		constexpr float kForearmToHandOffset = 8.0f;
		constexpr float kMinLookAtDist = 40.0f;
		// [remake] Tightened from 0.55: an actor seen from the side (dot ~0.6) still had its back to the
		// camera in the report, so anything short of "almost head-on" now triggers the turn.
		constexpr float kMinFrontLookDot = 0.85f;
		constexpr float kForceRotateLookDot = 0.98f;
		constexpr int   kClearanceHeights = 13;
		constexpr float kClearanceHeightStep = 8.0f;
		constexpr int   kClearanceBearings = 12;
		constexpr float kStandColumnFootZ = 2.0f;
		constexpr float kStandColumnHeadZ = 92.0f;
		constexpr float kLandSnapMaxDelta = 8.0f;
		constexpr float kSweepStepDeg = 15.0f;
		constexpr int   kSweepBearings = 24;
		constexpr std::size_t kMaxWalkNodes = 8192;
		constexpr int   kMaxWalkDepth = 20;
		constexpr float kMinRadiusForShape = 0.5f;

		// Global "tai" state as driven by the bridge. Only the global switch actually stops actors, so
		// this is the one state the rotation burst has to save and restore.
		bool g_aiFrozen = false;
	}

	// ===========================================================================
	// Shared helpers, also used by McpBridge's own commands.
	// ===========================================================================

	std::string SafeCString(const char* a_text)
	{
		return a_text ? std::string(a_text) : std::string();
	}

	std::string ToLowerCopy(std::string_view a_text)
	{
		std::string result;
		result.reserve(a_text.size());
		for (const char ch : a_text) {
			result.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + 32) : ch);
		}
		return result;
	}

	float WrapDeg180(float a_deg)
	{
		while (a_deg > 180.0f) a_deg -= 360.0f;
		while (a_deg < -180.0f) a_deg += 360.0f;
		return a_deg;
	}

	// The columns of NiCamera::world.rotate are [forward, up, right], so forward = column0.
	RE::NiPoint3 CameraForward()
	{
		if (auto* camera = RE::Main::WorldRootCamera()) {
			const auto& r = camera->world.rotate;
			return RE::NiPoint3(r.entry[0][0], r.entry[1][0], r.entry[2][0]);
		}
		return RE::NiPoint3(0.0f, 1.0f, 0.0f);
	}

	RE::NiPoint3 CameraPosition()
	{
		if (auto* camera = RE::Main::WorldRootCamera()) {
			return camera->world.translate;
		}
		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			return player->GetPosition();
		}
		return RE::NiPoint3();
	}

	// yawDeg is the compass heading of the view: 0 = +Y (north), +90 = +X (east); pitchDeg > 0 looks up.
	void AimAngles(const RE::NiPoint3& a_from, const RE::NiPoint3& a_to, float& a_yawDeg, float& a_pitchDeg)
	{
		const RE::NiPoint3 d = a_to - a_from;
		const float horiz = std::sqrt(d.x * d.x + d.y * d.y);
		a_yawDeg = std::atan2(d.x, d.y) * 180.0f / kPi;
		a_pitchDeg = std::atan2(d.z, horiz) * 180.0f / kPi;
	}

	bool IsUnderground(const RE::NiPoint3& a_point)
	{
		auto* tes = RE::TES::GetSingleton();
		if (!tes) {
			return false;
		}
		float landZ = 0.0f;
		if (tes->GetLandHeight(a_point, landZ)) {
			return a_point.z < landZ - 2.0f;
		}
		return false;
	}

	bool HasLineOfSightFromCamera(const RE::NiPoint3& a_camPos, const RE::NiPoint3& a_target)
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* cell = player ? player->GetParentCell() : nullptr;
		auto* world = cell ? cell->GetbhkWorld() : nullptr;
		if (!world) {
			return true;
		}

		RE::NiPoint3 dir = a_target - a_camPos;
		const float len = dir.Length();
		if (len < 40.0f) {
			return true;
		}
		dir *= 1.0f / len;

		auto* hkp = world->GetWorld2();
		if (!hkp) {
			return true;
		}

		const float scale = RE::bhkWorld::GetWorldScale();
		const RE::NiPoint3 from = a_camPos + dir * 20.0f;
		// [remake] End the ray 20 units before the target: heads and bodies are colliders themselves, and a
		// ray that finishes inside one reads as "blocked", which reported visible=0 on every face shot.
		const RE::NiPoint3 to = a_target - dir * 20.0f;
		const RE::NiPoint3 fromHk = from * scale;
		const RE::NiPoint3 toHk = to * scale;

		RE::bhkPickData pick;
		pick.rayInput.from = RE::hkVector4(fromHk);
		pick.rayInput.to = RE::hkVector4(toHk);
		pick.ray = RE::hkVector4(toHk - fromHk);
		pick.rayInput.enableShapeCollectionFilter = false;
		{
			RE::BSReadLockGuard lock(world->worldLock);
			hkp->CastRay(pick.rayInput, pick.rayOutput);
		}

		return !pick.rayOutput.HasHit() || pick.rayOutput.hitFraction >= 0.94f;
	}

	// Fraction of a Havok segment that stays free of collision (1.0 = nothing was hit).
	float SegmentHitFraction(const RE::NiPoint3& a_from, const RE::NiPoint3& a_to)
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* cell = player ? player->GetParentCell() : nullptr;
		auto* world = cell ? cell->GetbhkWorld() : nullptr;
		if (!world) {
			return 1.0f;
		}
		auto* hkp = world->GetWorld2();
		if (!hkp) {
			return 1.0f;
		}
		const float scale = RE::bhkWorld::GetWorldScale();
		const RE::NiPoint3 fromHk = a_from * scale;
		const RE::NiPoint3 toHk = a_to * scale;

		RE::bhkPickData pick;
		pick.rayInput.from = RE::hkVector4(fromHk);
		pick.rayInput.to = RE::hkVector4(toHk);
		pick.ray = RE::hkVector4(toHk - fromHk);
		pick.rayInput.enableShapeCollectionFilter = false;
		{
			RE::BSReadLockGuard lock(world->worldLock);
			hkp->CastRay(pick.rayInput, pick.rayOutput);
		}
		if (!pick.rayOutput.HasHit()) {
			return 1.0f;
		}
		return std::clamp(pick.rayOutput.hitFraction, 0.0f, 1.0f);
	}

	bool SegmentClear(const RE::NiPoint3& a_from, const RE::NiPoint3& a_to, float a_skipFraction)
	{
		return SegmentHitFraction(a_from, a_to) >= a_skipFraction;
	}

	// The engine counts PlayerCamera::idleTimer down while the player stands still and then switches to
	// the orbiting vanity camera. Resetting the countdown keeps the normal view during automated runs.
	void ResetIdleCameraTimer()
	{
		if (auto* camera = RE::PlayerCamera::GetSingleton()) {
			camera->GetRuntimeData2().idleTimer = 0.0f;
			camera->GetRuntimeData2().allowAutoVanityMode = false;
		}
	}

	std::vector<std::string> LookAt(float a_yawDeg, float a_pitchDeg)
	{
		ResetIdleCameraTimer();
		a_yawDeg = WrapDeg180(a_yawDeg);
		a_pitchDeg = std::clamp(a_pitchDeg, -85.0f, 85.0f);

		const float yawRad = a_yawDeg * kPi / 180.0f;
		const float pitchRad = a_pitchDeg * kPi / 180.0f;

		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			player->SetHeading(yawRad);
			player->SetLooking(-pitchRad);
		}
		if (auto* cam = RE::PlayerCamera::GetSingleton()) {
			cam->GetRuntimeData2().yaw = yawRad;
			if (cam->currentState) {
				if (cam->currentState->id == RE::CameraState::kFirstPerson) {
					auto* fps = static_cast<RE::FirstPersonState*>(cam->currentState.get());
					fps->sittingRotation = 0.0f;
				} else if (cam->currentState->id == RE::CameraState::kThirdPerson) {
					auto* tps = static_cast<RE::ThirdPersonState*>(cam->currentState.get());
					tps->targetYaw = yawRad;
					tps->currentYaw = yawRad;
					tps->freeRotation = RE::NiPoint2(0.0f, -pitchRad);
				}
			}
		}

		return {
			std::format("yawDeg={:.2f}", a_yawDeg),
			std::format("pitchDeg={:.2f}", a_pitchDeg),
			std::format("yawRad={:.4f}", yawRad),
			std::format("pitchRad={:.4f}", pitchRad),
			"method=native (actor+PlayerCamera)",
		};
	}

	bool IsAiFrozen()
	{
		return g_aiFrozen;
	}

	void SetAiFrozen(bool a_frozen)
	{
		g_aiFrozen = a_frozen;
	}
}

namespace McpNpc
{
	namespace
	{
		// -----------------------------------------------------------------------
		// Small value types shared by the commands.
		// -----------------------------------------------------------------------

		struct FurnitureState
		{
			bool         sitting{ false };
			bool         haveFurniture{ false };
			RE::FormID   id{ 0 };
			std::string  idText{ "none" };
			std::string  editorId;
			float        dist{ -1.0f };
			RE::NiPoint3 pos{};
			bool         havePos{ false };
			bool         busy{ false };
		};

		// One resolved 3D node: the world translation, the live world bound and the node name.
		struct ResolvedNode
		{
			std::string  name;
			RE::NiPoint3 pos;
			RE::NiPoint3 boundCenter;
			float        radius{ 0.0f };
		};

		struct ActorScan
		{
			std::vector<ResolvedNode> headNodes;
			std::vector<ResolvedNode> eyeShapes;
			std::vector<ResolvedNode> armNodes;
			std::vector<ResolvedNode> handNodes;

			ResolvedNode headShape{};
			bool         haveHeadShape{ false };
			ResolvedNode handShape{};
			bool         haveHandShape{ false };

			// [remake] The facegen eye shapes carry a live world bound while their world translation
			// stays near the actor origin, so the bound centre is the only usable eye position.
			RE::NiPoint3 eyeBoundCenter{};
			float        eyeBoundRadius{ 0.0f };
			bool         haveEyeBound{ false };

			RE::NiPoint3 face{};
			float        faceRadius{ 0.0f };
			bool         haveFace{ false };
			bool         faceFallback{ false };

			RE::NiPoint3 frontDir{};
			bool         haveFront{ false };

			RE::NiPoint3 handPoint{};
			bool         haveHandPoint{ false };
			// [remake] Where handPoint came from: handBone (the real NPC L/R Hand [LHnd] node),
			// forearmBone (axis extrapolation) or none.
			const char*  handSource{ "none" };
		};

		struct SceneMeshScan
		{
			std::size_t  faceGenMeshes{ 0 };
			RE::NiPoint3 faceGenCenter{};
			float        faceGenRadius{ 0.0f };
			RE::NiPoint3 handMeshCenter{};
			float        handMeshRadius{ 0.0f };
			std::size_t  meshCount{ 0 };
		};

		struct FacePreset
		{
			float distAuto{ 4.0f };
			float distMin{ 70.0f };
			float distMax{ 170.0f };
			float aimUpFrac{ 0.0f };
			float pitchBias{ 0.0f };
			bool  aimFaceGen{ true };
			bool  behind{ false };
		};

		struct StandQuery
		{
			RE::NiPoint3 searchCenter{};
			RE::NiPoint3 aim{};
			RE::NiPoint3 npcLook{};
			float        dist{ 100.0f };
			float        clearance{ kDefaultClearance };
			float        headR{ 8.0f };
			float        actorFloorZ{ 0.0f };
			bool         behind{ false };
			bool         havePlayer{ false };
		};

		struct StandSearchResult
		{
			bool         haveStand{ false };
			bool         usedFrontSpot{ false };
			RE::NiPoint3 stand{};
			float        margin{ 0.0f };
			float        offsetDeg{ 0.0f };
		};

		struct RotationResult
		{
			bool  rotated{ false };
			bool  nodeRotated{ false };
			bool  burstToggled{ false };
			float lookDot{ 0.0f };
			float verifyDot{ -1.0f };
			float appliedYaw{ 0.0f };
			int   iterations{ 0 };
			// [remake] Set when the closed loop re-measured the head and rewrote face/anchor/npcLook.
			bool  rescanned{ false };
		};

		struct CmdOutput
		{
			bool                     ok{ false };
			std::vector<std::string> lines;
		};

		// -----------------------------------------------------------------------
		// Furniture state. One implementation for npc_list, npc_state, npc_stand and npc_face.
		// -----------------------------------------------------------------------

		FurnitureState QueryActorFurniture(RE::Actor* a_actor)
		{
			FurnitureState state;
			if (!a_actor) {
				return state;
			}
			state.sitting = a_actor->IsSitting();
			if (const auto furniture = a_actor->GetOccupiedFurniture(); furniture && furniture.get()) {
				if (auto* furnitureRef = furniture.get().get()) {
					state.haveFurniture = true;
					state.id = furnitureRef->GetFormID();
					state.idText = std::format("0x{:08X}", state.id);
					state.editorId = SafeCString(furnitureRef->GetFormEditorID());
					state.pos = furnitureRef->GetPosition();
					state.havePos = true;
					const RE::NiPoint3 delta = a_actor->GetPosition() - state.pos;
					state.dist = std::sqrt(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
				}
			}
			// [remake] The furniture handle LATCHES: after ClearFurniture and a 60 unit step away the
			// marker is still reported, so "has furniture" is not "is busy". Only a marker the actor is
			// actually touching means the pose is buried in the furniture.
			state.busy = state.sitting || (state.dist >= 0.0f && state.dist < kBusyFurnitureDist);
			return state;
		}

		// -----------------------------------------------------------------------
		// ONE unified 3D walk, used by the initial scan and by the closed-loop rotation probe.
		// -----------------------------------------------------------------------

		ActorScan ScanActorSkeleton(RE::NiAVObject* a_root3D, const RE::NiPoint3& a_referencePos)
		{
			ActorScan scan;
			if (!a_root3D) {
				return scan;
			}

			std::vector<ResolvedNode> headNodesRaw;
			std::vector<ResolvedNode> eyeNodesRaw;

			{
				std::vector<std::pair<RE::NiAVObject*, int>> stack{ { a_root3D, 0 } };
				std::size_t visited = 0;
				while (!stack.empty() && visited < kMaxWalkNodes) {
					auto [object, depth] = stack.back();
					stack.pop_back();
					++visited;
					if (!object) {
						continue;
					}
					const ResolvedNode entry{ SafeCString(object->name.c_str()), object->world.translate,
						object->worldBound.center, object->worldBound.radius };
					const std::string lower = ToLowerCopy(entry.name);
					if (lower.find("eye") != std::string::npos) {
						eyeNodesRaw.push_back(entry);
					} else if (lower.find("hand") != std::string::npos) {
						scan.handNodes.push_back(entry);
					} else if (lower.find("forearm") != std::string::npos || lower.find("upperarm") != std::string::npos) {
						// [remake] Arm bones are collected without a radius test: skeleton bones often have
						// radius 0 and the old filter dropped every one of them, which is why the hand aim
						// fell back to a body-sized mesh bound.
						scan.armNodes.push_back(entry);
					} else if (lower.find("head") != std::string::npos) {
						headNodesRaw.push_back(entry);
					}
					if (depth < kMaxWalkDepth) {
						if (auto* asNode = netimmerse_cast<RE::NiNode*>(object)) {
							for (auto& child : asNode->GetChildren()) {
								if (child) {
									stack.push_back({ child.get(), depth + 1 });
								}
							}
						}
					}
				}
			}

			scan.headNodes = headNodesRaw;

			scan.eyeShapes.clear();
			for (const auto& entry : eyeNodesRaw) {
				if (entry.radius > kMinRadiusForShape) {
					scan.eyeShapes.push_back(entry);
				}
			}
			if (scan.eyeShapes.empty()) {
				scan.eyeShapes = eyeNodesRaw;
			}

			for (const auto& entry : scan.headNodes) {
				if (entry.radius > kMinRadiusForShape && (!scan.haveHeadShape || entry.radius > scan.headShape.radius)) {
					scan.headShape = entry;
					scan.haveHeadShape = true;
				}
			}
			for (const auto& entry : scan.handNodes) {
				if (entry.radius > kMinRadiusForShape && (!scan.haveHandShape || entry.radius > scan.handShape.radius)) {
					scan.handShape = entry;
					scan.haveHandShape = true;
				}
			}

			// Live eye bound cloud (the only eye position that tracks the animated model).
			if (!scan.eyeShapes.empty()) {
				RE::NiPoint3 sum{};
				float count = 0.0f;
				for (const auto& entry : scan.eyeShapes) {
					if (entry.radius > kMinRadiusForShape) {
						sum = sum + entry.boundCenter;
						scan.eyeBoundRadius = std::max(scan.eyeBoundRadius, entry.radius);
						count += 1.0f;
					}
				}
				if (count > 0.0f) {
					scan.eyeBoundCenter = sum * (1.0f / count);
					scan.haveEyeBound = true;
				}
			}

			// Face point: eye cloud, with Z taken from the head shape (facegen eye translations are stale).
			if (!scan.eyeShapes.empty()) {
				RE::NiPoint3 sum{};
				for (const auto& entry : scan.eyeShapes) {
					sum = sum + entry.pos;
					scan.faceRadius = std::max(scan.faceRadius, entry.radius);
				}
				scan.face = sum * (1.0f / static_cast<float>(scan.eyeShapes.size()));
				scan.haveFace = true;
				if (scan.haveHeadShape) {
					if (scan.haveEyeBound) {
						const float gx = scan.eyeBoundCenter.x - scan.headShape.boundCenter.x;
						const float gy = scan.eyeBoundCenter.y - scan.headShape.boundCenter.y;
						const float glen = std::sqrt(gx * gx + gy * gy);
						if (glen > 2.0f) {
							scan.frontDir = RE::NiPoint3(gx / glen, gy / glen, 0.0f);
							scan.haveFront = true;
							scan.face.x = scan.eyeBoundCenter.x;
							scan.face.y = scan.eyeBoundCenter.y;
						}
					}
					if (!scan.haveFront) {
						const float dx = scan.face.x - scan.headShape.boundCenter.x;
						const float dy = scan.face.y - scan.headShape.boundCenter.y;
						const float len = std::sqrt(dx * dx + dy * dy);
						if (len > 0.3f) {
							scan.frontDir = RE::NiPoint3(dx / len, dy / len, 0.0f);
							scan.haveFront = true;
						}
					}
					scan.face.z = scan.headShape.pos.z;
				}
			}

			// [remake] Fist/palm: the rig DOES expose hand bones (NPC L/R Hand [LHnd]). Their worldBound
		// radius is 0 because they are plain bones, which is exactly why an earlier radius filter hid
		// them and the code fell back to extrapolating 8 units along the forearm axis - that lands
		// inside the sleeve and the probe hit Farm02FBodyLarge instead of FemaleHands_1.
		// Primary source is the hand bone itself (the one nearest the camera); the forearm axis
		// extrapolation is only the fallback for rigs without hand nodes.
		{
			auto sideOfBone = [](const std::string& a_lower) -> char {
				if (a_lower.find(" l ") != std::string::npos) {
					return 'L';
				}
				if (a_lower.find(" r ") != std::string::npos) {
					return 'R';
				}
				return 0;
			};

			float bestHandDist2 = 1e9f;
			for (const auto& entry : scan.handNodes) {
				const std::string lower = ToLowerCopy(entry.name);
				// "CME L Hand" mirrors "NPC L Hand" at the same spot; keep a single one.
				if (lower.find("cme") != std::string::npos) {
					continue;
				}
				const float dx = entry.pos.x - a_referencePos.x;
				const float dy = entry.pos.y - a_referencePos.y;
				const float dz = entry.pos.z - a_referencePos.z;
				const float dist2 = dx * dx + dy * dy + dz * dz;
				if (dist2 >= bestHandDist2) {
					continue;
				}
				bestHandDist2 = dist2;
				scan.handPoint = entry.pos;
				scan.haveHandPoint = true;
				scan.handSource = "handBone";
			}

			if (!scan.haveHandPoint) {
				float bestDist = 1e9f;
				for (const auto& entry : scan.armNodes) {
					const std::string lower = ToLowerCopy(entry.name);
					if (lower.find("forearm") == std::string::npos) {
						continue;
					}
					const char side = sideOfBone(lower);
					const RE::NiPoint3* mate = nullptr;
					for (const auto& other : scan.armNodes) {
						const std::string otherLower = ToLowerCopy(other.name);
						if (otherLower.find("upperarm") != std::string::npos && sideOfBone(otherLower) == side) {
							mate = &other.pos;
							break;
						}
					}
					if (!mate) {
						continue;
					}
					const float dx = entry.pos.x - a_referencePos.x;
					const float dy = entry.pos.y - a_referencePos.y;
					const float dist2 = dx * dx + dy * dy;
					if (dist2 >= bestDist) {
						continue;
					}
					RE::NiPoint3 axis(entry.pos.x - mate->x, entry.pos.y - mate->y, entry.pos.z - mate->z);
					const float axisLen = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
					if (axisLen < 1.0f) {
						continue;
					}
					axis = axis * (1.0f / axisLen);
					bestDist = dist2;
					scan.handPoint = entry.pos + axis * kForearmToHandOffset;
					scan.haveHandPoint = true;
					scan.handSource = "forearmBone";
				}
			}
		}

		// [remake] The fallback runs here, not in the caller, so face and anchor can never be left at
			// the world origin when a model has no eye shapes at all.
			if (!scan.haveFace) {
				if (scan.haveHeadShape) {
					scan.face = scan.headShape.pos;
					scan.faceRadius = scan.headShape.radius;
				} else if (!scan.headNodes.empty()) {
					scan.face = scan.headNodes.front().pos;
					scan.faceRadius = scan.headNodes.front().radius;
				} else {
					scan.face = a_root3D->worldBound.center;
					scan.faceRadius = a_root3D->worldBound.radius;
					scan.face.z += scan.faceRadius * 0.5f;
				}
				scan.face.z += 8.0f;
				scan.haveFace = true;
				scan.faceFallback = true;
			}

			return scan;
		}
	}
}

namespace McpNpc
{
	namespace
	{
		// -----------------------------------------------------------------------
		// Meshes our renderer holds for this actor: the facegen head bound is the only aim source
		// guaranteed to sit on the visible face, and the skinned hand mesh is what rays really hit.
		// -----------------------------------------------------------------------

		SceneMeshScan ScanActorSceneMeshes(RE::TESObjectREFR* a_ref, float a_faceZ, bool a_verbose,
			std::vector<std::string>& a_lines)
		{
			SceneMeshScan scan;
			if (!a_ref) {
				return scan;
			}
			auto* scene = Scene::GetSingleton();
			auto* graph = scene ? scene->GetSceneGraph() : nullptr;
			if (!graph) {
				return scan;
			}
			for (const auto& [owner, cluster] : graph->GetOwnerClusters()) {
				if (owner != a_ref || !cluster) {
					continue;
				}
				for (auto* mesh : cluster->GetMembers()) {
					if (!mesh) {
						continue;
					}
					uint16_t materialType = 0xFFFF;
					uint16_t materialFeature = 0xFFFF;
					std::string texName = "<none>";
					if (auto& material = mesh->GetMaterial()) {
						if (const auto* data = material->GetData()) {
							materialType = data->Type;
							materialFeature = data->Feature;
						}
						if (auto* lighting = dynamic_cast<LightingMaterial*>(material.get())) {
							if (lighting->m_DiffuseTexture.sourceTexture) {
								if (auto* source = netimmerse_cast<RE::NiSourceTexture*>(lighting->m_DiffuseTexture.sourceTexture)) {
									texName = SafeCString(source->name.c_str());
								}
							}
						}
					}
					{
						const std::string lowerName = ToLowerCopy(mesh->GetName().c_str());
						const bool handLike = materialFeature == 5 || lowerName.find("hand") != std::string::npos;
						if (handLike) {
							const auto& bound = mesh->GetWorldBound();
							if (bound.radius > kMinRadiusForShape && bound.center.z < a_faceZ + 40.0f) {
								scan.handMeshCenter = RE::NiPoint3(bound.center.x, bound.center.y, bound.center.z);
								scan.handMeshRadius = bound.radius;
							}
						}
					}
					if (materialFeature == 4) {
						const auto& bound = mesh->GetWorldBound();
						if (bound.radius > 1.0f) {
							scan.faceGenCenter = RE::NiPoint3(bound.center.x, bound.center.y, bound.center.z);
							scan.faceGenRadius = bound.radius;
							++scan.faceGenMeshes;
						}
					}
					if (a_verbose) {
						a_lines.push_back(std::format("sceneMesh name={} meshType={} matType={} feature={} diffuse={}",
							mesh->GetName().c_str(), static_cast<int>(mesh->GetType()), materialType, materialFeature, texName));
					}
					++scan.meshCount;
				}
			}
			a_lines.push_back(std::format("sceneMeshCount={}", scan.meshCount));
			return scan;
		}

		// -----------------------------------------------------------------------
		// Intent presets: one name selects the standing side, distance, aim height and aim source, so
		// the caller states the shot instead of hand tuning numbers.
		// -----------------------------------------------------------------------

		FacePreset ResolveFacePreset(std::string& a_mode)
		{
			FacePreset preset;
			if (a_mode == "eyes") {
				preset = { 3.0f, 55.0f, 110.0f, 0.0f, 0.0f, true, false };
			} else if (a_mode == "hair" || a_mode == "head") {
				// Hair and the back of the skull read best from behind and slightly below.
				preset = { 3.5f, 70.0f, 150.0f, 0.35f, 5.0f, false, true };
			} else if (a_mode == "body" || a_mode == "outfit" || a_mode == "armor") {
				preset = { 6.0f, 120.0f, 230.0f, -0.45f, 0.0f, false, false };
			} else if (a_mode == "portrait") {
				preset = { 3.5f, 65.0f, 120.0f, 0.0f, -2.0f, true, false };
			} else if (a_mode == "back") {
				preset = { 4.0f, 70.0f, 160.0f, 0.1f, 0.0f, false, true };
			} else if (a_mode == "hand" || a_mode == "palm" || a_mode == "fist") {
				// [remake] Fist/palm close-up: the aim point is the hand, so the distance scales with the
				// hand and not with the head.
				a_mode = "hand";
				preset = { 12.0f, 70.0f, 130.0f, 0.0f, 0.0f, false, false };
			} else if (a_mode == "water" || a_mode == "river") {
				// [remake] Water shot: the body is teleported the ordinary way and only the view is tilted
				// down to the water surface, so the camera never has to be lowered into the river.
				a_mode = "water";
				preset = { 3.0f, 90.0f, 160.0f, 0.0f, -4.0f, true, false };
			} else {
				a_mode = "face";
				preset = { 4.0f, 70.0f, 170.0f, 0.0f, 0.0f, true, false };
			}
			return preset;
		}

		// -----------------------------------------------------------------------
		// Free-space tests around a candidate standing spot.
		// -----------------------------------------------------------------------

		// Distance from the stand point to the nearest solid geometry, capped at a_radius. A railing has
		// a hand rail at one height and legs at another, so the rays are cast over a grid of heights and
		// bearings instead of a few horizontal lines that slip through the gaps.
		float NearestObstacle(const RE::NiPoint3& a_stand, float a_radius)
		{
			float best = a_radius;
			for (int hi = 1; hi <= kClearanceHeights; ++hi) {
				const float h = static_cast<float>(hi) * kClearanceHeightStep;
				const RE::NiPoint3 pivot(a_stand.x, a_stand.y, a_stand.z + h);
				for (int step = 0; step < kClearanceBearings; ++step) {
					const float a = static_cast<float>(step) * (2.0f * kPi / static_cast<float>(kClearanceBearings));
					const RE::NiPoint3 dir(std::sin(a) * a_radius, std::cos(a) * a_radius, 0.0f);
					best = std::min(best, a_radius * SegmentHitFraction(pivot, pivot + dir));
					if (best <= 1.0f) {
						return best;
					}
				}
			}
			return best;
		}

		// The body column must be free from the feet up, not only the air above the head.
		bool StandingRoom(const RE::NiPoint3& a_stand)
		{
			const RE::NiPoint3 feet(a_stand.x, a_stand.y, a_stand.z + kStandColumnFootZ);
			const RE::NiPoint3 head(a_stand.x, a_stand.y, a_stand.z + kStandColumnHeadZ);
			return SegmentClear(feet, head);
		}

		// True when the candidate can see the aim point. The ray stops short of the head: the skull is a
		// collider, so a ray that ends inside it reports a hit and used to reject every candidate.
		bool FacingFree(const RE::NiPoint3& a_stand, const RE::NiPoint3& a_aim, float a_headR)
		{
			const RE::NiPoint3 probe = a_stand + RE::NiPoint3(0.0f, 0.0f, 40.0f);
			const RE::NiPoint3 delta = a_aim - probe;
			const float len = std::sqrt(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
			if (len < 1.0f) {
				return true;
			}
			const float reach = std::max(len - (a_headR + 12.0f), len * 0.5f);
			return SegmentClear(probe, probe + delta * (reach / len), 0.98f);
		}

		// -----------------------------------------------------------------------
		// The standing spot: in front of the face first, then a full sweep around the actor.
		// -----------------------------------------------------------------------

		StandSearchResult FindFreeStandSpot(const StandQuery& a_query, std::vector<std::string>& a_lines)
		{
			StandSearchResult result;
			if (!a_query.havePlayer) {
				return result;
			}

			auto* player = RE::PlayerCharacter::GetSingleton();
			const RE::NiPoint3 playerPos = player ? player->GetPosition() : RE::NiPoint3();
			const float bearing = std::atan2(playerPos.x - a_query.searchCenter.x, playerPos.y - a_query.searchCenter.y);

			auto snapToGround = [&](RE::NiPoint3& a_point) {
				float landZ = 0.0f;
				if (auto* tes = RE::TES::GetSingleton(); tes && tes->GetLandHeight(a_point, landZ)) {
					if (std::fabs(landZ - a_query.actorFloorZ) < kLandSnapMaxDelta) {
						a_point.z = landZ;
					}
				}
			};

			// Front first: standing in front of the face is the natural shot and needs no rotation.
			{
				RE::NiPoint3 frontSpot = a_query.searchCenter + a_query.npcLook * (a_query.behind ? -a_query.dist : a_query.dist);
				frontSpot.z = a_query.actorFloorZ;
				snapToGround(frontSpot);
				const bool roomFree = !IsUnderground(frontSpot) && StandingRoom(frontSpot) && FacingFree(frontSpot, a_query.aim, a_query.headR);
				if (roomFree) {
					const float frontMargin = NearestObstacle(frontSpot, a_query.clearance);
					if (frontMargin >= a_query.clearance - 0.5f) {
						result.stand = frontSpot;
						result.margin = frontMargin;
						result.offsetDeg = 0.0f;
						result.haveStand = true;
						result.usedFrontSpot = true;
						// [remake] The front spot returns immediately: the sweep below used to run anyway
						// and logged a second, contradictory standSpot=free line.
						a_lines.push_back(std::format("standSpot=frontFacing margin={:.1f} npcLook={:.2f},{:.2f}",
							frontMargin, a_query.npcLook.x, a_query.npcLook.y));
						return result;
					}
					a_lines.push_back(std::format("standSpot=frontBlocked margin={:.1f} clearance={:.1f}",
						frontMargin, a_query.clearance));
				} else {
					a_lines.push_back("standSpot=frontOccluded");
				}
			}

			// Clearance ladder: in a tight corner nothing keeps the full clearance, so retry with
			// 80/60/40 % of the request and keep the roomiest candidate seen instead of inventing a spot.
			RE::NiPoint3 rescueStand{};
			float rescueMargin = -1.0f;
			float bestPenalty = 1e9f;
			int rejRoom = 0;
			int rejLos = 0;
			int rejClear = 0;
			float bestRejectedMargin = 0.0f;

			for (const float tryClear : { a_query.clearance, a_query.clearance * 0.8f,
					 a_query.clearance * 0.6f, a_query.clearance * 0.4f }) {
				if (result.haveStand) {
					break;
				}
				bestPenalty = 1e9f;
				for (int ring = 0; ring < 5; ++ring) {
					const float ringDist = std::max(40.0f, a_query.dist + static_cast<float>(ring - 1) * 30.0f);
					for (int k = 0; k < kSweepBearings; ++k) {
						// Symmetric order around the player's bearing: 0, -15, +15, -30, +30, ... +180.
						const int pair = (k + 1) / 2;
						const float stepDeg = static_cast<float>(pair) * kSweepStepDeg;
						const float offDeg = ((k % 2) == 1) ? -stepDeg : stepDeg;
						const float a = bearing + offDeg * kPi / 180.0f;
						RE::NiPoint3 cand(a_query.searchCenter.x + std::sin(a) * ringDist,
							a_query.searchCenter.y + std::cos(a) * ringDist,
							a_query.actorFloorZ);
						snapToGround(cand);
						if (IsUnderground(cand)) {
							++rejRoom;
							continue;
						}
						if (!StandingRoom(cand)) {
							++rejRoom;
							continue;
						}
						if (!FacingFree(cand, a_query.aim, a_query.headR)) {
							++rejLos;
							continue;
						}
						const float margin = NearestObstacle(cand, tryClear);
						if (margin > rescueMargin) {
							rescueMargin = margin;
							rescueStand = cand;
						}
						if (margin < tryClear - 0.5f) {
							++rejClear;
							bestRejectedMargin = std::max(bestRejectedMargin, margin);
							continue;
						}
						const float penalty = std::fabs(offDeg) + std::fabs(ringDist - a_query.dist) * 0.5f;
						if (penalty < bestPenalty) {
							bestPenalty = penalty;
							result.margin = margin;
							result.stand = cand;
							result.offsetDeg = offDeg;
							result.haveStand = true;
						}
					}
				}
			}

			// A rescue spot that is barely clear is worse than not moving: teleporting behind a tanning
			// rack breaks the framing instead of helping it.
			if (!result.haveStand && rescueMargin >= a_query.clearance * 0.6f) {
				result.stand = rescueStand;
				result.margin = rescueMargin;
				result.offsetDeg = 999.0f;  // marks the rescue spot in the report
				result.haveStand = true;
			}
			if (result.haveStand) {
				a_lines.push_back(std::format("standSpot=free offsetDeg={:.1f} penalty={:.1f} clearance={:.1f} margin={:.1f}",
					result.offsetDeg, bestPenalty, a_query.clearance, result.margin));
			}
			a_lines.push_back(std::format("sweep rejRoom={} rejLos={} rejClear={} bestRejectedMargin={:.1f}",
				rejRoom, rejLos, rejClear, bestRejectedMargin));
			return result;
		}
	}
}

namespace McpNpc
{
	namespace
	{
		// -----------------------------------------------------------------------
		// Turn the rendered model towards the player.
		//
		// A frozen (tai) or seated actor ignores the data angle for its visuals, and the node yaw
		// convention cannot be trusted either, so the model is turned by the angular error measured on
		// the live world bounds (eye cloud vs skull) and re-measured until the face points at the
		// player. The unfreeze -> rotate -> freeze burst happens inside a single command, so no game
		// tick can slip in between and nothing moves.
		// -----------------------------------------------------------------------

		RotationResult RotateActorToCamera(RE::TESObjectREFR* a_ref, RE::Actor* a_actor,
			const RE::NiPoint3& a_camFrom, const FacePreset& a_preset, const std::string& a_mode,
			bool a_applied, bool a_usedFrontSpot, bool a_forceRotate,
			RE::NiPoint3& a_npcLook, RE::NiPoint3& a_anchor, RE::NiPoint3& a_face,
			std::string& a_aimSource)
		{
			RotationResult out;
			auto* player = RE::PlayerCharacter::GetSingleton();
			const bool handShot = (a_mode == "hand");
			// [remake] A hand shot only turns the actor when the body had to be moved to a side spot;
			// an aim-only hand probe leaves the actor untouched. Turning the model moves the arm, and a
			// pre-turn hand point then aims at whatever ended up in front of the camera.
			const bool allowed = !a_preset.behind && player && (!handShot || (a_applied && !a_usedFrontSpot));
			if (!allowed) {
				return out;
			}

			const RE::NiPoint3 actorPos = a_ref->GetPosition();
			RE::NiPoint3 toPlayer(a_camFrom.x - actorPos.x, a_camFrom.y - actorPos.y, 0.0f);
			const float len = std::sqrt(toPlayer.x * toPlayer.x + toPlayer.y * toPlayer.y);
			if (len <= 1.0f) {
				return out;
			}
			toPlayer.x /= len;
			toPlayer.y /= len;

			auto dotWith = [](const RE::NiPoint3& a_a, const RE::NiPoint3& a_b) {
				return a_a.x * a_b.x + a_a.y * a_b.y;
			};

			const float lookDot = dotWith(a_npcLook, toPlayer);
			out.lookDot = lookDot;
			const float threshold = a_forceRotate ? kForceRotateLookDot : kMinFrontLookDot;
			if (lookDot >= threshold) {
				return out;
			}

			auto rotateNodeBy = [&](float a_rad) {
				if (auto* node3D = a_ref->Get3D()) {
					RE::NiMatrix3 yaw;
					yaw.SetEulerAnglesXYZ(0.0f, 0.0f, a_rad);
					node3D->local.rotate = node3D->local.rotate * yaw;
					RE::NiUpdateData updateData{};
					updateData.flags = RE::NiUpdateData::Flag::kDirty;
					node3D->Update(updateData);
					out.nodeRotated = true;
					out.appliedYaw += a_rad;
				}
			};

			// The AI must be live for the model to re-pose; the global switch is the only one that works.
			if (IsAiFrozen()) {
				RE::Console::ExecuteCommand("tai");
				out.burstToggled = true;
			}
			if (a_actor) {
				RE::NiPoint3 angle = a_actor->GetAngle();
				angle.z = std::atan2(toPlayer.x, toPlayer.y);
				a_actor->SetAngle(angle);
			}

			float sign = 1.0f;
			float prevErr = 10.0f;
			for (int it = 0; it < 6; ++it) {
				const ActorScan probe = ScanActorSkeleton(a_ref->Get3D(), a_camFrom);
				if (!probe.haveFront) {
					break;
				}
				const float verifyDot = dotWith(probe.frontDir, toPlayer);
				out.verifyDot = verifyDot;
				const float cross = probe.frontDir.x * toPlayer.y - probe.frontDir.y * toPlayer.x;
				const float err = std::atan2(cross, verifyDot);
				if (std::fabs(err) < 0.03f) {
					break;
				}
				if (it > 0 && std::fabs(err) > prevErr) {
					sign = -sign;  // the first guess turned the wrong way round
				}
				rotateNodeBy(sign * err);
				prevErr = std::fabs(err);
				++out.iterations;
			}

			// Re-read the geometry after the loop: the aim must come from where the face really is now.
			const ActorScan finalScan = ScanActorSkeleton(a_ref->Get3D(), a_camFrom);
			if (finalScan.haveFront) {
				out.verifyDot = dotWith(finalScan.frontDir, toPlayer);
				a_anchor = finalScan.haveEyeBound ? finalScan.eyeBoundCenter : finalScan.face;
				if (a_preset.aimFaceGen) {
					a_face = a_anchor;  // literally the centre of the face
				} else if (handShot && finalScan.haveHandPoint) {
					a_face = finalScan.handPoint;  // the fist/palm after the turn
				}
				a_npcLook = finalScan.frontDir;
				if (a_actor) {
					RE::NiPoint3 angle = a_actor->GetAngle();
					angle.z = std::atan2(finalScan.frontDir.x, finalScan.frontDir.y);
					a_actor->SetAngle(angle);
				}
				out.rescanned = true;
			} else {
				a_npcLook = RE::NiPoint3(std::sin(std::atan2(toPlayer.x, toPlayer.y)),
					std::cos(std::atan2(toPlayer.x, toPlayer.y)), 0.0f);
			}

			if (out.burstToggled) {
				RE::Console::ExecuteCommand("tai");
			}
			if (a_preset.aimFaceGen) {
				a_aimSource = "betweenEyes";
			} else if (handShot) {
				a_aimSource = "hand";
			}
			out.lookDot = 1.0f;
			out.rotated = true;
			return out;
		}

		// -----------------------------------------------------------------------
		// Camera work: frame the face, then tilt the centre onto the real target, and report.
		// -----------------------------------------------------------------------

		void AimAndReportShot(RE::TESObjectREFR* a_ref, RE::PlayerCharacter* a_player,
			const std::string& a_mode, const FacePreset& a_preset, const SceneMeshScan& a_meshes,
			bool a_haveHandPoint, const RE::NiPoint3& a_handPoint,
			RE::NiPoint3 a_face, float a_headR, const RE::NiPoint3& a_anchor,
			RE::NiPoint3& a_npcLook, std::string& a_aimSource,
			RE::NiPoint3 a_camFrom, float a_eyeOffset, bool a_applied,
			std::vector<std::string>& a_lines)
		{
			RE::NiPoint3 aim = a_face;
			if (a_preset.aimUpFrac != 0.0f || a_preset.behind) {
				aim.z = a_face.z + a_preset.aimUpFrac * a_headR * 2.0f;
			}
			if (a_mode != "hand" && a_aimSource == "faceGenMesh" && a_meshes.faceGenMeshes > 0 &&
				std::fabs(a_meshes.faceGenCenter.z - a_face.z) < 40.0f) {
				aim = a_meshes.faceGenCenter;
			}

			// [remake] Two-stage aim, the way the shot is taken by hand: frame the face first (that is
			// what makes the framing repeatable) and only then tilt the centre to the real target.
			const RE::NiPoint3 faceAim = a_anchor;
			float faceYawDeg = 0.0f;
			float facePitchDeg = 0.0f;
			AimAngles(a_camFrom, faceAim, faceYawDeg, facePitchDeg);
			for (const auto& cameraLine : LookAt(faceYawDeg, facePitchDeg)) {
				a_lines.push_back(std::format("cameraStage1Face[{}]", cameraLine));
			}

			// [remake] Water target: probe the cell water surface along eight bearings and three reaches,
			// keep the closest-to-framing hit that lies below the camera. Nothing is invented: the height
			// comes from the cell's own water plane.
			if (a_mode == "water") {
				float bestScore = -1.0f;
				RE::NiPoint3 bestTarget{};
				if (auto* cell = a_ref ? a_ref->GetParentCell() : nullptr) {
					for (int k = 0; k < 8; ++k) {
						const float a = faceYawDeg * kPi / 180.0f + static_cast<float>(k) * kPi / 4.0f;
						const float dx = std::sin(a);
						const float dy = std::cos(a);
						for (const float reach : { 250.0f, 500.0f, 800.0f }) {
							const RE::NiPoint3 probe(a_camFrom.x + dx * reach, a_camFrom.y + dy * reach, a_camFrom.z);
							float waterZ = 0.0f;
							if (!cell->GetWaterHeight(probe, waterZ) || waterZ >= a_camFrom.z - 8.0f) {
								continue;
							}
							const float score = 1.0f - static_cast<float>(k) * 0.1f - reach / 4000.0f;
							if (score > bestScore) {
								bestScore = score;
								bestTarget = RE::NiPoint3(probe.x, probe.y, waterZ);
							}
						}
					}
				}
				if (bestScore >= 0.0f) {
					aim = bestTarget;
					a_aimSource = "waterSurface";
				} else {
					a_aimSource = "waterSurfaceMissing";
				}
				a_lines.push_back(std::format("waterProbe score={:.2f} target={:.1f},{:.1f},{:.1f}",
					bestScore, aim.x, aim.y, aim.z));
			}

			// [remake] Final target assertion: everything above is allowed to rewrite the aim, and for the
			// hand preset that put the centre on the belly at the hand's height. The requested target wins.
			if (a_mode == "hand") {
				aim = a_haveHandPoint ? a_handPoint : a_face;
				a_aimSource = a_haveHandPoint ? "handBone" : "handBound";
			}
			a_lines.push_back(std::format("targetAssert aim={:.1f},{:.1f},{:.1f} source={}",
				aim.x, aim.y, aim.z, a_aimSource));

			// Aim from the body the engine really has: the teleport plus the character controller can
			// settle the player tens of units away from the requested spot.
			if (a_player) {
				const RE::NiPoint3 live = a_player->GetPosition();
				a_camFrom = RE::NiPoint3(live.x, live.y, live.z + a_eyeOffset);
				a_lines.push_back(std::format("camFrom={:.1f},{:.1f},{:.1f} eyeOffset={:.1f}",
					a_camFrom.x, a_camFrom.y, a_camFrom.z, a_eyeOffset));
			}

			float yawDeg = 0.0f;
			float pitchDeg = 0.0f;
			AimAngles(a_camFrom, aim, yawDeg, pitchDeg);
			pitchDeg += a_preset.pitchBias;
			a_lines.push_back(std::format("faceAim yawDeg={:.2f} pitchDeg={:.2f}", faceYawDeg, facePitchDeg));
			a_lines.push_back(std::format("aim={:.1f},{:.1f},{:.1f} yawDeg={:.2f} pitchDeg={:.2f}",
				aim.x, aim.y, aim.z, yawDeg, pitchDeg));

			// [remake] Drive the camera here instead of only reporting the angles: a computed aim that is
			// never applied leaves the crosshair wherever the player happened to look.
			const bool targetDiffers = std::fabs(WrapDeg180(yawDeg - faceYawDeg)) > 0.01f ||
				std::fabs(pitchDeg - facePitchDeg) > 0.01f;
			if (targetDiffers) {
				for (const auto& cameraLine : LookAt(yawDeg, pitchDeg)) {
					a_lines.push_back(std::format("cameraStage2Target[{}]", cameraLine));
				}
			} else {
				a_lines.push_back("cameraStage2Target=skipped (centre already on the face)");
			}

			// frontness = +1 means the camera sits in front of the face (eyes visible), -1 = behind the head.
			{
				const RE::NiPoint3 toCam = a_camFrom - a_face;
				const float camLen = std::sqrt(toCam.x * toCam.x + toCam.y * toCam.y);
				const float frontness = camLen > 1.0f ? (toCam.x * a_npcLook.x + toCam.y * a_npcLook.y) / camLen : 0.0f;
				a_lines.push_back(std::format("frontness={:.3f} side={}", frontness,
					frontness > 0.35f ? "front" : (frontness < -0.35f ? "back" : "side")));
			}
			a_lines.push_back(std::format("visible={}",
				(!IsUnderground(a_face) && HasLineOfSightFromCamera(a_camFrom, aim)) ? 1 : 0));
			a_lines.push_back(std::format("applied={}", a_applied ? 1 : 0));
			// [remake] Re-aim on the next frame, from the camera that has actually snapped.
			if (a_applied) {
				QueueDeferredAim(aim);
			}
		}
	}
}

namespace McpNpc
{
	namespace
	{
		// -----------------------------------------------------------------------
		// npc_freeze - mass freeze for appearance work.
		//
		// Only the global "tai" switch actually stops actors: per-actor "disableai" and stopping a
		// single actor's animation both leave the actor walking, so the command drives "tai" once per
		// state change and nothing else. The actor count is reported for context only.
		// Usage: npc_freeze <0|1> [force] - "force" resends the toggle even when the bridge believes
		// the state already matches (needed after a manual "tai" typed in the console).
		// -----------------------------------------------------------------------

		CmdOutput CmdNpcFreeze(const std::vector<std::string>& a_args)
		{
			CmdOutput out;
			out.ok = true;
			const bool want = a_args.empty() ? true : std::atoi(a_args.front().c_str()) != 0;
			const bool force = a_args.size() > 1 && a_args[1] == "1";

			bool taiSent = false;
			if (want != IsAiFrozen() || force) {
				RE::Console::ExecuteCommand("tai");
				SetAiFrozen(want);
				taiSent = true;
			}

			std::size_t actors = 0;
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* tes = RE::TES::GetSingleton();
			if (player && tes && player->GetParentCell()) {
				tes->ForEachReferenceInRange(player, 4000.0f, [&](RE::TESObjectREFR* a_ref) {
					if (!a_ref || a_ref == player) {
						return RE::BSContainer::ForEachResult::kContinue;
					}
					auto* actor = a_ref->As<RE::Actor>();
					if (actor && !actor->IsDead()) {
						++actors;
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
			}

			out.lines = {
				std::format("frozen={}", want ? 1 : 0),
				std::format("taiSent={}", taiSent ? 1 : 0),
				std::format("actorsInRange={}", actors),
				std::string("method=global tai (only switch that stops actors)"),
			};
			return out;
		}

		// -----------------------------------------------------------------------
		// npc_list - candidate list for appearance shots.
		//
		// Choosing an idle actor is always better than pulling a working one out of its animation, so
		// the caller can see who is free before it disturbs anyone.
		// Usage: npc_list [radiusUnits]
		// -----------------------------------------------------------------------

		CmdOutput CmdNpcList(const std::vector<std::string>& a_args)
		{
			CmdOutput out;
			const float radius = a_args.empty() ? 1500.0f : static_cast<float>(std::atof(a_args.front().c_str()));
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* tes = RE::TES::GetSingleton();
			if (!player || !tes) {
				out.lines = { std::string("reason=no player or TES") };
				return out;
			}

			struct Entry
			{
				float       dist{ 0.0f };
				std::string line;
				bool        busy{ false };
			};

			std::vector<Entry> entries;
			if (player->GetParentCell()) {
				tes->ForEachReferenceInRange(player, radius, [&](RE::TESObjectREFR* a_ref) {
					if (!a_ref || a_ref == player) {
						return RE::BSContainer::ForEachResult::kContinue;
					}
					auto* actor = a_ref->As<RE::Actor>();
					if (!actor || actor->IsDead() || !actor->Get3D()) {
						return RE::BSContainer::ForEachResult::kContinue;
					}
					const FurnitureState furniture = QueryActorFurniture(actor);
					const RE::NiPoint3 delta = actor->GetPosition() - player->GetPosition();
					const float dist = std::sqrt(delta.x * delta.x + delta.y * delta.y);
					entries.push_back({ dist,
						std::format("actor=0x{:08X} name={} busy={} sitting={} furniture={} dist={:.1f}",
							actor->GetFormID(), SafeCString(actor->GetDisplayFullName()), furniture.busy ? 1 : 0,
							furniture.sitting ? 1 : 0, furniture.idText, dist),
						furniture.busy });
					return RE::BSContainer::ForEachResult::kContinue;
				});
			}

			std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.dist < b.dist; });
			int busyCount = 0;
			for (const auto& entry : entries) {
				out.lines.push_back(entry.line);
				if (entry.busy) {
					++busyCount;
				}
			}
			const int total = static_cast<int>(entries.size());
			out.lines.insert(out.lines.begin(), {
				std::format("count={}", total),
				std::format("busy={}", busyCount),
				std::format("free={}", total - busyCount),
				std::format("radius={:.0f}", radius),
			});
			out.ok = true;
			return out;
		}
	}
}

namespace McpNpc
{
	namespace
	{
		// Resolves the actor a command refers to. Reports the reason through a_out when it fails.
		RE::Actor* LookupActor(const std::vector<std::string>& a_args, CmdOutput& a_out)
		{
			if (a_args.empty()) {
				a_out.lines = { std::string("reason=usage: <hexFormID> argument is required") };
				return nullptr;
			}
			const auto id = static_cast<RE::FormID>(std::strtoul(a_args.front().c_str(), nullptr, 16));
			auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
			auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
			if (!actor) {
				a_out.lines = { std::format("reason=actor 0x{:08X} not found", id) };
			}
			return actor;
		}

		// -----------------------------------------------------------------------
		// npc_state - pose / furniture state of one actor.
		//
		// Appearance work needs the actor to STAND: a woodcutter, a tanner or a smith stays seated in
		// its furniture and the face is then framed from a kneeling pose. This command is the poller
		// side of that workflow, so it reports the same FurnitureState the shot itself uses.
		// Usage: npc_state <hexFormID>
		// -----------------------------------------------------------------------

		CmdOutput CmdNpcState(const std::vector<std::string>& a_args)
		{
			CmdOutput out;
			RE::Actor* actor = LookupActor(a_args, out);
			if (!actor) {
				return out;
			}
			const FurnitureState furniture = QueryActorFurniture(actor);
			const RE::NiPoint3 pos = actor->GetPosition();
			out.ok = true;
			out.lines = {
				std::format("sitting={}", furniture.sitting ? 1 : 0),
				std::format("furniture={}", furniture.idText),
				std::format("furnitureEditorID={}", furniture.editorId),
				std::format("furnitureDist={:.1f}", furniture.dist),
				std::format("busy={}", furniture.busy ? 1 : 0),
				std::format("pos={:.1f},{:.1f},{:.1f}", pos.x, pos.y, pos.z),
				std::format("angleZ={:.2f}", actor->GetAngleZ() * 180.0f / kPi),
				std::format("dead={}", actor->IsDead() ? 1 : 0),
				std::format("frozenFlag={}", IsAiFrozen() ? 1 : 0),
			};
			return out;
		}

		// -----------------------------------------------------------------------
		// npc_stand - asks a busy actor to leave its furniture and drop the work idle.
		//
		// Must be sent while the game is unfrozen (tai off), otherwise the pose never changes.
		// ClearFurniture is the AI-side "get up" signal; the package is re-evaluated so the actor does
		// not walk straight back into the same idle, and IdleForceDefaultState breaks idles that are
		// not furniture based (sharpening, hammering). The optional relocation step breaks the loop
		// where the AI re-claims the very same marker inside one frame.
		// Usage: npc_stand <hexFormID> [playIdle=1] [relocateUnits]
		// -----------------------------------------------------------------------

		CmdOutput CmdNpcStand(const std::vector<std::string>& a_args)
		{
			CmdOutput out;
			RE::Actor* actor = LookupActor(a_args, out);
			if (!actor) {
				return out;
			}
			const bool playIdle = a_args.size() < 2 || std::atoi(a_args[1].c_str()) != 0;
			const float relocate = a_args.size() > 2 ? static_cast<float>(std::atof(a_args[2].c_str())) : 0.0f;

			const FurnitureState before = QueryActorFurniture(actor);
			const RE::NiPoint3 posBefore = actor->GetPosition();

			bool cleared = false;
			bool idlePlayed = false;
			bool haveProcess = false;
			std::string idleName;
			auto& runtimeData = actor->GetActorRuntimeData();
			if (auto* process = runtimeData.currentProcess) {
				haveProcess = true;
				if (before.haveFurniture) {
					process->ClearFurniture(actor);
					cleared = true;
				}
				if (playIdle) {
					if (auto* idle = RE::TESForm::LookupByEditorID<RE::TESIdleForm>("IdleForceDefaultState")) {
						idleName = SafeCString(idle->GetFormEditorID());
						process->PlayIdle(actor, idle, nullptr);
						idlePlayed = true;
					}
				}
			}
			actor->EvaluatePackage(true, true);

			bool moved = false;
			RE::NiPoint3 posAfter = actor->GetPosition();
			if (relocate > 0.0f) {
				RE::NiPoint3 dir(0.0f, 1.0f, 0.0f);
				if (before.havePos) {
					dir = posBefore - before.pos;
				}
				const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y);
				if (len > 1.0f) {
					dir.x /= len;
					dir.y /= len;
				} else {
					dir = RE::NiPoint3(0.0f, 1.0f, 0.0f);
				}
				const RE::NiPoint3 target(posBefore.x + dir.x * relocate, posBefore.y + dir.y * relocate, posBefore.z);
				actor->SetPosition(target, true);
				posAfter = actor->GetPosition();
				moved = true;
			}

			const FurnitureState after = QueryActorFurniture(actor);
			out.ok = true;
			out.lines = {
				std::format("sittingBefore={}", before.sitting ? 1 : 0),
				std::format("furnitureBefore={}", before.idText),
				std::format("cleared={}", cleared ? 1 : 0),
				std::format("idlePlayed={}", idlePlayed ? 1 : 0),
				std::format("idle={}", idleName),
				std::format("haveProcess={}", haveProcess ? 1 : 0),
				std::format("sittingAfter={}", after.sitting ? 1 : 0),
				std::format("furnitureAfter={}", after.idText),
				std::format("busyAfter={}", after.busy ? 1 : 0),
				std::format("moved={}", moved ? 1 : 0),
				std::format("posBefore={:.1f},{:.1f},{:.1f}", posBefore.x, posBefore.y, posBefore.z),
				std::format("posAfter={:.1f},{:.1f},{:.1f}", posAfter.x, posAfter.y, posAfter.z),
				std::format("frozenFlag={}", IsAiFrozen() ? 1 : 0),
			};
			return out;
		}
	}
}

namespace McpNpc
{
	namespace
	{
		// -----------------------------------------------------------------------
		// npc_place - puts an actor back where it was before a release step displaced it.
		// Usage: npc_place <hexFormID> <x> <y> <z>
		// -----------------------------------------------------------------------

		CmdOutput CmdNpcPlace(const std::vector<std::string>& a_args)
		{
			CmdOutput out;
			if (a_args.size() < 4) {
				out.lines = { std::string("reason=usage: npc_place <hexFormID> <x> <y> <z>") };
				return out;
			}
			RE::Actor* actor = LookupActor(a_args, out);
			if (!actor) {
				return out;
			}
			const RE::NiPoint3 target(static_cast<float>(std::atof(a_args[1].c_str())),
				static_cast<float>(std::atof(a_args[2].c_str())),
				static_cast<float>(std::atof(a_args[3].c_str())));
			const RE::NiPoint3 before = actor->GetPosition();
			actor->SetPosition(target, true);
			const RE::NiPoint3 after = actor->GetPosition();
			const float dx = after.x - target.x;
			const float dy = after.y - target.y;
			const float dz = after.z - target.z;
			out.ok = true;
			out.lines = {
				std::format("from={:.1f},{:.1f},{:.1f}", before.x, before.y, before.z),
				std::format("to={:.1f},{:.1f},{:.1f}", after.x, after.y, after.z),
				std::format("delta={:.1f}", std::sqrt(dx * dx + dy * dy + dz * dz)),
			};
			return out;
		}

		// -----------------------------------------------------------------------
		// npc_nodes - dumps the 3D node tree of a reference.
		//
		// Appearance work needs the real bone that drives a body part (hands, head), and Skyrim bone
		// naming cannot be guessed.
		// Usage: npc_nodes <hexFormID> [nameFilter] [maxLines]
		// -----------------------------------------------------------------------

		CmdOutput CmdNpcNodes(const std::vector<std::string>& a_args)
		{
			CmdOutput out;
			if (a_args.empty()) {
				out.lines = { std::string("reason=usage: npc_nodes <hexFormID> [nameFilter] [maxLines]") };
				return out;
			}
			const auto id = static_cast<RE::FormID>(std::strtoul(a_args.front().c_str(), nullptr, 16));
			auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
			if (!ref || !ref->Get3D()) {
				out.lines = { std::format("reason=ref 0x{:08X} has no 3D", id) };
				return out;
			}
			const std::string filter = a_args.size() > 1 ? ToLowerCopy(a_args[1]) : std::string();
			const std::size_t maxLines = a_args.size() > 2 ? static_cast<std::size_t>(std::atoi(a_args[2].c_str())) : 120;

			std::vector<std::string> lines;
			std::vector<std::pair<RE::NiAVObject*, int>> stack{ { ref->Get3D(), 0 } };
			std::size_t visited = 0;
			std::size_t matched = 0;
			while (!stack.empty() && visited < kMaxWalkNodes && matched < maxLines) {
				auto [object, depth] = stack.back();
				stack.pop_back();
				++visited;
				if (!object) {
					continue;
				}
				const std::string name = SafeCString(object->name.c_str());
				const std::string lower = ToLowerCopy(name);
				if (filter.empty() || lower.find(filter) != std::string::npos) {
					const auto& bound = object->worldBound;
					lines.push_back(std::format("node d={} name={} pos={:.1f},{:.1f},{:.1f} bound={:.1f},{:.1f},{:.1f} r={:.1f}",
						depth, name, object->world.translate.x, object->world.translate.y, object->world.translate.z,
						bound.center.x, bound.center.y, bound.center.z, bound.radius));
					++matched;
				}
				if (depth < kMaxWalkDepth) {
					if (auto* asNode = netimmerse_cast<RE::NiNode*>(object)) {
						for (auto& child : asNode->GetChildren()) {
							if (child) {
								stack.push_back({ child.get(), depth + 1 });
							}
						}
					}
				}
			}
			lines.insert(lines.begin(), std::format("ref=0x{:08X} filter={} visited={} matched={}",
				id, filter.empty() ? "*" : filter, visited, matched));
			out.ok = true;
			out.lines = std::move(lines);
			return out;
		}

		// -----------------------------------------------------------------------
		// Head parts and the face textures the engine really uses for this actor.
		// -----------------------------------------------------------------------

		void AppendHeadPartLines(RE::TESObjectREFR* a_ref, std::vector<std::string>& a_lines)
		{
			auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
			auto* npc = base ? base->As<RE::TESNPC>() : nullptr;
			if (!npc) {
				return;
			}
			auto dumpPart = [&](RE::BGSHeadPart::HeadPartType a_type, const char* a_label) {
				auto* part = npc->GetCurrentHeadPartByType(a_type);
				if (!part) {
					return;
				}
				std::string diffuse;
				std::string normal;
				if (part->textureSet) {
					diffuse = SafeCString(part->textureSet->textures[RE::BSTextureSet::Textures::kDiffuse].textureName.c_str());
					normal = SafeCString(part->textureSet->textures[RE::BSTextureSet::Textures::kNormal].textureName.c_str());
				}
				const char* tri = part->morphs[RE::BGSHeadPart::MorphIndex::kDefaultMorph].GetModel();
				a_lines.push_back(std::format("headPart type={} editorID={} tri={} diffuse={} normal={}",
					a_label, SafeCString(part->formEditorID.c_str()), SafeCString(tri), diffuse, normal));
			};
			dumpPart(RE::BGSHeadPart::HeadPartType::kFace, "Face");
			dumpPart(RE::BGSHeadPart::HeadPartType::kEyes, "Eyes");
			dumpPart(RE::BGSHeadPart::HeadPartType::kHair, "Hair");
			dumpPart(RE::BGSHeadPart::HeadPartType::kFacialHair, "FacialHair");
			dumpPart(RE::BGSHeadPart::HeadPartType::kEyebrows, "Eyebrows");
			a_lines.push_back(std::format("npcSex={} weight={:.2f} height={:.2f}",
				npc->GetSex() == RE::SEX::kFemale ? "female" : "male", npc->weight, npc->height));
		}
	}
}

namespace McpNpc
{
	namespace
	{
		// -----------------------------------------------------------------------
		// npc_face argument handling.
		//
		// The MCP tool sends key=value pairs, but the console-style positional form is still accepted
		// because it is what a human types while tuning: [mode | distUnits] [apply] [rotate].
		// -----------------------------------------------------------------------

		struct FaceArgs
		{
			RE::FormID  id{ 0 };
			std::string mode{ "face" };
			bool        apply{ false };
			bool        rotate{ false };
			bool        verbose{ false };
			float       dist{ -1.0f };
			float       clearance{ kDefaultClearance };
		};

		bool IsModeKeyword(const std::string& a_lower)
		{
			static constexpr std::string_view kKeywords[] = {
				"face", "eyes", "portrait", "hair", "head", "back", "body", "outfit", "armor",
				"hand", "palm", "fist", "water", "river"
			};
			for (const auto keyword : kKeywords) {
				if (a_lower == keyword) {
					return true;
				}
			}
			return false;
		}

		FaceArgs ParseFaceArgs(const std::vector<std::string>& a_args)
		{
			FaceArgs parsed;
			parsed.id = static_cast<RE::FormID>(std::strtoul(a_args.front().c_str(), nullptr, 16));
			for (std::size_t i = 1; i < a_args.size(); ++i) {
				const std::string& arg = a_args[i];
				const auto eq = arg.find('=');
				if (eq != std::string::npos) {
					const std::string key = ToLowerCopy(arg.substr(0, eq));
					const std::string value = arg.substr(eq + 1);
					const float numeric = static_cast<float>(std::atof(value.c_str()));
					if (key == "mode") {
						parsed.mode = ToLowerCopy(value);
					} else if (key == "apply") {
						parsed.apply = std::atoi(value.c_str()) != 0;
					} else if (key == "rotate") {
						parsed.rotate = std::atoi(value.c_str()) != 0;
					} else if (key == "verbose") {
						parsed.verbose = std::atoi(value.c_str()) != 0;
					} else if (key == "dist" || key == "distance") {
						parsed.dist = numeric;
					} else if (key == "clearance") {
						parsed.clearance = std::clamp(numeric, kMinClearance, kMaxClearance);
					}
					continue;
				}
				// Positional form.
				const std::string lower = ToLowerCopy(arg);
				if (i == 1 && IsModeKeyword(lower)) {
					parsed.mode = lower;
				} else if (i == 1) {
					parsed.dist = static_cast<float>(std::atof(arg.c_str()));
				} else if (i == 2) {
					parsed.apply = std::atoi(arg.c_str()) != 0;
				} else if (i == 3) {
					parsed.rotate = std::atoi(arg.c_str()) != 0;
				}
			}
			return parsed;
		}

		// -----------------------------------------------------------------------
		// npc_face metadata block: identity, pose, furniture, head parts, scene meshes.
		// -----------------------------------------------------------------------

		void AppendIdentityLines(RE::TESObjectREFR* a_ref, RE::NiAVObject* a_root3D,
			const FaceArgs& a_args, std::vector<std::string>& a_lines)
		{
			a_lines.push_back(std::format("ref=0x{:08X} mode={}", a_ref->GetFormID(), a_args.mode));
			a_lines.push_back(std::format("name={}", SafeCString(a_ref->GetDisplayFullName())));
			a_lines.push_back(std::format("editorID={}", SafeCString(a_ref->GetFormEditorID())));
			a_lines.push_back(std::format("root3D={}", SafeCString(a_root3D->name.c_str())));
			a_lines.push_back(std::format("headingDeg={:.2f}", a_ref->GetAngleZ() * 180.0f / kPi));
		}

		// Direction the actor looks. The AI-side hint is only trusted when it points at something at
		// least kMinLookAtDist away: for a frozen or seated actor the call returns the actor's own
		// head node (0.4 units from the skull), which made the "is the face towards me" test
		// tautological and the tool happily framed the back of the head.
		bool TryLookAtDirection(RE::Actor* a_actor, const RE::NiPoint3& a_refPos, RE::NiPoint3& a_outDir)
		{
			if (!a_actor) {
				return false;
			}
			const RE::NiPoint3 lookingAt = a_actor->GetLookingAtLocation();
			const RE::NiPoint3 delta = lookingAt - a_refPos;
			const float len = std::sqrt(delta.x * delta.x + delta.y * delta.y);
			if (len <= kMinLookAtDist) {
				return false;
			}
			a_outDir = RE::NiPoint3(delta.x / len, delta.y / len, 0.0f);
			return true;
		}

		// Engine heading -> world forward is (sin z, cos z). Measured in Riverwood: this vector agrees
		// with (eyeMid - headShape) to 0.999, while the previously assumed (cos z, -sin z) is
		// perpendicular to it and puts the camera at the actor's shoulder.
		RE::NiPoint3 HeadingForward(float a_headingRad)
		{
			return RE::NiPoint3(std::sin(a_headingRad), std::cos(a_headingRad), 0.0f);
		}

		float MeasureEyeOffset(RE::PlayerCharacter* a_player)
		{
			float eyeOffset = 64.0f;
			if (!a_player) {
				return eyeOffset;
			}
			// Self-calibrating eye height: the distance between the live camera and the player feet.
			const float measured = CameraPosition().z - a_player->GetPosition().z;
			if (measured > 20.0f && measured < 220.0f) {
				eyeOffset = measured;
			}
			return eyeOffset;
		}
	}
}

namespace McpNpc
{
	namespace
	{
		// -----------------------------------------------------------------------
		// npc_face - deterministic appearance shot: scan the actor, stand in a free spot next to it,
		// turn the model towards the camera when the pose faces away, aim between the eyes (or at the
		// fist for the hand preset) and report the exact geometry that was used.
		// -----------------------------------------------------------------------

		CmdOutput CmdNpcFace(const std::vector<std::string>& a_args)
		{
			CmdOutput out;
			if (a_args.empty()) {
				out.lines = { std::string("reason=usage: npc_face <hexFormID> [mode=face|hand|hair|body|water]"
					" [apply=1] [rotate=1] [dist=N] [clearance=N] [verbose=1]") };
				return out;
			}
			const FaceArgs args = ParseFaceArgs(a_args);
			auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(args.id);
			if (!ref) {
				out.lines = { std::format("reason=ref 0x{:08X} not found", args.id) };
				return out;
			}
			auto* root3D = ref->Get3D();
			if (!root3D) {
				out.lines = { std::format("reason=ref 0x{:08X} has no 3D (not loaded?)", args.id) };
				return out;
			}
			auto* actor = ref->As<RE::Actor>();
			auto* player = RE::PlayerCharacter::GetSingleton();

			std::vector<std::string> lines;
			AppendIdentityLines(ref, root3D, args, lines);

			RE::NiPoint3 lookAtDir{};
			const bool haveLookAt = TryLookAtDirection(actor, ref->GetPosition(), lookAtDir);
			if (actor) {
				const RE::NiPoint3 lookingAt = actor->GetLookingAtLocation();
				lines.push_back(std::format("lookingAt={:.1f},{:.1f},{:.1f}", lookingAt.x, lookingAt.y, lookingAt.z));
			}
			const FurnitureState furniture = QueryActorFurniture(actor);
			lines.push_back(std::format("actorBusy={} sitting={} furniture={} furnitureDist={:.1f}",
				furniture.busy ? 1 : 0, furniture.sitting ? 1 : 0, furniture.idText, furniture.dist));

			// One unified skeleton walk: the face, the front direction and the fist all come from it.
			ActorScan scan = ScanActorSkeleton(root3D, CameraPosition());
			std::string frontSource = "bodyHeading";
			RE::NiPoint3 npcLook = HeadingForward(ref->GetAngleZ());
			if (scan.haveFront) {
				npcLook = scan.frontDir;
				frontSource = "headEyeBounds";
			} else if (haveLookAt) {
				npcLook = lookAtDir;
				frontSource = "lookingAt";
			}

			std::string aimSource = scan.faceFallback ? "faceNodeFallback" : "eyeShapes";
			RE::NiPoint3 face = scan.face;
			float headR = scan.faceRadius > 0.5f ? scan.faceRadius : 8.0f;
			RE::NiPoint3 anchor = scan.haveEyeBound ? scan.eyeBoundCenter : face;

			std::string modeRefName = args.mode;
			const FacePreset preset = ResolveFacePreset(modeRefName);

			const SceneMeshScan meshes = ScanActorSceneMeshes(ref, face.z, args.verbose, lines);
			// The facegen head bound is the only aim source guaranteed to sit on the visible face.
			if (args.mode != "hand" && meshes.faceGenMeshes > 0) {
				face = meshes.faceGenCenter;
				headR = meshes.faceGenRadius > 0.5f ? meshes.faceGenRadius : headR;
				anchor = face;
				aimSource = "faceGenMesh";
			}
			if (scan.haveEyeBound) {
				lines.push_back(std::format("eyeBound={:.1f},{:.1f},{:.1f} r={:.1f}",
					scan.eyeBoundCenter.x, scan.eyeBoundCenter.y, scan.eyeBoundCenter.z, scan.eyeBoundRadius));
			}
			lines.push_back(std::format("face={:.1f},{:.1f},{:.1f} faceR={:.1f} faceSource={}",
				face.x, face.y, face.z, headR, aimSource));
			const RE::NiPoint3 headingDir = HeadingForward(ref->GetAngleZ());
			lines.push_back(std::format("frontSource={} aimSource={} headingAgreement={:.3f}",
				frontSource, aimSource, headingDir.x * npcLook.x + headingDir.y * npcLook.y));
			AppendHeadPartLines(ref, lines);

			// Fist/palm: the hand bone first, then the skinned hand mesh, then the forearm extrapolation.
			RE::NiPoint3 handPoint = scan.handPoint;
			bool haveHandPoint = scan.haveHandPoint;
			const char* handSource = scan.handSource;
			if (!haveHandPoint && meshes.handMeshRadius > 0.5f) {
				handPoint = meshes.handMeshCenter;
				haveHandPoint = true;
				handSource = "sceneMesh";
			}
			if (haveHandPoint) {
				lines.push_back(std::format("hand={:.1f},{:.1f},{:.1f} source={} r={:.1f} meshR={:.1f}",
					handPoint.x, handPoint.y, handPoint.z, handSource, scan.faceRadius, meshes.handMeshRadius));
			}

			// [remake] Shot distance: the requested one wins, otherwise the preset scales with the head
			// so a tiny face and a big one are framed the same way.
			const float dist = args.dist > 0.0f ? args.dist
				: std::clamp(headR * preset.distAuto, preset.distMin, preset.distMax);
			const float eyeOffset = MeasureEyeOffset(player);
			const float actorFloorZ = ref->GetPosition().z;

			StandQuery query;
			query.searchCenter = RE::NiPoint3(anchor.x, anchor.y, actorFloorZ);
			query.aim = face;
			query.npcLook = npcLook;
			query.dist = dist;
			query.clearance = args.clearance;
			query.headR = headR;
			query.actorFloorZ = actorFloorZ;
			query.behind = preset.behind;
			query.havePlayer = (player != nullptr);
			const StandSearchResult standResult = FindFreeStandSpot(query, lines);

			// [remake] The body is placed the way a console teleport does it: on the ground next to the
			// actor, at the actor's own floor level. The target height (face, hand, water) never enters
			// this computation, so no aim point can sink the camera under the terrain; only the view tilts.
			RE::NiPoint3 stand = standResult.stand;
			stand.z = actorFloorZ;
			float standGroundZ = actorFloorZ;
			if (auto* tes = RE::TES::GetSingleton()) {
				float landZ = 0.0f;
				if (tes->GetLandHeight(stand, landZ) && std::fabs(landZ - stand.z) < kLandSnapMaxDelta) {
					standGroundZ = landZ;
				}
			}
			stand.z = standGroundZ;
			lines.push_back(std::format("stand={:.1f},{:.1f},{:.1f} dist={:.1f} eyeOffset={:.1f} floorActor={:.1f} floorGround={:.1f}",
				stand.x, stand.y, stand.z, dist, eyeOffset, actorFloorZ, standGroundZ));

			bool applied = false;
			if (args.apply && player && standResult.haveStand) {
				player->SetPosition(stand, true);
				applied = true;
			} else if (!standResult.haveStand) {
				lines.push_back("teleport=skipped reason=noFreeSpot");
			} else {
				lines.push_back("teleport=skipped reason=apply=0");
			}

			// Aim from the position the player actually ended up in: the character controller can push
			// the body out of collision by a couple of dozen units, and aiming from the predicted spot
			// then misses.
			RE::NiPoint3 camFrom = CameraPosition();
			if (player) {
				const RE::NiPoint3 landed = player->GetPosition();
				if (applied) {
					const float dx = landed.x - stand.x;
					const float dy = landed.y - stand.y;
					lines.push_back(std::format("landedOffset={:.1f}", std::sqrt(dx * dx + dy * dy)));
					lines.push_back(std::format("landedClearance={:.1f}",
						NearestObstacle(RE::NiPoint3(landed.x, landed.y, landed.z), args.clearance)));
				}
				camFrom = RE::NiPoint3(landed.x, landed.y, landed.z + eyeOffset);
			}

			const RotationResult rotation = RotateActorToCamera(ref, actor, camFrom, preset, modeRefName,
				applied, standResult.usedFrontSpot, args.rotate, npcLook, anchor, face, aimSource);
			lines.push_back(std::format("rotation rotated={} nodeRotated={} burst={} lookDot={:.3f} verifyDot={:.3f} iterations={} rescanned={}",
				rotation.rotated ? 1 : 0, rotation.nodeRotated ? 1 : 0, rotation.burstToggled ? 1 : 0,
				rotation.lookDot, rotation.verifyDot, rotation.iterations, rotation.rescanned ? 1 : 0));

			// Turning the model moves the arm, so a rotated hand shot has to re-read the fist.
			if (rotation.rotated && modeRefName == "hand") {
				const ActorScan post = ScanActorSkeleton(root3D, camFrom);
				if (post.haveHandPoint) {
					handPoint = post.handPoint;
					haveHandPoint = true;
					handSource = post.handSource;
				}
			}

			AimAndReportShot(ref, player, modeRefName, preset, meshes, haveHandPoint, handPoint,
				face, headR, anchor, npcLook, aimSource, camFrom, eyeOffset, applied, lines);
			out.ok = true;
			out.lines = std::move(lines);
			return out;
		}
	}
}

namespace McpNpc
{
	// -----------------------------------------------------------------------
	// Dispatcher. Returns false for any name it does not own, so the bridge can keep its own
	// command table without knowing which npc_* commands exist.
	// -----------------------------------------------------------------------

	bool HandleNpcCommand(const std::string& a_name, const std::vector<std::string>& a_args,
		bool& a_outOk, std::vector<std::string>& a_outLines)
	{
		CmdOutput out;
		if (a_name == "npc_freeze") {
			out = CmdNpcFreeze(a_args);
		} else if (a_name == "npc_list") {
			out = CmdNpcList(a_args);
		} else if (a_name == "npc_state") {
			out = CmdNpcState(a_args);
		} else if (a_name == "npc_stand") {
			out = CmdNpcStand(a_args);
		} else if (a_name == "npc_place") {
			out = CmdNpcPlace(a_args);
		} else if (a_name == "npc_nodes") {
			out = CmdNpcNodes(a_args);
		} else if (a_name == "npc_face") {
			out = CmdNpcFace(a_args);
		} else {
			return false;
		}
		a_outOk = out.ok;
		a_outLines = std::move(out.lines);
		return true;
	}

	// ---------------------------------------------------------------------------
	// Deferred aim: SetPosition is applied instantly, but the first-person camera
	// only snaps to the new body on the next frame. Computing the pitch from the
	// player node in the same tick therefore aims from an origin that is tens of
	// units too high (the character controller drops the feet to the ground), so a
	// hand shot passes under the fist and lands on the sleeve. Storing the target
	// and re-aiming two ticks later, from the real camera, fixes the framing without
	// splitting the command into two MCP round trips.
	// ---------------------------------------------------------------------------

	namespace
	{
		RE::NiPoint3 g_deferredAimTarget{};
		bool         g_haveDeferredAim = false;
		int          g_deferredAimTicks = 0;
	}

	void QueueDeferredAim(const RE::NiPoint3& a_target)
	{
		g_deferredAimTarget = a_target;
		g_haveDeferredAim = true;
		g_deferredAimTicks = 0;
	}

	void CancelDeferredAim() { g_haveDeferredAim=false; }

	void TickDeferredAim()
	{
		if (!g_haveDeferredAim) {
			return;
		}
		// Two ticks: one for the teleport to apply, one for the camera to follow the body.
		if (++g_deferredAimTicks < 2) {
			return;
		}
		g_haveDeferredAim = false;

		const RE::NiPoint3 cam = CameraPosition();
		float yawDeg = 0.0f;
		float pitchDeg = 0.0f;
		AimAngles(cam, g_deferredAimTarget, yawDeg, pitchDeg);
		LookAt(yawDeg, pitchDeg);
	}
}

#endif
