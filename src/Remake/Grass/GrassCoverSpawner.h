#pragma once

#include "nvrhi/nvrhi.h"
#include "Types/RE/RE.h"
#include "framework/DescriptorTableManager.h"

#include <EASTL/vector.h>
#include <EASTL/string.h>
#include <mutex>
#include <unordered_map>

// [remake][grasscover] GPU grass cover: 4 near + 2 mid LOD static 3D BLAS archetypes (no baked wind phases)
// and a compute spawner that plants up to 107520 tufts (65536 + 25600 + 16384 Ring 2) by
// ray-querying the previous frame SceneTLAS. The spawner owns a raw D3D12_RAYTRACING_INSTANCE_DESC buffer that TopLevelAS appends
// to its own instance buffer, so nothing is read back to the CPU.
class GrassCoverSpawner
{
public:
	static constexpr uint32_t kMaxInstances = 107520;
	static constexpr uint32_t kRing0Instances = 65536;
	static constexpr uint32_t kRing1Instances = 25600;
	static constexpr uint32_t kRing2Instances = 16384;
	static constexpr uint32_t kTemplateCount = 6;
	static constexpr uint32_t kInstanceIdBase = 0x800000u;
	static constexpr uint32_t kPaletteSlots = 8;
	static constexpr uint32_t kExclusionGridSize = 128;
	static constexpr uint32_t kExclusionCellCount = kExclusionGridSize * kExclusionGridSize;
	static constexpr float kExclusionCellStep = 48.0f;
	static constexpr uint32_t kMaxTrampleActors = 16;

	static GrassCoverSpawner* GetSingleton();

	// True when the user setting is on and the templates/pipeline exist.
	bool IsActive() const { return m_Active; }
	// The setting alone (templates may still be missing on the very first frames).
	static bool WantsGrassCover();

	// Builds the templates/pipeline on first use.
	void EnsureInitialized(nvrhi::ICommandList* a_commandList);

	// Dispatches the spawner against a previously built scene TLAS.
	void Execute(nvrhi::ICommandList* a_commandList, nvrhi::rt::IAccelStruct* a_sceneTlas);

	// Instance descs are written by the compute shader (fixed count, masked-out entries are inert).
	nvrhi::IBuffer* GetInstanceBuffer() const { return m_InstanceBuffer; }
	nvrhi::IBuffer* GetMetaBuffer() const { return m_MetaBuffer; }
	// Always returns a valid buffer (creates the pool on demand for the shading binding set).
	nvrhi::IBuffer* GetMetaBuffer(nvrhi::IDevice* a_device);
	uint32_t GetInstanceCount() const { return (m_Active && m_HasSpawned) ? kMaxInstances : 0u; }

	// Palette: the material offset and tint of a real grass material, fed by MergedInstanceMesh.
	void RegisterGrassMaterial(uint32_t a_materialOffset, const char* a_name);

private:
	void BuildTemplates(nvrhi::ICommandList* a_commandList);
	void BuildPipeline();
	bool CreateBuffers();
	void UpdateExclusionMap(nvrhi::ICommandList* a_commandList, const float3& a_eye);
	void RebuildStaticExclusion(int32_t a_originX, int32_t a_originY, uint32_t& a_outPreferredTriCount);

	uint32_t PickPaletteSlot(const char* a_name);

	bool m_Active = false;
	bool m_HasSpawned = false;
	bool m_Initialized = false;

	nvrhi::BufferHandle m_InstanceBuffer;
	nvrhi::BufferHandle m_MetaBuffer;
	nvrhi::BufferHandle m_ConstantBuffer;
	nvrhi::BufferHandle m_ExclusionBuffer;
	nvrhi::IBuffer* m_BoundCascade0 = nullptr;
	nvrhi::IBuffer* m_BoundCascade1 = nullptr;

	nvrhi::rt::AccelStructHandle m_Templates[kTemplateCount];
	nvrhi::BufferHandle m_TemplateVertexBuffers[kTemplateCount];
	nvrhi::BufferHandle m_TemplateIndexBuffers[kTemplateCount];
	DescriptorHandle m_TemplateVertexHandles[kTemplateCount];
	DescriptorHandle m_TemplateIndexHandles[kTemplateCount];
	uint32_t m_TemplateSlot[kTemplateCount] = {};
	uint32_t m_TemplateVertexSlot[kTemplateCount] = {};
	uint32_t m_TemplateIndexSlot[kTemplateCount] = {};

	nvrhi::ShaderHandle m_ComputeShader;
	nvrhi::BindingLayoutHandle m_BindingLayout;
	nvrhi::BindingSetHandle m_BindingSet;
	nvrhi::ComputePipelineHandle m_ComputePipeline;
	nvrhi::rt::IAccelStruct* m_BoundTlas = nullptr;
	uint64_t m_ClusterTriMapVersion = 0;

	float4 m_PaletteColors[kPaletteSlots] = {};
	uint32_t m_PaletteMaterial = 0;
	uint32_t m_PaletteCount = 0;
	uint32_t m_PaletteOffsets[kPaletteSlots] = {};
	eastl::string m_PaletteNames[kPaletteSlots] = {};
	std::mutex m_PaletteMutex;

	float4 m_PrevWindDir{ 1.0f, 0.0f, 0.0f, 0.0f };
	bool m_HasPrevWind = false;

	std::vector<float> m_StaticExclusion;
	int32_t m_ExclusionOriginX = 0;
	int32_t m_ExclusionOriginY = 0;
	RE::TESObjectCELL* m_ExclusionLastCell = nullptr;
	bool m_HasExclusionOrigin = false;
	uint32_t m_ExclusionCheckCounter = 0;
	uint32_t m_LastPreferredTriCount = 0;

	std::unordered_map<uint32_t, float4> m_PrevTrampleActorMap;
};
