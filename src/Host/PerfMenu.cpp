#include "PerfMenu.h"
#include "Core/ClusterManager.h"
#include "Mcp/TestHarness.h"
#include "Mcp/McpBridge.h"
#include "Pass/Utility/Atmosphere.h" // [remake]

#include "Bootstrap.h"
#include "D3D11On12.h"
#include "DeveloperSettings.h"
#include "PerfStats.h"
#include "ShaderPerf.h"
#include "Scene.h"
#include "Renderer.h"
#include "Renderer/RenderGraph.h"
#include "Pass/Raytracing/PathTracing.h"

#include <unordered_map>

#include "RE/B/ButtonEvent.h"
#include "RE/I/InputEvent.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <locale>
#include <sstream>
#include <string>

#pragma warning(push, 3)
#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#pragma warning(pop)

// The backend header keeps this declaration commented out on purpose (it does not want to pull in
// <windows.h>); the message handler has to forward-declare it in its own translation unit.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace Host
{
	namespace PerfMenu
	{
		namespace
		{
			constexpr int kToggleKey = VK_END;
			constexpr const char* kUserSettingsPath = "Data/SKSE/Plugins/CreationEngineRaytracing_User.ini";

			struct Hotkey
			{
				int key = 0;
				bool ctrl = false;
				bool alt = false;
				bool shift = false;
				bool systemConflict = false;
				bool gameConflict = false;
			};
			Hotkey g_probeHotkey{ VK_F8, false, false, false };
			Hotkey g_observeHotkey{ VK_F9, false, false, false };
				std::unordered_map<int, std::string> g_gameKeyEvents;
			int g_captureHotkey = 0; // 1 = probe, 2 = observe
			bool g_probeHotkeyDown = false;
			bool g_observeHotkeyDown = false;

			const char* KeyName(int a_key)
			{
				switch (a_key) {
				case 0: return "None";
				case VK_F1: return "F1";
				case VK_F2: return "F2";
				case VK_F3: return "F3";
				case VK_F4: return "F4";
				case VK_F5: return "F5";
				case VK_F6: return "F6";
				case VK_F7: return "F7";
				case VK_F8: return "F8";
				case VK_F9: return "F9";
				case VK_F10: return "F10";
				case VK_F11: return "F11";
				case VK_F12: return "F12";
				case VK_F13: return "F13";
				case VK_F14: return "F14";
				case VK_F15: return "F15";
				case VK_F16: return "F16";
				case VK_F17: return "F17";
				case VK_F18: return "F18";
				case VK_F19: return "F19";
				case VK_F20: return "F20";
				case VK_F21: return "F21";
				case VK_F22: return "F22";
				case VK_F23: return "F23";
				case VK_F24: return "F24";
				case VK_RETURN: return "Enter";
				case VK_SPACE: return "Space";
				case VK_TAB: return "Tab";
				case VK_BACK: return "Backspace";
				case VK_LEFT: return "Left";
				case VK_UP: return "Up";
				case VK_RIGHT: return "Right";
				case VK_DOWN: return "Down";
				case VK_NUMPAD0: return "Num0";
				case VK_NUMPAD1: return "Num1";
				case VK_NUMPAD2: return "Num2";
				case VK_NUMPAD3: return "Num3";
				case VK_NUMPAD4: return "Num4";
				case VK_NUMPAD5: return "Num5";
				case VK_NUMPAD6: return "Num6";
				case VK_NUMPAD7: return "Num7";
				case VK_NUMPAD8: return "Num8";
				case VK_NUMPAD9: return "Num9";
				case VK_INSERT: return "Insert";
				case VK_DELETE: return "Delete";
				case VK_HOME: return "Home";
				case VK_END: return "End";
				case VK_PRIOR: return "PageUp";
				case VK_NEXT: return "PageDown";
				case VK_OEM_3: return "~";
				case VK_OEM_MINUS: return "-";
				case VK_OEM_PLUS: return "=";
				case VK_OEM_4: return "[";
				case VK_OEM_6: return "]";
				case VK_OEM_1: return ";";
				case VK_OEM_7: return "'";
				case VK_OEM_COMMA: return ",";
				case VK_OEM_PERIOD: return ".";
				case VK_OEM_2: return "/";
				case VK_OEM_5: return "\\";
				default:
					if ((a_key >= 'A' && a_key <= 'Z') || (a_key >= '0' && a_key <= '9')) {
						static thread_local char name[2] = {};
						name[0] = static_cast<char>(a_key);
						name[1] = '\0';
						return name;
					}
					return "Key";
				}
			}

			std::string HotkeyName(const Hotkey& a_hotkey)
			{
				if (a_hotkey.key == 0)
					return "None";
				std::string name;
				if (a_hotkey.ctrl) name += "Ctrl+";
				if (a_hotkey.alt) name += "Alt+";
				if (a_hotkey.shift) name += "Shift+";
				name += KeyName(a_hotkey.key);
				return name;
			}

			bool HotkeyMatches(const Hotkey& a_hotkey)
			{
				if (a_hotkey.key == 0 || (::GetAsyncKeyState(a_hotkey.key) & 0x8000) == 0)
					return false;
				return a_hotkey.ctrl == ((::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) &&
					a_hotkey.alt == ((::GetAsyncKeyState(VK_MENU) & 0x8000) != 0) &&
					a_hotkey.shift == ((::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
			}

			int VirtualKeyToDirectInput(int a_key)
			{
				if (a_key >= 'A' && a_key <= 'Z')
					return 0x10 + (a_key - 'A');
				if (a_key >= '0' && a_key <= '9')
					return a_key == '0' ? 0x0B : 0x02 + (a_key - '1');
				switch (a_key) {
				case VK_ESCAPE: return 0x01;
				case VK_OEM_MINUS: return 0x0C;
				case VK_OEM_PLUS: return 0x0D;
				case VK_BACK: return 0x0E;
				case VK_TAB: return 0x0F;
				case 'Q': return 0x10;
				case VK_OEM_4: return 0x1A;
				case VK_OEM_6: return 0x1B;
				case VK_RETURN: return 0x1C;
				case VK_LCONTROL: return 0x1D;
				case VK_OEM_1: return 0x27;
				case VK_OEM_7: return 0x28;
				case VK_OEM_COMMA: return 0x29;
				case VK_OEM_PERIOD: return 0x2A;
				case VK_OEM_2: return 0x2B;
				case VK_RSHIFT: return 0x36;
				case VK_OEM_5: return 0x2C;
				case VK_LSHIFT: return 0x2D;
				case VK_SPACE: return 0x39;
				case VK_LMENU: return 0x38;
				case VK_RMENU: return 0xB8;
				case VK_LEFT: return 0xCB;
				case VK_RIGHT: return 0xCD;
				case VK_UP: return 0xC8;
				case VK_DOWN: return 0xD0;
				case VK_INSERT: return 0xD2;
				case VK_DELETE: return 0xD3;
				case VK_HOME: return 0xC7;
				case VK_END: return 0xCF;
				case VK_PRIOR: return 0xC9;
				case VK_NEXT: return 0xD1;
				case VK_RCONTROL: return 0x9D;
				default: break;
				}
				if (a_key >= VK_F1 && a_key <= VK_F12) {
					if (a_key >= VK_F9)
						return 0x43 + (a_key - VK_F9);
					return 0x3B + (a_key - VK_F1);
			}
				if (a_key >= VK_F13 && a_key <= VK_F24)
					return 0x64 + (a_key - VK_F13);
				if (a_key >= VK_NUMPAD0 && a_key <= VK_NUMPAD9)
					return 0x52 + (a_key - VK_NUMPAD0);
				return 0;
			}

			int DirectInputToVirtualKey(int a_key)
			{
				for (int key = 1; key <= 255; ++key) {
					if (VirtualKeyToDirectInput(key) == a_key)
						return key;
				}
				return 0;
			}

			void RememberGameKeyEvents(RE::InputEvent* const* a_events)
			{
				if (!a_events)
					return;
				for (auto* event = *a_events; event; event = event->next) {
					if (event->GetEventType() != RE::INPUT_EVENT_TYPE::kButton)
						continue;
					const auto* button = event->AsButtonEvent();
					if (!button || !button->IsPressed() || button->GetDevice() != RE::INPUT_DEVICE::kKeyboard)
						continue;
					const int key = DirectInputToVirtualKey(static_cast<int>(button->GetIDCode()));
					if (key == 0)
						continue;
					const std::string name = button->GetUserEvent().c_str();
					auto [it, inserted] = g_gameKeyEvents.try_emplace(key, name);
					if (!inserted && it->second.empty())
						it->second = name;
				}
			}

			HWND g_window = nullptr;

			void UpdateHotkeyConflicts()
			{
				static auto lastCheck = std::chrono::steady_clock::time_point{};
				const auto now = std::chrono::steady_clock::now();
				if (now - lastCheck < std::chrono::milliseconds(500))
					return;
				lastCheck = now;
				for (Hotkey* hotkey : { &g_probeHotkey, &g_observeHotkey }) {
					hotkey->systemConflict = false;
					hotkey->gameConflict = hotkey->key != 0 && g_gameKeyEvents.contains(hotkey->key);
					if (hotkey->key == 0)
						continue;
					const UINT modifiers = (hotkey->ctrl ? MOD_CONTROL : 0) |
						(hotkey->alt ? MOD_ALT : 0) | (hotkey->shift ? MOD_SHIFT : 0) | MOD_NOREPEAT;
					if (::RegisterHotKey(g_window, 0x4352, modifiers, static_cast<UINT>(hotkey->key)))
						::UnregisterHotKey(g_window, 0x4352);
					else
						hotkey->systemConflict = true;
				}
			}

			bool HotkeyConflicts(const Hotkey& a_hotkey, const Hotkey& a_other)
			{
				return a_hotkey.key != 0 && a_hotkey.key == a_other.key &&
					a_hotkey.ctrl == a_other.ctrl && a_hotkey.alt == a_other.alt &&
					a_hotkey.shift == a_other.shift;
			}

			void WriteHotkeys(std::ostream& a_out)
			{
				a_out << "\n[Hotkeys]\n";
				a_out << "ProbeKey=" << g_probeHotkey.key << '\n';
				a_out << "ProbeCtrl=" << (g_probeHotkey.ctrl ? 1 : 0) << '\n';
				a_out << "ProbeAlt=" << (g_probeHotkey.alt ? 1 : 0) << '\n';
				a_out << "ProbeShift=" << (g_probeHotkey.shift ? 1 : 0) << '\n';
				a_out << "ObserveKey=" << g_observeHotkey.key << '\n';
				a_out << "ObserveCtrl=" << (g_observeHotkey.ctrl ? 1 : 0) << '\n';
				a_out << "ObserveAlt=" << (g_observeHotkey.alt ? 1 : 0) << '\n';
				a_out << "ObserveShift=" << (g_observeHotkey.shift ? 1 : 0) << '\n';
			}

			void SaveHotkeys()
			{
				std::ifstream in(kUserSettingsPath);
				std::vector<std::string> kept;
				std::string line;
				bool inHotkeys = false;
				while (std::getline(in, line)) {
					if (!line.empty() && line.back() == '\r')
						line.pop_back();
					if (!line.empty() && line.front() == '[' && line.back() == ']') {
						inHotkeys = line == "[Hotkeys]";
						if (inHotkeys)
							continue;
					}
					if (!inHotkeys)
						kept.push_back(line);
				}
				std::ofstream out(kUserSettingsPath, std::ios::trunc);
				if (!out)
					return;
				for (const auto& keptLine : kept)
					out << keptLine << '\n';
				WriteHotkeys(out);
			}

			void LoadHotkeys()
			{
				std::ifstream in(kUserSettingsPath);
				if (!in)
					return;
				std::string line, section;
				while (std::getline(in, line)) {
					if (!line.empty() && line.back() == '\r')
						line.pop_back();
					if (!line.empty() && line.front() == '[' && line.back() == ']') {
						section = line;
						continue;
					}
					if (section != "[Hotkeys]")
						continue;
					const auto eq = line.find('=');
					if (eq == std::string::npos)
						continue;
					const std::string key = line.substr(0, eq), val = line.substr(eq + 1);
					auto* target = key.rfind("Probe", 0) == 0 ? &g_probeHotkey :
						(key.rfind("Observe", 0) == 0 ? &g_observeHotkey : nullptr);
					if (!target)
						continue;
					int value = 0;
					std::istringstream(val) >> value;
					if (key.ends_with("Key")) target->key = std::clamp(value, 0, 255);
					else if (key.ends_with("Ctrl")) target->ctrl = value != 0;
					else if (key.ends_with("Alt")) target->alt = value != 0;
					else if (key.ends_with("Shift")) target->shift = value != 0;
				}
			}

			bool DrawHotkey(const char* a_label, Hotkey& a_hotkey, int a_captureId)
			{
				const std::string name = HotkeyName(a_hotkey);
				const std::string label = a_label + std::string(": ") +
					(g_captureHotkey == a_captureId ? "press keys... (Esc cancels)" : name);
				ImGui::PushID(a_captureId);
				const bool conflict = a_hotkey.systemConflict || a_hotkey.gameConflict ||
					HotkeyConflicts(a_hotkey, a_captureId == 1 ? g_observeHotkey : g_probeHotkey);
				if (conflict)
					ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.08f, 0.08f, 1.0f));
				if (ImGui::Button(label.c_str()))
					g_captureHotkey = g_captureHotkey == a_captureId ? 0 : a_captureId;
				if (conflict) {
					ImGui::PopStyleColor();
					if (ImGui::IsItemHovered()) {
						if (a_hotkey.systemConflict)
							ImGui::SetTooltip("Reserved by Windows or another application");
						else if (a_hotkey.gameConflict)
							ImGui::SetTooltip("Game binding: %s", g_gameKeyEvents[a_hotkey.key].c_str());
						else
							ImGui::SetTooltip("Already assigned to the other diagnostic action");
					}
				}
				ImGui::SameLine();
				bool changed = false;
				if (ImGui::Button("Clear")) {
					a_hotkey = {};
					if (g_captureHotkey == a_captureId)
						g_captureHotkey = 0;
					changed = true;
				}
				ImGui::PopID();
				return changed;
			}

			enum class MenuTab
			{
				RayTracing,
				Lighting,
				Performance,
				Debug
			};

			bool g_initialized = false;
			bool g_visible = false;
			bool g_showPerformance = false;
			bool g_showFrameInspector = false;
			bool g_pausedGame = false;
			bool g_savedIgnoreKeyboardMouse = false;
			bool g_keyDown = false;
			MenuTab g_activeTab = MenuTab::RayTracing;
			ID3D11DeviceContext* g_context = nullptr;
			std::chrono::steady_clock::time_point g_lastFrame{};

			constexpr size_t kHistorySize = 120;
			std::array<float, kHistorySize> g_gpuHistory{};
			int g_historyOffset = 0;
			int g_historyCount = 0;
			uint64_t g_lastRecordedFrame = 0;

			Settings g_settings{};
			bool g_settingsValid = false;

			void ApplyMenuStyle()
			{
				ImGui::StyleColorsDark();
				ImGuiStyle& style = ImGui::GetStyle();

				style.WindowRounding = 6.0f;
				style.ChildRounding = 4.0f;
				style.FrameRounding = 3.0f;
				style.GrabRounding = 3.0f;
				style.PopupRounding = 4.0f;
				style.ScrollbarRounding = 4.0f;
				style.WindowBorderSize = 1.0f;
				style.FrameBorderSize = 0.0f;
				style.WindowPadding = ImVec2(16.0f, 12.0f);
				style.FramePadding = ImVec2(8.0f, 4.0f);
				style.ItemSpacing = ImVec2(10.0f, 6.0f);
				style.ScrollbarSize = 12.0f;

				auto& c = style.Colors;
				// Dark slate theme inspired by Community Shaders, with higher opacity for readability.
				c[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.08f, 0.10f, 0.90f);
				c[ImGuiCol_ChildBg] = ImVec4(0.05f, 0.06f, 0.08f, 0.45f);
				c[ImGuiCol_PopupBg] = ImVec4(0.08f, 0.09f, 0.12f, 0.96f);
				c[ImGuiCol_Border] = ImVec4(0.32f, 0.36f, 0.42f, 0.45f);
				c[ImGuiCol_Text] = ImVec4(0.93f, 0.94f, 0.96f, 1.00f);
				c[ImGuiCol_TextDisabled] = ImVec4(0.55f, 0.58f, 0.64f, 1.00f);
				c[ImGuiCol_FrameBg] = ImVec4(0.16f, 0.18f, 0.22f, 0.85f);
				c[ImGuiCol_FrameBgHovered] = ImVec4(0.22f, 0.25f, 0.31f, 0.95f);
				c[ImGuiCol_FrameBgActive] = ImVec4(0.26f, 0.32f, 0.42f, 1.00f);
				c[ImGuiCol_TitleBg] = ImVec4(0.07f, 0.08f, 0.10f, 0.95f);
				c[ImGuiCol_TitleBgActive] = ImVec4(0.07f, 0.08f, 0.10f, 0.95f);
				c[ImGuiCol_CheckMark] = ImVec4(0.85f, 0.91f, 0.98f, 1.00f);
				c[ImGuiCol_SliderGrab] = ImVec4(0.35f, 0.52f, 0.72f, 0.90f);
				c[ImGuiCol_SliderGrabActive] = ImVec4(0.45f, 0.64f, 0.85f, 1.00f);
				c[ImGuiCol_Button] = ImVec4(0.20f, 0.28f, 0.38f, 0.85f);
				c[ImGuiCol_ButtonHovered] = ImVec4(0.28f, 0.40f, 0.55f, 0.95f);
				c[ImGuiCol_ButtonActive] = ImVec4(0.34f, 0.48f, 0.66f, 1.00f);
				c[ImGuiCol_Header] = ImVec4(0.24f, 0.38f, 0.55f, 0.75f);
				c[ImGuiCol_HeaderHovered] = ImVec4(0.28f, 0.44f, 0.64f, 0.85f);
				c[ImGuiCol_HeaderActive] = ImVec4(0.32f, 0.50f, 0.72f, 0.95f);
				c[ImGuiCol_Separator] = ImVec4(0.35f, 0.39f, 0.46f, 0.45f);
				c[ImGuiCol_PlotLines] = ImVec4(0.45f, 0.72f, 0.96f, 1.00f);
				c[ImGuiCol_PlotHistogram] = ImVec4(0.30f, 0.52f, 0.76f, 0.85f);
				c[ImGuiCol_TableHeaderBg] = ImVec4(0.13f, 0.15f, 0.19f, 0.90f);
				c[ImGuiCol_TableRowBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
				c[ImGuiCol_TableRowBgAlt] = ImVec4(1.00f, 1.00f, 1.00f, 0.04f);
			}

			const char* DenoiserName(int a_denoiser)
			{
				switch (a_denoiser) {
				case 0:
					return "None";
				case 1:
					return "NRD Reblur";
				case 2:
					return "NRD Relax";
				case 3:
					return "DLSS RR";
				case 4:
					return "Accumulation";
				default:
					return "NRD Relax";
				}
			}

			bool Combo(const char* a_label, int* a_value, const char* const* a_items, int a_count)
			{
				if (a_count <= 0) {
					return false;
				}
				*a_value = std::clamp(*a_value, 0, a_count - 1);
				bool changed = false;
				if (ImGui::BeginCombo(a_label, a_items[*a_value])) {
					for (int i = 0; i < a_count; ++i) {
						const bool selected = i == *a_value;
						if (ImGui::Selectable(a_items[i], selected)) {
							*a_value = i;
							changed = true;
						}
						if (selected) {
							ImGui::SetItemDefaultFocus();
						}
					}
					ImGui::EndCombo();
				}
				return changed;
			}

			// Every applied change rebuilds renderer state, so sliders push their value on release
			// instead of on every drag tick.
			bool SliderIntDeferred(const char* a_label, int* a_value, int a_min, int a_max)
			{
				ImGui::SliderInt(a_label, a_value, a_min, a_max);
				return ImGui::IsItemDeactivatedAfterEdit();
			}

			bool SliderFloatDeferred(const char* a_label, float* a_value, float a_min, float a_max, const char* a_format)
			{
				ImGui::SliderFloat(a_label, a_value, a_min, a_max, a_format);
				return ImGui::IsItemDeactivatedAfterEdit();
			}

			void SaveUserSettings(const Settings& a_settings)
			{
				try {
					const std::filesystem::path path(kUserSettingsPath);
					if (path.has_parent_path()) {
						std::filesystem::create_directories(path.parent_path());
					}
					std::ofstream out(path, std::ios::trunc);
					if (!out.is_open()) {
						return;
					}
					out.imbue(std::locale::classic());
					out << "[Menu]\n";
					out << "Enabled=" << (a_settings.Enabled ? 1 : 0) << "\n";
					out << "Denoiser=" << static_cast<int>(a_settings.GeneralSettings.Denoiser) << "\n";
					out << "RaytracedShadows=" << (a_settings.GeneralSettings.RaytracedShadows ? 1 : 0) << "\n";
					out << "RemakePipeline=" << (a_settings.GeneralSettings.RemakePipeline ? 1 : 0) << "\n";
					out << "Bounces=" << a_settings.RaytracingSettings.Bounces << "\n";
					out << "SamplesPerPixel=" << a_settings.RaytracingSettings.SamplesPerPixel << "\n";
					out << "RussianRoulette=" << static_cast<int>(a_settings.RaytracingSettings.RussianRoulette) << "\n";
					out << "ResolutionScale=" << a_settings.RaytracingSettings.ResolutionScale << "\n";
					out << "WaterIndirectLighting=" << (a_settings.RaytracingSettings.WaterIndirectLighting ? 1 : 0) << "\n";
					out << "PathTracingCull=" << static_cast<int>(a_settings.ExperimentalSettings.PathTracingCull) << "\n";
					out << "GlobalLights=" << (a_settings.ExperimentalSettings.GlobalLights ? 1 : 0) << "\n";
					out << "RenderTreeLOD=" << (a_settings.ExperimentalSettings.RenderTreeLOD ? 1 : 0) << "\n";
					out << "RenderGrass=" << (a_settings.ExperimentalSettings.RenderGrass ? 1 : 0) << "\n";
	out << "Grass3D=" << (a_settings.ExperimentalSettings.Grass3D ? 1 : 0) << "\n";
	out << "GrassCover=" << (a_settings.ExperimentalSettings.GrassCover ? 1 : 0) << "\n";
				out << "GrassSeasonMode=" << a_settings.ExperimentalSettings.GrassSeasonMode << "\n";
					out << "ReSTIRGI=" << (a_settings.ReSTIRGI.Enabled ? 1 : 0) << "\n";
					out << "SHaRC=" << (a_settings.SHaRCSettings.Enabled ? 1 : 0) << "\n";
					out << "StablePlanes=" << (a_settings.AdvancedSettings.StablePlanes ? 1 : 0) << "\n";
					out << "LightingSky=" << a_settings.LightingSettings.Sky << "\n";
					out << "LightingPoint=" << a_settings.LightingSettings.Point << "\n";
					out << "LightingDirectional=" << a_settings.LightingSettings.Directional << "\n";
					out << "LightingEmissive=" << a_settings.LightingSettings.Emissive << "\n";
					out << "LightingEffect=" << a_settings.LightingSettings.Effect << "\n";
					out << "CelestialColors=" << static_cast<int>(a_settings.LightingSettings.CelestialColors) << "\n";
					out << "ShowPerformance=" << (g_showPerformance ? 1 : 0) << "\n";
					out << "ShowFrameInspector=" << (g_showFrameInspector ? 1 : 0) << "\n";
					const auto tm = Host::D3D11On12::GetToneMapSettings();
					out << "TonemapMode=" << tm.tonemapMode << "\n";
					out << "AutoExposure=" << (tm.autoExposure ? 1 : 0) << "\n";
					out << "ConvertAP1ToSRGB=" << (tm.convertAP1ToSRGB ? 1 : 0) << "\n";
					out << "ApplyGamma=" << (tm.applyGamma ? 1 : 0) << "\n";
					out << "ExposureBiasEV=" << tm.exposureBiasEV << "\n";
				WriteHotkeys(out);
					WriteHotkeys(out);
				} catch (...) {
					logger::warn("[PerfMenu] failed to save user settings to {}", kUserSettingsPath);
				}
			}

			void LoadUserSettingsFromFile(Settings* a_settings)
			{
				std::ifstream in(kUserSettingsPath);
				LoadHotkeys();
				if (!in.is_open()) {
					return;
				}
				std::string line;
				auto parseFloat = [](const std::string& a_val, float& a_out) {
					std::istringstream iss(a_val);
					iss.imbue(std::locale::classic());
					float v = a_out;
					if (iss >> v) {
						a_out = v;
					}
				};
				auto parseInt = [](const std::string& a_val, int& a_out) {
					std::istringstream iss(a_val);
					iss.imbue(std::locale::classic());
					int v = a_out;
					if (iss >> v) {
						a_out = v;
					}
				};
				while (std::getline(in, line)) {
					if (line.empty() || line[0] == '[' || line[0] == ';' || line[0] == '#') {
						continue;
					}
					const auto eq = line.find('=');
					if (eq == std::string::npos) {
						continue;
					}
					const std::string key = line.substr(0, eq);
					const std::string val = line.substr(eq + 1);
					int iv = 0;

					if (key == "ShowPerformance") {
						parseInt(val, iv);
						g_showPerformance = (iv != 0);
						continue;
					}
					if (key == "ShowFrameInspector") {
						parseInt(val, iv);
						g_showFrameInspector = (iv != 0);
						continue;
					}
					if (key == "TonemapMode") {
						parseInt(val, iv);
						auto tm = Host::D3D11On12::GetToneMapSettings();
						tm.tonemapMode = std::clamp(iv, 0, 3);
						Host::D3D11On12::SetToneMapSettings(tm);
						continue;
					}
					if (key == "AutoExposure") {
						parseInt(val, iv);
						auto tm = Host::D3D11On12::GetToneMapSettings();
						tm.autoExposure = (iv != 0);
						Host::D3D11On12::SetToneMapSettings(tm);
						continue;
					}
					if (key == "ConvertAP1ToSRGB") {
						parseInt(val, iv);
						auto tm = Host::D3D11On12::GetToneMapSettings();
						tm.convertAP1ToSRGB = (iv != 0);
						Host::D3D11On12::SetToneMapSettings(tm);
						continue;
					}
					if (key == "ApplyGamma") {
						parseInt(val, iv);
						auto tm = Host::D3D11On12::GetToneMapSettings();
						tm.applyGamma = (iv != 0);
						Host::D3D11On12::SetToneMapSettings(tm);
						continue;
					}
					if (key == "ExposureBiasEV") {
						auto tm = Host::D3D11On12::GetToneMapSettings();
						parseFloat(val, tm.exposureBiasEV);
						tm.exposureBiasEV = std::clamp(tm.exposureBiasEV, -4.0f, 4.0f);
						Host::D3D11On12::SetToneMapSettings(tm);
						continue;
					}
					if (!a_settings) {
						continue;
					}
					if (key == "Enabled") { parseInt(val, iv); a_settings->Enabled = (iv != 0); }
					else if (key == "Denoiser") { parseInt(val, iv); a_settings->GeneralSettings.Denoiser = static_cast<Denoiser>(std::clamp(iv, 0, 4)); }
					else if (key == "RaytracedShadows") { parseInt(val, iv); a_settings->GeneralSettings.RaytracedShadows = (iv != 0); }
					else if (key == "RemakePipeline") { parseInt(val, iv); a_settings->GeneralSettings.RemakePipeline = (iv != 0); }
					else if (key == "Bounces") { parseInt(val, iv); a_settings->RaytracingSettings.Bounces = std::clamp(iv, 1, 8); }
					else if (key == "SamplesPerPixel") { parseInt(val, iv); a_settings->RaytracingSettings.SamplesPerPixel = std::clamp(iv, 1, 8); }
					else if (key == "RussianRoulette") { parseInt(val, iv); a_settings->RaytracingSettings.RussianRoulette = static_cast<RussianRoulette>(std::clamp(iv, 0, 2)); }
					else if (key == "ResolutionScale") { parseFloat(val, a_settings->RaytracingSettings.ResolutionScale); a_settings->RaytracingSettings.ResolutionScale = std::clamp(a_settings->RaytracingSettings.ResolutionScale, 0.5f, 1.0f); }
					else if (key == "WaterIndirectLighting") { parseInt(val, iv); a_settings->RaytracingSettings.WaterIndirectLighting = (iv != 0); }
					else if (key == "PathTracingCull") { parseInt(val, iv); a_settings->ExperimentalSettings.PathTracingCull = static_cast<PTCullMode>(std::clamp(iv, 0, 2)); }
					else if (key == "GlobalLights") { parseInt(val, iv); a_settings->ExperimentalSettings.GlobalLights = (iv != 0); }
					else if (key == "RenderTreeLOD") { parseInt(val, iv); a_settings->ExperimentalSettings.RenderTreeLOD = (iv != 0); }
					else if (key == "RenderGrass") { parseInt(val, iv); a_settings->ExperimentalSettings.RenderGrass = (iv != 0); }
			else if (key == "Grass3D") { parseInt(val, iv); a_settings->ExperimentalSettings.Grass3D = (iv != 0); }
			else if (key == "GrassCover") { parseInt(val, iv); a_settings->ExperimentalSettings.GrassCover = (iv != 0); }
			else if (key == "GrassSeasonMode") { parseInt(val, iv); a_settings->ExperimentalSettings.GrassSeasonMode = std::clamp(iv, 0, 4); }
					else if (key == "ReSTIRGI") { parseInt(val, iv); a_settings->ReSTIRGI.Enabled = (iv != 0); }
					else if (key == "SHaRC") { parseInt(val, iv); a_settings->SHaRCSettings.Enabled = (iv != 0); }
					else if (key == "StablePlanes") { parseInt(val, iv); a_settings->AdvancedSettings.StablePlanes = (iv != 0); }
					else if (key == "LightingSky") { parseFloat(val, a_settings->LightingSettings.Sky); }
					else if (key == "LightingPoint") { parseFloat(val, a_settings->LightingSettings.Point); }
					else if (key == "LightingDirectional") { parseFloat(val, a_settings->LightingSettings.Directional); }
					else if (key == "LightingEmissive") { parseFloat(val, a_settings->LightingSettings.Emissive); }
					else if (key == "LightingEffect") { parseFloat(val, a_settings->LightingSettings.Effect); }
					else if (key == "CelestialColors") { parseInt(val, iv); a_settings->LightingSettings.CelestialColors = static_cast<CelestialColorMode>(std::clamp(iv, 0, 2)); }
				}
				logger::info("[PerfMenu] loaded user settings from {}", kUserSettingsPath);
			}

			bool EnsureSettingsSynced()
			{
				if (auto* scene = Scene::GetSingleton()) {
					if (!g_settingsValid) {
						g_settings = scene->m_Settings;
						g_settingsValid = true;
					}
				}
				return g_settingsValid;
			}

			void ApplySettingsToScene()
			{
				Host::Bootstrap::SetPathTracingEnabled(g_settings.Enabled);
				if (auto* scene = Scene::GetSingleton()) {
					// Start from the live settings so a menu opened before a cell load cannot
					// push a stale mode back into the renderer; only the exposed fields are taken
					// from the edit buffer.
					Settings updated = scene->m_Settings;
					updated.Enabled = g_settings.Enabled;
					if (updated.Enabled) {
						updated.GeneralSettings.Mode = Mode::PathTracing;
					}
					updated.GeneralSettings.Denoiser = g_settings.GeneralSettings.Denoiser;
					updated.GeneralSettings.RaytracedShadows = g_settings.GeneralSettings.RaytracedShadows;
					updated.GeneralSettings.RemakePipeline = g_settings.GeneralSettings.RemakePipeline;
					updated.RaytracingSettings = g_settings.RaytracingSettings;
					updated.ExperimentalSettings = g_settings.ExperimentalSettings;
					updated.LightingSettings = g_settings.LightingSettings;
					updated.ReSTIRGI.Enabled = g_settings.ReSTIRGI.Enabled;
					updated.SHaRCSettings.Enabled = g_settings.SHaRCSettings.Enabled;
					updated.AdvancedSettings.StablePlanes = g_settings.AdvancedSettings.StablePlanes;
					updated.DebugSettings.PTDebugView = g_settings.DebugSettings.PTDebugView;
					updated.DebugSettings.AlbedoDebug = g_settings.DebugSettings.AlbedoDebug;
					scene->UpdateSettings(updated);
					// Persist the menu's own edit buffer: it is the source of truth for every exposed
					// setting, including ones changed while PT is disabled.
					SaveUserSettings(g_settings);
				} else {
					SaveUserSettings(g_settings);
				}
			}

			void DrawRayTracingTab()
			{
				if (!EnsureSettingsSynced()) {
					ImGui::TextDisabled("Waiting for renderer initialization...");
					return;
				}

				bool changed = false;

				if (ImGui::BeginTable("##rt-columns", 2, ImGuiTableFlags_SizingStretchSame)) {
					ImGui::TableSetupColumn("Left", ImGuiTableColumnFlags_WidthStretch, 0.52f);
					ImGui::TableSetupColumn("Right", ImGuiTableColumnFlags_WidthStretch, 0.48f);
					ImGui::TableNextRow();

					// Left column: Core path tracing and denoiser controls
					ImGui::TableSetColumnIndex(0);
					ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.56f);

					ImGui::TextDisabled("GENERAL");
					ImGui::Separator();
					ImGui::Spacing();

					changed |= ImGui::Checkbox("Enable Path Tracing", &g_settings.Enabled);
					ImGui::Spacing();

					static constexpr Denoiser kDenoiserValues[] = {
						Denoiser::None,
						Denoiser::NRD_Reblur,
						Denoiser::NRD_Relax,
						Denoiser::Accumulation
					};
					static constexpr const char* kDenoiserLabels[] = {
						"None",
						"NRD Reblur",
						"NRD Relax",
						"Accumulation"
					};
					int denoiserIdx = 2;  // default to NRD Relax
					for (int i = 0; i < 4; ++i) {
						if (g_settings.GeneralSettings.Denoiser == kDenoiserValues[i]) {
							denoiserIdx = i;
							break;
						}
					}
					if (Combo("Denoiser", &denoiserIdx, kDenoiserLabels, 4)) {
						g_settings.GeneralSettings.Denoiser = kDenoiserValues[denoiserIdx];
						changed = true;
					}

					changed |= SliderIntDeferred("Bounces", &g_settings.RaytracingSettings.Bounces, 1, 8);
					changed |= SliderIntDeferred("Samples per pixel", &g_settings.RaytracingSettings.SamplesPerPixel, 1, 8);

					int rr = static_cast<int>(g_settings.RaytracingSettings.RussianRoulette);
					static constexpr const char* kRussianRoulette[] = { "Disabled", "Standard", "Enhanced" };
					if (Combo("Russian roulette", &rr, kRussianRoulette, 3)) {
						g_settings.RaytracingSettings.RussianRoulette = static_cast<RussianRoulette>(rr);
						changed = true;
					}

					changed |= SliderFloatDeferred("Resolution scale", &g_settings.RaytracingSettings.ResolutionScale, 0.5f, 1.0f, "%.2f");
					changed |= ImGui::Checkbox("Raytraced shadows", &g_settings.GeneralSettings.RaytracedShadows);
					changed |= ImGui::Checkbox("Remake PT (own pipeline)", &g_settings.GeneralSettings.RemakePipeline);
					changed |= ImGui::Checkbox("Water indirect lighting", &g_settings.RaytracingSettings.WaterIndirectLighting);

					ImGui::PopItemWidth();

					// Right column: GI acceleration and scene culling toggles
					ImGui::TableSetColumnIndex(1);
					ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.56f);

					ImGui::TextDisabled("ACCELERATION & EXPERIMENTAL");
					ImGui::Separator();
					ImGui::Spacing();

					int cull = static_cast<int>(g_settings.ExperimentalSettings.PathTracingCull);
					static constexpr const char* kCullModes[] = { "Disabled", "Enabled", "Full" };
					if (Combo("Path tracing cull", &cull, kCullModes, 3)) {
						g_settings.ExperimentalSettings.PathTracingCull = static_cast<PTCullMode>(cull);
						changed = true;
					}

					changed |= ImGui::Checkbox("ReSTIR GI", &g_settings.ReSTIRGI.Enabled);
					changed |= ImGui::Checkbox("SHaRC Radiance Cache", &g_settings.SHaRCSettings.Enabled);
					changed |= ImGui::Checkbox("Stable Planes", &g_settings.AdvancedSettings.StablePlanes);
					changed |= ImGui::Checkbox("Global lights", &g_settings.ExperimentalSettings.GlobalLights);
					changed |= ImGui::Checkbox("Render tree LOD", &g_settings.ExperimentalSettings.RenderTreeLOD);
					changed |= ImGui::Checkbox("Render grass", &g_settings.ExperimentalSettings.RenderGrass);
			changed |= ImGui::Checkbox("Grass 3D (procedural, opaque)", &g_settings.ExperimentalSettings.Grass3D);
			changed |= ImGui::Checkbox("GPU Grass Cover (dense 3D)", &g_settings.ExperimentalSettings.GrassCover);
			static constexpr const char* kGrassSeasonModes[] = { "Auto (calendar)", "Spring", "Summer", "Autumn", "Winter" };
			if (Combo("Grass season", &g_settings.ExperimentalSettings.GrassSeasonMode, kGrassSeasonModes, 5)) {
				g_settings.ExperimentalSettings.GrassSeasonMode = std::clamp(g_settings.ExperimentalSettings.GrassSeasonMode, 0, 4);
				changed = true;
			}

					ImGui::PopItemWidth();
					ImGui::EndTable();
				}

				if (changed) {
					ApplySettingsToScene();
				}
			}

			void DrawLightingTab()
			{
				if (!EnsureSettingsSynced()) {
					ImGui::TextDisabled("Waiting for renderer initialization...");
					return;
				}

				{
					auto tm = Host::D3D11On12::GetToneMapSettings();
					bool tmChanged = false;
					ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.58f);
					ImGui::TextDisabled("TONEMAPPING & EXPOSURE (INSTANT)");
					ImGui::Separator();
					ImGui::Spacing();

					static constexpr const char* kTonemappers[] = {
						"ACES Filmic",
						"AgX",
						"Reinhard",
						"Raw Bypass (Debug)"
					};
					tmChanged |= Combo("Tonemapper", &tm.tonemapMode, kTonemappers, 4);
					tmChanged |= ImGui::Checkbox("Auto Exposure (Eye Adaptation)", &tm.autoExposure);
					tmChanged |= ImGui::Checkbox("Convert ACEScg -> sRGB", &tm.convertAP1ToSRGB);
					tmChanged |= ImGui::Checkbox("Apply Gamma 2.2 (off for vanilla ImageSpace)", &tm.applyGamma);
					tmChanged |= ImGui::SliderFloat("Exposure Bias (EV)", &tm.exposureBiasEV, -4.0f, 4.0f, "%+.2f EV");
					ImGui::PopItemWidth();

					if (tmChanged) {
						Host::D3D11On12::SetToneMapSettings(tm);
						SaveUserSettings(g_settings);
					}
					ImGui::Spacing();
				}

				bool changed = false;
				ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.58f);

				ImGui::TextDisabled("LIGHTING MULTIPLIERS");
				ImGui::Separator();
				ImGui::Spacing();

				changed |= SliderFloatDeferred("Sky brightness", &g_settings.LightingSettings.Sky, 0.0f, 20.0f, "%.1f");
				changed |= SliderFloatDeferred("Point light multiplier", &g_settings.LightingSettings.Point, 0.0f, 20.0f, "%.1f");
				changed |= SliderFloatDeferred("Directional light multiplier", &g_settings.LightingSettings.Directional, 0.0f, 20.0f, "%.1f");
				changed |= SliderFloatDeferred("Emissive multiplier", &g_settings.LightingSettings.Emissive, 0.0f, 20.0f, "%.1f");
				changed |= SliderFloatDeferred("Effect multiplier", &g_settings.LightingSettings.Effect, 0.0f, 20.0f, "%.1f");

				int celestial = static_cast<int>(g_settings.LightingSettings.CelestialColors);
				static constexpr const char* kCelestial[] = { "Default", "Hue", "Absolute" };
				if (Combo("Moon colours", &celestial, kCelestial, 3)) {
					g_settings.LightingSettings.CelestialColors = static_cast<CelestialColorMode>(celestial);
					changed = true;
				}

				ImGui::Spacing();
				if (ImGui::Button("Reset lighting multipliers")) {
					g_settings.LightingSettings.Sky = 1.0f;
					g_settings.LightingSettings.Point = 1.0f;
					g_settings.LightingSettings.Directional = 1.0f;
					g_settings.LightingSettings.Emissive = 1.0f;
					g_settings.LightingSettings.Effect = 1.0f;
					changed = true;
				}

				ImGui::PopItemWidth();
				if (changed) {
					ApplySettingsToScene();
				}
			}

			void DrawDebugTab()
			{
				ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.58f);

				ImGui::TextDisabled("ENGINE RENDER TARGETS");
				ImGui::Separator();
				ImGui::Spacing();

				int debugTarget = Host::D3D11On12::GetDebugEngineTarget();
				static constexpr const char* kDebugTargets[] = {
					"0: Path Traced (Normal)",
					"1: MAIN_ONLY_ALPHA",
					"2: UNDERWATER_MASK",
					"3: GETHIT_BUFFER",
					"4: VOLUMETRIC_LIGHTING",
					"5: LDR_DOWNSAMPLE0",
					"6: HDR_BLOOM",
					"7: SAO",
					"8: SHADOW_MASK",
					"9: MAIN"
				};
				if (Combo("Engine debug target", &debugTarget, kDebugTargets, 10)) {
					Host::D3D11On12::SetDebugEngineTarget(debugTarget);
				}

				ImGui::Spacing();
				ImGui::TextDisabled("PATH TRACING DEBUG VIEW");
				ImGui::Separator();
				ImGui::Spacing();

				int ptView = EnsureSettingsSynced() ? g_settings.DebugSettings.PTDebugView : 0;
				static constexpr const char* kPTDebugViews[] = {
					"0: Normal",
					"1: Diffuse Albedo",
					"2: Direct Light",
					"3: Indirect Light"
				};
				if (Combo("PT debug view", &ptView, kPTDebugViews, 4)) {
					if (EnsureSettingsSynced()) {
						g_settings.DebugSettings.PTDebugView = ptView;
						ApplySettingsToScene();
					}
				}

				int albedoView = EnsureSettingsSynced() ? g_settings.DebugSettings.AlbedoDebug : 0;
				static constexpr const char* kAlbedoDebugViews[] = {
					"0: Normal",
					"1: Albedo without vertex colour",
					"2: Vertex colour only",
					"3: Albedo without coat tint",
					"4: Raw texel (no sRGB/AP1)",
					"5: Texel linearised (no AP1)"
				};
				if (Combo("Albedo debug", &albedoView, kAlbedoDebugViews, 6)) {
					if (EnsureSettingsSynced()) {
						g_settings.DebugSettings.AlbedoDebug = albedoView;
						ApplySettingsToScene();
					}
				}

				ImGui::Spacing();
				ImGui::TextDisabled("DIAGNOSTIC HOTKEYS");
				ImGui::Separator();
				ImGui::Spacing();
				bool hotkeysChanged = false;
				hotkeysChanged |= DrawHotkey("Probe", g_probeHotkey, 1);
				ImGui::SameLine();
				ImGui::TextDisabled("Probe 5s -> CreationEngineRaytracing.log [Probe]");
				hotkeysChanged |= DrawHotkey("Observe", g_observeHotkey, 2);
				ImGui::SameLine();
				ImGui::TextDisabled("CERT_MCP/responses/hotkey_observe.txt");
				ImGui::TextDisabled("Click a binding, then press a key combination. Esc cancels. Works while the menu is closed.");
				if (hotkeysChanged)
					SaveHotkeys();

				ImGui::Spacing();
				ImGui::TextDisabled("REMAKE PIXEL PROBE");
				ImGui::Separator();
				ImGui::Spacing();
				{
					auto* graph = Renderer::GetSingleton() ? Renderer::GetSingleton()->GetRenderGraph() : nullptr;
					auto* pt = graph ? graph->GetPass<Pass::PathTracing>() : nullptr;
					const bool probeActive = pt && pt->IsProbeActive();
					if (ImGui::Button(probeActive ? "Probe running..." : "Probe 5s")) {
						if (pt)
							pt->TriggerProbe(5.0f);
					}
					ImGui::SameLine();
					ImGui::TextDisabled("center pixel -> CreationEngineRaytracing.log [Probe]");
					if (!pt)
						ImGui::TextDisabled("(no PathTracing pass; needs Mode=PathTracing + RemakePipeline=1)");
				}

				ImGui::PopItemWidth();
			}

			void RecordFrameHistory(const Perf::Snapshot& a_snapshot)
			{
				if (!a_snapshot.valid || a_snapshot.frameIndex == g_lastRecordedFrame) {
					return;
				}
				g_lastRecordedFrame = a_snapshot.frameIndex;
				g_gpuHistory[static_cast<size_t>(g_historyOffset)] = a_snapshot.frameGpuMs;
				g_historyOffset = (g_historyOffset + 1) % static_cast<int>(kHistorySize);
				if (g_historyCount < static_cast<int>(kHistorySize)) {
					++g_historyCount;
				}
			}

			void DrawFrameGraph()
			{
				if (g_historyCount == 0) {
					return;
				}

				float minMs = g_gpuHistory[0];
				float maxMs = g_gpuHistory[0];
				float sumMs = 0.0f;
				for (int i = 0; i < g_historyCount; ++i) {
					const float v = g_gpuHistory[static_cast<size_t>(i)];
					minMs = std::min(minMs, v);
					maxMs = std::max(maxMs, v);
					sumMs += v;
				}
				const float avgMs = sumMs / static_cast<float>(g_historyCount);
				const float scaleMax = std::max(33.3f, maxMs * 1.15f);

				char overlay[96];
				std::snprintf(overlay, sizeof(overlay), "GPU avg %.2f ms (min %.2f / max %.2f)", avgMs, minMs, maxMs);
				ImGui::PlotLines("##gpu-frametime", g_gpuHistory.data(), static_cast<int>(kHistorySize),
					g_historyOffset, overlay, 0.0f, scaleMax, ImVec2(-1.0f, 64.0f));
			}

			void DrawShaderWarmupOverlay(const Host::Bootstrap::WarmupProgress& a_warmup, uint32_t a_width, uint32_t a_height)
			{
				const float screenW = static_cast<float>(a_width);
				const float screenH = static_cast<float>(a_height);

				// Fullscreen dark backdrop hiding the Main Menu until shader compilation finishes.
				ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
				ImGui::SetNextWindowSize(ImVec2(screenW, screenH), ImGuiCond_Always);
				ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.03f, 0.03f, 0.04f, 0.98f));
				ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
				constexpr ImGuiWindowFlags backdropFlags =
					ImGuiWindowFlags_NoDecoration |
					ImGuiWindowFlags_NoMove |
					ImGuiWindowFlags_NoSavedSettings |
					ImGuiWindowFlags_NoNav |
					ImGuiWindowFlags_NoBringToFrontOnFocus;
				ImGui::Begin("##cert-warmup-backdrop", nullptr, backdropFlags);
				ImGui::End();
				ImGui::PopStyleVar();
				ImGui::PopStyleColor();

				// Centered progress card (Community Shaders style).
				const float cardW = 540.0f;
				ImGui::SetNextWindowPos(ImVec2(screenW * 0.5f, screenH * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
				ImGui::SetNextWindowSize(ImVec2(cardW, 0.0f), ImGuiCond_Always);
				ImGui::SetNextWindowBgAlpha(0.96f);
				constexpr ImGuiWindowFlags cardFlags =
					ImGuiWindowFlags_NoDecoration |
					ImGuiWindowFlags_AlwaysAutoResize |
					ImGuiWindowFlags_NoMove |
					ImGuiWindowFlags_NoSavedSettings |
					ImGuiWindowFlags_NoNav |
					ImGuiWindowFlags_NoInputs;

				if (ImGui::Begin("##cert-shader-warmup", nullptr, cardFlags)) {
					ImGui::Text("Creation Engine Raytracing");
					ImGui::TextDisabled("Compiling shaders before entering the game (%d / %d)...", a_warmup.completed, a_warmup.total);
					ImGui::Spacing();

					const float fraction = a_warmup.total > 0
						? static_cast<float>(a_warmup.completed) / static_cast<float>(a_warmup.total)
						: 0.0f;
					char barText[64];
					std::snprintf(barText, sizeof(barText), "%.0f%%   (%d / %d)   %.1fs",
						fraction * 100.0f, a_warmup.completed, a_warmup.total, a_warmup.elapsedSeconds);
					ImGui::ProgressBar(fraction, ImVec2(-1.0f, 22.0f), barText);

					ImGui::Spacing();
					if (a_warmup.currentLabel[0] != '\0') {
						ImGui::TextDisabled("Current: %s", a_warmup.currentLabel);
					}
				}
				ImGui::End();
			}

			void DrawFrameInspectorOverlay(const Perf::Snapshot& a_snapshot, uint32_t a_width)
			{
				const auto tm = Host::D3D11On12::GetToneMapTelemetry();
				static constexpr const char* kTmNames[] = { "ACES Filmic", "AgX", "Reinhard", "Raw Bypass" };
				const char* tmName = (tm.tonemapMode >= 0 && tm.tonemapMode <= 3) ? kTmNames[tm.tonemapMode] : "?";

				ImGui::SetNextWindowPos(ImVec2(static_cast<float>(a_width) - 16.0f, 16.0f), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
				ImGui::SetNextWindowBgAlpha(0.78f);
				constexpr ImGuiWindowFlags flags =
					ImGuiWindowFlags_NoDecoration |
					ImGuiWindowFlags_AlwaysAutoResize |
					ImGuiWindowFlags_NoSavedSettings |
					ImGuiWindowFlags_NoFocusOnAppearing |
					ImGuiWindowFlags_NoNav |
					ImGuiWindowFlags_NoInputs;

				if (ImGui::Begin("##cert-frame-inspector", nullptr, flags)) {
					ImGui::Text("Frame Inspector");
					ImGui::Separator();
					ImGui::Text("Color: %s  |  Gamma: %s",
						tm.acesCgToSrgb ? "ACEScg -> sRGB" : "Passthrough",
						tm.gammaEncoded ? "2.2" : "OFF");
					ImGui::Text("Tonemap: %s  |  AutoExp: %s", tmName, tm.autoExposure ? "ON" : "OFF");
					ImGui::Text("Avg Luma: %.4f  |  Target: %+.2f EV", tm.avgLuminance, tm.targetEV);
					ImGui::Text("Adapted:  %+.2f EV  |  Gain: %.2fx", tm.adaptedEV, tm.appliedExposure);
					if (a_snapshot.valid) {
						ImGui::Separator();
						ImGui::Text("Cell: %s  |  Lights: %u active / %u shadow",
							a_snapshot.interior ? "Interior" : "Exterior",
							a_snapshot.lightsActive,
							a_snapshot.shadowLights);
					}
					if (g_settingsValid) {
						ImGui::Text("PT Bounce Mults: Pt %.2f | Dir %.2f | Sky %.2f | Em %.2f",
							g_settings.LightingSettings.Point,
							g_settings.LightingSettings.Directional,
							g_settings.LightingSettings.Sky,
							g_settings.LightingSettings.Emissive);
					}
				}
				ImGui::End();
			}

			void DrawShaderDrawCalls();

			void DrawPerformanceOverlay(const Perf::Snapshot& a_snapshot)
			{
				ImGui::SetNextWindowPos(ImVec2(16.0f, 16.0f), ImGuiCond_Always);
				ImGui::SetNextWindowSizeConstraints(ImVec2(430.0f, 0.0f), ImVec2(620.0f, 900.0f));
				ImGui::SetNextWindowBgAlpha(0.80f);
				constexpr ImGuiWindowFlags hudFlags =
					ImGuiWindowFlags_NoDecoration |
					ImGuiWindowFlags_AlwaysAutoResize |
					ImGuiWindowFlags_NoSavedSettings |
					ImGuiWindowFlags_NoFocusOnAppearing |
					ImGuiWindowFlags_NoNav |
					ImGuiWindowFlags_NoInputs;

				if (ImGui::Begin("##cert-perf-overlay", nullptr, hudFlags)) {
					if (a_snapshot.valid) {
						const float fps = a_snapshot.frameGpuMs > 0.0f ? 1000.0f / a_snapshot.frameGpuMs : 0.0f;
						ImGui::Text("CERT | %.1f FPS | Lights %u/%u sh | B %d | SPP %d",
							fps, a_snapshot.lightsActive, a_snapshot.shadowLights,
							a_snapshot.bounces, a_snapshot.samplesPerPixel);
						DrawFrameGraph();

						if (!a_snapshot.passes.empty()) {
							ImGui::Separator();
							constexpr ImGuiTableFlags tableFlags =
								ImGuiTableFlags_RowBg |
								ImGuiTableFlags_BordersInnerV |
								ImGuiTableFlags_SizingStretchProp;
							if (ImGui::BeginTable("##hud-passes", 3, tableFlags)) {
								ImGui::TableSetupColumn("Pass", ImGuiTableColumnFlags_WidthStretch, 0.62f);
								ImGui::TableSetupColumn("CPU", ImGuiTableColumnFlags_WidthFixed, 62.0f);
								ImGui::TableSetupColumn("GPU", ImGuiTableColumnFlags_WidthFixed, 62.0f);
								ImGui::TableHeadersRow();

								float totalCpu = 0.0f;
								float totalGpu = 0.0f;
								for (const auto& pass : a_snapshot.passes) {
									totalCpu += pass.cpuMs;
									totalGpu += pass.gpuMs;
									ImGui::TableNextRow();
									ImGui::TableSetColumnIndex(0);
									ImGui::TextUnformatted(pass.name.c_str());
									ImGui::TableSetColumnIndex(1);
									ImGui::Text("%.3f", pass.cpuMs);
									ImGui::TableSetColumnIndex(2);
									ImGui::Text("%.3f", pass.gpuMs);
								}

								ImGui::TableNextRow();
								ImGui::TableSetColumnIndex(0);
								ImGui::TextUnformatted("Total");
								ImGui::TableSetColumnIndex(1);
								ImGui::Text("%.3f", a_snapshot.frameCpuMs > 0.0f ? a_snapshot.frameCpuMs : totalCpu);
								ImGui::TableSetColumnIndex(2);
								ImGui::Text("%.3f", a_snapshot.frameGpuMs > 0.0f ? a_snapshot.frameGpuMs : totalGpu);
								ImGui::EndTable();
							}
						}
					} else {
						ImGui::TextUnformatted("CERT | Waiting for frame data...");
					}
				}
				ImGui::End();
			}

			void DrawLightingState(const Perf::Snapshot& a_snapshot)
			{
				ImGui::Text("Linear lighting: %s, ACEScg: %s",
					a_snapshot.linearLighting ? "on" : "off",
					a_snapshot.acescg ? "on" : "off");
				ImGui::Text("Cell: interior=%d, open sky=%d", a_snapshot.interior ? 1 : 0, a_snapshot.openSky ? 1 : 0);
				ImGui::Separator();
				ImGui::Spacing();
				DrawShaderDrawCalls();
				ImGui::Text("Directional: (%.3f, %.3f, %.3f) fade %.2f",
					a_snapshot.directional[0], a_snapshot.directional[1], a_snapshot.directional[2],
					a_snapshot.directionalFade);
				ImGui::Text("Sky: (%.3f, %.3f, %.3f)",
					a_snapshot.sky[0], a_snapshot.sky[1], a_snapshot.sky[2]);
				ImGui::Text("Bounces %d, SPP %d, denoiser %s",
					a_snapshot.bounces, a_snapshot.samplesPerPixel, DenoiserName(a_snapshot.denoiser));
				ImGui::Text("Lights: active %u / written %u / shadow %u, update %.2f ms",
					a_snapshot.lightsActive, a_snapshot.lightsWritten, a_snapshot.shadowLights,
					a_snapshot.updateLightsMs);
			}

			void DrawShaderDrawCalls()
			{
				const auto snap = Host::ShaderPerf::Get();
				if (snap.rows.empty()) {
					ImGui::TextUnformatted("No draw calls yet.");
					return;
				}

				ImGui::TextUnformatted("30 FPS: 33.3 ms      60 FPS: 16.7 ms      120 FPS: 8.3 ms");

				constexpr ImGuiTableFlags tableFlags =
					ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
					ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_Sortable;
				if (!ImGui::BeginTable("shader-draw-calls", 4, tableFlags)) {
					return;
				}

				ImGui::TableSetupColumn("Shader Type", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_DefaultSort, 1.4f);
				ImGui::TableSetupColumn("Draw Calls", ImGuiTableColumnFlags_WidthStretch, 0.8f);
				ImGui::TableSetupColumn("Frame Time", ImGuiTableColumnFlags_WidthStretch, 1.4f);
				ImGui::TableSetupColumn("Cost/Call", ImGuiTableColumnFlags_WidthStretch, 0.9f);
				ImGui::TableHeadersRow();

				auto rows = snap.rows;
				if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs()) {
					if (specs->SpecsCount > 0) {
						const ImGuiTableColumnSortSpecs& spec = specs->Specs[0];
						const bool descending = spec.SortDirection == ImGuiSortDirection_Descending;
						std::sort(rows.begin(), rows.end(), [&](const Host::ShaderPerf::Row& a, const Host::ShaderPerf::Row& b) {
							int cmp = 0;
							switch (spec.ColumnIndex) {
							case 1: cmp = (a.drawCalls > b.drawCalls) - (a.drawCalls < b.drawCalls); break;
							case 2: cmp = (a.frameMs > b.frameMs) - (a.frameMs < b.frameMs); break;
							case 3: cmp = (a.costPerCallUs > b.costPerCallUs) - (a.costPerCallUs < b.costPerCallUs); break;
							default: cmp = a.name.compare(b.name); break;
							}
							if (cmp == 0) cmp = a.name.compare(b.name);
							return descending ? cmp > 0 : cmp < 0;
						});
					}
				}

				for (const auto& r : rows) {
					ImGui::TableNextRow();
					const float share = snap.totalMs > 0.0f ? r.frameMs / snap.totalMs * 100.0f : 0.0f;
					const ImVec4 shareColor = share >= 50.0f ? ImVec4(1.0f, 0.35f, 0.30f, 1.0f) :
											   share >= 25.0f ? ImVec4(1.0f, 0.62f, 0.20f, 1.0f) :
											   ImVec4(0.35f, 0.90f, 0.45f, 1.0f);

					ImGui::TableSetColumnIndex(0);
					ImGui::TextUnformatted(r.name.c_str());
					ImGui::TableSetColumnIndex(1);
					ImGui::Text("%u", r.drawCalls);
					ImGui::TableSetColumnIndex(2);
					ImGui::PushStyleColor(ImGuiCol_Text, shareColor);
					ImGui::Text("%.2f ms (%.1f%%)", r.frameMs, share);
					ImGui::PopStyleColor();
					ImGui::TableSetColumnIndex(3);
					ImGui::PushStyleColor(ImGuiCol_Text, shareColor);
					if (r.drawCalls == 0 || r.costPerCallUs <= 0.0f)
						ImGui::TextUnformatted("0 ms");
					else if (r.costPerCallUs >= 1000.0f)
						ImGui::Text("%.2f ms", r.costPerCallUs / 1000.0f);
					else
						ImGui::Text("%.2f us", r.costPerCallUs);
					ImGui::PopStyleColor();
				}
				ImGui::EndTable();
			}

			void DrawPassTable(const Perf::Snapshot& a_snapshot)
			{
				if (a_snapshot.passes.empty()) {
					ImGui::TextUnformatted("No timings yet.");
					return;
				}

				const float frameGpu = a_snapshot.frameGpuMs > 0.0f ? a_snapshot.frameGpuMs : 1.0f;

				constexpr ImGuiTableFlags tableFlags =
					ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp;
				if (!ImGui::BeginTable("light-processes", 4, tableFlags)) {
					return;
				}

				ImGui::TableSetupColumn("Process", ImGuiTableColumnFlags_WidthStretch, 0.45f);
				ImGui::TableSetupColumn("GPU ms", ImGuiTableColumnFlags_WidthFixed, 70.0f);
				ImGui::TableSetupColumn("CPU ms", ImGuiTableColumnFlags_WidthFixed, 70.0f);
				ImGui::TableSetupColumn("Share", ImGuiTableColumnFlags_WidthFixed, 130.0f);
				ImGui::TableHeadersRow();

				float total = 0.0f;
				for (const auto& pass : a_snapshot.passes) {
					total += pass.gpuMs;
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0);
					ImGui::TextUnformatted(pass.name.c_str());
					ImGui::TableSetColumnIndex(1);
					ImGui::Text("%.2f", pass.gpuMs);
					ImGui::TableSetColumnIndex(2);
					ImGui::Text("%.2f", pass.cpuMs);
					ImGui::TableSetColumnIndex(3);
					const float share = std::clamp(pass.gpuMs / frameGpu, 0.0f, 1.0f);
					char label[32];
					std::snprintf(label, sizeof(label), "%.1f%%", share * 100.0f);
					ImGui::ProgressBar(share, ImVec2(-1.0f, 0.0f), label);
				}

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextUnformatted("Light processes total");
				ImGui::TableSetColumnIndex(1);
				ImGui::Text("%.2f", total);
				ImGui::TableSetColumnIndex(3);
				char label[32];
				std::snprintf(label, sizeof(label), "%.1f%%", std::clamp(total / frameGpu, 0.0f, 1.0f) * 100.0f);
				ImGui::ProgressBar(std::clamp(total / frameGpu, 0.0f, 1.0f), ImVec2(-1.0f, 0.0f), label);

				ImGui::EndTable();
			}

			bool g_blockedInput = false;

			bool IsInMenuOrLoading()
			{
				if (auto* ui = RE::UI::GetSingleton()) {
					return ui->IsMenuOpen(RE::MainMenu::MENU_NAME) ||
						ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) ||
						ui->IsMenuOpen(RE::FaderMenu::MENU_NAME);
				}
				return true;
			}

			void ReleaseGameplayPause()
			{
				if (!g_pausedGame) {
					return;
				}
				if (auto* ui = RE::UI::GetSingleton()) {
					if (ui->numPausesGame > 0) {
						--ui->numPausesGame;
					}
				}
				g_pausedGame = false;
			}

			void SetVisible(bool a_visible)
			{
				if (g_visible == a_visible) {
					return;
				}
				g_visible = a_visible;

				if (a_visible) {
					// Only pause the simulation during active gameplay; never pause MainMenu or LoadingMenu.
					if (!g_pausedGame && !IsInMenuOrLoading()) {
						if (auto* ui = RE::UI::GetSingleton()) {
							++ui->numPausesGame;
							g_pausedGame = true;
						}
					}
					if (!g_blockedInput) {
						if (auto* controlMap = RE::ControlMap::GetSingleton()) {
							g_savedIgnoreKeyboardMouse = controlMap->ignoreKeyboardMouse;
							controlMap->ignoreKeyboardMouse = true;
							g_blockedInput = true;
						}
					}
					if (auto* scene = Scene::GetSingleton()) {
						// LoadUserSettings() already filled the edit buffer from the user INI. Do not
						// clobber it with Scene::m_Settings: while PT is off that copy can be stale
						// (Scene::Execute, which applies pending settings, does not run).
						if (!g_settingsValid) {
							g_settings = scene->m_Settings;
							g_settingsValid = true;
						}
					}
					::ClipCursor(nullptr);
				} else {
					ReleaseGameplayPause();
					if (g_blockedInput) {
						if (auto* controlMap = RE::ControlMap::GetSingleton()) {
							controlMap->ignoreKeyboardMouse = g_savedIgnoreKeyboardMouse;
						}
						g_blockedInput = false;
					}
				}
			}
		}

		namespace
		{
			struct DispatchInputEventHook
			{
				static void thunk(RE::BSTEventSource<RE::InputEvent*>* a_dispatcher, RE::InputEvent* const* a_events)
				{
					RememberGameKeyEvents(a_events);
					if (g_visible || Host::Bootstrap::GetWarmupProgress().active) {
						// Feed an empty input list to Skyrim while the CERT menu or startup shader compilation is active.
						constexpr RE::InputEvent* const dummy = nullptr;
						func(a_dispatcher, &dummy);
						return;
					}
					func(a_dispatcher, a_events);
				}

				static inline REL::Relocation<decltype(thunk)> func;
			};

			bool g_inputHookInstalled = false;
		}

		void InstallInputHook()
		{
			if (g_inputHookInstalled) {
				return;
			}
			g_inputHookInstalled = true;

			// Same dispatch call hooked by Community Shaders (BSInputDeviceManager::PollInputDevices -> SendEvent).
			SKSE::AllocTrampoline(14);
			const REL::Relocation<std::uintptr_t> target{ RELOCATION_ID(67315, 68617) };
			DispatchInputEventHook::func = SKSE::GetTrampoline().write_call<5>(
				target.address() + REL::Relocate(0x7B, 0x7B, 0x81),
				DispatchInputEventHook::thunk);
			logger::info("[PerfMenu] input dispatch hook installed");
		}

		void LoadUserSettings(Settings& a_settings)
		{
			LoadUserSettingsFromFile(&a_settings);
			g_settings = a_settings;
			g_settingsValid = true;
		}

		namespace
		{
			std::string NormalizeKey(const std::string& a_name)
			{
				std::string key;
				key.reserve(a_name.size());
				for (const char c : a_name) {
					if (c == '_' || c == '-' || c == ' ') {
						continue;
					}
					key.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
				}
				return key;
			}
		}

		bool SetSettingStringValue(const std::string& a_name, const std::string& a_value)
		{
			const std::string key = NormalizeKey(a_name);
			if (key == "season" || key == "grassseason" || key == "grassseasonmode") {
				std::string v;
				for (char c : a_value) {
					if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
						v.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
				}
				int mode = -1;
				if (v == "auto" || v == "0") mode = 0;
				else if (v == "spring" || v == "1") mode = 1;
				else if (v == "summer" || v == "2") mode = 2;
				else if (v == "autumn" || v == "fall" || v == "3") mode = 3;
				else if (v == "winter" || v == "4") mode = 4;
				if (mode < 0)
					return false;
				return SetSettingByName("grassseasonmode", static_cast<double>(mode));
			}
			return false;
		}

		bool SetSettingByName(const std::string& a_name, double a_value)
		{
			const std::string key = NormalizeKey(a_name);
			const bool b = a_value != 0.0;
			const int i = static_cast<int>(std::lround(a_value));

			// [remake] Temporary cloud genus isolation, never written to user settings.
			if (key == "cloudtype") {
				if (i < 0 || i > 10) return false;
				::Pass::Utility::Atmosphere::CloudOverride.store(i);
				return true;
			}
			// Tone mapping / overlays are independent of Settings and take effect immediately.
			if (key == "tonemap" || key == "tonemapper" || key == "tonemapmode") {
				auto tm = Host::D3D11On12::GetToneMapSettings();
				tm.tonemapMode = std::clamp(i, 0, 3);
				Host::D3D11On12::SetToneMapSettings(tm);
				return true;
			}
			if (key == "autoexposure") {
				auto tm = Host::D3D11On12::GetToneMapSettings();
				tm.autoExposure = b;
				Host::D3D11On12::SetToneMapSettings(tm);
				return true;
			}
			if (key == "convertap1" || key == "convertap1tosrgb") {
				auto tm = Host::D3D11On12::GetToneMapSettings();
				tm.convertAP1ToSRGB = b;
				Host::D3D11On12::SetToneMapSettings(tm);
				return true;
			}
			if (key == "applygamma" || key == "gamma") {
				auto tm = Host::D3D11On12::GetToneMapSettings();
				tm.applyGamma = b;
				Host::D3D11On12::SetToneMapSettings(tm);
				return true;
			}
			if (key == "exposurebias" || key == "exposure" || key == "ev") {
				auto tm = Host::D3D11On12::GetToneMapSettings();
				tm.exposureBiasEV = std::clamp(static_cast<float>(a_value), -4.0f, 4.0f);
				Host::D3D11On12::SetToneMapSettings(tm);
				return true;
			}
			if (key == "timings" || key == "timerqueries") {
				g_settings.DebugSettings.Timings = static_cast<TimingMode>(std::clamp(i, 0, 2));
				if (auto* scene = Scene::GetSingleton())
					scene->m_Settings.DebugSettings.Timings = g_settings.DebugSettings.Timings;
				return true;
			}
			if (key == "showperformance") {
				SetOverlayEnabled("perf", b);
				return true;
			}
			if (key == "showframeinspector" || key == "inspector") {
				SetOverlayEnabled("inspector", b);
				return true;
			}
			if (key == "menu" || key == "menuvisible") {
				SetMenuVisible(b);
				return true;
			}

			if (!g_settingsValid) {
				if (auto* scene = Scene::GetSingleton()) {
					g_settings = scene->m_Settings;
					g_settingsValid = true;
				} else {
					return false;
				}
			}

			if (key == "enabled" || key == "pathtracing") {
				g_settings.Enabled = b;
			} else if (key == "denoiser") {
				g_settings.GeneralSettings.Denoiser = static_cast<Denoiser>(std::clamp(i, 0, 4));
			} else if (key == "raytracedshadows" || key == "shadows") {
				g_settings.GeneralSettings.RaytracedShadows = b;
			} else if (key == "remakepipeline" || key == "remake") {
				g_settings.GeneralSettings.RemakePipeline = b;
			} else if (key == "bounces") {
				g_settings.RaytracingSettings.Bounces = std::clamp(i, 1, 8);
			} else if (key == "spp" || key == "samplesperpixel") {
				g_settings.RaytracingSettings.SamplesPerPixel = std::clamp(i, 1, 8);
			} else if (key == "russianroulette" || key == "rr") {
				g_settings.RaytracingSettings.RussianRoulette = static_cast<RussianRoulette>(std::clamp(i, 0, 2));
			} else if (key == "resolutionscale") {
				g_settings.RaytracingSettings.ResolutionScale = std::clamp(static_cast<float>(a_value), 0.5f, 1.0f);
			} else if (key == "waterindirectlighting" || key == "waterlighting") {
				g_settings.RaytracingSettings.WaterIndirectLighting = b;
			} else if (key == "pathtracingcull" || key == "cull") {
				g_settings.ExperimentalSettings.PathTracingCull = static_cast<PTCullMode>(std::clamp(i, 0, 2));
			} else if (key == "globallights") {
				g_settings.ExperimentalSettings.GlobalLights = b;
			} else if (key == "rendertreelod") {
				g_settings.ExperimentalSettings.RenderTreeLOD = b;
			} else if (key == "rendergrass") {
				g_settings.ExperimentalSettings.RenderGrass = b;
			} else if (key == "grass3d") {
				g_settings.ExperimentalSettings.Grass3D = b;
			} else if (key == "grasscover") {
				g_settings.ExperimentalSettings.GrassCover = b;
			} else if (key == "grassseasonmode" || key == "grassseason") {
				g_settings.ExperimentalSettings.GrassSeasonMode = std::clamp(i, 0, 4);
			} else if (key == "clusterblas") {
				ClusterManager::GetSingleton()->SetEnabled(b);
			} else if (key == "restirgi" || key == "restir") {
				g_settings.ReSTIRGI.Enabled = b;
			} else if (key == "sharc") {
				g_settings.SHaRCSettings.Enabled = b;
			} else if (key == "stableplanes") {
				g_settings.AdvancedSettings.StablePlanes = b;
			} else if (key == "lightingsky" || key == "skymult") {
				g_settings.LightingSettings.Sky = static_cast<float>(a_value);
			} else if (key == "lightingpoint" || key == "pointmult") {
				g_settings.LightingSettings.Point = static_cast<float>(a_value);
			} else if (key == "lightingdirectional" || key == "directionalmult") {
				g_settings.LightingSettings.Directional = static_cast<float>(a_value);
			} else if (key == "lightingemissive" || key == "emissivemult") {
				g_settings.LightingSettings.Emissive = static_cast<float>(a_value);
			} else if (key == "lightingeffect" || key == "effectmult") {
				g_settings.LightingSettings.Effect = static_cast<float>(a_value);
			} else if (key == "celestialcolors") {
				g_settings.LightingSettings.CelestialColors = static_cast<CelestialColorMode>(std::clamp(i, 0, 2));
			} else if (key == "ptdebugview" || key == "debugview") {
				g_settings.DebugSettings.PTDebugView = std::clamp(i, 0, 3);
			} else if (key == "albedodebug" || key == "albedoview") {
				g_settings.DebugSettings.AlbedoDebug = std::clamp(i, 0, 5);
			} else {
				return false;
			}

			ApplySettingsToScene();
			return true;
		}

		void SetOverlayEnabled(const std::string& a_name, bool a_enabled)
		{
			const std::string key = NormalizeKey(a_name);
			if (key == "perf" || key == "performance" || key == "showperformance") {
				g_showPerformance = a_enabled;
			} else if (key == "inspector" || key == "frameinspector" || key == "showframeinspector") {
				g_showFrameInspector = a_enabled;
			}
		}

		void SetMenuVisible(bool a_visible)
		{
			SetVisible(a_visible);
		}

		std::vector<std::string> DescribeSettings()
		{
			std::vector<std::string> lines;

			if (!g_settingsValid) {
				if (auto* scene = Scene::GetSingleton()) {
					g_settings = scene->m_Settings;
					g_settingsValid = true;
				}
			}

			const auto& s = g_settings;
			lines.push_back(std::format("enabled={}", s.Enabled ? 1 : 0));
			lines.push_back(std::format("denoiser={}", static_cast<int>(s.GeneralSettings.Denoiser)));
			lines.push_back(std::format("raytracedshadows={}", s.GeneralSettings.RaytracedShadows ? 1 : 0));
			lines.push_back(std::format("remakepipeline={}", s.GeneralSettings.RemakePipeline ? 1 : 0));
			lines.push_back(std::format("bounces={}", s.RaytracingSettings.Bounces));
			lines.push_back(std::format("spp={}", s.RaytracingSettings.SamplesPerPixel));
			lines.push_back(std::format("russianroulette={}", static_cast<int>(s.RaytracingSettings.RussianRoulette)));
			lines.push_back(std::format("resolutionscale={:.2f}", s.RaytracingSettings.ResolutionScale));
			lines.push_back(std::format("waterindirectlighting={}", s.RaytracingSettings.WaterIndirectLighting ? 1 : 0));
			lines.push_back(std::format("pathtracingcull={}", static_cast<int>(s.ExperimentalSettings.PathTracingCull)));
			lines.push_back(std::format("globallights={}", s.ExperimentalSettings.GlobalLights ? 1 : 0));
			lines.push_back(std::format("rendertreelod={}", s.ExperimentalSettings.RenderTreeLOD ? 1 : 0));
			lines.push_back(std::format("rendergrass={}", s.ExperimentalSettings.RenderGrass ? 1 : 0));
			lines.push_back(std::format("grass3d={}", s.ExperimentalSettings.Grass3D ? 1 : 0));
			lines.push_back(std::format("grasscover={}", s.ExperimentalSettings.GrassCover ? 1 : 0));
			lines.push_back(std::format("season={}", s.ExperimentalSettings.GrassSeasonMode));
			lines.push_back(std::format("clusterblas={}", ClusterManager::GetSingleton()->IsEnabled() ? 1 : 0));
			lines.push_back(std::format("restirgi={}", s.ReSTIRGI.Enabled ? 1 : 0));
			lines.push_back(std::format("sharc={}", s.SHaRCSettings.Enabled ? 1 : 0));
			lines.push_back(std::format("stableplanes={}", s.AdvancedSettings.StablePlanes ? 1 : 0));
			lines.push_back(std::format("cloudtype={}", ::Pass::Utility::Atmosphere::CloudOverride.load())); // [remake]
			lines.push_back(std::format("skymult={:.2f}", s.LightingSettings.Sky));
			lines.push_back(std::format("pointmult={:.2f}", s.LightingSettings.Point));
			lines.push_back(std::format("directionalmult={:.2f}", s.LightingSettings.Directional));
			lines.push_back(std::format("emissivemult={:.2f}", s.LightingSettings.Emissive));
			lines.push_back(std::format("effectmult={:.2f}", s.LightingSettings.Effect));
			lines.push_back(std::format("ptdebugview={}", s.DebugSettings.PTDebugView));
			lines.push_back(std::format("albedodebug={}", s.DebugSettings.AlbedoDebug));
			lines.push_back(std::format("timings={}", static_cast<int>(s.DebugSettings.Timings)));

			const auto tm = Host::D3D11On12::GetToneMapSettings();
			lines.push_back(std::format("tonemap={}", tm.tonemapMode));
			lines.push_back(std::format("autoexposure={}", tm.autoExposure ? 1 : 0));
			lines.push_back(std::format("convertap1={}", tm.convertAP1ToSRGB ? 1 : 0));
			lines.push_back(std::format("applygamma={}", tm.applyGamma ? 1 : 0));
			lines.push_back(std::format("exposure={:.2f}", tm.exposureBiasEV));
			lines.push_back(std::format("showperformance={}", g_showPerformance ? 1 : 0));
			lines.push_back(std::format("showframeinspector={}", g_showFrameInspector ? 1 : 0));
			lines.push_back(std::format("menuvisible={}", g_visible ? 1 : 0));

			const auto tel = Host::D3D11On12::GetToneMapTelemetry();
			lines.push_back(std::format("avg_luma={:.4f}", tel.avgLuminance));
			lines.push_back(std::format("target_ev={:+.2f}", tel.targetEV));
			lines.push_back(std::format("adapted_ev={:+.2f}", tel.adaptedEV));
			lines.push_back(std::format("gain={:.2f}", tel.appliedExposure));
			return lines;
		}

		bool Initialize(ID3D11Device* a_device, ID3D11DeviceContext* a_context, HWND a_window)
		{
			if (g_initialized) {
				return true;
			}
			LoadUserSettingsFromFile(nullptr);
			if (!a_device || !a_context || !a_window) {
				return false;
			}

			IMGUI_CHECKVERSION();
			ImGui::CreateContext();

			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;  // no imgui.ini next to the game executable
			io.LogFilename = nullptr;

			ApplyMenuStyle();

			// A real font keeps the numbers readable at 1440p and above.
			if (!io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 21.0f)) {
				io.Fonts->AddFontDefault();
			}

			if (!ImGui_ImplWin32_Init(a_window)) {
				ImGui::DestroyContext();
				return false;
			}

			if (!ImGui_ImplDX11_Init(a_device, a_context)) {
				ImGui_ImplWin32_Shutdown();
				ImGui::DestroyContext();
				return false;
			}

			g_initialized = true;
			g_visible = false;
			// g_showPerformance is restored by LoadUserSettingsFromFile(nullptr) above.
			g_context = a_context;
			g_window = a_window;
			g_lastFrame = std::chrono::steady_clock::now();

			logger::info("[PerfMenu] initialized (ImGui + D3D11 + Win32), End opens the ray tracing menu");
			return true;
		}

		void Shutdown()
		{
			if (!g_initialized) {
				return;
			}

			SetVisible(false);
			ImGui_ImplDX11_Shutdown();
			ImGui_ImplWin32_Shutdown();
			ImGui::DestroyContext();
			g_initialized = false;
			g_context = nullptr;
			g_window = nullptr;
		}

		bool IsVisible()
		{
			return g_visible;
		}

		bool HandleWindowMessage(HWND a_window, UINT a_message, WPARAM a_wParam, LPARAM a_lParam)
		{
			if (g_initialized && a_window==g_window && a_message==WM_KEYDOWN && a_wParam==VK_PAUSE &&
                ::GetForegroundWindow()==g_window) {
                Harness::Stop();
                return true;
            }
            if (!g_initialized || !g_visible || a_window != g_window) {
				return false;
			}

			// Mouse buttons are fed from GetAsyncKeyState in Render() (one authoritative source, so a
			// physical click can never arrive twice). Forwarding them to the Win32 backend as well
			// produced duplicate down/up pairs: checkboxes toggled twice in a row and combo popups
			// closed immediately after opening.
			switch (a_message) {
			case WM_LBUTTONDOWN:
			case WM_LBUTTONUP:
			case WM_LBUTTONDBLCLK:
			case WM_RBUTTONDOWN:
			case WM_RBUTTONUP:
			case WM_MBUTTONDOWN:
			case WM_MBUTTONUP:
				return true;
			default:
				break;
			}

			ImGui_ImplWin32_WndProcHandler(a_window, a_message, a_wParam, a_lParam);

			switch (a_message) {
			case WM_SETCURSOR:
			case WM_MOUSEMOVE:
			case WM_LBUTTONDOWN:
			case WM_LBUTTONUP:
			case WM_LBUTTONDBLCLK:
			case WM_RBUTTONDOWN:
			case WM_RBUTTONUP:
			case WM_MBUTTONDOWN:
			case WM_MBUTTONUP:
			case WM_MOUSEWHEEL:
			case WM_MOUSEHWHEEL:
			case WM_KEYDOWN:
			case WM_KEYUP:
			case WM_SYSKEYDOWN:
			case WM_SYSKEYUP:
			case WM_CHAR:
			case WM_INPUT:
				return true;  // the menu consumes input while it is open
			default:
				return false;
			}
		}

		void Render(ID3D11RenderTargetView* a_target, uint32_t a_width, uint32_t a_height)
		{
			if (!g_initialized || !a_target || a_width == 0 || a_height == 0) {
				return;
			}

			if (g_window && ::GetForegroundWindow()==g_window && (::GetAsyncKeyState(VK_PAUSE)&0x8000))
                Harness::Stop();
            const bool showHarness=g_visible || Harness::stopped || Harness::Now()<Harness::showUntil;
            const bool keyDown = g_captureHotkey == 0 && (GetAsyncKeyState(kToggleKey) & 0x8000) != 0;
			if (keyDown && !g_keyDown) {
				SetVisible(!g_visible);
			}
			g_keyDown = keyDown;

			if (g_window && ::GetForegroundWindow() == g_window && !g_visible && g_captureHotkey == 0) {
				const bool probeDown = HotkeyMatches(g_probeHotkey);
				if (probeDown && !g_probeHotkeyDown) {
					auto* graph = Renderer::GetSingleton() ? Renderer::GetSingleton()->GetRenderGraph() : nullptr;
					auto* pt = graph ? graph->GetPass<Pass::PathTracing>() : nullptr;
					if (pt)
						pt->TriggerProbe(5.0f);
				}
				g_probeHotkeyDown = probeDown;
				const bool observeDown = HotkeyMatches(g_observeHotkey);
				if (observeDown && !g_observeHotkeyDown)
					McpBridge::Get().TriggerHotkeyObserve();
				g_observeHotkeyDown = observeDown;
			} else {
				g_probeHotkeyDown = false;
				g_observeHotkeyDown = false;
			}

			const auto snapshot = Perf::Get();
			RecordFrameHistory(snapshot);

			// Never hold gameplay pause across a loading screen or main menu transition.
			if (g_pausedGame && IsInMenuOrLoading()) {
				ReleaseGameplayPause();
			}

			const auto warmup = Host::Bootstrap::GetWarmupProgress();
			if (!g_visible && !g_showPerformance && !g_showFrameInspector && !warmup.active && !showHarness) {
				return;
			}

			const auto now = std::chrono::steady_clock::now();
			const float deltaSeconds = std::chrono::duration<float>(now - g_lastFrame).count();
			g_lastFrame = now;

			// Mirror Community Shaders cursor handling: draw ImGui cursor when open (which hides the OS
			// cursor in imgui_impl_win32) and disable cursor changes completely when closed.
			ImGuiIO& io = ImGui::GetIO();
			if (g_visible) {
				io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
				io.MouseDrawCursor = true;
			} else {
				io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
				io.MouseDrawCursor = false;
			}

			static int s_renderedFrames = 0;
			const bool trace = s_renderedFrames < 3;

			if (trace) {
				logger::info("[PerfMenu] render {}: ImGui_ImplDX11_NewFrame + Win32_NewFrame", s_renderedFrames);
			}
			// DX11 NewFrame builds the font atlas and GPU resources on the first frame.
			ImGui_ImplDX11_NewFrame();
			ImGui_ImplWin32_NewFrame();

			io.DisplaySize = ImVec2(static_cast<float>(a_width), static_cast<float>(a_height));
			io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
			io.DeltaTime = std::clamp(deltaSeconds, 1.0f / 1000.0f, 0.25f);

			if (g_visible && g_window) {
				::ClipCursor(nullptr);

				// Map cursor coordinates from the Win32 client area into backbuffer space (fixes DPI/resolution mismatch).
				RECT clientRect{};
				POINT cursorPos{};
				if (::GetClientRect(g_window, &clientRect) &&
					::GetCursorPos(&cursorPos) &&
					::ScreenToClient(g_window, &cursorPos)) {
					const float clientW = static_cast<float>(clientRect.right - clientRect.left);
					const float clientH = static_cast<float>(clientRect.bottom - clientRect.top);
					if (clientW > 0.0f && clientH > 0.0f) {
						const float scaleX = static_cast<float>(a_width) / clientW;
						const float scaleY = static_cast<float>(a_height) / clientH;
						io.AddMousePosEvent(
							static_cast<float>(cursorPos.x) * scaleX,
							static_cast<float>(cursorPos.y) * scaleY);
					}
				}

				// Poll mouse buttons directly: the engine's DirectInput path can swallow the Win32
				// button messages, and the message-based path alone left the menu unclickable.
				if (::GetForegroundWindow() == g_window) {
					static bool s_prevButtons[3] = { false, false, false };
					static constexpr int kMouseButtons[3] = { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON };
					for (int i = 0; i < 3; ++i) {
						const bool isDown = (::GetAsyncKeyState(kMouseButtons[i]) & 0x8000) != 0;
						if (isDown != s_prevButtons[i]) {
							s_prevButtons[i] = isDown;
							io.AddMouseButtonEvent(i, isDown);
						}
					}
				}
			}

			if (trace) {
				logger::info("[PerfMenu] render {}: ImGui::NewFrame", s_renderedFrames);
			}
			UpdateHotkeyConflicts();
			ImGui::NewFrame();

			if (g_visible && g_captureHotkey != 0 && g_window && ::GetForegroundWindow() == g_window) {
				Hotkey& target = g_captureHotkey == 1 ? g_probeHotkey : g_observeHotkey;
				target.ctrl = (::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
				target.alt = (::GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
				target.shift = (::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
				int captured = 0;
				if ((::GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0)
					captured = VK_ESCAPE;
				else {
					for (int key = 1; key <= 255; ++key) {
						if (key == VK_END || key == VK_CONTROL || key == VK_LCONTROL || key == VK_RCONTROL ||
							key == VK_MENU || key == VK_LMENU || key == VK_RMENU || key == VK_SHIFT ||
							key == VK_LSHIFT || key == VK_RSHIFT || key == VK_LBUTTON || key == VK_RBUTTON)
							continue;
						if ((::GetAsyncKeyState(key) & 0x8000) != 0) {
							captured = key;
							break;
						}
					}
				}
				if (captured != 0) {
					if (captured == VK_ESCAPE)
						LoadHotkeys();
					else {
						target.key = captured;
						target.systemConflict = false;
						target.gameConflict = g_gameKeyEvents.contains(captured);
						SaveHotkeys();
					}
					g_captureHotkey = 0;
					g_probeHotkeyDown = false;
					g_observeHotkeyDown = false;
				}
			}

			if (g_visible && !warmup.active) {
				const float winW = static_cast<float>(a_width) * 0.90f;
				const float winH = static_cast<float>(a_height) * 0.88f;
				ImGui::SetNextWindowPos(
					ImVec2((static_cast<float>(a_width) - winW) * 0.5f, (static_cast<float>(a_height) - winH) * 0.5f),
					ImGuiCond_Always);
				ImGui::SetNextWindowSize(ImVec2(winW, winH), ImGuiCond_Always);
				constexpr ImGuiWindowFlags windowFlags =
					ImGuiWindowFlags_NoTitleBar |
					ImGuiWindowFlags_NoCollapse |
					ImGuiWindowFlags_NoResize |
					ImGuiWindowFlags_NoMove |
					ImGuiWindowFlags_NoSavedSettings;

				if (ImGui::Begin("##cert-main-menu", nullptr, windowFlags)) {
					// Top header bar (Community Shaders style)
					const char* title = "CERT Ray Tracing";
					const float availW = ImGui::GetContentRegionAvail().x;
					const float titleW = ImGui::CalcTextSize(title).x;
					ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (availW - titleW) * 0.5f));
					ImGui::TextUnformatted(title);
					ImGui::SameLine();
					ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - 28.0f);
					if (ImGui::SmallButton("X")) {
						SetVisible(false);
					}
					ImGui::Separator();

					// Two-column body (left navigation sidebar + right content area)
					const float footerHeight = ImGui::GetFrameHeightWithSpacing() + 6.0f;
					const float bodyHeight = std::max(120.0f, ImGui::GetContentRegionAvail().y - footerHeight);

					ImGui::BeginChild("##cert-sidebar", ImVec2(230.0f, bodyHeight), ImGuiChildFlags_None);
					{
						ImGui::Spacing();
						ImGui::TextDisabled("  SECTIONS");
						ImGui::Separator();
						ImGui::Spacing();

						if (ImGui::Selectable("  Ray Tracing", g_activeTab == MenuTab::RayTracing)) {
							g_activeTab = MenuTab::RayTracing;
						}
						if (ImGui::Selectable("  Lighting", g_activeTab == MenuTab::Lighting)) {
							g_activeTab = MenuTab::Lighting;
						}
						if (ImGui::Selectable("  Performance", g_activeTab == MenuTab::Performance)) {
							g_activeTab = MenuTab::Performance;
						}
						if (ImGui::Selectable("  Debug", g_activeTab == MenuTab::Debug)) {
							g_activeTab = MenuTab::Debug;
						}

						ImGui::Spacing();
						ImGui::Spacing();
						ImGui::TextDisabled("  OVERLAY");
						ImGui::Separator();
						ImGui::Spacing();
						if (ImGui::Checkbox("Show Performance", &g_showPerformance)) {
							if (EnsureSettingsSynced()) {
								SaveUserSettings(g_settings);
							}
						}
						if (ImGui::Checkbox("Show Frame Inspector", &g_showFrameInspector)) {
							if (EnsureSettingsSynced()) {
								SaveUserSettings(g_settings);
							}
						}
						ImGui::TextDisabled("Shown in top-left\nwhen menu closes");
					}
					ImGui::EndChild();

					ImGui::SameLine();

					ImGui::BeginChild("##cert-content", ImVec2(0.0f, bodyHeight), ImGuiChildFlags_None);
					{
						ImGui::Spacing();
						switch (g_activeTab) {
						case MenuTab::RayTracing:
							DrawRayTracingTab();
							break;
						case MenuTab::Lighting:
							DrawLightingTab();
							ImGui::Spacing();
							ImGui::TextDisabled("CURRENT LIGHTING STATE");
							ImGui::Separator();
							ImGui::Spacing();
							DrawLightingState(snapshot);
							break;
						case MenuTab::Performance:
							ImGui::TextDisabled("FRAME TIMING");
							ImGui::Separator();
							ImGui::Spacing();
							if (snapshot.valid) {
								const float fps = snapshot.frameGpuMs > 0.0f ? 1000.0f / snapshot.frameGpuMs : 0.0f;
								ImGui::Text("Frame %llu: GPU %.2f ms, CPU %.2f ms, %.1f FPS",
									static_cast<unsigned long long>(snapshot.frameIndex),
									snapshot.frameGpuMs, snapshot.frameCpuMs, fps);
								DrawFrameGraph();
							} else {
								ImGui::TextDisabled("No frame data yet.");
							}
							ImGui::Spacing();
							ImGui::TextDisabled("LIGHTING STATE");
							ImGui::Separator();
							ImGui::Spacing();
							DrawLightingState(snapshot);
							ImGui::Spacing();
							ImGui::TextDisabled("GPU PASSES");
							ImGui::Separator();
							ImGui::Spacing();
							DrawPassTable(snapshot);
							ImGui::Spacing();
							DrawShaderDrawCalls();
							break;
						case MenuTab::Debug:
							DrawDebugTab();
							break;
						}
					}
					ImGui::EndChild();

					// Bottom status bar (Community Shaders style)
					ImGui::Separator();
					const float fps = (snapshot.valid && snapshot.frameGpuMs > 0.0f) ? (1000.0f / snapshot.frameGpuMs) : 0.0f;
					char cacheStatus[96];
					if (warmup.active) {
						std::snprintf(cacheStatus, sizeof(cacheStatus), "Compiling active preset (%d/%d)...", warmup.completed, warmup.total);
					} else if (warmup.bgActive) {
						std::snprintf(cacheStatus, sizeof(cacheStatus), "Shaders ready  *  background warmup %d/%d",
							warmup.bgCompleted, warmup.bgTotal);
					} else if (warmup.finished) {
						std::snprintf(cacheStatus, sizeof(cacheStatus), "Shaders cached (%d/%d + %d)",
							warmup.completed, warmup.total, warmup.bgTotal);
					} else {
						std::snprintf(cacheStatus, sizeof(cacheStatus), "Shaders ready");
					}
					ImGui::TextDisabled("  * %s   * Linear: %s   * ACEScg: %s   * Cell: %s   * GPU: %.2f ms (%.1f FPS)   * Press End to close",
						cacheStatus,
						snapshot.linearLighting ? "ON" : "OFF",
						snapshot.acescg ? "ON" : "OFF",
						snapshot.interior ? "Interior" : "Exterior",
						snapshot.valid ? snapshot.frameGpuMs : 0.0f,
						fps);
				}
				ImGui::End();
			}

			if (warmup.active) {
				DrawShaderWarmupOverlay(warmup, a_width, a_height);
			} else if (!g_visible) {
				// The overlay needs per-pass CPU/GPU timings even with TimingMode::Disabled.
				// Never disable what the MCP bridge keeps on for backend metrics (perf_stats).
				Host::Perf::SetStatsEnabled(g_showPerformance || Host::Perf::StatsEnabled());
				if (g_showPerformance) {
					DrawPerformanceOverlay(snapshot);
				}
				if (g_showFrameInspector) {
					DrawFrameInspectorOverlay(snapshot, a_width);
				}
			}

			if (trace) {
				logger::info("[PerfMenu] render {}: ImGui::Render", s_renderedFrames);
			}
			if (showHarness) {
                const bool locked=Harness::stopped.load();
                ImGui::SetNextWindowPos(ImVec2(a_width*0.5f,10),ImGuiCond_Always,ImVec2(0.5f,0));
                ImGui::SetNextWindowBgAlpha(0.92f);
                ImGui::Begin("##testHarness",nullptr,ImGuiWindowFlags_AlwaysAutoResize |
                    ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                    (g_visible ? 0 : ImGuiWindowFlags_NoInputs));
                ImGui::TextColored(locked ? ImVec4(1,.35f,.26f,1) : ImVec4(.4f,.9f,1,1),
                    "%s",locked ? "CERT   /   REMOTE STOPPED" : "CERT   /   TEST SESSION");
                ImGui::SameLine();
                if (g_visible) {
                    if (!locked) {
                        ImGui::PushStyleColor(ImGuiCol_Button,ImVec4(.8f,.12f,.09f,1));
                        if (ImGui::Button("STOP  [Pause]")) Harness::Stop();
                        ImGui::PopStyleColor();
                    } else if (Harness::drained && ImGui::Button("Resume remote control")) Harness::resumeRequested=true;
                } else ImGui::TextUnformatted(locked ? "End: controls" : "Pause: STOP   End: controls");
                {
                    std::lock_guard lock(Harness::guard);
                    ImGui::TextUnformatted(Harness::location.c_str());
                    ImGui::Separator();
                    for (auto& line:Harness::events) ImGui::TextUnformatted(line.c_str());
                }
                ImGui::End();
            }
            ImGui::Render();

			// ImGui's D3D11 backend renders into whatever render target is bound to the context and
			// restores the state it changed afterwards, so bind the presented backbuffer here.
			ID3D11RenderTargetView* targets[] = { a_target };
			g_context->OMSetRenderTargets(1, targets, nullptr);
			if (trace) {
				logger::info("[PerfMenu] render {}: RenderDrawData", s_renderedFrames);
			}
			ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
			g_context->OMSetRenderTargets(0, nullptr, nullptr);
			if (trace) {
				logger::info("[PerfMenu] render {}: done", s_renderedFrames);
			}
			++s_renderedFrames;
		}
	}
}
