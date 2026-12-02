#include "Mcp/McpBridge.h"

#include "DeveloperSettings.h"
#include "Scene.h"
#include "SceneGraph.h"
#include "Window/WindowActive.h"
#include "Host/Bootstrap.h"
#include "Host/D3D11On12.h"
#include "Host/PerfMenu.h"

#include "Types/RE/RE.h"

#if defined(SKYRIM)

#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <ctime>
#include <format>
#include <fstream>

namespace
{
	std::string JoinArgs(const std::vector<std::string>& a_args, std::size_t a_from = 0)
	{
		std::string result;
		for (std::size_t i = a_from; i < a_args.size(); ++i) {
			if (!result.empty()) {
				result += ' ';
			}
			result += a_args[i];
		}
		return result;
	}

	std::string SafeCString(const char* a_text)
	{
		return a_text ? std::string(a_text) : std::string();
	}
}

McpBridge& McpBridge::Get()
{
	static McpBridge instance;
	return instance;
}

void McpBridge::Initialize()
{
	if (m_Initialized) {
		return;
	}
	m_Initialized = true;

	const auto& developerSettings = DeveloperSettings::Get();
	if (!developerSettings.mcpEnabled) {
		logger::info("[MCP] bridge disabled by INI");
		return;
	}

	const auto logDirectory = logger::log_directory();
	if (!logDirectory) {
		logger::warn("[MCP] log directory unavailable, bridge not started");
		return;
	}

	m_RootDir = *logDirectory / "CERT_MCP";
	m_CommandDir = m_RootDir / "commands";
	m_ResponseDir = m_RootDir / "responses";
	m_StatusPath = m_RootDir / "status.txt";
	m_PollIntervalMs = developerSettings.mcpPollIntervalMs > 0 ? developerSettings.mcpPollIntervalMs : 100u;

	std::error_code ec;
	std::filesystem::create_directories(m_CommandDir, ec);
	std::filesystem::create_directories(m_ResponseDir, ec);
	if (ec) {
		logger::warn("[MCP] cannot create bridge directories under {}: {}", m_RootDir.string(), ec.message());
		return;
	}

	WriteLines(m_StatusPath, { "state=starting" });

	// Drop commands left over from a previous session: a command file can survive if the game
	// exited before deleting it (e.g. a queued quit), and the next launch would execute it.
	{
		std::error_code cleanupEc;
		for (auto it = std::filesystem::directory_iterator(m_CommandDir, cleanupEc);
			 !cleanupEc && it != std::filesystem::directory_iterator();
			 it.increment(cleanupEc)) {
			if (it->is_regular_file(cleanupEc)) {
				std::error_code removeEc;
				std::filesystem::remove(it->path(), removeEc);
			}
		}
	}

	m_Stop = false;
	m_Worker = std::thread([this]() { WorkerLoop(); });
	logger::info("[MCP] bridge started, dir={}", m_RootDir.string());
}

void McpBridge::WorkerLoop()
{
	while (!m_Stop.load()) {
		std::this_thread::sleep_for(std::chrono::milliseconds(m_PollIntervalMs));

		// One task at a time: keeps command order and bounds main-thread load.
		if (m_Pending.exchange(true)) {
			continue;
		}

		auto* taskInterface = SKSE::GetTaskInterface();
		if (!taskInterface) {
			m_Pending = false;
			continue;
		}

		taskInterface->AddTask([]() { McpBridge::Get().TickOnMainThread(); });
	}
}

