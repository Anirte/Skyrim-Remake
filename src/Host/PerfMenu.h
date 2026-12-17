#pragma once

#include <Windows.h>
#include <cstdint>
#include <string>
#include <vector>
#include <vector>

#include "Types/Settings.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;

// In-game CERT menu (ImGui over the engine's own D3D11 device), opened and closed with End.
// Ray tracing parameters are edited in place and applied through Scene::UpdateSettings, and the
// light-related performance counters can be shown as an overlay inside the same window.
namespace Host
{
	namespace PerfMenu
	{
		// Installs the engine input-queue hook (Community Shaders approach) to freeze the game cursor and UI while open.
		void InstallInputHook();
		// Loads persisted user menu settings into a_settings before the renderer starts.
		void LoadUserSettings(Settings& a_settings);

		// Remote (MCP bridge) control of the menu's own state, so automated checks do not need a mouse.
		// a_name is a case-insensitive setting name ("denoiser", "bounces", "tonemap", "exposure", ...).
		bool SetSettingByName(const std::string& a_name, double a_value);
		// [remake][grasscover] String-valued settings (e.g. "season auto|spring|summer|autumn|winter").
		bool SetSettingStringValue(const std::string& a_name, const std::string& a_value);
		void SetOverlayEnabled(const std::string& a_name, bool a_enabled);
		void SetMenuVisible(bool a_visible);
		std::vector<std::string> DescribeSettings();

		bool Initialize(ID3D11Device* a_device, ID3D11DeviceContext* a_context, HWND a_window);
		void Shutdown();

		// Draws the menu into the presented backbuffer. Called on the present thread, after the
		// engine (and CERT) have finished the frame.
		void Render(ID3D11RenderTargetView* a_target, uint32_t a_width, uint32_t a_height);

		// Feeds input to the menu and tells the window procedure whether the game should see the
		// message as well. Returns true while the menu is open and consumes input.
		bool HandleWindowMessage(HWND a_window, UINT a_message, WPARAM a_wParam, LPARAM a_lParam);

		bool IsVisible();
	}
}
