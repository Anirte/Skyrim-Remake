#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

// [remake] Lightweight GPU virtual-address allocation history for post-mortem (device-lost)
// analysis. Records create/replace/retire/destroy events of the resources most relevant to an
// inline DXR traversal fault (TLAS ring slot handles, TLAS instance buffers, BLASes and cluster
// build output buffers). Thread-safe, bounded ring, controlled by [Diagnostics] GpuVaTrace=1.
namespace GpuVaTrace
{
	enum class Kind : uint8_t
	{
		TopLevelAS,
		InstanceBuffer,
		BLAS,
		ClusterBatch,
		Other,
	};

	enum class Event : uint8_t
	{
		Create,
		Replace,
		Retire,
		Destroy,
	};

	static constexpr uint32_t kMaxRecords = 2048;
	static constexpr size_t kNameChars = 64;

	struct VaRecord
	{
		uint64_t stableId = 0;
		uint32_t generation = 0;
		Kind kind = Kind::Other;
		Event event = Event::Create;
		char debugName[kNameChars] = {};
		uint64_t baseVA = 0;
		uint64_t size = 0;
		uint64_t frame = 0;
	};

	// Records one VA event. No-op when [Diagnostics] GpuVaTrace=0.
	void Record(Event a_event, Kind a_kind, uint64_t a_stableId, uint32_t a_generation,
		const char* a_debugName, uint64_t a_baseVA, uint64_t a_size);

	// Stable numeric id for a logical resource key (e.g. "TLAS.handle").
	uint64_t StableId(const char* a_key);
	uint64_t StableIdForSlot(const char* a_baseKey, uint32_t a_slot);

	// Monotonic generation counter per stable id (incremented on each allocation).
	uint32_t NextGeneration(uint64_t a_stableId);
	uint32_t CurrentGeneration(uint64_t a_stableId);

	// Chronological snapshot of the ring (oldest first).
	std::vector<VaRecord> Snapshot();

	// Returns every historical VaRecord whose [baseVA, baseVA + size) overlaps [a_va, a_va + a_size).
	std::vector<VaRecord> FindOverlapping(uint64_t a_va, uint64_t a_size = 1);

	// Writes the whole history to <a_dir>/va_history_<a_frame>.txt and logs the last 40 entries.
	void DumpHistory(const std::filesystem::path& a_dir, uint64_t a_frame);

	const char* EventName(Event a_event);
	const char* KindName(Kind a_kind);
}
