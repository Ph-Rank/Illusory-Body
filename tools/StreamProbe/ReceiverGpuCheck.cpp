// SPDX-License-Identifier: GPL-3.0-only
#include "ReceiverGpuCheck.h"
#include "../../src/Magpie.Core/StreamingInput.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <mfapi.h>
#include <wrl/client.h>

#include <bit>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using Magpie::StreamingGeometry::AspectFit;

constexpr LONG OutputWidth = 1920;
constexpr LONG OutputHeight = 1440;
constexpr UINT BytesPerPixel = 4;

void Check(HRESULT status, const char* operation) {
	if (FAILED(status)) {
		std::fprintf(stderr, "%s failed (0x%08lx)\n", operation, static_cast<unsigned long>(status));
		throw std::runtime_error("receiver frame probe could not finish");
	}
}

std::vector<BYTE> DecodeRows(IMFSample& sample, IMFMediaType& mediaType, UINT width, UINT height) {
	const UINT rowBytes = width * BytesPerPixel;
	std::vector<BYTE> result(size_t(rowBytes) * height);

	ComPtr<IMFMediaBuffer> buffer;
	Check(sample.ConvertToContiguousBuffer(&buffer), "contiguous RGB32 sample");
	auto copy = [&](const BYTE* top, LONG pitch) {
		for (UINT y = 0; y < height; ++y) {
			std::memcpy(result.data() + size_t(y) * rowBytes, top + std::ptrdiff_t(y) * pitch, rowBytes);
		}
	};

	ComPtr<IMF2DBuffer> surface;
	BYTE* data = nullptr;
	if (SUCCEEDED(buffer.As(&surface))) {
		LONG pitch = 0;
		Check(surface->Lock2D(&data, &pitch), "lock RGB32 surface");
		const bool valid = std::abs(int64_t(pitch)) >= rowBytes;
		if (valid) {
			copy(data, pitch);
		}
		Check(surface->Unlock2D(), "unlock RGB32 surface");
		if (!valid) {
			throw std::runtime_error("decoded surface does not contain complete rows");
		}
		return result;
	}

	UINT32 rawStride = rowBytes;
	mediaType.GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride);
	const LONG pitch = std::bit_cast<LONG>(rawStride);
	const auto absPitch = size_t(std::abs(int64_t(pitch)));
	DWORD length = 0;
	Check(buffer->Lock(&data, nullptr, &length), "lock linear RGB32 buffer");
	const bool valid = absPitch >= rowBytes && absPitch * height <= length;
	if (valid) {
		copy(pitch < 0 ? data + (height - 1) * absPitch : data, pitch);
	}
	Check(buffer->Unlock(), "unlock linear RGB32 buffer");
	if (!valid) {
		throw std::runtime_error("decoded buffer does not contain complete rows");
	}
	return result;
}

constexpr char Hlsl[] = R"hlsl(
struct Vertex {
	float4 position : SV_Position;
	float2 uv : TEXCOORD;
};

Vertex FullscreenTriangle(uint index : SV_VertexID) {
	Vertex output;
	output.uv = float2((index << 1) & 2, index & 2);
	output.position = float4(output.uv * float2(2, -2) + float2(-1, 1), 0, 1);
	return output;
}

cbuffer SourceGeometry : register(b0) {
	float2 inputSize;
	float2 inputPixel;
};

float2 GetInputSize() {
	return inputSize;
}

float2 GetInputPt() {
	return inputPixel;
}

Texture2D baseline : register(t0);
SamplerState linearSampler : register(s0);

float4 LinearVideo(Vertex vertex) : SV_Target {
	return float4(baseline.SampleLevel(linearSampler, vertex.uv, 0).rgb, 1);
}

float4 LocalOverlay(Vertex vertex) : SV_Target {
	return float4(0.25, 1.0, 0.75, 1.0);
}
)hlsl";

ComPtr<ID3DBlob> Compile(const std::string& source, const char* entry, const char* profile) {
	ComPtr<ID3DBlob> bytecode;
	ComPtr<ID3DBlob> diagnostics;
	const HRESULT status = D3DCompile(
		source.data(), source.size(), nullptr, nullptr, nullptr, entry, profile,
		D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &bytecode, &diagnostics
	);
	if (FAILED(status) && diagnostics) {
		std::fwrite(diagnostics->GetBufferPointer(), 1, diagnostics->GetBufferSize(), stderr);
	}
	Check(status, entry);
	return bytecode;
}

ComPtr<ID3D11PixelShader> BuildPixelShader(ID3D11Device& device, const std::string& source, const char* entry) {
	const auto bytecode = Compile(source, entry, "ps_5_0");
	ComPtr<ID3D11PixelShader> shader;
	Check(device.CreatePixelShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &shader), entry);
	return shader;
}