void McpBridge::TickOnMainThread()
{
	// Poked every poll interval: installs the window subclass once the game window exists and
	// keeps the engine's "active" flags set (see Window/WindowActive.h).
	WindowActive::Tick();

	// Step 3 of dropping CS: when Community Shaders is absent, CERT initializes itself here.
	Host::Bootstrap::TryStart();

	WriteLines(m_StatusPath, BuildStatusLines());

	std::vector<std::filesystem::path> commands;
	std::error_code ec;
	for (auto it = std::filesystem::directory_iterator(m_CommandDir, ec);
		 !ec && it != std::filesystem::directory_iterator();
		 it.increment(ec)) {
		const auto& entry = *it;
		if (entry.is_regular_file(ec) && entry.path().extension() == ".txt") {
			commands.push_back(entry.path());
		}
	}

	if (!commands.empty()) {
		std::sort(commands.begin(), commands.end());

		std::string name;
		std::vector<std::string> args;
		const auto commandPath = commands.front();
		if (ReadCommandFile(commandPath, name, args)) {
			HandleCommand(name, args, commandPath);
		}
		std::error_code removeEc;
		std::filesystem::remove(commandPath, removeEc);
	}

	m_Pending = false;
}

bool McpBridge::ReadCommandFile(const std::filesystem::path& a_path, std::string& a_name, std::vector<std::string>& a_args) const
{
	std::ifstream in(a_path);
	if (!in) {
		return false;
	}

	a_args.clear();
	std::string line;
	if (!std::getline(in, a_name)) {
		return false;
	}
	while (std::getline(in, line)) {
		if (!line.empty()) {
			a_args.push_back(line);
		}
	}
	return !a_name.empty();
}

void McpBridge::WriteResponse(const std::filesystem::path& a_commandPath, bool a_ok, const std::vector<std::string>& a_lines) const
{
	std::vector<std::string> lines;
	lines.reserve(a_lines.size() + 1);
	lines.push_back(a_ok ? "ok" : "error");
	lines.insert(lines.end(), a_lines.begin(), a_lines.end());
	WriteLines(m_ResponseDir / a_commandPath.filename(), lines);
}

void McpBridge::WriteLines(const std::filesystem::path& a_path, const std::vector<std::string>& a_lines)
{
	std::ofstream out(a_path, std::ios::trunc);
	if (!out) {
		return;
	}
	for (const auto& line : a_lines) {
		out << line << '\n';
	}
}

