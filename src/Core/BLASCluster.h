#pragma once

#include "Core/Mesh/BaseMesh.h"
#include "Constants.h"

#include "Instance.hlsli"
#include "Light.hlsli"

#include <mutex>

class SceneGraph;
class BLASResource;

struct Light;

// Aggregates the geometry of all meshes belonging to a single owner (RE::TESObjectREFR) into one
// BLAS / one TLAS instance, to avoid many small overlapping AABBs. Meshes are referenced (weak_ptr)
// and owned by the SceneGraph registry. Null-owner meshes get a degenerate single-member cluster.
//
// The owner pointer is used only as a grouping key (never dereferenced). Transforms are captured in
// the traversal (while alive): the per-member local-to-owner is baked into each mesh's geometry descs,
// and the instance (owner-world) transform is cached here via SetInstanceTransform.
// [remake] TreeDiag: two-phase GPU readback of a pine live vertex buffer.
// Phase 1 copies live -> staging, phase 2 maps the staging buffer (which blocks on the copy
// fence) and decodes the first few vertex positions on the CPU.
struct TreeDiagReadback {
enum class Stage : uint8_t { Copy, Read };
std::string name;
uint16_t meshIndex = UINT16_MAX;
uint32_t vertexCount = 0;
uint32_t geometryEntries = 0;
uint32_t triangles = 0;
uint64_t vertexDescRaw = 0;
size_t copyBytes = 0;
// [remake] TreeSteady: 0 = interleaved live vertices, 1 = float4 animated positions, 2 = uint16 indices.
uint32_t kind = 0;
uint64_t srcOffset = 0;
Stage stage = Stage::Copy;
nvrhi::BufferHandle live;
nvrhi::BufferHandle staging;
};

class BLASCluster
{
protected:
	enum class BuildMode
	{
		Skip,
		Rebuild,
		Update
	};

	enum Flags
	{
		None = 0,
		Updatable = 1 << 0,
		Player = 1 << 1,
		TwoSided = 1 << 2,
		FrustumCulled = 1 << 3,
		Dynamic = 1 << 4,
		Water = 1 << 5,
		MergedInstance = 1 << 6
	};

	// [remake] Safe engine handle instead of a raw TESObjectREFR*: Skyrim can destroy the refr
	// (cell unload / quit) while a TTL-retained cluster is still updated by SceneGraph workers.
	// m_HasOwner keeps the orphan classification stable even if the handle no longer resolves.
	RE::ObjectRefHandle m_OwnerHandle{};
	bool m_HasOwner = false;

	eastl::vector<TreeDiagReadback> m_TreeDiagReadbacks;      // [remake] TreeDiag
	eastl::vector<std::string> m_TreeDiagReadbackKeys;        // [remake] TreeDiag

	eastl::vector<BaseMesh*> m_Members;
	eastl::hash_set<BaseMesh*> m_MemberSet;
	mutable std::mutex m_MemberMutex;

	std::vector<nvrhi::rt::GeometryDesc> m_GeometryDescs;

	eastl::vector<uint16_t> m_GeometrySlots;

	nvrhi::rt::AccelStructHandle m_BLAS;
	eastl::shared_ptr<BLASResource> m_BLASResource;

	eastl::string m_Name;

	float3x4 m_Transform = Constants::kIdentityTransform;
	float3x4 m_PrevTransform = Constants::kIdentityTransform;
	bool m_NeedsPrevInit = true;

	// Used to calculate instance light data
	RE::NiBound m_WorldBound;

	friend class SceneGraph;

	uint32_t m_UpdateCount = 0;
	uint64_t m_LastBuildFrame = Constants::INVALID_FRAME_INDEX;

	// TLAS instance slot, assigned during SceneGraph::Update population
	uint32_t m_InstanceIndex = 0;
public:
	// [remake] TreeSteady: TLAS instance slot assigned during population.
	uint32_t GetInstanceIndex() const { return m_InstanceIndex; }

	// [remake][RTXMG-Diag] read-only owner accessor for one-shot transform diagnostics.
	// Resolves through the engine handle so a destroyed refr yields nullptr instead of a dangling pointer.
	RE::TESObjectREFR* GetOwner() const
	{
		if (!m_OwnerHandle)
			return nullptr;
		auto ownerPtr = m_OwnerHandle.get();
		return ownerPtr.get();
	}
protected: 

	CESEAdapter::REX::EnumSet<Flags> m_Flags = Flags::None;

