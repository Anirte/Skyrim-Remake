#include "Mcp/McpPlayerNav.h"

#if defined(SKYRIM)

#include "Mcp/McpNpcTools.h"
#include "Mcp/TestHarness.h"
#include "Types/RE/RE.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <limits>
#include <mutex>
#include <queue>
#include <unordered_map>
#include <vector>

namespace McpNav
{
	namespace
	{
		constexpr float kWaypointRadius = 55.0f;
		constexpr float kDefaultArrivalRadius = 50.0f;
		constexpr float kDefaultTurnRateRadPerSec = 9.0f;
		constexpr float kPreferredCostFactor = 0.60f;
		constexpr float kStuckWindowSeconds = 1.5f;
		constexpr float kStuckMinProgressUnits = 15.0f;
		constexpr int   kMaxRepathAttempts = 2;
		constexpr int   kMaxAStarExpansions = 40000;
		constexpr float kMaxZDiffForWaypoint = 130.0f;

		enum class SpeedMode : std::uint8_t
		{
			Walk = 0,
			Run = 1,
			Sprint = 2,
		};

		enum class NavState : std::uint8_t
		{
			Idle = 0,
			Moving = 1,
			Arrived = 2,
			Stuck = 3,
			Stopped = 4,
			Failed = 5,
		};

		const char* NavStateName(NavState a_state)
		{
			switch (a_state) {
			case NavState::Idle:
				return "idle";
			case NavState::Moving:
				return "moving";
			case NavState::Arrived:
				return "arrived";
			case NavState::Stuck:
				return "stuck";
			case NavState::Stopped:
				return "stopped";
			case NavState::Failed:
				return "failed";
			}
			return "unknown";
		}

		const char* SpeedModeName(SpeedMode a_speed)
		{
			switch (a_speed) {
			case SpeedMode::Walk:
				return "walk";
			case SpeedMode::Run:
				return "run";
			case SpeedMode::Sprint:
				return "sprint";
			}
			return "run";
		}

		struct NavRuntime
		{
			std::mutex mutex;
			bool active = false;
			NavState state = NavState::Idle;
			SpeedMode speed = SpeedMode::Run;
			bool faceTarget = true;
			float arrivalRadius = kDefaultArrivalRadius;
			float timeoutSeconds = 120.0f;

			RE::FormID targetRefId = 0;
			RE::NiPoint3 rawGoal{};
			RE::NiPoint3 snappedGoal{};
			std::vector<RE::NiPoint3> waypoints;
			std::size_t waypointIndex = 0;
			float totalPathLength = 0.0f;
			std::size_t navMeshesLoaded = 0;
			int astarExpanded = 0;

			std::chrono::steady_clock::time_point startedAt{};
			std::chrono::steady_clock::time_point lastProgressAt{};
			RE::NiPoint3 lastProgressPos{};
			int repathAttempts = 0;
			bool sprintActive = false;
			std::string lastReason;
		};

		NavRuntime g_nav;

		bool IsInMenuOrLoading()
		{
			if (auto* ui = RE::UI::GetSingleton()) {
				return ui->IsMenuOpen(RE::MainMenu::MENU_NAME) ||
					ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) ||
					ui->IsMenuOpen(RE::FaderMenu::MENU_NAME) ||
					ui->GameIsPaused();
			}
			return true;
		}

		float Dist2D(const RE::NiPoint3& a_a, const RE::NiPoint3& a_b)
		{
			return std::hypot(a_b.x - a_a.x, a_b.y - a_a.y);
		}

		float Dist3D(const RE::NiPoint3& a_a, const RE::NiPoint3& a_b)
		{
			const float dx = a_b.x - a_a.x;
			const float dy = a_b.y - a_a.y;
			const float dz = a_b.z - a_a.z;
			return std::sqrt(dx * dx + dy * dy + dz * dz);
		}

		float WrapRadPi(float a_rad)
		{
			while (a_rad > McpNpc::kPi) a_rad -= 2.0f * McpNpc::kPi;
			while (a_rad < -McpNpc::kPi) a_rad += 2.0f * McpNpc::kPi;
			return a_rad;
		}

		float Cross2D(const RE::NiPoint3& a_o, const RE::NiPoint3& a_a, const RE::NiPoint3& a_b)
		{
			return (a_a.x - a_o.x) * (a_b.y - a_o.y) - (a_a.y - a_o.y) * (a_b.x - a_o.x);
		}

		RE::NiPoint3 ClosestPointOnTriangle(const RE::NiPoint3& a_p,
			const RE::NiPoint3& a_a,
			const RE::NiPoint3& a_b,
			const RE::NiPoint3& a_c)
		{
			const RE::NiPoint3 ab = a_b - a_a;
			const RE::NiPoint3 ac = a_c - a_a;
			const RE::NiPoint3 ap = a_p - a_a;

			const float d1 = ab.Dot(ap);
			const float d2 = ac.Dot(ap);
			if (d1 <= 0.0f && d2 <= 0.0f) return a_a;

			const RE::NiPoint3 bp = a_p - a_b;
			const float d3 = ab.Dot(bp);
			const float d4 = ac.Dot(bp);
			if (d3 >= 0.0f && d4 <= d3) return a_b;

			const float vc = d1 * d4 - d3 * d2;
			if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
				const float v = d1 / (d1 - d3);
				return a_a + ab * v;
			}

