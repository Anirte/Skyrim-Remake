#include "Mcp/McpBridge.h"

#include "DeveloperSettings.h"
#include "Scene.h"
#include "SceneGraph.h"
#include "Window/WindowActive.h"
#include "Host/Bootstrap.h"
#include "Host/D3D11On12.h"
#include "Host/PerfMenu.h"
#include "Host/PerfStats.h"
#include "ShaderCache.h"
#include "Renderer.h"
#include "Renderer/RenderGraph.h"
#include "Pass/Raytracing/PathTracing.h"

#include "Types/RE/RE.h"

#if defined(SKYRIM)

#include <algorithm>
#include <cmath>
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

	// MCP-side gameplay pause (bridge "pause" command). Independent of PerfMenu's own pause: the
	// engine keeps rendering frames, only the simulation freezes, so the idle/vanity camera cannot
	// kick in while an automated session is not testing anything.
	bool g_mcpPaused = false;

	// Telemetry for the survival-prompt auto-answer, so an automated run can tell whether the dialog
	// ever appeared and how it was resolved.
	std::string g_lastSurvivalAnswer;
	std::uint32_t g_survivalAnswers = 0;

	bool IsInMenuOrLoading()
	{
		if (auto* ui = RE::UI::GetSingleton()) {
			return ui->IsMenuOpen(RE::MainMenu::MENU_NAME) ||
				ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) ||
				ui->IsMenuOpen(RE::FaderMenu::MENU_NAME);
		}
		return true;
	}

	void ReleaseMcpPause()
	{
		if (!g_mcpPaused) {
			return;
		}
		if (auto* ui = RE::UI::GetSingleton()) {
			if (ui->numPausesGame > 0) {
				--ui->numPausesGame;
			}
		}
		g_mcpPaused = false;
	}

	// The engine counts PlayerCamera::idleTimer down while the player stands still and then switches
	// to the orbiting vanity camera. Resetting the countdown every bridge tick keeps the normal view.
	void ResetIdleCameraTimer()
	{
		if (auto* camera = RE::PlayerCamera::GetSingleton()) {
			camera->GetRuntimeData2().idleTimer = 0.0f;
			camera->GetRuntimeData2().allowAutoVanityMode = false;
		}
	}

	// ---------------------------------------------------------------------------
	// Camera aiming helpers (scan_refs / look_at).
	//
	// Convention (matches the render adapter, see Utils/Adapter.cpp): the columns of
	// NiCamera::world.rotate are [forward, up, right], so forward = column0.
	// yawDeg is the compass heading of the view: 0 = +Y (north), +90 = +X (east);
	// pitchDeg > 0 looks up.
	constexpr float kPi = 3.14159265358979f;

	float WrapDeg180(float a_deg)
	{
		while (a_deg > 180.0f) a_deg -= 360.0f;
		while (a_deg < -180.0f) a_deg += 360.0f;
		return a_deg;
	}

	RE::NiPoint3 CameraForward()
	{
		if (auto* camera = RE::Main::WorldRootCamera()) {
			const auto& r = camera->world.rotate;
			return RE::NiPoint3(r.entry[0][0], r.entry[1][0], r.entry[2][0]);
		}
		return RE::NiPoint3(0.0f, 1.0f, 0.0f);
	}

	RE::NiPoint3 CameraPosition()
	{
		if (auto* camera = RE::Main::WorldRootCamera()) {
			return camera->world.translate;
		}
		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			return player->GetPosition();
		}
		return RE::NiPoint3();
	}

	void AimAngles(const RE::NiPoint3& a_from, const RE::NiPoint3& a_to, float& a_yawDeg, float& a_pitchDeg)
	{
		const RE::NiPoint3 d = a_to - a_from;
		const float horiz = std::sqrt(d.x * d.x + d.y * d.y);
		a_yawDeg = std::atan2(d.x, d.y) * 180.0f / kPi;
		a_pitchDeg = std::atan2(d.z, horiz) * 180.0f / kPi;
	}

	// CPU visibility helpers (scan_refs / scan_water): terrain height + Havok LOS pick.

	bool IsUnderground(const RE::NiPoint3& a_point)
	{
		auto* tes = RE::TES::GetSingleton();
		if (!tes) {
			return false;
		}
		float landZ = 0.0f;
		if (tes->GetLandHeight(a_point, landZ)) {
			return a_point.z < landZ - 2.0f;
		}
		return false;
	}

	bool HasLineOfSightFromCamera(const RE::NiPoint3& a_camPos, const RE::NiPoint3& a_target)
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* cell = player ? player->GetParentCell() : nullptr;
		auto* world = cell ? cell->GetbhkWorld() : nullptr;
		if (!world) {
			return true;
		}

		RE::NiPoint3 dir = a_target - a_camPos;
		const float len = dir.Length();
		if (len < 40.0f) {
			return true;
		}
		dir *= 1.0f / len;

		auto* hkp = world->GetWorld2();
		if (!hkp) {
			return true;
		}

		const float scale = RE::bhkWorld::GetWorldScale();
		const RE::NiPoint3 from = a_camPos + dir * 20.0f;
		const RE::NiPoint3 fromHk = from * scale;
		const RE::NiPoint3 toHk = a_target * scale;

		RE::bhkPickData pick;
		pick.rayInput.from = RE::hkVector4(fromHk);
		pick.rayInput.to = RE::hkVector4(toHk);
		pick.ray = RE::hkVector4(toHk - fromHk);
		pick.rayInput.enableShapeCollectionFilter = false;
		{
			RE::BSReadLockGuard lock(world->worldLock);
			hkp->CastRay(pick.rayInput, pick.rayOutput);
		}

		return !pick.rayOutput.HasHit() || pick.rayOutput.hitFraction >= 0.94f;
	}

	// Native camera aiming: set actor heading/looking AND the active camera state.
	// Do NOT overwrite WorldRootCamera->local.rotate here: the parent camera node already
	// carries the actor/camera-state rotation, so writing local.rotate doubles the angles.
	std::vector<std::string> LookAt(float a_yawDeg, float a_pitchDeg)
	{
		ResetIdleCameraTimer();
		a_yawDeg = WrapDeg180(a_yawDeg);
		a_pitchDeg = std::clamp(a_pitchDeg, -85.0f, 85.0f);

		const float yawRad = a_yawDeg * kPi / 180.0f;
		const float pitchRad = a_pitchDeg * kPi / 180.0f;

		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			player->SetHeading(yawRad);
			player->SetLooking(-pitchRad);
		}
		if (auto* cam = RE::PlayerCamera::GetSingleton()) {
			cam->GetRuntimeData2().yaw = yawRad;
			if (cam->currentState) {
				if (cam->currentState->id == RE::CameraState::kFirstPerson) {
					auto* fps = static_cast<RE::FirstPersonState*>(cam->currentState.get());
					fps->sittingRotation = 0.0f;
				} else if (cam->currentState->id == RE::CameraState::kThirdPerson) {
					auto* tps = static_cast<RE::ThirdPersonState*>(cam->currentState.get());
					tps->targetYaw = yawRad;
					tps->currentYaw = yawRad;
					tps->freeRotation = RE::NiPoint2(0.0f, -pitchRad);
				}
			}
		}

		return {
			std::format("yawDeg={:.2f}", a_yawDeg),
			std::format("pitchDeg={:.2f}", a_pitchDeg),
			std::format("yawRad={:.4f}", yawRad),
			std::format("pitchRad={:.4f}", pitchRad),
			"method=native (actor+PlayerCamera)",
		};
	}

	// ---------------------------------------------------------------------------
	// Message-box auto-answer (the "Survival Mode?" prompt blocks unattended save loads).
	//
	// Skyrim consumes the keyboard in DirectInput/raw input, so the WM_KEYDOWN messages posted by the
	// `key`/`dismiss_popups` commands never reach the game — only the Scaleform menu sees its own
	// input. So answer the dialog from the inside instead: CommonLibSSE-NG exposes the engine's
	// message-box queue, and MessageBoxMenu::SelectOption pops the current message, hides the menu
	// and runs the dialog's own IMessageBoxCallback — exactly what a click on the button does.
	//
	// Encoding caveat: the dialog strings come back in the ANSI codepage of the game's UI language
	// (CP1251 for the Russian localisation), while this source file is UTF-8 and the project compiles
	// without /utf-8. A literal Cyrillic string here is therefore not guaranteed to be in either
	// encoding, so every pattern below is spelled out as explicit bytes for both encodings.
	std::string ToLowerCopy(std::string_view a_text)
	{
		std::string result;
		result.reserve(a_text.size());
		for (const char ch : a_text) {
			result.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + 32) : ch);
		}
		return result;
	}

	// "survival" in English, plus "выживан" in the two encodings the dialog can arrive in.
	bool IsSurvivalPrompt(const std::string& a_lowerBody)
	{
		static constexpr std::string_view kPatterns[] = {
			"survival"sv,
			"\xe2\xfb\xe6\xe8\xe2\xe0\xed"sv,               // CP1251
			"\xd0\xb2\xd1\x8b\xd0\xb6\xd0\xb8\xd0\xb2\xd0\xb0\xd0\xbd"sv, // UTF-8
		};
		for (const auto& pattern : kPatterns) {
			if (a_lowerBody.find(pattern) != std::string::npos) {
				return true;
			}
		}
		return false;
	}

	// "No" / "Нет" (both encodings). Matched as a whole label, so a button that merely mentions the
	// word is not clicked.
	bool IsDeclineLabel(const std::string& a_lowerLabel)
	{
		static constexpr std::string_view kLabels[] = {
			"no"sv,
			"no, thanks"sv,
			"no thanks"sv,
			"\xed\xe5\xf2"sv,                               // CP1251 "нет"
			"\xd0\xbd\xd0\xb5\xd1\x82"sv,                   // UTF-8 "нет"
			"\xed\xe5\xf2, \xf1\xef\xe0\xf1\xe8\xe1\xe0"sv, // CP1251 "нет, спасибо"
			"\xd0\xbd\xd0\xb5\xd1\x82, \xd1\x81\xd0\xbf\xd0\xb0\xd1\x81\xd0\xb8\xd0\xb1\xd0\xb0"sv, // UTF-8
		};
		for (const auto& label : kLabels) {
			if (a_lowerLabel == label) {
				return true;
			}
		}
		return false;
	}

	// Answers the survival-mode prompt with "No". Returns what happened, or an empty string when the
	// dialog on screen is not the survival prompt (never auto-click a foreign message box). The
	// vanilla prompt is [Yes, No], so if the decline label is not recognised (another UI language)
	// the last button is taken — for this dialog the right-hand button is always the refusal.
	std::string AutoAnswerSurvivalPrompt()
	{
		auto* data = RE::MessageBoxMenu::GetCurrentMessageBoxData();
		if (!data) {
			return {};
		}

		const std::string lowerBody = ToLowerCopy(SafeCString(data->bodyText.c_str()));
		if (!IsSurvivalPrompt(lowerBody)) {
			return {};
		}

		const auto count = static_cast<std::int32_t>(data->buttonText.size());
		if (count <= 0) {
			return std::format("survival prompt has no buttons");
		}

		std::int32_t chosen = count - 1;  // fallback: right-hand button
		const char* how = "last button";
		for (std::int32_t index = 0; index < count; ++index) {
			const auto& button = data->buttonText[static_cast<std::size_t>(index)];
			if (IsDeclineLabel(ToLowerCopy(SafeCString(button.c_str())))) {
				chosen = index;
				how = "decline label";
				break;
			}
		}

		RE::MessageBoxMenu::SelectOption(chosen);
		return std::format("answered button {} of {} as {}", chosen, count, how);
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

	ResetIdleCameraTimer();

	// Never hold the MCP pause across a loading screen or the main menu (same rule as PerfMenu).
	if (g_mcpPaused && IsInMenuOrLoading()) {
		ReleaseMcpPause();
	}

	// The survival-mode dialog appears while a save is loading and blocks the game for unattended
	// runs, so refuse it as soon as the bridge sees it.
	if (DeveloperSettings::Get().mcpAutoAnswerSurvival) {
		if (const auto answer = AutoAnswerSurvivalPrompt(); !answer.empty()) {
			logger::info("[MCP] survival prompt: {}", answer);
			g_lastSurvivalAnswer = answer;
			g_survivalAnswers++;
		}
	}

	// Backend metrics for MCP without an overlay or a screenshot: keep per-pass CPU/GPU timings
	// flowing while the game renders (Host::Perf::Publish only runs with timings enabled).
	Host::Perf::SetStatsEnabled(true);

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
	lines.push_back(std::format("paused={}", g_mcpPaused ? 1 : 0));
	lines.push_back(std::format("survivalAnswers={}", g_survivalAnswers));
	if (!g_lastSurvivalAnswer.empty()) {
		lines.push_back(std::format("lastSurvivalAnswer={}", g_lastSurvivalAnswer));
	}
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

	auto* graph = Renderer::GetSingleton() ? Renderer::GetSingleton()->GetRenderGraph() : nullptr;
	auto* pt = graph ? graph->GetPass<Pass::PathTracing>() : nullptr;
	lines.push_back(std::format("probeActive={}", (pt && pt->IsProbeActive()) ? 1 : 0));

	return lines;
}

