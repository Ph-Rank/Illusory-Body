// SPDX-License-Identifier: GPL-3.0-only
#include "VnSharedTexture.h"

#include <objbase.h>
#include <sddl.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <iterator>
#include <memory>
#include <string_view>
#include <vector>

namespace Magpie {
namespace {

using Microsoft::WRL::ComPtr;
using OwnedLocalMemory = std::unique_ptr<void, decltype(&LocalFree)>;

constexpr wchar_t NamePrefix[] = LR"(Local\VN_Upscaler_Texture_)";
constexpr wchar_t ConsumedSuffix[] = L"_Consumed";
constexpr wchar_t ReadySuffix[] = L"_Ready";
constexpr size_t TextureNameLength = std::size(NamePrefix) - 1 + 38;
constexpr UINT64 WriteKey = 0;
constexpr UINT64 ReadKey = 1;

bool SupportedFormat(DXGI_FORMAT format) noexcept {
	return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM;
}

bool SameAdapter(LUID first, LUID second) noexcept {
	return first.HighPart == second.HighPart && first.LowPart == second.LowPart;
}

bool Matches(ID3D11Texture2D* texture, UINT width, UINT height, DXGI_FORMAT format) noexcept {
	D3D11_TEXTURE2D_DESC desc{};
	texture->GetDesc(&desc);
	return desc.Width == width && desc.Height == height &&
		desc.Format == format && desc.SampleDesc.Count == 1 && desc.MipLevels == 1 && desc.ArraySize == 1;
}

bool IsOwnTexture(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture) noexcept {
	if (!device || !context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !texture) {
		return false;
	}
	ComPtr<ID3D11Device> contextDevice;
	ComPtr<ID3D11Device> textureDevice;
	context->GetDevice(&contextDevice);
	texture->GetDevice(&textureDevice);
	return device == contextDevice.Get() && device == textureDevice.Get();
}

HRESULT BuildTextureSecurity(OwnedLocalMemory& descriptor) {
	HANDLE rawToken = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken)) {
		return HRESULT_FROM_WIN32(GetLastError());
	}
	const std::unique_ptr<void, decltype(&CloseHandle)> token(rawToken, CloseHandle);
	DWORD needed = 0;
	GetTokenInformation(token.get(), TokenUser, nullptr, 0, &needed);
	if (!needed) {
		return HRESULT_FROM_WIN32(GetLastError());
	}
	std::vector<unsigned char> buffer(needed);
	if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), needed, &needed)) {
		return HRESULT_FROM_WIN32(GetLastError());
	}

	LPWSTR rawSid = nullptr;
	if (!ConvertSidToStringSidW(reinterpret_cast<const TOKEN_USER*>(buffer.data())->User.Sid, &rawSid)) {
		return HRESULT_FROM_WIN32(GetLastError());
	}
	const OwnedLocalMemory sid(rawSid, LocalFree);
	const std::wstring sddl = std::wstring(L"D:P(A;;GA;;;") + rawSid + L")";
	PSECURITY_DESCRIPTOR security = nullptr;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &security, nullptr)) {
		return HRESULT_FROM_WIN32(GetLastError());
	}
	descriptor.reset(security);
	return S_OK;
}

bool IsTextureName(const std::wstring& name) noexcept {
	// Resource names are generated as the local prefix followed by a standard GUID.
	const size_t prefixSize = std::size(NamePrefix) - 1;
	if (name.size() != TextureNameLength || !name.starts_with(NamePrefix) ||
		name[prefixSize] != L'{' || name.back() != L'}') {
		return false;
	}
	const wchar_t* guid = name.c_str() + prefixSize;
	for (size_t index = 1; index < 37; ++index) {
		const wchar_t value = guid[index];
		if (index == 9 || index == 14 || index == 19 || index == 24) {
			if (value != L'-') {
				return false;
			}
		} else if (!((value >= L'0' && value <= L'9') || (value >= L'a' && value <= L'f') ||
			(value >= L'A' && value <= L'F'))) {
			return false;
		}
	}
	return true;
}

template<size_t N>
auto EventName(const std::wstring& name, const wchar_t (&suffix)[N]) noexcept {
	std::array<wchar_t, TextureNameLength + N> result{};
	std::copy(name.begin(), name.end(), result.begin());
	std::copy(std::begin(suffix), std::end(suffix), result.begin() + TextureNameLength);
	return result;
}

