// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <Windows.h>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace Vn {

class UiSession final {
public:
	using Handler = std::string(*)(HWND, std::string_view);
	static std::unique_ptr<UiSession> Open() noexcept;
	~UiSession();
	bool Start(HWND window, UINT message) noexcept;
	bool Dispatch(HWND window, Handler handle);
	void Stop() noexcept;

private:
	UiSession(HANDLE input, HANDLE output) noexcept : _input(input), _output(output) {}
	void _Read(HWND window, UINT message) noexcept;
	bool _RoundTrip(HWND window, UINT message, std::string request);
	bool _Reply(std::string response) const;

	HANDLE _input, _output;
	std::thread _reader;
	std::mutex _mutex;
	std::condition_variable _ready;
	std::optional<std::string> _request, _response;
	bool _stopping = false;
	bool _disconnected = false;
};

}
