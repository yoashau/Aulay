#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <windows.h>
#include <wil/resource.h>

// Low-level input hooks must never wait for the XAML thread. In particular,
// mouse movement can arrive hundreds of times a second while a game is active.
class FlyoutInputHook {
	struct State {
		HWND window;
		UINT clickMessage;
		UINT activityMessage;
		DWORD ownerProcessId;
		std::atomic_bool active { true };
		std::atomic_bool mouseInstalled { false };
		std::atomic_bool rawMouseInstalled { false };
		std::atomic_bool keyboardInstalled { false };
		std::atomic_bool movementPending { false };
		wil::unique_event stop { wil::EventOptions::ManualReset };
		wil::unique_event ready { wil::EventOptions::ManualReset };

		State(HWND owner, UINT click, UINT activity)
			: window(owner)
			, clickMessage(click)
			, activityMessage(activity)
			, ownerProcessId(GetCurrentProcessId())
		{
		}
	};

	std::shared_ptr<State> state;
	inline static thread_local State* current = nullptr;

	static HWND ForeignForeground(State const& context) noexcept
	{
		auto foreground = GetForegroundWindow();
		DWORD processId = 0;
		if (foreground)
			GetWindowThreadProcessId(foreground, &processId);
		return processId && processId != context.ownerProcessId ? foreground : nullptr;
	}

	static void PostClick(State const& context, POINT point) noexcept
	{
		PostMessageW(context.window, context.clickMessage,
			static_cast<WPARAM>(static_cast<INT_PTR>(point.x)), static_cast<LPARAM>(point.y));
	}

	static void HandleRawMouse(State const& context, MSG const& message) noexcept
	{
		// A game can remain foreground without a corresponding low-level click.
		// Use the queued position before the game can recenter the cursor.
		RAWINPUT input {};
		UINT size = sizeof(input);
		constexpr auto buttons = RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN
			| RI_MOUSE_MIDDLE_BUTTON_DOWN | RI_MOUSE_BUTTON_4_DOWN | RI_MOUSE_BUTTON_5_DOWN;
		if (GetRawInputData(reinterpret_cast<HRAWINPUT>(message.lParam), RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) == sizeof(input)
			&& input.header.dwType == RIM_TYPEMOUSE && (input.data.mouse.usButtonFlags & buttons))
			PostClick(context, message.pt);
	}

	static LRESULT CALLBACK MouseHookProc(int code, WPARAM message, LPARAM data) noexcept
	{
		auto context = current;
		if (code >= 0 && context && context->active && data
			&& (message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN
				|| message == WM_MBUTTONDOWN || message == WM_XBUTTONDOWN
				|| message == WM_NCLBUTTONDOWN || message == WM_NCRBUTTONDOWN)) {
			PostClick(*context, reinterpret_cast<MSLLHOOKSTRUCT const*>(data)->pt);
		} else if (code >= 0 && context && context->active && message == WM_MOUSEMOVE
			&& !context->movementPending && ForeignForeground(*context)) {
			// Keep at most one notification outstanding. The UI checks the latest
			// cursor position again before releasing this gate, so a final movement
			// is not lost while a notification is queued.
			context->movementPending = true;
			if (!PostMessageW(context->window, context->activityMessage, 0, 0))
				context->movementPending = false;
		}
		return CallNextHookEx(nullptr, code, message, data);
	}

	static LRESULT CALLBACK KeyboardHookProc(int code, WPARAM message, LPARAM data) noexcept
	{
		auto context = current;
		if (code >= 0 && context && context->active && data
			&& (message == WM_KEYDOWN || message == WM_KEYUP || message == WM_SYSKEYDOWN || message == WM_SYSKEYUP)) {
			if (auto foreground = ForeignForeground(*context)) {
				// Only the destination window is forwarded, never the key or its text.
				PostMessageW(context->window, context->activityMessage, reinterpret_cast<WPARAM>(foreground), 1);
			}
		}
		return CallNextHookEx(nullptr, code, message, data);
	}

	static void Run(std::shared_ptr<State> context) noexcept
	{
		// Raw mouse registration is process-wide. Serialize detached workers so
		// teardown from a previous opening cannot unregister the new target.
		static std::mutex workerMutex;
		std::lock_guard lock(workerMutex);
		if (!context->active)
			return;
		current = context.get();
		MSG message {};
		PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE); // Create the thread's message queue.
		auto sink = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
		RAWINPUTDEVICE mouse { 0x01, 0x02, RIDEV_INPUTSINK, sink }; // Generic desktop mouse
		context->rawMouseInstalled = sink && RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
		if (!context->rawMouseInstalled)
			OutputDebugStringW(L"Aulay: unable to register raw mouse input for the device flyout.\n");
		auto mouseHook = context->active ? SetWindowsHookExW(WH_MOUSE_LL, MouseHookProc, nullptr, 0) : nullptr;
		auto keyboardHook = context->active ? SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHookProc, nullptr, 0) : nullptr;
		context->mouseInstalled = mouseHook != nullptr;
		context->keyboardInstalled = keyboardHook != nullptr;
		context->ready.SetEvent();
		if (!mouseHook && context->active)
			OutputDebugStringW(L"Aulay: unable to install the device flyout mouse hook.\n");
		if (!keyboardHook && context->active)
			OutputDebugStringW(L"Aulay: unable to install the device flyout keyboard hook.\n");

		if (mouseHook || keyboardHook || context->rawMouseInstalled) {
			auto stop = context->stop.get();
			while (context->active) {
				auto result = MsgWaitForMultipleObjects(1, &stop, FALSE, INFINITE, QS_ALLINPUT);
				if (result != WAIT_OBJECT_0 + 1)
					break;
				while (context->active && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
					if (message.message == WM_QUIT)
						context->active = false;
					else {
						if (message.message == WM_INPUT && message.hwnd == sink)
							HandleRawMouse(*context, message);
						TranslateMessage(&message);
						DispatchMessageW(&message);
					}
				}
			}
			if (mouseHook)
				UnhookWindowsHookEx(mouseHook);
			if (keyboardHook)
				UnhookWindowsHookEx(keyboardHook);
		}
		if (context->rawMouseInstalled) {
			mouse.dwFlags = RIDEV_REMOVE;
			mouse.hwndTarget = nullptr;
			if (!RegisterRawInputDevices(&mouse, 1, sizeof(mouse)))
				OutputDebugStringW(L"Aulay: unable to unregister device flyout raw mouse input.\n");
		}
		if (sink)
			DestroyWindow(sink);
		current = nullptr;
	}

public:
	~FlyoutInputHook() { Stop(); }

	bool Start(HWND window, UINT clickMessage, UINT activityMessage) noexcept
	{
		Stop();
		try {
			auto context = std::make_shared<State>(window, clickMessage, activityMessage);
			std::thread([context] { Run(context); }).detach();
			state = std::move(context);
			return true;
		} catch (...) {
			return false;
		}
	}

	void Stop() noexcept
	{
		if (auto context = std::exchange(state, {})) {
			context->active = false;
			context->stop.SetEvent();
		}
	}

	bool Active() const noexcept { return bool(state); }

	void AcknowledgeMovement() noexcept
	{
		if (auto context = state)
			context->movementPending = false;
	}

	// Used by the native integration test; the UI never waits for this thread.
	bool WaitUntilReady(DWORD timeout) const noexcept
	{
		auto context = state;
		return context && WaitForSingleObject(context->ready.get(), timeout) == WAIT_OBJECT_0
			&& context->mouseInstalled && context->keyboardInstalled && context->rawMouseInstalled;
	}
};