template<class Integer>
bool TakeInteger(std::string_view& line, Integer& value) noexcept {
	if (line.empty()) {
		return false;
	}
	const char* end = line.data() + line.size();
	const auto [after, error] = std::from_chars(line.data(), end, value);
	if (error != std::errc{}) {
		return false;
	}
	if (after == end) {
		line = {};
		return true;
	}
	if (*after != ' ' || after + 1 == end) {
		return false;
	}
	line = std::string_view(after + 1, size_t(end - after - 1));
	return true;
}

VnTextureTransfer Transfer(ID3D11DeviceContext* context, IDXGIKeyedMutex* mutex,
	ID3D11Texture2D* source, ID3D11Texture2D* destination, UINT64 acquire, UINT64 release
) noexcept {
	const HRESULT acquired = mutex->AcquireSync(acquire, 0);
	if (acquired == WAIT_TIMEOUT) {
		return VnTextureTransfer::NoFrame;
	}
	if (acquired != S_OK) {
		return VnTextureTransfer::Failed;
	}
	context->CopyResource(destination, source);
	if (mutex->ReleaseSync(release) != S_OK) {
		return VnTextureTransfer::Failed;
	}
	context->Flush();
	return VnTextureTransfer::Copied;
}

}

HRESULT VnTextureAdapter(ID3D11Device* device, LUID& adapter) noexcept {
	if (!device) {
		return E_POINTER;
	}
	ComPtr<IDXGIDevice> dxgi;
	HRESULT result = device->QueryInterface(IID_PPV_ARGS(&dxgi));
	if (FAILED(result)) {
		return result;
	}
	ComPtr<IDXGIAdapter> handle;
	result = dxgi->GetAdapter(&handle);
	if (FAILED(result)) {
		return result;
	}
	DXGI_ADAPTER_DESC desc{};
	result = handle->GetDesc(&desc);
	if (SUCCEEDED(result)) {
		adapter = desc.AdapterLuid;
	}
	return result;
}

VnSharedTextureProducer::~VnSharedTextureProducer() {
	Close();
}

