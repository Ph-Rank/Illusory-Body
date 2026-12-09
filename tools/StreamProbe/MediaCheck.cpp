// SPDX-License-Identifier: GPL-3.0-only
#include "ReceiverGpuCheck.h"
#include <Windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string_view>

namespace {

using Microsoft::WRL::ComPtr;

struct Error {
	HRESULT hr;
};

void Check(HRESULT status) {
	if (FAILED(status)) {
		throw Error{ status };
	}
}

struct MovieFrame {
	int colored = 0;
	int darkEdges = 0;
};

MovieFrame SampleColors(IMFSample& sample, UINT32 width, UINT32 height) {
	ComPtr<IMFMediaBuffer> buffer;
	Check(sample.ConvertToContiguousBuffer(&buffer));
	BYTE* bytes = nullptr;
	DWORD length = 0;
	Check(buffer->Lock(&bytes, nullptr, &length));
	if (length / height < width * 4) {
		buffer->Unlock();
		throw std::runtime_error("decoded row stride is too small");
	}

	MovieFrame color;
	for (UINT y = 1; y <= 16; ++y) {
		const BYTE* row = bytes + size_t(y * height / 17) * (length / height);
		for (UINT x = 1; x <= 20; ++x) {
			const BYTE* pixel = row + size_t(x * width / 21) * 4;
			const int high = (std::max)({ pixel[0], pixel[1], pixel[2] });
			const int low = (std::min)({ pixel[0], pixel[1], pixel[2] });
			if (x == 1 || x == 20) {
				color.darkEdges += high <= 14;
			} else {
				color.colored += high > 14 && high - low > 10;
			}
		}
	}
	Check(buffer->Unlock());
	return color;
}

void Inspect(const wchar_t* file, const wchar_t* receiverEffect) {
	ComPtr<IMFAttributes> attrs;
	Check(MFCreateAttributes(&attrs, 1));
	Check(attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE));
	ComPtr<IMFSourceReader> reader;
	Check(MFCreateSourceReaderFromURL(file, attrs.Get(), &reader));

	constexpr DWORD video = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
	Check(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE));
	Check(reader->SetStreamSelection(video, TRUE));

	ComPtr<IMFMediaType> requested;
	Check(MFCreateMediaType(&requested));
	Check(requested->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
	Check(requested->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32));
	Check(reader->SetCurrentMediaType(video, nullptr, requested.Get()));
	ComPtr<IMFMediaType> output;
	Check(reader->GetCurrentMediaType(video, &output));
	UINT32 width = 0;
	UINT32 height = 0;
	Check(MFGetAttributeSize(output.Get(), MF_MT_FRAME_SIZE, &width, &height));
	if (width < 320 || height < 240 || width > 7680 || height > 4320) {
		throw std::runtime_error("unexpected recording dimensions");
	}

	int frames = 0;
	int minColored = 288;
	int minDarkEdges = 32;
	LONGLONG minTimestamp = 0;
	LONGLONG maxTimestamp = 0;
	for (int attempt = 0; attempt < 32 && frames < 8; ++attempt) {
		DWORD flags = 0;
		LONGLONG timestamp = 0;
		ComPtr<IMFSample> sample;
		Check(reader->ReadSample(video, 0, nullptr, &flags, &timestamp, &sample));
		if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
			break;
		}
		if (!sample) {
			continue;
		}
		if (receiverEffect) {
			InspectReceiverFrame(*sample.Get(), *output.Get(), width, height, receiverEffect);
			return;
		}
		const MovieFrame content = SampleColors(*sample.Get(), width, height);
		minColored = (std::min)(minColored, content.colored);
		minDarkEdges = (std::min)(minDarkEdges, content.darkEdges);
		if (frames == 0) {
			minTimestamp = timestamp;
		}
		maxTimestamp = timestamp;
		++frames;
	}

	if (frames < 8 || minColored < 64 || minDarkEdges < 30 || maxTimestamp <= minTimestamp) {
		std::fprintf(stderr, "frames=%d minColored=%d minDarkEdges=%d\n", frames, minColored, minDarkEdges);
		throw std::runtime_error("recording did not preserve colored source and dark side borders");
	}
	std::printf(
		"{\"status\":\"pass\",\"width\":%u,\"height\":%u,\"decoded_samples\":%d,"
		"\"sample_span_ms\":%lld,\"min_colored_interior\":%d,\"min_dark_edge_samples\":%d}\n",
		width, height, frames, (maxTimestamp - minTimestamp) / 10000, minColored, minDarkEdges
	);
}

}

int wmain(int argc, wchar_t* argv[]) {
	const bool receiver = argc == 4 && std::wstring_view(argv[2]) == L"--receiver" &&
		std::filesystem::path(argv[3]).root_name() == L"E:";
	if ((argc != 2 && !receiver) || std::filesystem::path(argv[1]).root_name() != L"E:") {
		std::fputs("Usage: MediaCheck.exe <MP4 file on E:> [--receiver <Lanczos.hlsl on E:>]\n", stderr);
		return 2;
	}
	bool com = false;
	bool media = false;
	int result = 1;
	try {
		Check(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
		com = true;
		Check(MFStartup(MF_VERSION));
		media = true;
		Inspect(argv[1], receiver ? argv[3] : nullptr);
		result = 0;
	} catch (const Error& error) {
		std::fprintf(stderr, "FAIL: HRESULT 0x%08lx\n", static_cast<unsigned long>(error.hr));
	} catch (const std::exception& error) {
		std::fprintf(stderr, "FAIL: %s\n", error.what());
	}
	if (media) {
		MFShutdown();
	}
	if (com) {
		CoUninitialize();
	}
	return result;
}
