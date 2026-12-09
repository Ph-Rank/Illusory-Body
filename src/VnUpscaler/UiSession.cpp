// SPDX-License-Identifier: GPL-3.0-only
#include "UiSession.h"
#include <algorithm>
#include <array>
#include <new>
#include <utility>

namespace Vn {

std::unique_ptr<UiSession> UiSession::Open() noexcept {
	const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
	const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
	if (GetFileType(input) != FILE_TYPE_PIPE || GetFileType(output) != FILE_TYPE_PIPE) {
		return nullptr;
	}
	return std::unique_ptr<UiSession>(new(std::nothrow) UiSession(input, output));
}

UiSession::~UiSession() { Stop(); }

bool UiSession::Start(HWND window, UINT message) noexcept {
	if (_reader.joinable()) return false;
	try {
		_reader = std::thread(&UiSession::_Read, this, window, message);
		return true;
	} catch (const std::system_error&) {
		return false;
	}
}

void UiSession::Stop() noexcept {
	if (!_reader.joinable()) return;
	{
		std::lock_guard lock(_mutex);
		_stopping = true;
	}
	_ready.notify_all();
	const HANDLE thread = _reader.native_handle();
	// An anonymous pipe uses synchronous I/O. A read or write can start just
	// before shutdown, between our first cancellation and the kernel call.
	do {
		CancelSynchronousIo(thread);
	} while (WaitForSingleObject(thread, 10) == WAIT_TIMEOUT);
	_reader.join();
}

bool UiSession::_Reply(std::string response) const {
	response += '\n';
	size_t written = 0;
	while (written < response.size()) {
		DWORD count = 0;
		const DWORD part = static_cast<DWORD>((std::min)(response.size() - written, size_t(16384)));
		if (!WriteFile(_output, response.data() + written, part, &count, nullptr) || !count) {
			return false;
		}
		written += count;
	}
	return true;
}

bool UiSession::Dispatch(HWND window, Handler handle) {
	std::optional<std::string> request;
	{
		std::lock_guard lock(_mutex);
		if (_disconnected || _stopping) return false;
		request = std::exchange(_request, std::nullopt);
	}
	// A nested window loop cannot handle this request twice.
	if (!request) return true;
	auto response = handle(window, *request);
	{
		std::lock_guard lock(_mutex);
		if (_stopping) return false;
		_response = std::move(response);
	}
	_ready.notify_one();
	return true;
}

bool UiSession::_RoundTrip(HWND window, UINT message, std::string request) {
	std::unique_lock lock(_mutex);
	if (_stopping) return false;
	_request = std::move(request);
	if (!PostMessageW(window, message, 0, 0)) return false;
	_ready.wait(lock, [this] { return _stopping || _response.has_value(); });
	if (_stopping) return false;
	auto response = std::move(*_response);
	_response.reset();
	lock.unlock();
	return _Reply(std::move(response));
}

void UiSession::_Read(HWND window, UINT message) noexcept {
	try {
		constexpr size_t maxRequest = 16384;
		std::array<char, 4096> bytes{};
		std::string pending;
		bool connected = true;
		while (connected) {
			{
				std::lock_guard lock(_mutex);
				if (_stopping) return;
			}
			DWORD count = 0;
			if (!ReadFile(_input, bytes.data(), DWORD(bytes.size()), &count, nullptr) || !count) break;
			pending.append(bytes.data(), count);
			for (size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1)) {
				if (end > maxRequest || !_RoundTrip(window, message, pending.substr(0, end))) {
					connected = false;
					break;
				}
			}
			if (pending.size() > maxRequest) break;
		}
	} catch (const std::exception&) {
		// The same disconnect path handles an unavailable request buffer.
	}
	std::lock_guard lock(_mutex);
	_disconnected = true;
	if (!_stopping) PostMessageW(window, message, 0, 0);
}

}