			const RE::NiPoint3 cp = a_p - a_c;
			const float d5 = ab.Dot(cp);
			const float d6 = ac.Dot(cp);
			if (d6 >= 0.0f && d5 <= d6) return a_c;

			const float vb = d5 * d2 - d1 * d6;
			if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
				const float w = d2 / (d2 - d6);
				return a_a + ac * w;
			}

			const float va = d3 * d6 - d5 * d4;
			if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
				const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
				return a_b + (a_c - a_b) * w;
			}

			const float denom = 1.0f / (va + vb + vc);
			const float v = vb * denom;
			const float w = vc * denom;
			return a_a + ab * v + ac * w;
		}

		RE::NiPoint3 TriangleCentroid(const RE::BSNavmesh* a_nav, std::uint16_t a_tri)
		{
			const auto& t = a_nav->triangles[a_tri];
			const auto& v0 = a_nav->vertices[t.vertices[0]].location;
			const auto& v1 = a_nav->vertices[t.vertices[1]].location;
			const auto& v2 = a_nav->vertices[t.vertices[2]].location;
			return (v0 + v1 + v2) * (1.0f / 3.0f);
		}

		struct TriRef
		{
			const RE::BSNavmesh* nav = nullptr;
			std::uint32_t meshId = 0;
			std::uint16_t tri = 0xFFFF;
			RE::NiPoint3 snapped{};
		};

		TriRef ResolveNavmeshPoint(RE::Pathing* a_pathing,
			const RE::NiPoint3& a_pos,
			RE::TESObjectCELL* a_hintCell,
			RE::TESWorldSpace* a_worldspace,
			const RE::BSTArray<RE::BSTSmartPointer<RE::BSNavmesh>>& a_loaded)
		{
			TriRef result;
			if (a_pathing) {
				RE::BSTSmartPointer<RE::BSPathingCell> pathCell;
				if (a_pathing->GetPathingCell(a_pos, a_hintCell, a_worldspace, pathCell) && pathCell) {
					RE::BSPathingLocation loc(a_pos, pathCell);
					if (loc.ResolveToClosestNavmeshAndTriangle(a_pathing->defaultTriangleFilter)) {
						RE::BSTSmartPointer<RE::BSNavmesh> nav;
						std::uint16_t tri = 0xFFFF;
						if (loc.GetNavMeshAndTriangle(nav, tri) && nav && tri < nav->triangles.size()) {
							const auto& t = nav->triangles[tri];
							if (!t.triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kDeleted) &&
								t.vertices[0] < nav->vertices.size() &&
								t.vertices[1] < nav->vertices.size() &&
								t.vertices[2] < nav->vertices.size()) {
								result.nav = nav.get();
								result.meshId = nav->QNavmeshID();
								result.tri = tri;
								result.snapped = ClosestPointOnTriangle(
									a_pos,
									nav->vertices[t.vertices[0]].location,
									nav->vertices[t.vertices[1]].location,
									nav->vertices[t.vertices[2]].location);
								return result;
							}
						}
					}
				}
			}

			// Fallback: scan loaded navmeshes directly for the closest non-deleted triangle.
			float bestDistSq = std::numeric_limits<float>::max();
			for (const auto& navPtr : a_loaded) {
				const auto* nav = navPtr.get();
				if (!nav || nav->vertices.empty() || nav->triangles.empty()) {
					continue;
				}
				const std::uint32_t meshId = const_cast<RE::BSNavmesh*>(nav)->QNavmeshID();
				const auto vertCount = nav->vertices.size();
				for (std::uint16_t i = 0; i < nav->triangles.size(); ++i) {
					const auto& t = nav->triangles[i];
					if (t.triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kDeleted)) {
						continue;
					}
					if (t.vertices[0] >= vertCount || t.vertices[1] >= vertCount || t.vertices[2] >= vertCount) {
						continue;
					}
					const RE::NiPoint3 pt = ClosestPointOnTriangle(
						a_pos,
						nav->vertices[t.vertices[0]].location,
						nav->vertices[t.vertices[1]].location,
						nav->vertices[t.vertices[2]].location);
					const RE::NiPoint3 d = pt - a_pos;
					const float distSq = d.x * d.x + d.y * d.y + d.z * d.z * 2.0f;
					if (distSq < bestDistSq) {
						bestDistSq = distSq;
						result.nav = nav;
						result.meshId = meshId;
						result.tri = i;
						result.snapped = pt;
					}
				}
			}
			return result;
		}

		struct PortalEdge
		{
			RE::NiPoint3 left{};
			RE::NiPoint3 right{};
		};

		std::vector<RE::NiPoint3> FunnelSmooth(const RE::NiPoint3& a_start,
			const RE::NiPoint3& a_goal,
			const std::vector<PortalEdge>& a_portals)
		{
			std::vector<RE::NiPoint3> path;
			if (a_portals.empty()) {
				path.push_back(a_goal);
				return path;
			}

			std::vector<PortalEdge> portals;
			portals.reserve(a_portals.size() + 2);
			portals.push_back({ a_start, a_start });
			portals.insert(portals.end(), a_portals.begin(), a_portals.end());
			portals.push_back({ a_goal, a_goal });

			RE::NiPoint3 portalApex = a_start;
			RE::NiPoint3 portalLeft = a_start;
			RE::NiPoint3 portalRight = a_start;
			std::size_t apexIndex = 0;
			std::size_t leftIndex = 0;
			std::size_t rightIndex = 0;

			for (std::size_t i = 1; i < portals.size(); ++i) {
				const RE::NiPoint3& left = portals[i].left;
				const RE::NiPoint3& right = portals[i].right;

				// Update right vertex.
				if (Cross2D(portalApex, portalRight, right) >= 0.0f) {
					if ((portalApex.x == portalRight.x && portalApex.y == portalRight.y) ||
						Cross2D(portalApex, portalLeft, right) < 0.0f) {
						portalRight = right;
						rightIndex = i;
					} else {
						path.push_back(portalLeft);
						portalApex = portalLeft;
						apexIndex = leftIndex;
						portalLeft = portalApex;
						portalRight = portalApex;
						leftIndex = apexIndex;
						rightIndex = apexIndex;
						i = apexIndex;
						continue;
					}
				}

				// Update left vertex.
				if (Cross2D(portalApex, portalLeft, left) <= 0.0f) {
					if ((portalApex.x == portalLeft.x && portalApex.y == portalLeft.y) ||
						Cross2D(portalApex, portalRight, left) > 0.0f) {
						portalLeft = left;
						leftIndex = i;
					} else {
						path.push_back(portalRight);
						portalApex = portalRight;
						apexIndex = rightIndex;
						portalLeft = portalApex;
						portalRight = portalApex;
						leftIndex = apexIndex;
						rightIndex = apexIndex;
						i = apexIndex;
						continue;
					}
				}
			}

			if (path.empty() || Dist2D(path.back(), a_goal) > 5.0f) {
				path.push_back(a_goal);
			} else {
				path.back() = a_goal;
			}
			return path;
		}

		struct PathPlanResult
		{
			bool ok = false;
			std::string reason;
			RE::NiPoint3 snappedStart{};
			RE::NiPoint3 snappedGoal{};
			std::vector<RE::NiPoint3> waypoints;
			float totalLength = 0.0f;
			std::size_t navMeshesLoaded = 0;
			int astarExpanded = 0;
		};

		PathPlanResult PlanNavmeshPath(RE::PlayerCharacter* a_player, const RE::NiPoint3& a_goal)
		{
			PathPlanResult out;
			auto* pathing = RE::Pathing::GetSingleton();
			if (!pathing || !a_player) {
				out.reason = "Pathing singleton or player unavailable";
				return out;
			}

			RE::BSTArray<RE::BSTSmartPointer<RE::BSNavmesh>> loaded;
			pathing->GetAllLoadedNavmeshes5(loaded);
			out.navMeshesLoaded = loaded.size();
			if (loaded.empty()) {
				out.reason = "no loaded navmeshes in current area";
				return out;
			}

			std::unordered_map<std::uint32_t, const RE::BSNavmesh*> navById;
			navById.reserve(loaded.size());
			for (const auto& navPtr : loaded) {
				if (auto* nav = navPtr.get()) {
					navById[nav->QNavmeshID()] = nav;
				}
			}

			auto* cell = a_player->GetParentCell();
			auto* worldspace = a_player->GetWorldspace();
			const RE::NiPoint3 startPos = a_player->GetPosition();

			const TriRef startTri = ResolveNavmeshPoint(pathing, startPos, cell, worldspace, loaded);
			if (!startTri.nav || startTri.tri == 0xFFFF) {
				out.reason = "player is not near any loaded navmesh";
				return out;
			}
			const TriRef goalTri = ResolveNavmeshPoint(pathing, a_goal, cell, worldspace, loaded);
			if (!goalTri.nav || goalTri.tri == 0xFFFF) {
				out.reason = "goal is not near any loaded navmesh";
				return out;
			}

			out.snappedStart = startTri.snapped;
			out.snappedGoal = goalTri.snapped;

			auto makeKey = [](std::uint32_t a_meshId, std::uint16_t a_tri) -> std::uint64_t {
				return (static_cast<std::uint64_t>(a_meshId) << 16) | static_cast<std::uint64_t>(a_tri);
			};

			const std::uint64_t startKey = makeKey(startTri.meshId, startTri.tri);
			const std::uint64_t goalKey = makeKey(goalTri.meshId, goalTri.tri);

			if (startKey == goalKey) {
				out.ok = true;
				out.waypoints.push_back(goalTri.snapped);
				out.totalLength = Dist3D(startTri.snapped, goalTri.snapped);
				return out;
			}

			struct ParentLink
			{
				std::uint64_t parentKey = 0;
				std::uint8_t edge = 0;
				bool hasParent = false;
			};

			struct QueueNode
			{
				float f = 0.0f;
				std::uint64_t key = 0;
				bool operator>(const QueueNode& a_rhs) const noexcept { return f > a_rhs.f; }
			};

			std::unordered_map<std::uint64_t, float> gScore;
			std::unordered_map<std::uint64_t, ParentLink> cameFrom;
			std::priority_queue<QueueNode, std::vector<QueueNode>, std::greater<QueueNode>> open;

			gScore[startKey] = 0.0f;
			cameFrom[startKey] = {};
			open.push({ Dist3D(startTri.snapped, goalTri.snapped) * kPreferredCostFactor, startKey });

			bool found = false;
			while (!open.empty() && out.astarExpanded < kMaxAStarExpansions) {
				const auto cur = open.top();
				open.pop();

				const auto gIt = gScore.find(cur.key);
				if (gIt == gScore.end()) {
					continue;
				}
				const float curG = gIt->second;
				if (cur.key == goalKey) {
					found = true;
					break;
				}

				++out.astarExpanded;

				const std::uint32_t meshId = static_cast<std::uint32_t>(cur.key >> 16);
				const std::uint16_t triIdx = static_cast<std::uint16_t>(cur.key & 0xFFFFu);
				const auto navIt = navById.find(meshId);
				if (navIt == navById.end()) {
					continue;
				}
				const RE::BSNavmesh* nav = navIt->second;
				if (triIdx >= nav->triangles.size()) {
					continue;
				}

				const auto& tri = nav->triangles[triIdx];
				const RE::NiPoint3 curCenter = TriangleCentroid(nav, triIdx);

				for (std::uint8_t edge = 0; edge < 3; ++edge) {
					const auto linkFlag = static_cast<RE::BSNavmeshTriangle::TriangleFlag>(1u << edge);
					const RE::BSNavmesh* nbrNav = nav;
					std::uint32_t nbrMeshId = meshId;
					std::uint16_t nbrTri = 0xFFFF;

					if (!tri.triangleFlags.any(linkFlag)) {
						nbrTri = tri.triangles[edge];
					} else {
						const std::uint16_t extraIdx = tri.triangles[edge];
						if (extraIdx < nav->extraEdgeInfo.size()) {
							const auto& info = nav->extraEdgeInfo[extraIdx];
							if (info.type == RE::EDGE_EXTRA_INFO_TYPE::kPortal ||
								info.type == RE::EDGE_EXTRA_INFO_TYPE::kEnableDisablePortal) {
								const auto otherIt = navById.find(info.portal.otherMeshID);
								if (otherIt != navById.end()) {
									nbrNav = otherIt->second;
									nbrMeshId = info.portal.otherMeshID;
									nbrTri = info.portal.triangle;
								}
							}
						}
					}

					if (!nbrNav || nbrTri == 0xFFFF || nbrTri >= nbrNav->triangles.size()) {
						continue;
					}
					const auto& nt = nbrNav->triangles[nbrTri];
					if (nt.triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kDeleted)) {
						continue;
					}
					if (nt.vertices[0] >= nbrNav->vertices.size() ||
						nt.vertices[1] >= nbrNav->vertices.size() ||
						nt.vertices[2] >= nbrNav->vertices.size()) {
						continue;
					}

					const RE::NiPoint3 nbrCenter = TriangleCentroid(nbrNav, nbrTri);
					float stepCost = Dist3D(curCenter, nbrCenter);
					if (nt.triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kPreferred)) {
						stepCost *= kPreferredCostFactor;
					}
					const float tentativeG = curG + stepCost;
					const std::uint64_t nbrKey = makeKey(nbrMeshId, nbrTri);
					const auto nbrGIt = gScore.find(nbrKey);
					if (nbrGIt == gScore.end() || tentativeG < nbrGIt->second) {
						gScore[nbrKey] = tentativeG;
						cameFrom[nbrKey] = { cur.key, edge, true };
						const float h = Dist3D(nbrCenter, goalTri.snapped) * kPreferredCostFactor;
						open.push({ tentativeG + h, nbrKey });
					}
				}
			}

			if (!found) {
				out.reason = std::format("no navmesh path found (expanded {} triangles across {} meshes)",
					out.astarExpanded, out.navMeshesLoaded);
				return out;
			}

			// Reconstruct edge transitions from start to goal.
			struct Step
			{
				std::uint64_t fromKey;
				std::uint8_t edge;
			};
			std::vector<Step> steps;
			std::uint64_t trace = goalKey;
			while (trace != startKey) {
				const auto it = cameFrom.find(trace);
				if (it == cameFrom.end() || !it->second.hasParent) {
					out.reason = "internal path reconstruction error";
					return out;
				}
				steps.push_back({ it->second.parentKey, it->second.edge });
				trace = it->second.parentKey;
			}
			std::reverse(steps.begin(), steps.end());

			std::vector<PortalEdge> portals;
			portals.reserve(steps.size());
			for (const auto& step : steps) {
				const std::uint32_t meshId = static_cast<std::uint32_t>(step.fromKey >> 16);
				const std::uint16_t triIdx = static_cast<std::uint16_t>(step.fromKey & 0xFFFFu);
				const RE::BSNavmesh* nav = navById[meshId];
				const auto& tri = nav->triangles[triIdx];
				const RE::NiPoint3& va = nav->vertices[tri.vertices[step.edge]].location;
				const RE::NiPoint3& vb = nav->vertices[tri.vertices[(step.edge + 1) % 3]].location;
				const RE::NiPoint3 center = TriangleCentroid(nav, triIdx);

				// Orient (left, right) relative to walking direction from center across edge (va, vb).
				if (Cross2D(center, va, vb) >= 0.0f) {
					portals.push_back({ vb, va });
				} else {
					portals.push_back({ va, vb });
				}
			}

			out.waypoints = FunnelSmooth(startTri.snapped, goalTri.snapped, portals);
			float len = 0.0f;
			RE::NiPoint3 prev = startTri.snapped;
			for (const auto& wp : out.waypoints) {
				len += Dist3D(prev, wp);
				prev = wp;
			}
			out.totalLength = len;
			out.ok = true;
			return out;
		}

		void SetSprintEnabled(RE::PlayerCharacter* a_player, bool a_enable)
		{
			if (g_nav.sprintActive == a_enable) {
				return;
			}
			g_nav.sprintActive = a_enable;
			if (auto* controls = RE::PlayerControls::GetSingleton()) {
				if (controls->sprintHandler) {
					controls->sprintHandler->SetHeldStateActive(a_enable);
				}
			}
			if (a_player) {
				a_player->NotifyAnimationGraph(a_enable ? "SprintStart" : "SprintStop");
			}
		}

		void ClearPlayerMoveInputs(RE::PlayerCharacter* a_player)
		{
			if (auto* controls = RE::PlayerControls::GetSingleton()) {
				controls->data.moveInputVec = RE::NiPoint2(0.0f, 0.0f);
				controls->data.autoMove = false;
			}
			SetSprintEnabled(a_player, false);
		}

		void SteerCameraAndHeading(RE::PlayerCharacter* a_player, float a_desiredYawRad, float a_delta)
		{
			const float curYaw = a_player->GetAngleZ();
			const float diff = WrapRadPi(a_desiredYawRad - curYaw);
			const float maxStep = kDefaultTurnRateRadPerSec * std::clamp(a_delta, 0.001f, 0.1f);
			const float nextYaw = WrapRadPi(curYaw + std::clamp(diff, -maxStep, maxStep));

			a_player->SetHeading(nextYaw);
			if (auto* cam = RE::PlayerCamera::GetSingleton()) {
				cam->GetRuntimeData2().yaw = nextYaw;
				if (cam->currentState) {
					if (cam->currentState->id == RE::CameraState::kFirstPerson) {
						auto* fps = static_cast<RE::FirstPersonState*>(cam->currentState.get());
						fps->sittingRotation = 0.0f;
					} else if (cam->currentState->id == RE::CameraState::kThirdPerson) {
						auto* tps = static_cast<RE::ThirdPersonState*>(cam->currentState.get());
						tps->targetYaw = nextYaw;
						tps->currentYaw = nextYaw;
						tps->freeRotation.x = 0.0f;
					}
				}
			}
		}

		void TickMovementLocked(RE::PlayerCharacter* a_player, float a_delta, bool a_updateProgress)
		{
			if (!g_nav.active || !a_player) {
				return;
			}

			if (Harness::stopped || IsInMenuOrLoading() || a_player->IsDead()) {
				g_nav.active = false;
				g_nav.state = NavState::Stopped;
				g_nav.lastReason = Harness::stopped ? "stopped by user" : "menu/loading/dead";
				ClearPlayerMoveInputs(a_player);
				return;
			}

			McpNpc::ResetIdleCameraTimer();

			const RE::NiPoint3 pos = a_player->GetPosition();
			const auto now = std::chrono::steady_clock::now();
			const float elapsed = std::chrono::duration<float>(now - g_nav.startedAt).count();
			if (elapsed > g_nav.timeoutSeconds) {
				g_nav.active = false;
				g_nav.state = NavState::Failed;
				g_nav.lastReason = "timeout";
				ClearPlayerMoveInputs(a_player);
				return;
			}

			// Refresh goal if tracking a moving reference (e.g. an NPC).
			if (g_nav.targetRefId != 0 && a_updateProgress) {
				if (auto* targetRef = RE::TESForm::LookupByID<RE::TESObjectREFR>(g_nav.targetRefId)) {
					g_nav.rawGoal = targetRef->GetPosition();
					if (!g_nav.waypoints.empty() && Dist2D(g_nav.rawGoal, g_nav.waypoints.back()) > g_nav.arrivalRadius * 1.5f) {
						const auto replan = PlanNavmeshPath(a_player, g_nav.rawGoal);
						if (replan.ok && !replan.waypoints.empty()) {
							g_nav.snappedGoal = replan.snappedGoal;
							g_nav.waypoints = replan.waypoints;
							g_nav.waypointIndex = 0;
							g_nav.totalPathLength = replan.totalLength;
						}
					}
				}
			}

			// Advance through intermediate waypoints (including passed waypoints so we never double back).
			while (g_nav.waypointIndex + 1 < g_nav.waypoints.size()) {
				const RE::NiPoint3& wp = g_nav.waypoints[g_nav.waypointIndex];
				const RE::NiPoint3& nextWp = g_nav.waypoints[g_nav.waypointIndex + 1];
				const float distToWp = Dist2D(pos, wp);
				const bool zOk = std::fabs(pos.z - wp.z) <= kMaxZDiffForWaypoint;
				const float segDx = nextWp.x - wp.x;
				const float segDy = nextWp.y - wp.y;
				const float dotPast = (pos.x - wp.x) * segDx + (pos.y - wp.y) * segDy;
				const bool passedAlongSegment = (dotPast > 0.0f && distToWp <= 140.0f && zOk);
				if ((distToWp <= kWaypointRadius && zOk) || passedAlongSegment) {
					++g_nav.waypointIndex;
				} else {
					break;
				}
			}

			const float distToGoal = Dist2D(pos, g_nav.snappedGoal);
			if (g_nav.waypointIndex + 1 >= g_nav.waypoints.size() &&
				distToGoal <= g_nav.arrivalRadius &&
				std::fabs(pos.z - g_nav.snappedGoal.z) <= kMaxZDiffForWaypoint) {
				g_nav.active = false;
				g_nav.state = NavState::Arrived;
				g_nav.lastReason = "arrived";
				ClearPlayerMoveInputs(a_player);
				logger::info("[McpNav] arrived at ({:.1f}, {:.1f}, {:.1f}) in {:.2f}s",
					pos.x, pos.y, pos.z, elapsed);
				return;
			}

			// Stuck detection & automatic repath.
			if (a_updateProgress) {
				const float progressDt = std::chrono::duration<float>(now - g_nav.lastProgressAt).count();
				if (Dist2D(pos, g_nav.lastProgressPos) >= kStuckMinProgressUnits) {
					g_nav.lastProgressPos = pos;
					g_nav.lastProgressAt = now;
				} else if (progressDt >= kStuckWindowSeconds) {
					if (g_nav.repathAttempts < kMaxRepathAttempts) {
						++g_nav.repathAttempts;
						g_nav.lastProgressPos = pos;
						g_nav.lastProgressAt = now;
						const auto replan = PlanNavmeshPath(a_player, g_nav.rawGoal);
						if (replan.ok && !replan.waypoints.empty()) {
							g_nav.snappedGoal = replan.snappedGoal;
							g_nav.waypoints = replan.waypoints;
							g_nav.waypointIndex = 0;
							g_nav.totalPathLength = replan.totalLength;
							logger::info("[McpNav] repath attempt {} ({} waypoints)", g_nav.repathAttempts, g_nav.waypoints.size());
						}
					} else {
						g_nav.active = false;
						g_nav.state = NavState::Stuck;
						g_nav.lastReason = "stuck";
						ClearPlayerMoveInputs(a_player);
						logger::warn("[McpNav] stuck at ({:.1f}, {:.1f}, {:.1f}), distRemaining={:.1f}",
							pos.x, pos.y, pos.z, distToGoal);
						return;
					}
				}
			}

			const RE::NiPoint3& target = g_nav.waypoints[std::min(g_nav.waypointIndex, g_nav.waypoints.size() - 1)];
			const float desiredYawRad = std::atan2(target.x - pos.x, target.y - pos.y);

			if (g_nav.faceTarget && a_updateProgress) {
				SteerCameraAndHeading(a_player, desiredYawRad, a_delta);
			}

			const float relYaw = WrapRadPi(desiredYawRad - a_player->GetAngleZ());
			const RE::NiPoint2 moveVec(std::sin(relYaw), std::cos(relYaw));

			if (auto* controls = RE::PlayerControls::GetSingleton()) {
				controls->data.moveInputVec = moveVec;
				controls->data.running = (g_nav.speed != SpeedMode::Walk);
			}
			SetSprintEnabled(a_player, g_nav.speed == SpeedMode::Sprint && g_nav.faceTarget && std::fabs(relYaw) < 0.5f);
		}

		struct PlayerCharacter_Update
		{
			static void thunk(RE::PlayerCharacter* a_this, float a_delta)
			{
				{
					std::lock_guard lock(g_nav.mutex);
					if (g_nav.active) {
						TickMovementLocked(a_this, a_delta, true);
					}
				}
				func(a_this, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct PlayerControls_ProcessEvent
		{
			static RE::BSEventNotifyControl thunk(RE::PlayerControls* a_this,
				RE::InputEvent* const* a_event,
				RE::BSTEventSource<RE::InputEvent*>* a_source)
			{
				const auto res = func(a_this, a_event, a_source);
				std::lock_guard lock(g_nav.mutex);
				if (g_nav.active) {
					if (auto* player = RE::PlayerCharacter::GetSingleton()) {
						TickMovementLocked(player, 0.0f, false);
					}
				}
				return res;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		float EstimateRemainingDistanceLocked(const RE::NiPoint3& a_pos)
		{
			if (g_nav.waypoints.empty() || g_nav.waypointIndex >= g_nav.waypoints.size()) {
				return Dist2D(a_pos, g_nav.snappedGoal);
			}
			float dist = Dist3D(a_pos, g_nav.waypoints[g_nav.waypointIndex]);
			for (std::size_t i = g_nav.waypointIndex + 1; i < g_nav.waypoints.size(); ++i) {
				dist += Dist3D(g_nav.waypoints[i - 1], g_nav.waypoints[i]);
			}
			return dist;
		}
	}

	void InstallHooks()
	{
		stl::write_vfunc<0xAD, PlayerCharacter_Update>(RE::VTABLE_PlayerCharacter[0]);
		stl::write_vfunc<0x1, PlayerControls_ProcessEvent>(RE::VTABLE_PlayerControls[0]);
		logger::info("[McpNav] installed PlayerCharacter::Update and PlayerControls::ProcessEvent hooks");
	}

	void Cancel()
	{
		std::lock_guard lock(g_nav.mutex);
		if (!g_nav.active) {
			return;
		}
		g_nav.active = false;
		g_nav.state = NavState::Stopped;
		g_nav.lastReason = "cancelled";
		ClearPlayerMoveInputs(RE::PlayerCharacter::GetSingleton());
	}

	bool IsActive()
	{
		std::lock_guard lock(g_nav.mutex);
		return g_nav.active;
	}

	void AppendStatusLines(std::vector<std::string>& a_outLines)
	{
		std::lock_guard lock(g_nav.mutex);
		a_outLines.push_back(std::format("navActive={}", g_nav.active ? 1 : 0));
		a_outLines.push_back(std::format("navState={}", NavStateName(g_nav.state)));
		if (g_nav.active) {
			auto* player = RE::PlayerCharacter::GetSingleton();
			const float rem = player ? EstimateRemainingDistanceLocked(player->GetPosition()) : 0.0f;
			a_outLines.push_back(std::format("navDistRemaining={:.1f}", rem));
			a_outLines.push_back(std::format("navWaypoint={}/{}",
				std::min(g_nav.waypointIndex + 1, g_nav.waypoints.size()), g_nav.waypoints.size()));
		}
	}

	bool HandleNavCommand(const std::string& a_name,
		const std::vector<std::string>& a_args,
		bool& a_outOk,
		std::vector<std::string>& a_outLines)
	{
		if (a_name == "nav_stop") {
			std::lock_guard lock(g_nav.mutex);
			const bool wasActive = g_nav.active;
			g_nav.active = false;
			g_nav.state = NavState::Stopped;
			g_nav.lastReason = "nav_stop";
			auto* player = RE::PlayerCharacter::GetSingleton();
			ClearPlayerMoveInputs(player);
			const RE::NiPoint3 pos = player ? player->GetPosition() : RE::NiPoint3{};
			const float rem = player ? EstimateRemainingDistanceLocked(pos) : 0.0f;
			a_outOk = true;
			a_outLines = {
				std::format("wasActive={}", wasActive ? 1 : 0),
				"state=stopped",
				std::format("pos={:.1f},{:.1f},{:.1f}", pos.x, pos.y, pos.z),
				std::format("distRemaining={:.1f}", rem),
			};
			return true;
		}

		if (a_name == "nav_status") {
			std::lock_guard lock(g_nav.mutex);
			auto* player = RE::PlayerCharacter::GetSingleton();
			const RE::NiPoint3 pos = player ? player->GetPosition() : RE::NiPoint3{};
			const float elapsed = g_nav.startedAt.time_since_epoch().count() > 0
				? std::chrono::duration<float>(std::chrono::steady_clock::now() - g_nav.startedAt).count()
				: 0.0f;
			const float rem = player ? EstimateRemainingDistanceLocked(pos) : 0.0f;
			a_outOk = true;
			a_outLines = {
				std::format("active={}", g_nav.active ? 1 : 0),
				std::format("state={}", NavStateName(g_nav.state)),
				std::format("speed={}", SpeedModeName(g_nav.speed)),
				std::format("faceTarget={}", g_nav.faceTarget ? 1 : 0),
				std::format("pos={:.1f},{:.1f},{:.1f}", pos.x, pos.y, pos.z),
				std::format("goal={:.1f},{:.1f},{:.1f}", g_nav.snappedGoal.x, g_nav.snappedGoal.y, g_nav.snappedGoal.z),
				std::format("waypoint={}/{}", std::min(g_nav.waypointIndex + 1, g_nav.waypoints.size()), g_nav.waypoints.size()),
				std::format("distRemaining={:.1f}", rem),
				std::format("distRemainingM={:.2f}", rem / 70.0f),
				std::format("elapsed={:.2f}", elapsed),
				std::format("isMoving={}", (player && player->IsMoving()) ? 1 : 0),
				std::format("isRunning={}", (player && player->IsRunning()) ? 1 : 0),
				std::format("reason={}", g_nav.lastReason),
			};
			return true;
		}

		if (a_name == "nav_move_to") {
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player || !player->GetParentCell() || IsInMenuOrLoading()) {
				a_outOk = false;
				a_outLines = { "reason=not in active gameplay" };
				return true;
			}

			RE::FormID refId = 0;
			bool haveXYZ = false;
			RE::NiPoint3 goalPos{};
			SpeedMode speed = SpeedMode::Run;
			float arrivalRadius = kDefaultArrivalRadius;
			bool faceTarget = true;
			float timeoutSeconds = 120.0f;

			for (const auto& arg : a_args) {
				const auto eq = arg.find('=');
				if (eq == std::string::npos) {
					continue;
				}
				const std::string key = McpNpc::ToLowerCopy(arg.substr(0, eq));
				const std::string val = arg.substr(eq + 1);
				if (key == "ref") {
					refId = static_cast<RE::FormID>(std::strtoul(val.c_str(), nullptr, 16));
				} else if (key == "x") {
					goalPos.x = static_cast<float>(std::atof(val.c_str()));
					haveXYZ = true;
				} else if (key == "y") {
					goalPos.y = static_cast<float>(std::atof(val.c_str()));
					haveXYZ = true;
				} else if (key == "z") {
					goalPos.z = static_cast<float>(std::atof(val.c_str()));
				} else if (key == "speed") {
					const std::string s = McpNpc::ToLowerCopy(val);
					if (s == "walk") speed = SpeedMode::Walk;
					else if (s == "sprint") speed = SpeedMode::Sprint;
					else speed = SpeedMode::Run;
				} else if (key == "radius") {
					arrivalRadius = std::clamp(static_cast<float>(std::atof(val.c_str())), 15.0f, 500.0f);
				} else if (key == "face") {
					faceTarget = (std::atoi(val.c_str()) != 0);
				} else if (key == "timeout") {
					timeoutSeconds = std::clamp(static_cast<float>(std::atof(val.c_str())), 5.0f, 600.0f);
				}
			}

			if (refId != 0) {
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(refId);
				if (!ref) {
					a_outOk = false;
					a_outLines = { std::format("reason=ref 0x{:08X} not found", refId) };
					return true;
				}
				goalPos = ref->GetPosition();
			} else if (!haveXYZ) {
				a_outOk = false;
				a_outLines = { "reason=usage: nav_move_to ref=<hex> | x=<f> y=<f> [z=<f>]" };
				return true;
			} else if (goalPos.z == 0.0f) {
				if (auto* tes = RE::TES::GetSingleton()) {
					float landZ = 0.0f;
					if (tes->GetLandHeight(goalPos, landZ)) {
						goalPos.z = landZ;
					} else {
						goalPos.z = player->GetPosition().z;
					}
				}
			}

			const PathPlanResult plan = PlanNavmeshPath(player, goalPos);
			if (!plan.ok || plan.waypoints.empty()) {
				std::lock_guard lock(g_nav.mutex);
				g_nav.active = false;
				g_nav.state = NavState::Failed;
				g_nav.lastReason = plan.reason;
				a_outOk = false;
				a_outLines = {
					"state=failed",
					"reason=" + plan.reason,
					std::format("navMeshesLoaded={}", plan.navMeshesLoaded),
					std::format("astarExpanded={}", plan.astarExpanded),
				};
				return true;
			}

			const RE::NiPoint3 startPos = player->GetPosition();
			{
				std::lock_guard lock(g_nav.mutex);
				g_nav.active = true;
				g_nav.state = NavState::Moving;
				g_nav.speed = speed;
				g_nav.faceTarget = faceTarget;
				g_nav.arrivalRadius = arrivalRadius;
				g_nav.timeoutSeconds = timeoutSeconds;
				g_nav.targetRefId = refId;
				g_nav.rawGoal = goalPos;
				g_nav.snappedGoal = plan.snappedGoal;
				g_nav.waypoints = plan.waypoints;
				g_nav.waypointIndex = 0;
				g_nav.totalPathLength = plan.totalLength;
				g_nav.navMeshesLoaded = plan.navMeshesLoaded;
				g_nav.astarExpanded = plan.astarExpanded;
				g_nav.startedAt = std::chrono::steady_clock::now();
				g_nav.lastProgressAt = g_nav.startedAt;
				g_nav.lastProgressPos = startPos;
				g_nav.repathAttempts = 0;
				g_nav.lastReason = "moving";
			}

			const float approxUnitsPerSec = (speed == SpeedMode::Walk) ? 105.0f : (speed == SpeedMode::Sprint ? 520.0f : 370.0f);
			const float etaSeconds = plan.totalLength / approxUnitsPerSec;

			logger::info("[McpNav] start path: waypoints={}, len={:.1f} ({:.1f}m), speed={}, goal=({:.1f},{:.1f},{:.1f})",
				plan.waypoints.size(), plan.totalLength, plan.totalLength / 70.0f, SpeedModeName(speed),
				plan.snappedGoal.x, plan.snappedGoal.y, plan.snappedGoal.z);

			a_outOk = true;
			a_outLines = {
				"state=moving",
				std::format("speed={}", SpeedModeName(speed)),
				std::format("faceTarget={}", faceTarget ? 1 : 0),
				std::format("start={:.1f},{:.1f},{:.1f}", startPos.x, startPos.y, startPos.z),
				std::format("goal={:.1f},{:.1f},{:.1f}", goalPos.x, goalPos.y, goalPos.z),
				std::format("snappedGoal={:.1f},{:.1f},{:.1f}", plan.snappedGoal.x, plan.snappedGoal.y, plan.snappedGoal.z),
				std::format("waypoints={}", plan.waypoints.size()),
				std::format("pathLengthUnits={:.1f}", plan.totalLength),
				std::format("pathLengthMeters={:.2f}", plan.totalLength / 70.0f),
				std::format("etaSeconds={:.1f}", etaSeconds),
				std::format("navMeshesLoaded={}", plan.navMeshesLoaded),
				std::format("astarExpanded={}", plan.astarExpanded),
			};
			return true;
		}

		return false;
	}
}

#else

namespace McpNav
{
	void InstallHooks() {}
	void Cancel() {}
	bool IsActive() { return false; }
	void AppendStatusLines(std::vector<std::string>&) {}
	bool HandleNavCommand(const std::string&, const std::vector<std::string>&, bool&, std::vector<std::string>&)
	{
		return false;
	}
}

#endif