	CESEAdapter::REX::EnumSet<DirtyFlags> m_DirtyFlags = DirtyFlags::None;
	mutable std::mutex m_DirtyMutex;

	// [remake] Set by SceneGraph::Update when the per-frame static BLAS build budget defers this
	// cluster's rebuild; SceneGraph::BuildClusters skips it and keeps the dirty flags for next frame.
	bool m_BuildDeferredThisFrame = false;

	bool m_IsValid = false;

	virtual void UpdateTransform();
	BuildMode DetermineBuildMode(SceneGraph* sceneGraph, uint64_t frameIndex);

	void PromoteToDynamic(SceneGraph* sceneGraph);

	// [remake] Routes the dedicated BLAS that is about to be replaced or destroyed through the
	// BLASManager deferred-release queue (GPU fence), instead of dropping the handle immediately
	// while in-flight TLAS builds / traces may still reference it.
	void DeferReleaseDedicatedBLAS();

	nvrhi::rt::AccelStructDesc MakeDesc(BuildMode mode) const;

	void SetValid(bool valid) { m_IsValid = valid; }
public:
	explicit BLASCluster(RE::TESObjectREFR* owner);
	~BLASCluster();  // [remake] defers release of a dedicated BLAS behind the GPU fence

	// [remake] TreeDiag: two-phase readback driver, called once per SceneGraph::Update.
	void UpdateTreeDiagReadbacks(nvrhi::ICommandList* commandList);

	// [remake] TreeSteady: enqueue a one-shot GPU readback (copy now, map on a later frame).
	void QueueTreeDiagReadback(const char* name, uint16_t meshIndex, uint32_t vertexCount,
		uint64_t vertexDescRaw, uint32_t entries, uint32_t triangles,
		nvrhi::IBuffer* src, uint32_t kind, uint64_t srcOffset);

	void AddMember(BaseMesh* mesh);
	void RemoveMember(BaseMesh* mesh);

	const auto& GetMembers() const { return m_Members; }

	const eastl::shared_ptr<BLASResource>& GetBLASResource() const noexcept { return m_BLASResource; }
	nvrhi::rt::IAccelStruct* GetBLAS() const;

	inline bool IsPlayer() const { return m_Flags.all(Flags::Player); }

	void UpdateDirtyFlags(const DirtyFlags& meshDirtyFlags);

	// No live members remain.
	bool Empty() const;

	// Has visible meshes — valid only after Update() has been called this frame.
	bool Valid() const;

	// Rebuilds or refits the BLAS as needed (once per frame), pulling dirty state from its members.
	// [remake] Returns false when a static rebuild was deferred by the per-frame BLAS build budget;
	// in that case the dirty flags and m_LastBuildFrame are left untouched so the next frame retries.
	bool BuildUpdate(SceneGraph* sceneGraph, bool allowDefer = true);

	// [remake] Single publish predicate shared with SceneGraph instance counting: a cluster is only
	// published when it has a valid, address-bearing BLAS and a finite instance transform.
	[[nodiscard]] bool HasPublishableBlas() const;
	[[nodiscard]] bool HasFiniteTransform() const;
	// [remake] True when the next build is a full Rebuild (may allocate a new BLAS and is
	// throttled by the per-frame Rebuild budget). Refits (Update) and skips return false.
	[[nodiscard]] bool NeedsFullBlasRebuild() const;

	nvrhi::rt::InstanceDesc MakeInstanceDesc() const;
	uint64_t GetClusterBlasAddress() const;

	virtual uint32_t GetInstanceCount() const { return Valid() ? 1u : 0u; }

	virtual void AppendInstanceDescs(eastl::vector<nvrhi::rt::InstanceDesc>& outDescs) const;

	void SetInstanceIndex(uint32_t index) { m_InstanceIndex = index; }

	// Updates the cluster and returns the number of visible geometry entries.
	//
	// Phase G worker contract: Update() may be invoked concurrently for DISTINCT clusters by the scene
	// graph's thread pool. Implementations (and everything they reach) must therefore touch only
	// cluster-local state and internally thread-safe managers (MeshManager, etc.); shared SceneGraph
	// registries and light data are read-only for the duration of the phase. Membership is immutable
	// while Update() runs. Do not add unsynchronized writes to shared SceneGraph state here.
	virtual uint32_t Update();

	const auto& GetGeometrySlots() const { return m_GeometrySlots; }

	virtual void WriteInstanceData(uint32_t firstMesh, uint32_t meshCount, InstanceData* outInstances, float4* outBounds) const;
};