void SetViewport(ID3D11DeviceContext& context, RECT rect) {
	D3D11_VIEWPORT viewport = {
		float(rect.left), float(rect.top), float(rect.right - rect.left), float(rect.bottom - rect.top), 0, 1
	};
	context.RSSetViewports(1, &viewport);
}

std::vector<BYTE> Draw(
	ID3D11DeviceContext& context, ID3D11RenderTargetView* targetView, ID3D11Texture2D* target,
	ID3D11Texture2D* staging, ID3D11ShaderResourceView* sourceView, ID3D11PixelShader* video,
	ID3D11PixelShader* overlay, RECT videoRect, RECT overlayRect
) {
	const float black[]{ 0, 0, 0, 1 };
	context.ClearRenderTargetView(targetView, black);
	context.OMSetRenderTargets(1, &targetView, nullptr);
	context.PSSetShaderResources(0, 1, &sourceView);
	context.PSSetShader(video, nullptr, 0);
	SetViewport(context, videoRect);
	context.Draw(3, 0);

	ID3D11ShaderResourceView* unbind = nullptr;
	context.PSSetShaderResources(0, 1, &unbind);
	context.PSSetShader(overlay, nullptr, 0);
	SetViewport(context, overlayRect);
	context.Draw(3, 0);

	context.OMSetRenderTargets(0, nullptr, nullptr);
	context.CopyResource(staging, target);
	std::vector<BYTE> pixels(size_t(OutputWidth) * OutputHeight * BytesPerPixel);
	D3D11_MAPPED_SUBRESOURCE mapped{};
	Check(context.Map(staging, 0, D3D11_MAP_READ, 0, &mapped), "read receiver output");
	const auto* bytes = static_cast<const BYTE*>(mapped.pData);
	for (LONG y = 0; y < OutputHeight; ++y) {
		std::memcpy(
			pixels.data() + size_t(y) * OutputWidth * BytesPerPixel, bytes + size_t(y) * mapped.RowPitch,
			size_t(OutputWidth) * BytesPerPixel
		);
	}
	context.Unmap(staging, 0);
	return pixels;
}

} // namespace