void McpBridge::HandleCommand(const std::string& a_name, const std::vector<std::string>& a_args, const std::filesystem::path& a_commandPath)
{
	auto* scene = Scene::GetSingleton();

	if (a_name == "ping" || a_name == "status") {
		WriteResponse(a_commandPath, true, BuildStatusLines());
		return;
	}

	if (a_name == "perf_stats") {
		// Backend performance counters: the same Perf::Snapshot the in-game overlay draws, so
		// automated measurements never need to read numbers off a screenshot. Optional first
		// argument enables/disables timing collection (left on by the bridge tick).
		if (!a_args.empty()) {
			Host::Perf::SetStatsEnabled(std::atoi(a_args.front().c_str()) != 0);
		}
		const auto snapshot = Host::Perf::Get();
		std::vector<std::string> lines{
			std::format("valid={}", snapshot.valid ? 1 : 0),
			std::format("statsEnabled={}", Host::Perf::StatsEnabled() ? 1 : 0),
			std::format("frameIndex={}", snapshot.frameIndex),
			std::format("frameGpuMs={:.3f}", snapshot.frameGpuMs),
			std::format("frameCpuMs={:.3f}", snapshot.frameCpuMs),
			std::format("gpuFps={:.1f}", snapshot.frameGpuMs > 0.0f ? 1000.0f / snapshot.frameGpuMs : 0.0f),
			std::format("bounces={}", snapshot.bounces),
			std::format("spp={}", snapshot.samplesPerPixel),
			std::format("denoiser={}", snapshot.denoiser),
			std::format("lightsActive={}", snapshot.lightsActive),
			std::format("lightsWritten={}", snapshot.lightsWritten),
			std::format("shadowLights={}", snapshot.shadowLights),
			std::format("updateLightsMs={:.3f}", snapshot.updateLightsMs),
		};
		float totalCpu = 0.0f;
		float totalGpu = 0.0f;
		for (const auto& pass : snapshot.passes) {
			totalCpu += pass.cpuMs;
			totalGpu += pass.gpuMs;
			// key=value with the pass name inside the key: "pass.PathTracing=10.213|0.512" (GPU|CPU ms).
			lines.push_back(std::format("pass.{}={:.3f}|{:.3f}", pass.name, pass.gpuMs, pass.cpuMs));
		}
		lines.push_back(std::format("passesTotalGpuMs={:.3f}", totalGpu));
		lines.push_back(std::format("passesTotalCpuMs={:.3f}", totalCpu));

		const auto tm = Host::D3D11On12::GetToneMapTelemetry();
		lines.push_back(std::format("tmAvgLuma={:.4f}", tm.avgLuminance));
		lines.push_back(std::format("tmTargetEV={:.2f}", tm.targetEV));
		lines.push_back(std::format("tmAdaptedEV={:.2f}", tm.adaptedEV));
		lines.push_back(std::format("tmGain={:.2f}", tm.appliedExposure));
		lines.push_back(std::format("tmMode={}", tm.tonemapMode));
		lines.push_back(std::format("tmAutoExposure={}", tm.autoExposure ? 1 : 0));

		const auto warmup = Host::Bootstrap::GetWarmupProgress();
		lines.push_back(std::format("warmupActive={}", warmup.active ? 1 : 0));
		lines.push_back(std::format("warmupFinished={}", warmup.finished ? 1 : 0));
		lines.push_back(std::format("warmupCompleted={}", warmup.completed));
		lines.push_back(std::format("warmupTotal={}", warmup.total));
		lines.push_back(std::format("warmupBgActive={}", warmup.bgActive ? 1 : 0));
		lines.push_back(std::format("warmupBgCompleted={}", warmup.bgCompleted));
		lines.push_back(std::format("warmupBgTotal={}", warmup.bgTotal));
		lines.push_back(std::format("warmupElapsedSeconds={:.1f}", warmup.elapsedSeconds));
		lines.push_back(std::format("warmupCurrent={}", warmup.currentLabel));
		WriteResponse(a_commandPath, true, lines);
		return;
	}

	if (a_name == "shader_stats") {
		// Backend shader-cache/warmup counters (session totals), straight from ShaderCache.
		ShaderCache::Stats stats{};
		ShaderCache::GetStats(stats);
		const auto warmup = Host::Bootstrap::GetWarmupProgress();
		WriteResponse(a_commandPath, true, {
			std::format("memoryHits={}", stats.memoryHits),
			std::format("diskHits={}", stats.diskHits),
			std::format("preprocessRuns={}", stats.preprocessRuns),
			std::format("compiles={}", stats.compiles),
			std::format("preprocessMs={:.1f}", stats.preprocessMs),
			std::format("compileMs={:.1f}", stats.compileMs),
			std::format("warmupActive={}", warmup.active ? 1 : 0),
			std::format("warmupFinished={}", warmup.finished ? 1 : 0),
			std::format("warmupCompleted={}", warmup.completed),
			std::format("warmupTotal={}", warmup.total),
			std::format("warmupBgActive={}", warmup.bgActive ? 1 : 0),
			std::format("warmupBgCompleted={}", warmup.bgCompleted),
			std::format("warmupBgTotal={}", warmup.bgTotal),
			std::format("warmupElapsedSeconds={:.1f}", warmup.elapsedSeconds),
			std::format("warmupCurrent={}", warmup.currentLabel),
		});
		return;
	}

	if (a_name == "pause") {
		// Freeze the simulation while automated work is not testing the game (frames keep rendering).
		// "pause 1" only pauses during active gameplay, never MainMenu/LoadingMenu; "pause 0" resumes.
		const bool want = a_args.empty() ? true : std::atoi(a_args.front().c_str()) != 0;
		std::string reason;
		if (want && !g_mcpPaused) {
			if (Host::PerfMenu::IsVisible()) {
				reason = "menu open (PerfMenu already pauses the game)";
			} else if (IsInMenuOrLoading()) {
				reason = "main menu or loading screen";
			} else if (auto* ui = RE::UI::GetSingleton()) {
				++ui->numPausesGame;
				g_mcpPaused = true;
			}
		} else if (!want) {
			ReleaseMcpPause();
		}
		std::vector<std::string> lines{ std::format("paused={}", g_mcpPaused ? 1 : 0) };
		if (!reason.empty()) {
			lines.push_back("reason=" + reason);
		}
		WriteResponse(a_commandPath, true, lines);
		return;
	}

	if (a_name == "nudge_camera") {
		// Anti-idle nudge for external keep-alives: reset the vanity-camera countdown and rotate the
		// view by one small step (default 0.02 rad, alternating direction; optional argument = radians,
		// sign selects the side). Position is untouched, so framing stays the same for screenshots.
		ResetIdleCameraTimer();

		static bool s_nudgeLeft = true;
		const float magnitude = a_args.empty() ? 0.02f : std::fabs(static_cast<float>(std::atof(a_args.front().c_str())));
		const float delta = magnitude * (s_nudgeLeft ? 1.0f : -1.0f);
		s_nudgeLeft = !s_nudgeLeft;

		bool moved = false;
		if (auto* camera = RE::Main::WorldRootCamera()) {
			// Same transform the render adapter reads (world.rotate columns are [-forward, up, right]).
			// Pre-multiplying a Z rotation yaws the view around the world vertical axis in both first
			// and third person, whatever pitch/roll the camera currently has.
			RE::NiMatrix3 yaw;
			yaw.MakeZRotation(delta);
			camera->local.rotate = yaw * camera->local.rotate;
			camera->world.rotate = yaw * camera->world.rotate;
			moved = true;
		}

		// Keep the player heading in sync so the engine does not interpolate the view back on the
		// next camera update (third person derives the camera from the actor angles).
		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			if (player->GetParentCell()) {
				RE::NiPoint3 angle = player->GetAngle();
				angle.z += delta;
				player->SetAngle(angle);
				moved = true;
			}
		}

		WriteResponse(a_commandPath, true, {
			std::format("nudged={}", moved ? 1 : 0),
			std::format("deltaRad={:.4f}", delta),
			"idleTimer=0",
		});
		return;
	}

	if (a_name == "scan_refs") {
		const float radius = a_args.empty() ? 2000.0f : static_cast<float>(std::atof(a_args.front().c_str()));
		const std::string filter = a_args.size() > 1 ? ToLowerCopy(a_args[1]) : std::string();
		const bool showAll = a_args.size() > 2 && a_args[2] == "1";

		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* tes = RE::TES::GetSingleton();
		if (!player || !tes || !player->GetParentCell()) {
			WriteResponse(a_commandPath, false, { "reason=not in game" });
			return;
		}

		const RE::NiPoint3 camPos = CameraPosition();
		const RE::NiPoint3 fwd = CameraForward();
		const float viewYaw = std::atan2(fwd.x, fwd.y) * 180.0f / kPi;

		struct Entry
		{
			float dist;
			bool visible;
			std::string line;
			std::string haystack;
		};
		std::vector<Entry> entries;

		tes->ForEachReferenceInRange(player, radius, [&](RE::TESObjectREFR* a_ref) {
			if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted() || a_ref == player) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			auto* base = a_ref->GetBaseObject();
			if (!base) {
				return RE::BSContainer::ForEachResult::kContinue;
			}

			RE::NiPoint3 target = a_ref->GetPosition();
			std::string rootName;
			float boundRadius = 0.0f;
			if (auto* ni = a_ref->Get3D()) {
				rootName = ni->name.c_str() ? ni->name.c_str() : "";
				if (ni->worldBound.radius > 0.0f) {
					target = ni->worldBound.center;
					boundRadius = ni->worldBound.radius;
				}
			}

			std::string nif;
			if (auto* model = base->As<RE::TESModel>()) {
				if (const char* m = model->GetModel())
					nif = m;
			}

			const char* editorID = a_ref->GetFormEditorID();
			const char* name = a_ref->GetDisplayFullName();
			const char* baseEditorID = base->GetFormEditorID();
			const char* baseName = base->GetName();
			const auto formType = base->GetFormType();
			const std::string formTypeName(magic_enum::enum_name(formType));

			float yawDeg = 0.0f, pitchDeg = 0.0f;
			AimAngles(camPos, target, yawDeg, pitchDeg);
			float dist = (target - camPos).Length();
			float relYaw = WrapDeg180(yawDeg - viewYaw);

			const bool underground = IsUnderground(target);
			bool occluded = !HasLineOfSightFromCamera(camPos, target);
			if (occluded && boundRadius > 50.0f) {
				RE::NiPoint3 raised = target;
				raised.z += boundRadius * 0.4f;
				if (!IsUnderground(raised) && HasLineOfSightFromCamera(camPos, raised)) {
					occluded = false;
					target = raised;
					AimAngles(camPos, target, yawDeg, pitchDeg);
					dist = (target - camPos).Length();
					relYaw = WrapDeg180(yawDeg - viewYaw);
				}
			}
			const char* visTag = underground ? " UNDERGROUND" : (occluded ? " OCCLUDED" : "");

			Entry e;
			e.dist = dist;
			e.visible = !underground && !occluded;
			e.line = std::format("ref 0x{:08X} d={:.0f} yaw={:.1f} pitch={:.1f} relYaw={:.1f} type={} editor={} name={} base={} baseName={} nif={} root3d={}{}",
				a_ref->GetFormID(), dist, yawDeg, pitchDeg, relYaw, formTypeName,
				editorID ? editorID : "", name ? name : "",
				baseEditorID ? baseEditorID : "", baseName ? baseName : "", nif, rootName, visTag);
			e.haystack = ToLowerCopy(std::string(editorID ? editorID : "") + " " + (name ? name : "") + " " +
				(baseEditorID ? baseEditorID : "") + " " + (baseName ? baseName : "") + " " + nif + " " + formTypeName);
			entries.push_back(std::move(e));
			return RE::BSContainer::ForEachResult::kContinue;
		});

		std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.dist < b.dist; });

		std::vector<std::string> lines;
		lines.push_back(std::format("radius={:.0f}", radius));
		lines.push_back(std::format("camPos={:.1f},{:.1f},{:.1f}", camPos.x, camPos.y, camPos.z));
		lines.push_back(std::format("viewYawDeg={:.1f}", viewYaw));
		lines.push_back(std::format("scanned={}", entries.size()));
		lines.push_back(std::format("mode={}", showAll ? "all" : "visible-only"));
		std::size_t shown = 0;
		for (const auto& e : entries) {
			if (!showAll && !e.visible)
				continue;
			if (!filter.empty() && e.haystack.find(filter) == std::string::npos)
				continue;
			if (shown >= 60)
				break;
			lines.push_back(e.line);
			logger::info("[ScanRefs] {}", e.line);
			++shown;
		}
		lines.push_back(std::format("shown={}", shown));
		WriteResponse(a_commandPath, true, lines);
		return;
	}

	if (a_name == "look_at") {
		if (a_args.size() < 2) {
			WriteResponse(a_commandPath, false, { "reason=usage: look_at <yawDeg> <pitchDeg>" });
			return;
		}
		const float yaw = static_cast<float>(std::atof(a_args[0].c_str()));
		const float pitch = static_cast<float>(std::atof(a_args[1].c_str()));
		auto lines = LookAt(yaw, pitch);
		for (const auto& l : lines)
			logger::info("[LookAt] {}", l);
		WriteResponse(a_commandPath, true, lines);
		return;
	}

	if (a_name == "look_at_ref") {
		if (a_args.empty()) {
			WriteResponse(a_commandPath, false, { "reason=usage: look_at_ref <hexFormID>" });
			return;
		}
		const auto id = static_cast<RE::FormID>(std::strtoul(a_args.front().c_str(), nullptr, 16));
		auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
		if (!ref) {
			WriteResponse(a_commandPath, false, { std::format("reason=ref 0x{:08X} not found", id) });
			return;
		}
		RE::NiPoint3 target = ref->GetPosition();
		float boundRadius = 0.0f;
		if (auto* ni = ref->Get3D()) {
			if (ni->worldBound.radius > 0.0f) {
				target = ni->worldBound.center;
				boundRadius = ni->worldBound.radius;
			}
		}
		const RE::NiPoint3 camPos = CameraPosition();
		bool visible = !IsUnderground(target) && HasLineOfSightFromCamera(camPos, target);
		if (!visible && boundRadius > 0.0f) {
			RE::NiPoint3 raised = target;
			raised.z += boundRadius * 0.4f;
			if (!IsUnderground(raised) && HasLineOfSightFromCamera(camPos, raised)) {
				target = raised;
				visible = true;
			}
		}
		float yawDeg = 0.0f, pitchDeg = 0.0f;
		AimAngles(camPos, target, yawDeg, pitchDeg);
		auto lines = LookAt(yawDeg, pitchDeg);
		lines.push_back(std::format("target=0x{:08X}", id));
		lines.push_back(std::format("targetPos={:.1f},{:.1f},{:.1f}", target.x, target.y, target.z));
		lines.push_back(std::format("visible={}", visible ? 1 : 0));
		WriteResponse(a_commandPath, true, lines);
		return;
	}

	if (a_name == "scan_water") {
		const float radius = a_args.empty() ? 3000.0f : static_cast<float>(std::atof(a_args.front().c_str()));

		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* tes = RE::TES::GetSingleton();
		auto* waterScene = Scene::GetSingleton();
		auto* sg = waterScene ? waterScene->GetSceneGraph() : nullptr;
		if (!player || !tes || !player->GetParentCell() || !sg) {
			WriteResponse(a_commandPath, false, { "reason=not in game or no SceneGraph" });
			return;
		}

		const RE::NiPoint3 camPos = CameraPosition();
		const RE::NiPoint3 fwd = CameraForward();
		const float viewYaw = std::atan2(fwd.x, fwd.y) * 180.0f / kPi;

		struct WaterCandidate
		{
			float dist;
			std::string line;
		};
		std::vector<WaterCandidate> found;
		std::size_t surfaces = 0, rejectedUnder = 0, rejectedOccl = 0;

		auto testSurface = [&](const std::string& label, const RE::NiPoint3& center, float boundRadius) {
			if (boundRadius <= 0.0f)
				return;
			const float horizDist = std::sqrt(
				(center.x - camPos.x) * (center.x - camPos.x) +
				(center.y - camPos.y) * (center.y - camPos.y));
			if (horizDist - boundRadius > radius)
				return;
			++surfaces;

			const float surfaceZ = center.z;
			for (int iy = 0; iy < 5; ++iy) {
				for (int ix = 0; ix < 5; ++ix) {
					RE::NiPoint3 pt(
						center.x + (ix / 4.0f * 2.0f - 1.0f) * boundRadius * 0.8f,
						center.y + (iy / 4.0f * 2.0f - 1.0f) * boundRadius * 0.8f,
						surfaceZ);
					const RE::NiPoint3 d = pt - camPos;
					const float dist = d.Length();
					if (dist > radius)
						continue;

					float landZ = 0.0f;
					const bool hasLand = tes->GetLandHeight(pt, landZ);
					if (hasLand && pt.z < landZ + 1.0f) {
						++rejectedUnder;
						continue;
					}
					RE::NiPoint3 probePt = pt;
					probePt.z += 2.0f;
					if (!HasLineOfSightFromCamera(camPos, probePt)) {
						++rejectedOccl;
						continue;
					}

					float yawDeg = 0.0f, pitchDeg = 0.0f;
					AimAngles(camPos, pt, yawDeg, pitchDeg);
					WaterCandidate c;
					c.dist = dist;
					c.line = std::format("water d={:.0f} yaw={:.1f} pitch={:.1f} relYaw={:.1f} pt={:.0f},{:.0f},{:.0f} waterZ={:.0f} landZ={:.0f} clearance={:.0f} src={}",
						dist, yawDeg, pitchDeg, WrapDeg180(yawDeg - viewYaw),
						pt.x, pt.y, pt.z, pt.z, hasLand ? landZ : 0.0f,
						hasLand ? pt.z - landZ : 9999.0f, label);
					found.push_back(std::move(c));
				}
			}
		};

		for (const auto& [tri, mesh] : sg->GetDirectMeshes()) {
			if (!mesh || !mesh->GetMaterial())
				continue;
			auto* data = mesh->GetMaterial()->GetData();
			if (!data || data->Type != MaterialBase::Type::Water)
				continue;
			const auto& bound = mesh->GetWorldBound();
			testSurface(std::string("mesh:") + mesh->GetName().c_str(), bound.center, bound.radius);
		}

		tes->ForEachReferenceInRange(player, radius, [&](RE::TESObjectREFR* a_ref) {
			if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
				return RE::BSContainer::ForEachResult::kContinue;
			auto* base = a_ref->GetBaseObject();
			if (!base)
				return RE::BSContainer::ForEachResult::kContinue;
			std::string nif;
			if (auto* model = base->As<RE::TESModel>()) {
				if (const char* m = model->GetModel())
					nif = m;
			}
			const bool isWaterType = base->GetFormType() == RE::FormType::Water;
			std::string rootName;
			if (auto* ni = a_ref->Get3D())
				rootName = SafeCString(ni->name.c_str());
			const std::string haystack = ToLowerCopy(nif + " " + SafeCString(a_ref->GetFormEditorID()) + " " + rootName);
			if (!isWaterType && haystack.find("water") == std::string::npos)
				return RE::BSContainer::ForEachResult::kContinue;
			RE::NiPoint3 center = a_ref->GetPosition();
			float boundRadius = 64.0f;
			if (auto* ni = a_ref->Get3D()) {
				if (ni->worldBound.radius > 0.0f) {
					center = ni->worldBound.center;
					boundRadius = ni->worldBound.radius;
				}
			}
			testSurface(std::format("ref:0x{:08X}", a_ref->GetFormID()), center, boundRadius);
			return RE::BSContainer::ForEachResult::kContinue;
		});

		std::sort(found.begin(), found.end(), [](const WaterCandidate& a, const WaterCandidate& b) { return a.dist < b.dist; });

		std::vector<std::string> lines;
		lines.push_back(std::format("radius={:.0f}", radius));
		lines.push_back(std::format("camPos={:.1f},{:.1f},{:.1f}", camPos.x, camPos.y, camPos.z));
		lines.push_back(std::format("viewYawDeg={:.1f}", viewYaw));
		lines.push_back(std::format("surfaces={} rejectedUnderground={} rejectedOccluded={} visiblePoints={}",
			surfaces, rejectedUnder, rejectedOccl, found.size()));
		const std::size_t shown = std::min<std::size_t>(found.size(), 15);
		for (std::size_t i = 0; i < shown; ++i) {
			lines.push_back(found[i].line);
			logger::info("[ScanWater] {}", found[i].line);
		}
		lines.push_back(std::format("shown={}", shown));
		WriteResponse(a_commandPath, true, lines);
		return;
	}

	if (a_name == "probe") {
		const float seconds = a_args.empty() ? 5.0f : static_cast<float>(std::atof(a_args.front().c_str()));
		auto* graph = Renderer::GetSingleton() ? Renderer::GetSingleton()->GetRenderGraph() : nullptr;
		auto* pt = graph ? graph->GetPass<Pass::PathTracing>() : nullptr;
		if (!pt) {
			WriteResponse(a_commandPath, false, { "reason=no PathTracing pass (Mode != PathTracing?)" });
			return;
		}
		pt->TriggerProbe(seconds > 0.0f ? seconds : 5.0f);
		WriteResponse(a_commandPath, true, {
			std::format("probeActive={}", pt->IsProbeActive() ? 1 : 0),
			std::format("seconds={:.1f}", seconds),
			"log=CreationEngineRaytracing.log [Probe]",
		});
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

		// dismiss_popups: Skyrim reads the keyboard in DirectInput, so WM_KEYDOWN never reaches the
		// Scaleform menus. Answer a message box through its own button callback instead (decline
		// label first, else the last/right button — Enter would activate the *default* button, which
		// for the survival prompt is "Yes"). Non-message-box dialogs still get the posted Enter.
		if (auto* messageData = RE::MessageBoxMenu::GetCurrentMessageBoxData()) {
			const auto count = static_cast<std::int32_t>(messageData->buttonText.size());
			std::int32_t chosen = count > 0 ? count - 1 : 0;
			for (std::int32_t index = 0; index < count; ++index) {
				const auto& button = messageData->buttonText[static_cast<std::size_t>(index)];
				if (IsDeclineLabel(ToLowerCopy(SafeCString(button.c_str())))) {
					chosen = index;
					break;
				}
			}
			if (count > 0) {
				RE::MessageBoxMenu::SelectOption(chosen);
				WriteResponse(a_commandPath, true, { std::format("dismissed=messagebox button {} of {}", chosen, count) });
				return;
			}
		}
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
