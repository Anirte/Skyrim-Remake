#include "PerfStats.h"

#include <atomic>

namespace Host
{
	namespace Perf
	{
		namespace
		{
			std::mutex g_mutex;
			Snapshot g_snapshot;
			std::atomic<bool> g_statsEnabled = false;
		}

		void Publish(const Snapshot& a_snapshot)
		{
			std::scoped_lock lock(g_mutex);
			g_snapshot = a_snapshot;
		}

		Snapshot Get()
		{
			std::scoped_lock lock(g_mutex);
			return g_snapshot;
		}

		void SetStatsEnabled(bool a_enabled)
		{
			g_statsEnabled.store(a_enabled, std::memory_order_release);
		}

		bool StatsEnabled()
		{
			return g_statsEnabled.load(std::memory_order_acquire);
		}
	}
}