HRESULT VnSharedTextureProducer::Create(ID3D11Device1* device, UINT width, UINT height, DXGI_FORMAT format) {
	if (!device || !width || !height || !SupportedFormat(format)) {
		return E_INVALIDARG;
	}

	VnSharedTextureInfo info;
	HRESULT result = VnTextureAdapter(device, info.adapter);
	if (FAILED(result)) {
		return result;
	}
	GUID session{};
	result = CoCreateGuid(&session);
	if (FAILED(result)) {
		return result;
	}
	wchar_t guid[39]{};
	if (StringFromGUID2(session, guid, int(std::size(guid))) != int(std::size(guid))) {
		return E_FAIL;
	}
	info.name = std::wstring(NamePrefix) + guid;
	info.width = width;
	info.height = height;
	info.format = format;

	const D3D11_TEXTURE2D_DESC desc{
		.Width = width, .Height = height, .MipLevels = 1, .ArraySize = 1, .Format = format,
		.SampleDesc = { 1,0 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE,
		.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX
	};
	ComPtr<ID3D11Texture2D> texture;
	result = device->CreateTexture2D(&desc, nullptr, &texture);
	if (FAILED(result)) {
		return result;
	}
	ComPtr<IDXGIResource1> resource;
	ComPtr<IDXGIKeyedMutex> mutex;
	if (FAILED(result = texture.As(&resource)) || FAILED(result = texture.As(&mutex))) {
		return result;
	}
	OwnedLocalMemory security(nullptr, LocalFree);
	result = BuildTextureSecurity(security);
	if (FAILED(result)) {
		return result;
	}
	SECURITY_ATTRIBUTES attributes{ sizeof(attributes), security.get(), FALSE };
	HANDLE handle = nullptr;
	result = resource->CreateSharedHandle(&attributes, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
		info.name.c_str(), &handle);
	if (FAILED(result)) {
		return result;
	}

	const auto consumedName = EventName(info.name, ConsumedSuffix);
	SetLastError(ERROR_SUCCESS);
	HANDLE consumed = CreateEventExW(&attributes, consumedName.data(), 0, SYNCHRONIZE);
	const DWORD eventError = GetLastError();
	if (!consumed || eventError == ERROR_ALREADY_EXISTS) {
		if (consumed) {
			CloseHandle(consumed);
		}
		CloseHandle(handle);
		return eventError ? HRESULT_FROM_WIN32(eventError) : E_FAIL;
	}
	const auto readyName = EventName(info.name, ReadySuffix);
	SetLastError(ERROR_SUCCESS);
	HANDLE ready = CreateEventExW(&attributes, readyName.data(), 0, EVENT_MODIFY_STATE);
	if (ready && GetLastError() == ERROR_ALREADY_EXISTS) {
		CloseHandle(ready);
		ready = nullptr;
	}

	Close();
	_handle = handle;
	_consumed = consumed;
	_ready = ready;
	_device = device;
	_texture = std::move(texture);
	_mutex = std::move(mutex);
	_info = std::move(info);
	return S_OK;
}

void VnSharedTextureProducer::Close() noexcept {
	if (_ready) {
		CloseHandle(_ready);
		_ready = nullptr;
	}
	if (_consumed) {
		CloseHandle(_consumed);
		_consumed = nullptr;
	}
	if (_handle) {
		CloseHandle(_handle);
		_handle = nullptr;
	}
	_mutex.Reset();
	_texture.Reset();
	_device.Reset();
	_info = {};
}

VnTextureTransfer VnSharedTextureProducer::Publish(ID3D11DeviceContext* context, ID3D11Texture2D* source) noexcept {
	if (!_mutex || !IsOwnTexture(_device.Get(), context, source) ||
		!Matches(source, _info.width, _info.height, _info.format)) {
		return VnTextureTransfer::Failed;
	}
	const auto status = Transfer(context, _mutex.Get(), source, _texture.Get(), WriteKey, ReadKey);
	if (status == VnTextureTransfer::Copied && _ready) {
		SetEvent(_ready);
	}
	return status;
}

VnSharedTextureConsumer::~VnSharedTextureConsumer() {
	if (_ready) {
		CloseHandle(_ready);
	}
	if (_consumed) {
		CloseHandle(_consumed);
	}
}

HRESULT VnSharedTextureConsumer::Open(ID3D11Device1* device, const VnSharedTextureInfo& info) noexcept {
	if (!device || !IsTextureName(info.name) || !info.width || !info.height || !SupportedFormat(info.format)) {
		return E_INVALIDARG;
	}

	LUID adapter{};
	HRESULT result = VnTextureAdapter(device, adapter);
	if (FAILED(result)) {
		return result;
	}
	if (!SameAdapter(adapter, info.adapter)) {
		return DXGI_ERROR_UNSUPPORTED;
	}
	ComPtr<ID3D11Texture2D> texture;
	result = device->OpenSharedResourceByName(info.name.c_str(), DXGI_SHARED_RESOURCE_READ, IID_PPV_ARGS(&texture));
	if (FAILED(result)) {
		return result;
	}
	if (!Matches(texture.Get(), info.width, info.height, info.format)) {
		return E_INVALIDARG;
	}
	ComPtr<IDXGIKeyedMutex> mutex;
	result = texture.As(&mutex);
	if (FAILED(result)) {
		return result;
	}

	// These optional events can be missing with earlier v1 producers.
	const auto consumedName = EventName(info.name, ConsumedSuffix);
	const auto readyName = EventName(info.name, ReadySuffix);
	if (_ready) {
		CloseHandle(_ready);
	}
	if (_consumed) {
		CloseHandle(_consumed);
	}
	_consumed = OpenEventW(EVENT_MODIFY_STATE, FALSE, consumedName.data());
	_ready = OpenEventW(SYNCHRONIZE, FALSE, readyName.data());
	_device = device;
	_texture = std::move(texture);
	_mutex = std::move(mutex);
	return S_OK;
}

VnTextureTransfer VnSharedTextureConsumer::Read(ID3D11DeviceContext* context, ID3D11Texture2D* destination) noexcept {
	if (!_mutex || !IsOwnTexture(_device.Get(), context, destination)) {
		return VnTextureTransfer::Failed;
	}
	D3D11_TEXTURE2D_DESC shared{};
	_texture->GetDesc(&shared);
	if (!Matches(destination, shared.Width, shared.Height, shared.Format)) {
		return VnTextureTransfer::Failed;
	}
	const auto status = Transfer(context, _mutex.Get(), _texture.Get(), destination, ReadKey, WriteKey);
	if (status == VnTextureTransfer::Copied && _consumed) {
		SetEvent(_consumed);
	}
	return status;
}

VnSharedTextureManifest::~VnSharedTextureManifest() {
	if (_file != INVALID_HANDLE_VALUE) {
		CloseHandle(_file);
	}
}

HRESULT VnSharedTextureManifest::Create(const wchar_t* path) noexcept {
	if (!path || !*path || _file != INVALID_HANDLE_VALUE) {
		return E_INVALIDARG;
	}
	_file = CreateFileW(path, GENERIC_WRITE | DELETE, FILE_SHARE_READ, nullptr, CREATE_NEW,
		FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
	return _file == INVALID_HANDLE_VALUE ? HRESULT_FROM_WIN32(GetLastError()) : S_OK;
}

HRESULT VnSharedTextureManifest::Write(const VnSharedTextureInfo& info) {
	if (_file == INVALID_HANDLE_VALUE || !IsTextureName(info.name) || !info.width || !info.height ||
		!SupportedFormat(info.format)) {
		return E_INVALIDARG;
	}
	std::string name;
	name.reserve(info.name.size());
	for (wchar_t value : info.name) {
		name.push_back(static_cast<char>(value));
	}
	const std::string bytes = "vn-shared-texture 1\n" + name + '\n' +
		std::to_string(info.width) + ' ' + std::to_string(info.height) + ' ' + std::to_string(info.format) + '\n' +
		std::to_string(info.adapter.LowPart) + ' ' + std::to_string(info.adapter.HighPart) + '\n' +
		std::to_string(GetCurrentProcessId()) + '\n';
	DWORD written = 0;
	if (!SetFilePointerEx(_file, {}, nullptr, FILE_BEGIN) ||
		!WriteFile(_file, bytes.data(), DWORD(bytes.size()), &written, nullptr) ||
		!SetEndOfFile(_file)) {
		return HRESULT_FROM_WIN32(GetLastError());
	}
	return written == bytes.size() ? S_OK : HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
}

void VnSharedTextureManifest::Clear() noexcept {
	if (_file != INVALID_HANDLE_VALUE && SetFilePointerEx(_file, {}, nullptr, FILE_BEGIN)) {
		SetEndOfFile(_file);
	}
}

HRESULT VnReadSharedTextureManifest(const wchar_t* path, VnSharedTextureInfo& info, DWORD& producerPid) noexcept {
	if (!path || !*path) {
		return E_INVALIDARG;
	}
	HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		return HRESULT_FROM_WIN32(GetLastError());
	}
	const std::unique_ptr<void, decltype(&CloseHandle)> owned(file, CloseHandle);
	if (GetFileType(file) != FILE_TYPE_DISK) {
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	std::array<char, 512> buffer{};
	DWORD count = 0;
	if (!ReadFile(file, buffer.data(), DWORD(buffer.size()), &count, nullptr)) {
		return HRESULT_FROM_WIN32(GetLastError());
	}
	if (!count) {
		return E_PENDING;
	}
	if (count == buffer.size()) {
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	std::string_view remainder(buffer.data(), count);
	std::array<std::string_view, 5> lines;
	for (auto& line : lines) {
		const size_t separator = remainder.find('\n');
		if (separator == std::string_view::npos) {
			return E_PENDING;
		}
		line = remainder.substr(0, separator);
		remainder.remove_prefix(separator + 1);
	}
	if (!remainder.empty() || lines[0] != "vn-shared-texture 1") {
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}

	VnSharedTextureInfo candidate;
	try {
		candidate.name.assign(lines[1].begin(), lines[1].end());
	} catch (const std::bad_alloc&) {
		return E_OUTOFMEMORY;
	}
	UINT format = 0;
	DWORD owner = 0;
	if (!IsTextureName(candidate.name) || !TakeInteger(lines[2], candidate.width) ||
		!TakeInteger(lines[2], candidate.height) || !TakeInteger(lines[2], format) || !lines[2].empty() ||
		!TakeInteger(lines[3], candidate.adapter.LowPart) || !TakeInteger(lines[3], candidate.adapter.HighPart) ||
		!lines[3].empty() || !TakeInteger(lines[4], owner) || !owner || !lines[4].empty()) {
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	candidate.format = DXGI_FORMAT(format);
	if (!SupportedFormat(candidate.format) || !candidate.width || !candidate.height ||
		candidate.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || candidate.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		return E_INVALIDARG;
	}
	info = std::move(candidate);
	producerPid = owner;
	return S_OK;
}

}
