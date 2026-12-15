#pragma once

#include <d3d12.h>
#include <nvrhi/nvrhi.h>

#include "Renderer.h"
#include "Utils/DredMarkers.h"

// [remake] Explicit GPU barriers for acceleration structures. NVRHI's automatic state tracker
// leaves an accel struct in AccelStructWrite after a build; buildTopLevelAccelStructFromBuffer
// reads BLAS addresses from a GPU buffer and never inserts the write->read dependency for those
// BLASes, nor a write->read dependency on the TLAS before the first ray query dispatch.
namespace GpuBarriers
{
	inline void AccelStructBarrier(nvrhi::ICommandList* a_commandList, nvrhi::rt::IAccelStruct* a_accelStruct,
		D3D12_BARRIER_SYNC a_syncAfter, D3D12_BARRIER_ACCESS a_accessAfter)
	{
		if (!a_commandList || !a_accelStruct)
			return;
		auto* native = DredMarkers::NativeCommandList(a_commandList);
		auto* resource = static_cast<ID3D12Resource*>(a_accelStruct->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource));
		if (!native || !resource)
			return;

		// [remake] Legacy UAV barrier only. NVRHI command lists are recorded with legacy resource
		// barriers; mixing an Enhanced Barrier (ID3D12GraphicsCommandList7::Barrier) into the same
		// list is invalid and can hang the GPU on the RT queues. The DXR spec requires a UAV
		// barrier (on the accel-struct resource) between a build and any subsequent read/write.
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		barrier.UAV.pResource = resource;
		native->ResourceBarrier(1, &barrier);
		(void)a_syncAfter;
		(void)a_accessAfter;
	}

	// [remake] Global barrier equivalent to a legacy NULL UAV barrier: synchronizes all preceding
	// shader/accel-struct writes (bindless vertex/prev/dynamic/grass buffers written by compute,
	// BLAS builds) with subsequent TLAS builds and ray-query dispatches. Required because bindless
	// tables are invisible to NVRHI's automatic resource state tracking.
	inline void GlobalUavBarrier(nvrhi::ICommandList* a_commandList)
	{
		if (!a_commandList)
			return;
		auto* native = DredMarkers::NativeCommandList(a_commandList);
		if (!native)
			return;

		// [remake] Legacy NULL UAV barrier only (see AccelStructBarrier): an Enhanced global
		// barrier on a legacy-recorded NVRHI command list is invalid and can hang the GPU.

		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
		barrier.UAV.pResource = nullptr;
		native->ResourceBarrier(1, &barrier);
	}

	// BLAS build writes -> TLAS build reads the BLAS.
	inline void BlasBuildToTlasBuild(nvrhi::ICommandList* a_commandList, nvrhi::rt::IAccelStruct* a_blas)
	{
		AccelStructBarrier(a_commandList, a_blas,
			D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE,
			D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ);
	}

	// TLAS build writes -> ray query shader dispatch reads the TLAS.
	inline void TlasBuildToShaderRead(nvrhi::ICommandList* a_commandList, nvrhi::rt::IAccelStruct* a_tlas)
	{
		AccelStructBarrier(a_commandList, a_tlas,
			D3D12_BARRIER_SYNC_ALL_SHADING,
			D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ);
	}
}