void InspectReceiverFrame(IMFSample& sample, IMFMediaType& mediaType, UINT width, UINT height, const wchar_t* effectFile) {
	// The file is the existing Magpie effect. Its annotations are comments in HLSL.
	std::ifstream effect{ std::filesystem::path(effectFile), std::ios::binary };
	if (!effect) {
		throw std::runtime_error("cannot open the project Lanczos HLSL file");
	}
	std::string shaderSource{ Hlsl };
	shaderSource += std::string(std::istreambuf_iterator<char>(effect), {});
	shaderSource += R"hlsl(
float4 LanczosVideo(Vertex vertex) : SV_Target {
	return Pass1(vertex.uv);
}
)hlsl";
	// Replace the effect descriptor's runtime scalar declaration with the same
	// default value that Magpie reads from the upstream DEFAULT annotation.
	const auto strength = shaderSource.find("float ARStrength;");
	if (strength == std::string::npos) {
		throw std::runtime_error("project HLSL does not expose the expected Lanczos setting");
	}
	shaderSource.replace(strength, sizeof("float ARStrength;") - 1, "static const float ARStrength = 0.5;");

	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	bool warp = false;
	HRESULT status = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
	if (FAILED(status)) {
		warp = true;
		status = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
			nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
	}
	Check(status, "create receiver D3D11 device");

	const auto vertexCode = Compile(Hlsl, "FullscreenTriangle", "vs_5_0");
	ComPtr<ID3D11VertexShader> vertex;
	Check(device->CreateVertexShader(vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(), nullptr, &vertex), "receiver vertex shader");
	const auto linear = BuildPixelShader(*device.Get(), Hlsl, "LinearVideo");
	const auto lanczos = BuildPixelShader(*device.Get(), shaderSource, "LanczosVideo");
	const auto overlay = BuildPixelShader(*device.Get(), Hlsl, "LocalOverlay");

	const auto rgb = DecodeRows(sample, mediaType, width, height);
	const D3D11_TEXTURE2D_DESC sourceDesc = {
		width, height, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 },
		D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0
	};
	const D3D11_SUBRESOURCE_DATA upload = { rgb.data(), width * BytesPerPixel, 0 };
	ComPtr<ID3D11Texture2D> source;
	Check(device->CreateTexture2D(&sourceDesc, &upload, &source), "upload decoded RGB32 frame");
	ComPtr<ID3D11ShaderResourceView> sourceView;
	Check(device->CreateShaderResourceView(source.Get(), nullptr, &sourceView), "decoded RGB32 shader view");

	D3D11_TEXTURE2D_DESC outputDesc = {
		OutputWidth, OutputHeight, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 },
		D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0
	};
	ComPtr<ID3D11Texture2D> target;
	Check(device->CreateTexture2D(&outputDesc, nullptr, &target), "receiver output");
	ComPtr<ID3D11RenderTargetView> targetView;
	Check(device->CreateRenderTargetView(target.Get(), nullptr, &targetView), "receiver output view");
	outputDesc.Usage = D3D11_USAGE_STAGING;
	outputDesc.BindFlags = 0;
	outputDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ComPtr<ID3D11Texture2D> staging;
	Check(device->CreateTexture2D(&outputDesc, nullptr, &staging), "receiver staging buffer");

	D3D11_SAMPLER_DESC sampling{};
	sampling.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sampling.AddressU = sampling.AddressV = sampling.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampling.MaxLOD = D3D11_FLOAT32_MAX;
	ComPtr<ID3D11SamplerState> linearSampler;
	Check(device->CreateSamplerState(&sampling, &linearSampler), "linear video sampler");
	sampling.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	ComPtr<ID3D11SamplerState> pointSampler;
	Check(device->CreateSamplerState(&sampling, &pointSampler), "Lanczos video sampler");

	const float values[] = { float(width), float(height), 1.0f / float(width), 1.0f / float(height) };
	const D3D11_BUFFER_DESC constantsDesc = {
		sizeof(values), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0
	};
	const D3D11_SUBRESOURCE_DATA constantData = { values, 0, 0 };
	ComPtr<ID3D11Buffer> constants;
	Check(device->CreateBuffer(&constantsDesc, &constantData, &constants), "receiver source geometry constants");

	context->VSSetShader(vertex.Get(), nullptr, 0);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	const RECT videoRect = AspectFit({ LONG(width), LONG(height) }, { 0, 0, OutputWidth, OutputHeight });
	const RECT overlayRect{ 24, videoRect.top - 12, 124, videoRect.top + 23 };
	context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
	context->PSSetSamplers(0, 1, linearSampler.GetAddressOf());
	const auto baseline = Draw(*context.Get(), targetView.Get(), target.Get(), staging.Get(), sourceView.Get(),
		linear.Get(), overlay.Get(), videoRect, overlayRect);
	context->PSSetSamplers(0, 1, pointSampler.GetAddressOf());
	const auto filtered = Draw(*context.Get(), targetView.Get(), target.Get(), staging.Get(), sourceView.Get(),
		lanczos.Get(), overlay.Get(), videoRect, overlayRect);

	unsigned overlayPixels = 0;
	unsigned clearPixels = 0;
	unsigned changedVideoPixels = 0;
	for (LONG y = 0; y < OutputHeight; ++y) {
		for (LONG x = 0; x < OutputWidth; ++x) {
			const size_t offset = (size_t(y) * OutputWidth + x) * BytesPerPixel;
			const bool changed = std::memcmp(baseline.data() + offset, filtered.data() + offset, BytesPerPixel) != 0;
			const BYTE* color = filtered.data() + offset;
			if (PtInRect(&overlayRect, { x, y })) {
				if (changed || color[0] != 64 || color[1] != 255 || color[2] != 191 || color[3] != 255) {
					throw std::runtime_error("local overlay was altered or missing");
				}
				++overlayPixels;
			} else if (!PtInRect(&videoRect, { x, y })) {
				if (changed || color[0] || color[1] || color[2] || color[3] != 255) {
					throw std::runtime_error("letterbox bars were altered");
				}
				++clearPixels;
			} else {
				changedVideoPixels += changed;
			}
		}
	}
	if (overlayPixels != 3500 || clearPixels < 10000 || changedVideoPixels < 10000) {
		throw std::runtime_error("fixture did not exercise renderer, letterbox bars and overlay together");
	}
	std::printf(
		"{\"status\":\"pass\",\"receiver_gpu\":\"%s\",\"filter\":\"Magpie Lanczos\",\"source_size\":[%u,%u],"
		"\"video_rect\":[%ld,%ld,%ld,%ld],\"surface_size\":[%ld,%ld],"
		"\"changed_video_pixels\":%u,\"unchanged_overlay_pixels\":%u,\"unchanged_bar_pixels\":%u}\n",
		warp ? "d3d11-warp" : "d3d11-hardware", width, height, videoRect.left, videoRect.top, videoRect.right, videoRect.bottom,
		OutputWidth, OutputHeight, changedVideoPixels, overlayPixels, clearPixels
	);
}
