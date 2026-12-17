// [remake] GPU virtual-address allocation history ring (see Utils/GpuVaTrace.h).

#include "Utils/GpuVaTrace.h"

#include "DeveloperSettings.h"
#include "Utils/GpuBreadcrumbs.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>

namespace
{
	using namespace GpuVaTrace;

	struct State
	{
		std::mutex mutex;
		std::unordered_map<std::string, uint64_t> ids;
		std::unordered_map<uint64_t, uint32_t> generations;
		uint64_t nextStableId = 1;
		std::array<VaRecord, kMaxRecords> ring{};
		uint64_t written = 0; // total records ever written; slot = index % kMaxRecords
	};

	State& GetState()
	{
		static State s;
		return s;
	}

	bool Enabled()
	{
		return DeveloperSettings::Get().gpuVaTrace;
	}

	void CopyName(char (&a_dst)[kNameChars], const char* a_src)
	{
		if (!a_src) {
			a_dst[0] = '\0';
			return;
		}
		std::snprintf(a_dst, sizeof(a_dst), "%s", a_src);
	}

	std::vector<VaRecord> SnapshotLocked(const State& a_state)
	{
		std::vector<VaRecord> out;
		const uint64_t count = a_state.written < kMaxRecords ? a_state.written : kMaxRecords;
		out.reserve(static_cast<size_t>(count));
		for (uint64_t i = 0; i < count; ++i) {
			const uint64_t index = a_state.written - count + i;
			out.push_back(a_state.ring[static_cast<size_t>(index % kMaxRecords)]);
		}
		return out;
	}
}

namespace GpuVaTrace
{
	const char* EventName(Event a_event)
	{
		switch (a_event) {
		case Event::Create: return "Create";
		case Event::Replace: return "Replace";
		case Event::Retire: return "Retire";
		case Event::Destroy: return "Destroy";
		default: return "Unknown";
		}
	}

	const char* KindName(Kind a_kind)
	{
		switch (a_kind) {
		case Kind::TopLevelAS: return "TLAS";
		case Kind::InstanceBuffer: return "InstanceBuffer";
		case Kind::BLAS: return "BLAS";
		case Kind::ClusterBatch: return "ClusterBatch";
		case Kind::Other: return "Other";
		default: return "Unknown";
		}
	}

	void Record(Event a_event, Kind a_kind, uint64_t a_stableId, uint32_t a_generation,
		const char* a_debugName, uint64_t a_baseVA, uint64_t a_size)
	{
		if (!Enabled())
			return;

		VaRecord rec{};
		rec.stableId = a_stableId;
		rec.generation = a_generation;
		rec.kind = a_kind;
		rec.event = a_event;
		CopyName(rec.debugName, a_debugName);
		rec.baseVA = a_baseVA;
		rec.size = a_size;
		rec.frame = GpuBreadcrumbs::FrameCounter().load(std::memory_order_relaxed);

		{
			auto& s = GetState();
			std::scoped_lock lock(s.mutex);
			s.ring[static_cast<size_t>(s.written % kMaxRecords)] = rec;
			++s.written;
		}

		logger::info("[VaTrace] ev={} kind={} id={} gen={} name='{}' va=0x{:X} size={} frame={}",
			EventName(rec.event), KindName(rec.kind), rec.stableId, rec.generation,
			rec.debugName, rec.baseVA, rec.size, rec.frame);
	}

	uint64_t StableId(const char* a_key)
	{
		if (!a_key || !*a_key)
			return 0;
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		auto it = s.ids.find(a_key);
		if (it != s.ids.end())
			return it->second;
		const uint64_t id = s.nextStableId++;
		s.ids.emplace(a_key, id);
		return id;
	}

	uint64_t StableIdForSlot(const char* a_baseKey, uint32_t a_slot)
	{
		char key[96]{};
		std::snprintf(key, sizeof(key), "%s.slot%u", a_baseKey ? a_baseKey : "", a_slot);
		return StableId(key);
	}

	uint32_t NextGeneration(uint64_t a_stableId)
	{
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		uint32_t& gen = s.generations[a_stableId];
		++gen;
		return gen;
	}

	uint32_t CurrentGeneration(uint64_t a_stableId)
	{
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		const auto it = s.generations.find(a_stableId);
		return it != s.generations.end() ? it->second : 0u;
	}

	std::vector<VaRecord> Snapshot()
	{
		auto& s = GetState();
		std::scoped_lock lock(s.mutex);
		return SnapshotLocked(s);
	}

	std::vector<VaRecord> FindOverlapping(uint64_t a_va, uint64_t a_size)
	{
		const uint64_t queryEnd = a_va + (a_size > 0 ? a_size : 1u);
		std::vector<VaRecord> out;
		for (const VaRecord& rec : Snapshot()) {
			if (rec.baseVA == 0 || rec.size == 0)
				continue;
			const uint64_t recEnd = rec.baseVA + rec.size;
			if (a_va < recEnd && queryEnd > rec.baseVA)
				out.push_back(rec);
		}
		return out;
	}

	void DumpHistory(const std::filesystem::path& a_dir, uint64_t a_frame)
	{
		std::vector<VaRecord> records;
		uint64_t totalWritten = 0;
		{
			auto& s = GetState();
			std::scoped_lock lock(s.mutex);
			records = SnapshotLocked(s);
			totalWritten = s.written;
		}

		std::error_code ec;
		if (!a_dir.empty())
			std::filesystem::create_directories(a_dir, ec);

		const std::filesystem::path path = a_dir / ("va_history_" + std::to_string(a_frame) + ".txt");
		std::ofstream file(path, std::ios::trunc);
		if (file.is_open()) {
			file << "# GpuVaTrace history frame=" << a_frame << " entries=" << records.size()
				 << " totalWritten=" << totalWritten << " capacity=" << kMaxRecords << "\n";
			file << "# columns: seq event kind stableId generation baseVA size frame name\n";
			for (size_t i = 0; i < records.size(); ++i) {
				const VaRecord& r = records[i];
				char line[256]{};
				std::snprintf(line, sizeof(line), "%zu %s %s %llu %u 0x%llX %llu %llu '%s'\n",
					i, EventName(r.event), KindName(r.kind),
					static_cast<unsigned long long>(r.stableId), r.generation,
					static_cast<unsigned long long>(r.baseVA),
					static_cast<unsigned long long>(r.size),
					static_cast<unsigned long long>(r.frame), r.debugName);
				file << line;
			}
			file.close();
			if (file)
				logger::info("[VaTrace] history dumped: '{}' ({} entries, totalWritten={})", path.string(), records.size(), totalWritten);
			else
				logger::error("[VaTrace] failed to write history file '{}'", path.string());
		} else {
			logger::error("[VaTrace] failed to open history file '{}'", path.string());
		}

		constexpr size_t kTail = 40;
		const size_t first = records.size() > kTail ? records.size() - kTail : 0;
		logger::error("[VaTrace] last {} entries (of {}, totalWritten={}):", records.size() - first, records.size(), totalWritten);
		for (size_t i = first; i < records.size(); ++i) {
			const VaRecord& r = records[i];
			logger::error("[VaTrace] [{}] ev={} kind={} id={} gen={} name='{}' va=0x{:X} size={} frame={}",
				i, EventName(r.event), KindName(r.kind), r.stableId, r.generation,
				r.debugName, r.baseVA, r.size, r.frame);
		}
	}
}
