#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

// File-based remote control for automated testing.
//
// An external MCP server writes command files into Documents/.../SKSE/CERT_MCP/commands,
// a background thread picks them up and posts a tiny task to the game's main thread,
// the command is executed there (console commands, light dumps, quit) and a response file
// is written into .../responses. A status snapshot is rewritten a few times per second so
// the outside tool knows whether the game is alive and where the player is.
//
// Text protocol (kept deliberately dumb, so a crash cannot lose more than one command):
//   command file : first line = command name, following lines = arguments
//   response file: first line = "ok" or "error", following lines = "key=value"
class McpBridge
{
public:
	static McpBridge& Get();

	void Initialize();

	// [remake] Capture the MCP observe payload from a menu hotkey (main thread only).
	// Written to CERT_MCP/responses/hotkey_observe.txt.
	void TriggerHotkeyObserve() const;

	// [remake] Stops and joins the polling thread. The instance is a function-local static, so this
	// runs at process exit; without it the joinable m_Worker would call std::terminate().
	~McpBridge();

private:
	void WorkerLoop();
	void TickOnMainThread();
	void HandleCommand(const std::string& a_name, const std::vector<std::string>& a_args, const std::filesystem::path& a_commandPath);

	bool ReadCommandFile(const std::filesystem::path& a_path, std::string& a_name, std::vector<std::string>& a_args) const;
	void WriteResponse(const std::filesystem::path& a_commandPath, bool a_ok, const std::vector<std::string>& a_lines) const;
	static void WriteLines(const std::filesystem::path& a_path, const std::vector<std::string>& a_lines);
	std::vector<std::string> BuildStatusLines() const;

	std::filesystem::path m_RootDir;
	std::filesystem::path m_CommandDir;
	std::filesystem::path m_ResponseDir;
	std::filesystem::path m_StatusPath;

	bool m_Initialized = false;
	std::atomic<bool> m_Pending{ false };
	std::atomic<bool> m_Stop{ false };
	std::uint32_t m_PollIntervalMs = 100;
	std::thread m_Worker;
};
