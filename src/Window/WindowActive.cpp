#include "WindowActive.h"
#include "DeveloperSettings.h"
#include "Host/PerfMenu.h"

#include <Windows.h>

namespace WindowActive
{
	namespace
	{
		WNDPROC g_originalWndProc = nullptr;
		HWND    g_gameWindow = nullptr;

		using GetWindowFn = HWND(WINAPI*)();
		GetWindowFn g_originalGetForegroundWindow = nullptr;
		GetWindowFn g_originalGetActiveWindow = nullptr;

		HWND WINAPI HookGetForegroundWindow()
		{
			if (DeveloperSettings::Get().forceWindowActive && g_gameWindow && ::IsWindow(g_gameWindow)) {
				return g_gameWindow;
			}
			return g_originalGetForegroundWindow ? g_originalGetForegroundWindow() : ::GetForegroundWindow();
		}

		HWND WINAPI HookGetActiveWindow()
		{
			if (DeveloperSettings::Get().forceWindowActive && g_gameWindow && ::IsWindow(g_gameWindow)) {
				return g_gameWindow;
			}
			return g_originalGetActiveWindow ? g_originalGetActiveWindow() : ::GetActiveWindow();
		}

		// Replace an imported function pointer in the game executable's import table. The engine
		// polls GetForegroundWindow/GetActiveWindow to decide whether it is in the background, so
		// answering with the game's own window keeps it in the active state while another window
		// has the real focus.
		bool PatchImport(const char* a_dllName, const char* a_functionName, void* a_replacement, void** a_original)
		{
			const auto base = reinterpret_cast<std::uint8_t*>(::GetModuleHandleW(nullptr));
			if (!base) {
				return false;
			}

			auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
			auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
			const auto& importDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (!importDir.VirtualAddress) {
				return false;
			}

			bool patched = false;
			auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + importDir.VirtualAddress);
			for (; descriptor->Name; ++descriptor) {
				const char* dllName = reinterpret_cast<const char*>(base + descriptor->Name);
				if (_stricmp(dllName, a_dllName) != 0) {
					continue;
				}

				auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->FirstThunk);
				auto* originalThunk = descriptor->OriginalFirstThunk
					? reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->OriginalFirstThunk)
					: nullptr;
				if (!originalThunk) {
					continue;
				}

				for (; thunk->u1.Function; ++thunk, ++originalThunk) {
					if (!(originalThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG)) {
						const auto* import = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + originalThunk->u1.AddressOfData);
						if (_stricmp(reinterpret_cast<const char*>(import->Name), a_functionName) != 0) {
							continue;
						}
					} else {
						continue;
					}

					DWORD oldProtect = 0;
					if (!::VirtualProtect(&thunk->u1.Function, sizeof(thunk->u1.Function), PAGE_READWRITE, &oldProtect)) {
						logger::warn("[WindowActive] VirtualProtect failed for {}", a_functionName);
						return false;
					}

					if (a_original && !*a_original) {
						*a_original = reinterpret_cast<void*>(thunk->u1.Function);
					}
					thunk->u1.Function = reinterpret_cast<ULONG_PTR>(a_replacement);

					DWORD ignored = 0;
					::VirtualProtect(&thunk->u1.Function, sizeof(thunk->u1.Function), oldProtect, &ignored);

					patched = true;
				}
			}

			return patched;
		}

		LRESULT CALLBACK ActiveWindowProc(HWND a_hwnd, UINT a_message, WPARAM a_wParam, LPARAM a_lParam)
		{
			if (Host::PerfMenu::HandleWindowMessage(a_hwnd, a_message, a_wParam, a_lParam)) {
				return 0;
			}

			if (DeveloperSettings::Get().forceWindowActive) {
				switch (a_message) {
				// "Your window lost activation" -> present it to the engine as a normal activation.
				case WM_ACTIVATEAPP:
					if (a_wParam == FALSE) {
						a_wParam = TRUE;
					}
					break;
				case WM_ACTIVATE:
					if (LOWORD(a_wParam) == WA_INACTIVE) {
						a_wParam = MAKELONG(WA_ACTIVE, HIWORD(a_wParam));
					}
					break;
				case WM_NCACTIVATE:
					if (a_wParam == FALSE) {
						a_wParam = TRUE;
					}
					break;
				default:
					break;
				}
			}

			return ::CallWindowProcW(g_originalWndProc, a_hwnd, a_message, a_wParam, a_lParam);
		}

		bool InstallOnGameWindow()
		{
			auto* main = RE::Main::GetSingleton();
			if (!main) {
				return false;
			}

			const HWND window = reinterpret_cast<HWND>(main->wnd);
			if (!window || !::IsWindow(window)) {
				return false;
			}

			if (g_gameWindow == window && g_originalWndProc) {
				return true;
			}

			const auto previous = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(ActiveWindowProc)));
			if (!previous) {
				logger::error("[WindowActive] SetWindowLongPtrW(GWLP_WNDPROC) failed, error {}", ::GetLastError());
				return false;
			}

			g_originalWndProc = previous;
			g_gameWindow = window;

			const bool foregroundHooked = PatchImport("USER32.dll", "GetForegroundWindow", reinterpret_cast<void*>(&HookGetForegroundWindow), reinterpret_cast<void**>(&g_originalGetForegroundWindow)) ||
			                              PatchImport("user32.dll", "GetForegroundWindow", reinterpret_cast<void*>(&HookGetForegroundWindow), reinterpret_cast<void**>(&g_originalGetForegroundWindow));
			const bool activeWindowHooked = PatchImport("USER32.dll", "GetActiveWindow", reinterpret_cast<void*>(&HookGetActiveWindow), reinterpret_cast<void**>(&g_originalGetActiveWindow)) ||
			                                PatchImport("user32.dll", "GetActiveWindow", reinterpret_cast<void*>(&HookGetActiveWindow), reinterpret_cast<void**>(&g_originalGetActiveWindow));

			logger::info("[WindowActive] window subclassed (0x{:X}); GetForegroundWindow hooked={}, GetActiveWindow hooked={}",
				reinterpret_cast<uintptr_t>(window), foregroundHooked, activeWindowHooked);
			return true;
		}
	}

	void Init()
	{
		InstallOnGameWindow();
	}

	void Tick()
	{
		// The window may not exist yet when the plugin loads, so retry until it does. The subclass
		// is installed even when the window-active workarounds are off, because the in-game menu
		// takes its input through the same window procedure.
		if (!g_originalWndProc) {
			if (!InstallOnGameWindow()) {
				return;
			}
		}

		if (!DeveloperSettings::Get().forceWindowActive) {
			return;
		}

		// Belt and braces: the engine also polls these flags directly (e.g. after a loading
		// screen), so keep them in the active state instead of relying on messages alone.
		if (auto* main = RE::Main::GetSingleton()) {
			auto& runtimeData = main->GetRuntimeData();
			if (!runtimeData.gameActive) {
				runtimeData.gameActive = true;
			}
			if (runtimeData.onIdle) {
				runtimeData.onIdle = false;
			}
		}
	}

	bool IsInstalled()
	{
		return g_originalWndProc != nullptr;
	}
}