std::vector<std::string> McpBridge::BuildStatusLines() const
{
	std::vector<std::string> lines;

	const auto now = std::chrono::system_clock::now().time_since_epoch();
	const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now).count();
	lines.push_back(std::format("time={}", seconds));

	auto* scene = Scene::GetSingleton();
	lines.push_back(std::format("mode={}", static_cast<int>(scene->m_Settings.GeneralSettings.Mode)));
	lines.push_back(std::format("rendererEnabled={}", scene->m_Settings.Enabled ? 1 : 0));

	auto* player = RE::PlayerCharacter::GetSingleton();
	RE::TESObjectCELL* cell = player ? player->GetParentCell() : nullptr;

	lines.push_back(std::format("inGame={}", (player && cell) ? 1 : 0));
	lines.push_back(std::format("cellID=0x{:08X}", cell ? cell->GetFormID() : 0u));
	lines.push_back(std::format("cellEditorID={}", cell ? SafeCString(cell->GetFormEditorID()) : std::string()));
	lines.push_back(std::format("cellName={}", cell ? SafeCString(cell->GetFullName()) : std::string()));
	lines.push_back(std::format("interior={}", (cell && cell->IsInteriorCell()) ? 1 : 0));

	if (player) {
		const auto position = player->GetPosition();
		lines.push_back(std::format("pos={:.1f},{:.1f},{:.1f}", position.x, position.y, position.z));
	}

	// Whether the game window is in the foreground: Skyrim stops presenting frames when it is
	// not focused, which otherwise looks like a hang in automated runs.
	const HWND foreground = ::GetForegroundWindow();
	const HWND gameWindow = reinterpret_cast<HWND>(RE::Main::GetSingleton() ? RE::Main::GetSingleton()->wnd : nullptr);
	lines.push_back(std::format("foreground={}", (foreground && gameWindow && foreground == gameWindow) ? 1 : 0));

	// Menus currently on screen. Automated runs use this to dismiss blocking popups (the
	// "dismiss_popups" command presses Enter for the focused dialog). IMenu has no name on the
	// flat build, so query the popup menus we care about by name.
	if (auto* ui = RE::UI::GetSingleton()) {
		static const char* kPopupMenus[] = {
			"MessageBoxMenu", "MCM", "Journal Menu", "Tween Menu", "LevelUp Menu",
			"RaceSex Menu", "Sleep/Wait Menu", "Training Menu", "Book Menu", "BarterMenu", "Mist Menu"
		};
		std::string menus;
		for (const char* menuName : kPopupMenus) {
			if (ui->IsMenuOpen(menuName)) {
				if (!menus.empty()) {
					menus += ',';
				}
				menus += menuName;
			}
		}
		lines.push_back(std::format("menus={}", menus));
		lines.push_back(std::format("pauseMenus={}", ui->numPausesGame));
	}

	if (auto* calendar = RE::Calendar::GetSingleton()) {
		lines.push_back(std::format("hour={:.2f}", calendar->GetHour()));
	}

	if (auto* sceneGraph = scene->GetSceneGraph()) {
		const auto& stats = sceneGraph->GetLightFrameStats();
		lines.push_back(std::format("lightsActive={}", stats.active));
		lines.push_back(std::format("lightsWritten={}", stats.written));
		lines.push_back(std::format("lightsTracked={}", stats.trackedLights));
		lines.push_back(std::format("activeLights={}", stats.activeLights));
		lines.push_back(std::format("activeShadowLights={}", stats.activeShadowLights));
		lines.push_back(std::format("slotlessShadow={}", stats.slotlessShadow));
		lines.push_back(std::format("wouldFilter={}", stats.wouldFilter));
		// Data that Community Shaders supplies in its mode. Zero/absent values here explain a dark
		// frame in bootstrap mode (see DROP_CS_PLAN.md).
		lines.push_back(std::format("lightIntensityAvg={:.3f}", stats.intensityAvg));
		lines.push_back(std::format("lightIntensityMax={:.3f}", stats.intensityMax));
		lines.push_back(std::format("lightRadiusAvg={:.0f}", stats.radiusAvg));
		lines.push_back(std::format("materials={}", sceneGraph->GetMaterialCount()));
		lines.push_back(std::format("meshes={}", static_cast<std::uint32_t>(sceneGraph->GetDirectMeshes().size())));
		lines.push_back(std::format("instances={}", static_cast<std::uint32_t>(sceneGraph->GetOwnerClusters().size() + sceneGraph->GetOrphanClusters().size())));
		lines.push_back(std::format("skyHemi={}", scene->GetSkyHemiTexture() ? 1 : 0));
		lines.push_back(std::format("lightCellID=0x{:08X}", stats.cellFormID));
		lines.push_back(std::format("updateLightsMs={:.3f}", stats.updateLightsMs));
	}

	return lines;
}

