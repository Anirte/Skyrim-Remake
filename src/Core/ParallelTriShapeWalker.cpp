#include "Core/ParallelTriShapeWalker.h"
#include "SceneGraph.h"

// [remake] TreeDiag helpers need plain string/char utilities.
#include <atomic>
#include <cctype>
#include <cstring>
#include <string>
#include "Core/Mesh/BaseMesh.h"
#include "Utils/Traversal.h"

// [remake] TreeDiag: budgeted counter shared with SceneGraph phases B/C.
std::atomic<int> g_treeDiagCount{ 0 };
// [remake] TreeDiag: separate budgets for the later stages (mesh init / per-frame update / BLAS).
std::atomic<int> g_treeDiagSkinned{ 0 };
std::atomic<int> g_treeDiagUpdate{ 0 };
std::atomic<int> g_treeDiagTlas{ 0 };
// [remake] TreeSteady: load-time TreeDiag spam disabled; the steady capture runs on ProbeArmed instead.
std::atomic<bool> g_treeDiagEnabled{ false };

namespace
{
	char TreeDiagLower(char c)
	{
		return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}

	bool TreeDiagContains(const std::string& haystack, const char* needle)
	{
		if (haystack.empty())
			return false;

		const size_t needleLen = std::strlen(needle);
		for (size_t i = 0; i + needleLen <= haystack.size(); ++i) {
			size_t j = 0;
			while (j < needleLen && TreeDiagLower(haystack[i + j]) == TreeDiagLower(needle[j]))
				++j;
			if (j == needleLen)
				return true;
		}

		return false;
	}

	std::string TreeDiagIdentity(RE::TESObjectREFR* a_refr)
	{
		std::string text;
		if (!a_refr)
			return text;

		const auto* base = a_refr->GetBaseObject();
		if (!base)
			return text;

		if (const char* editorID = base->GetFormEditorID(); editorID && *editorID)
			text += editorID;
		text += " ";
		if (const auto* model = base->As<RE::TESModel>(); model && model->GetModel())
			text += model->GetModel();

		return text;
	}
}

// [remake] TreeDiag: pine crown/trunk shapes only. Restricted to "TreePineForest" so the
// log always shows the :0 (trunk) and :1 (crown) pair together instead of generic pines.
bool IsTreePineDiagTarget(RE::TESObjectREFR* a_refr, RE::BSTriShape* a_bsTriShape)
{
	if (TreeDiagContains(TreeDiagIdentity(a_refr), "treepineforest"))
		return true;

	return a_bsTriShape && TreeDiagContains(a_bsTriShape->name.c_str(), "treepineforest");
}

// [remake] TreeDiag: name-only variant for stages that no longer have the refr/shape at hand
// (SkinnedMesh / BLASCluster see only BaseMesh::m_Name, which is derived from the shape name).
bool IsTreePineDiagName(const char* a_name)
{
	return a_name && TreeDiagContains(a_name, "treepineforest");
}

ParallelTriShapeWalker::ParallelTriShapeWalker(
	SceneGraph* a_sceneGraph,
	eastl::vector<eastl::pair<RE::NiAVObject*, RE::TESObjectREFR*>>* a_forkedChildren,
	RE::NiAVObject* a_firstPersonRoot)
	: m_SceneGraph(a_sceneGraph),
	  m_ForkedChildren(a_forkedChildren),
	  m_FirstPersonRoot(a_firstPersonRoot)
{
}

void ParallelTriShapeWalker::VisitLeaf(RE::BSTriShape* bsTriShape, RE::TESObjectREFR* refr, size_t workerIdx)
{
	if (!bsTriShape) {
		logger::critical("[PhaseA-DBG] VisitLeaf[{0}] was passed a NULL bsTriShape (refr={1:p})", workerIdx, static_cast<const void*>(refr));
		return;
	}

	auto* shaderProperty = Util::Adapter::GetShaderProperty(bsTriShape);
	if (shaderProperty) {
		const bool diagTarget = g_treeDiagEnabled.load(std::memory_order_relaxed) && IsTreePineDiagTarget(refr, bsTriShape);

		if (shaderProperty->alpha <= std::numeric_limits<float>::epsilon()) {
			// [remake] TreeDiag: pine dropped by the zero-alpha early return.
			if (diagTarget && g_treeDiagCount.fetch_add(1) < 20)
				logger::info("[TreeDiag] VisitLeaf drop alpha=0 shape='{}' refr='{}' flags=0x{:X}",
					bsTriShape->name.c_str(), TreeDiagIdentity(refr),
					shaderProperty->flags.underlying());
			return;
		}

		if (shaderProperty->flags.all(RE::BSShaderProperty::EShaderPropertyFlag::kRefraction)) {
			// [remake] TreeDiag: pine dropped by the kRefraction early return.
			if (diagTarget && g_treeDiagCount.fetch_add(1) < 20)
				logger::info("[TreeDiag] VisitLeaf drop refraction shape='{}' alpha={:.3f} flags=0x{:X}",
					bsTriShape->name.c_str(), shaderProperty->alpha,
					shaderProperty->flags.underlying());
			return;
		}
	}

	auto it = m_SceneGraph->m_Meshes.find(bsTriShape);
	if (it != m_SceneGraph->m_Meshes.end()) {
		auto mesh = it->second.get();
		m_SceneGraph->m_PerWorkerUpdateList[workerIdx].push_back({ mesh, refr });
		m_SceneGraph->m_PerWorkerCurrentVisible[workerIdx].push_back(mesh);
	} else {
		m_SceneGraph->m_PerWorkerCreateList[workerIdx].push_back({ bsTriShape, refr });
	}
}

void ParallelTriShapeWalker::ProcessSubtree(RE::NiAVObject* object, RE::TESObjectREFR* parentRefr, size_t workerIdx)
{
	Util::Traversal::SceneGraphTriShapes<false>(
		object,
		[this, workerIdx](RE::BSTriShape* bsTriShape, RE::TESObjectREFR* refr) {
			VisitLeaf(bsTriShape, refr, workerIdx);
		},
		parentRefr,
		m_FirstPersonRoot
	);
}

void ParallelTriShapeWalker::Walk(RE::NiAVObject* root)
{
	Util::Traversal::SceneGraphTriShapes<true>(
		root,
		[this](RE::BSTriShape* bsTriShape, RE::TESObjectREFR* refr) {
			// Leaves reached during the serial descent route to slot 0 (no concurrent writers;
			// the worker tasks haven't been dispatched yet).
			VisitLeaf(bsTriShape, refr, 0);
		},
		nullptr, // parentRefr
		m_FirstPersonRoot,
		[this](RE::NiNode* node, RE::TESObjectREFR* refr, const eastl::vector<RE::NiAVObject*>& portalChildren) {
			// Wide fan-out: record children for post-descent chunked parallel processing instead
			// of recursing. This is the deliberate granularity decision: forking 1:1 per child
			// (1,254 tasks in a typical frame) swamps the pool with mutex overhead; chunking here
			// keeps total pool tasks at exactly numWorkers, matching the existing Phase B pattern.
			auto& children = Util::Adapter::GetChildren(node);
			for (auto& child : children) {
				if (child) {
					m_ForkedChildren->push_back({ child.get(), refr });
				}
			}
			for (auto* child : portalChildren) {
				if (child) {
					m_ForkedChildren->push_back({ child, refr });
				}
			}
		}
	);
}
