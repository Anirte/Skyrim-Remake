#pragma once

#include "Constants.h"
#include "Types/RE/RE.h"
#include "Utils/Adapter.h"
#include "Utils/Traversal.h"

#include <eastl/vector.h>
#include <eastl/unordered_map.h>
#include <eastl/utility.h>
#include <memory>
#include <atomic>

class BaseMesh;
class SceneGraph;

// [remake] TreeDiag: shared, budgeted log counter for bare pine tri-shapes.
// Defined in ParallelTriShapeWalker.cpp and reused by SceneGraph phases B/C.
extern std::atomic<int> g_treeDiagCount;
extern std::atomic<int> g_treeDiagSkinned;
extern std::atomic<int> g_treeDiagUpdate;
extern std::atomic<int> g_treeDiagTlas;
// [remake] TreeSteady: master gate for the load-time TreeDiag stages; armed by the steady-state probe capture.
extern std::atomic<bool> g_treeDiagEnabled;

// [remake] TreeDiag: true when the shape belongs to a vanilla pine master
// (editor id / nif path / shape name contains "TreePine", case-insensitive).
bool IsTreePineDiagTarget(RE::TESObjectREFR* a_refr, RE::BSTriShape* a_bsTriShape);
bool IsTreePineDiagName(const char* a_name);

class ParallelTriShapeWalker
{
public:
	ParallelTriShapeWalker(
		SceneGraph* a_sceneGraph,
		eastl::vector<eastl::pair<RE::NiAVObject*, RE::TESObjectREFR*>>* a_forkedChildren,
		RE::NiAVObject* a_firstPersonRoot);

	// Routes a leaf into the per-worker buffer [workerIdx].
	void VisitLeaf(RE::BSTriShape* bsTriShape, RE::TESObjectREFR* refr, size_t workerIdx);

	// Walks a single subtree serially, routing leaves into per-worker buffer [workerIdx].
	void ProcessSubtree(RE::NiAVObject* object, RE::TESObjectREFR* parentRefr, size_t workerIdx);

	// Recursive top-down descent. Hit wide NiNodes will have their children appended to forkedChildren.
	void Walk(RE::NiAVObject* root);

private:
	SceneGraph* m_SceneGraph{ nullptr };
	eastl::vector<eastl::pair<RE::NiAVObject*, RE::TESObjectREFR*>>* m_ForkedChildren{ nullptr };
	RE::NiAVObject* m_FirstPersonRoot{ nullptr };
};
