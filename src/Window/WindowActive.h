#pragma once

namespace WindowActive
{
	// Tell the game window it is active even when the user works in another window.
	//
	// Skyrim stops rendering when its window loses activation: the WndProc turns WM_ACTIVATE /
	// WM_ACTIVATEAPP into Main::SetActive(false), the main loop then idles. The borderless +
	// bAlwaysActive combination helps, but the engine still *thinks* it is in the background, so
	// any animation/simulation throttle remains. This module subclasses the game window and
	// rewrites the deactivation messages to activation ones, which keeps the engine in its normal
	// active state while the window is not focused.
	//
	// Needs the window to exist, so it is (re)tried from the per-frame tick.
	void Init();
	void Tick();
	bool IsInstalled();
}