void McpBridge::HandleCommand(const std::string& a_name, const std::vector<std::string>& a_args, const std::filesystem::path& a_commandPath)
{
	auto* scene = Scene::GetSingleton();

	if (a_name == "ping" || a_name == "status") {
		WriteResponse(a_commandPath, true, BuildStatusLines());
		return;
	}

	if (a_name == "console") {
		const std::string command = JoinArgs(a_args);
		if (command.empty()) {
			WriteResponse(a_commandPath, false, { "reason=empty command" });
			return;
		}
		RE::Console::ExecuteCommand(command.c_str());
		WriteResponse(a_commandPath, true, { "executed=" + command });
		return;
	}

	if (a_name == "coc" || a_name == "goto") {
		const std::string cell = JoinArgs(a_args);
		if (cell.empty()) {
			WriteResponse(a_commandPath, false, { "reason=empty cell" });
			return;
		}
		const std::string command = "coc " + cell;
		RE::Console::ExecuteCommand(command.c_str());
		WriteResponse(a_commandPath, true, { "executed=" + command });
		return;
	}

	if (a_name == "set_time" || a_name == "time") {
		const std::string hour = JoinArgs(a_args);
		if (hour.empty()) {
			WriteResponse(a_commandPath, false, { "reason=empty hour" });
			return;
		}
		const std::string command = "set gamehour to " + hour;
		RE::Console::ExecuteCommand(command.c_str());
		WriteResponse(a_commandPath, true, { "executed=" + command });
		return;
	}

	if (a_name == "weather") {
		const std::string weather = JoinArgs(a_args);
		if (weather.empty()) {
			WriteResponse(a_commandPath, false, { "reason=empty weather" });
			return;
		}
		const std::string command = "fw " + weather;
		RE::Console::ExecuteCommand(command.c_str());
		WriteResponse(a_commandPath, true, { "executed=" + command });
		return;
	}

	if (a_name == "dump_lights") {
		if (auto* sceneGraph = scene->GetSceneGraph()) {
			sceneGraph->RequestLightDump();
			WriteResponse(a_commandPath, true, { "requested=1", std::format("cellID=0x{:08X}", sceneGraph->GetLightFrameStats().cellFormID) });
		} else {
			WriteResponse(a_commandPath, false, { "reason=no scene graph" });
		}
		return;
	}

	if (a_name == "light_stats") {
		if (auto* sceneGraph = scene->GetSceneGraph()) {
			const auto& stats = sceneGraph->GetLightFrameStats();
			WriteResponse(a_commandPath, true, {
				std::format("cellID=0x{:08X}", stats.cellFormID),
				std::format("active={}", stats.active),
				std::format("written={}", stats.written),
				std::format("tracked={}", stats.trackedLights),
				std::format("activeLights={}", stats.activeLights),
				std::format("activeShadowLights={}", stats.activeShadowLights),
				std::format("slotlessShadow={}", stats.slotlessShadow),
				std::format("wouldFilter={}", stats.wouldFilter),
				std::format("truncated={}", stats.truncated),
				std::format("updateLightsMs={:.3f}", stats.updateLightsMs),
			});
		} else {
			WriteResponse(a_commandPath, false, { "reason=no scene graph" });
		}
		return;
	}

	if (a_name == "screenshot") {
		// Vanilla console command; writes ScreenShot<N>.png next to SkyrimSE.exe.
		RE::Console::ExecuteCommand("screenshot");
		WriteResponse(a_commandPath, true, { "executed=screenshot" });
		return;
	}

	if (a_name == "save_load" || a_name == "load") {
		const std::string saveName = JoinArgs(a_args);
		if (saveName.empty()) {
			WriteResponse(a_commandPath, false, { "reason=empty save name" });
			return;
		}
		const std::string command = "load " + saveName;
		RE::Console::ExecuteCommand(command.c_str());
		WriteResponse(a_commandPath, true, { "executed=" + command });
		return;
	}

	if (a_name == "key" || a_name == "click" || a_name == "dismiss_popups") {
		// Minimal input injection so unattended runs can press "OK" on mod announcements.
		// Messages go to the game window directly, so they work even while it is unfocused.
		auto* main = RE::Main::GetSingleton();
		const HWND window = reinterpret_cast<HWND>(main ? main->wnd : nullptr);
		if (!window) {
			WriteResponse(a_commandPath, false, { "no game window" });
			return;
		}

		auto postKey = [window](std::uint32_t a_vk) {
			::PostMessageW(window, WM_KEYDOWN, a_vk, 0);
			::PostMessageW(window, WM_KEYUP, a_vk, 0);
		};

		if (a_name == "key") {
			const auto vk = a_args.empty() ? VK_RETURN : static_cast<std::uint32_t>(std::atoi(a_args.front().c_str()));
			postKey(vk);
			WriteResponse(a_commandPath, true, { std::format("key={}", vk) });
			return;
		}

		if (a_name == "click") {
			RECT client{};
			::GetClientRect(window, &client);
			const int x = a_args.size() > 0 ? std::atoi(a_args[0].c_str()) : client.right / 2;
			const int y = a_args.size() > 1 ? std::atoi(a_args[1].c_str()) : client.bottom / 2;
			const LPARAM position = MAKELPARAM(x, y);
			::PostMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, position);
			::PostMessageW(window, WM_LBUTTONUP, 0, position);
			WriteResponse(a_commandPath, true, { std::format("click={},{}", x, y) });
			return;
		}

		// dismiss_popups: Enter is what Skyrim message boxes accept for their default button.
		postKey(VK_RETURN);
		WriteResponse(a_commandPath, true, { "dismissed=enter" });
		return;
	}

	if (a_name == "force_active") {
		// Pretend the window is active (iteration testing helper; also available via [Window] ForceActive).
		const std::string value = a_args.empty() ? std::string("1") : a_args.front();
		const bool enabled = std::atoi(value.c_str()) != 0;
		DeveloperSettings::Get().forceWindowActive = enabled;
		if (enabled) {
			WindowActive::Init();
		}
		WriteResponse(a_commandPath, true, { std::format("force_active={}", enabled ? 1 : 0) });
		return;
	}

	if (a_name == "lights_filter" || a_name == "unlimited_shadows") {
		// Test hook: toggle the iteration-1 light behaviour without restarting the game so an
		// A/B run can switch between filtered and unfiltered frames in one session.
		const std::string value = a_args.empty() ? std::string("1") : a_args.front();
		const bool enabled = std::atoi(value.c_str()) != 0;
		auto& developerSettings = DeveloperSettings::Get();
		if (a_name == "lights_filter") {
			developerSettings.filterFakeLights = enabled;
		} else {
			developerSettings.unlimitedShadowLights = enabled;
		}
		WriteResponse(a_commandPath, true, { std::format("{}={}", a_name, enabled ? 1 : 0) });
		return;
	}

	if (a_name == "set_mode") {
		// Test hook: switch the renderer mode without touching the Community Shaders UI.
		// 0 = None, 1 = GlobalIllumination, 2 = PathTracing, 3 = Debug.
		const std::string value = a_args.empty() ? std::string() : a_args.front();
		if (value.empty()) {
			WriteResponse(a_commandPath, false, { "reason=empty mode" });
			return;
		}
		const int mode = std::atoi(value.c_str());
		Settings settings = scene->m_Settings;
		settings.GeneralSettings.Mode = static_cast<Mode>(mode);
		scene->UpdateSettings(settings);
		WriteResponse(a_commandPath, true, { std::format("mode={}", mode) });
		return;
	}

	if (a_name == "ptfeat") {
		// Toggle a path-tracing feature cache at runtime: ptfeat / <ReSTIRGI|Sharc|NRD> / <0|1>.
		if (a_args.size() < 2) {
			WriteResponse(a_commandPath, false, { "reason=usage: ptfeat <name> <0|1>" });
			return;
		}
		std::string name = a_args[0];
		for (auto& character : name) {
			character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
		}
		const bool enabled = std::atoi(a_args[1].c_str()) != 0;
		Settings settings = scene->m_Settings;
		if (name == "restirgi") {
			settings.ReSTIRGI.Enabled = enabled;
		} else if (name == "sharc") {
			settings.SHaRCSettings.Enabled = enabled;
		} else if (name == "nrd") {
			settings.GeneralSettings.Denoiser = enabled ? Denoiser::NRD_Relax : Denoiser::None;
		} else {
			WriteResponse(a_commandPath, false, { std::format("reason=unknown feature {}", name) });
			return;
		}
		scene->UpdateSettings(settings);
		WriteResponse(a_commandPath, true, { std::format("{}={}", name, enabled ? 1 : 0) });
		return;
	}

	if (a_name == "set") {
		// Remote control of the in-game menu settings: "set <name> <value>".
		if (a_args.size() < 2) {
			WriteResponse(a_commandPath, false, { "reason=usage: set <name> <value>" });
			return;
		}
		const double value = std::atof(a_args[1].c_str());
		if (Host::PerfMenu::SetSettingByName(a_args[0], value)) {
			WriteResponse(a_commandPath, true, { std::format("set={}", a_args[0]), std::format("value={}", a_args[1]) });
		} else {
			WriteResponse(a_commandPath, false, { "reason=unknown setting " + a_args[0] });
		}
		return;
	}

	if (a_name == "settings") {
		WriteResponse(a_commandPath, true, Host::PerfMenu::DescribeSettings());
		return;
	}

	if (a_name == "menu") {
		const bool visible = a_args.empty() ? true : std::atoi(a_args.front().c_str()) != 0;
		Host::PerfMenu::SetMenuVisible(visible);
		WriteResponse(a_commandPath, true, { std::format("menuvisible={}", visible ? 1 : 0) });
		return;
	}

	if (a_name == "overlay") {
		const std::string name = a_args.empty() ? std::string("perf") : a_args[0];
		const bool enabled = a_args.size() < 2 ? true : std::atoi(a_args[1].c_str()) != 0;
		Host::PerfMenu::SetOverlayEnabled(name, enabled);
		WriteResponse(a_commandPath, true, { std::format("{}={}", name, enabled ? 1 : 0) });
		return;
	}

	if (a_name == "debugtarget") {
		// Debug: 0 = path tracing, 1..N = draw that engine render target instead.
		const std::string value = a_args.empty() ? std::string("0") : a_args.front();
		const int index = std::atoi(value.c_str());
		Host::D3D11On12::SetDebugEngineTarget(index);
		WriteResponse(a_commandPath, true, { std::format("debugtarget={}", index) });
		return;
	}

	if (a_name == "skipimagespace") {
		const std::string value = a_args.empty() ? std::string("1") : a_args.front();
		const bool enabled = std::atoi(value.c_str()) != 0;
		DeveloperSettings::Get().skipImagespace = enabled;
		WriteResponse(a_commandPath, true, { std::format("skipimagespace={}", enabled ? 1 : 0) });
		return;
	}

	if (a_name == "quit") {
		// Graceful shutdown: the game polls this flag at the end of its main loop and then
		// saves/exits the same way the "Quit" menu entry does. Delete our command file first,
		// otherwise the next game session would pick it up and quit immediately.
		{
			std::error_code removeEc;
			std::filesystem::remove(a_commandPath, removeEc);
		}
		WriteResponse(a_commandPath, true, { "executed=Main::quitGame" });
		if (auto* main = RE::Main::GetSingleton()) {
			main->GetRuntimeData().quitGame = true;
		} else {
			RE::Console::ExecuteCommand("qqq");
		}
		return;
	}

	WriteResponse(a_commandPath, false, { "reason=unknown command " + a_name });
}

#else  // FALLOUT4 / other games: no remote control bridge

McpBridge& McpBridge::Get()
{
	static McpBridge instance;
	return instance;
}

void McpBridge::Initialize()
{
	m_Initialized = true;
	logger::info("[MCP] bridge is only implemented for Skyrim");
}

void McpBridge::WorkerLoop() {}
void McpBridge::TickOnMainThread() {}
void McpBridge::HandleCommand(const std::string&, const std::vector<std::string>&, const std::filesystem::path&) {}
bool McpBridge::ReadCommandFile(const std::filesystem::path&, std::string&, std::vector<std::string>&) const { return false; }
void McpBridge::WriteResponse(const std::filesystem::path&, bool, const std::vector<std::string>&) const {}
void McpBridge::WriteLines(const std::filesystem::path&, const std::vector<std::string>&) {}
std::vector<std::string> McpBridge::BuildStatusLines() const { return {}; }

#endif
