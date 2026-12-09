// SPDX-License-Identifier: GPL-3.0-only
#include <Windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
}

#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>

namespace {

constexpr int ExpectedFrames = 8;
constexpr DWORD VideoStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
using Microsoft::WRL::ComPtr;

struct DecodeSession {
	AVCodecContext* decoder = nullptr;
	AVBufferRef* device = nullptr;
	AVPacket* packet = av_packet_alloc();
	AVFrame* frame = av_frame_alloc();
	AVPixelFormat hardwareFormat = AV_PIX_FMT_NONE;

	~DecodeSession() {
		av_frame_free(&frame);
		av_packet_free(&packet);
		avcodec_free_context(&decoder);
		av_buffer_unref(&device);
	}
};

struct Result {
	const char* name = nullptr;
	const char* stage = "not-started";
	bool registered = false;
	bool deviceCreated = false;
	int frames = 0;
	int width = 0;
	int height = 0;
	int error = 0;
	HRESULT mediaError = S_OK;
};

AVPixelFormat SelectFormat(AVCodecContext* decoder, const AVPixelFormat* candidates) {
	const auto format = static_cast<DecodeSession*>(decoder->opaque)->hardwareFormat;
	for (; *candidates != AV_PIX_FMT_NONE; ++candidates) {
		if (*candidates == format) {
			return format;
		}
	}
	return AV_PIX_FMT_NONE;
}

Result Decode(const std::filesystem::path& file, AVHWDeviceType type, const char* name) {
	Result result{ name };
	DecodeSession session;
	result.stage = "allocate";
	if (!session.packet || !session.frame) {
		return result;
	}

	result.stage = "open-local-mp4";
	// The pinned FFmpeg bundle has no MP4 demuxer. Media Foundation extracts
	// the native compressed H.264 samples; the pinned FFmpeg still decodes them.
	ComPtr<IMFSourceReader> reader;
	ComPtr<IMFMediaType> native;
	GUID subtype{};
	UINT32 frameWidth = 0;
	UINT32 frameHeight = 0;
	if (FAILED(result.mediaError = MFCreateSourceReaderFromURL(file.c_str(), nullptr, &reader)) ||
		FAILED(result.mediaError = reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE)) ||
		FAILED(result.mediaError = reader->SetStreamSelection(VideoStream, TRUE)) ||
		FAILED(result.mediaError = reader->GetNativeMediaType(VideoStream, 0, &native)) ||
		FAILED(result.mediaError = native->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
		FAILED(result.mediaError = MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &frameWidth, &frameHeight))) {
		return result;
	}
	if (subtype != MFVideoFormat_H264 || frameWidth > 7680 || frameHeight > 4320 ||
		FAILED(result.mediaError = reader->SetCurrentMediaType(VideoStream, nullptr, native.Get()))) {
		result.stage = "unsupported-native-video-type";
		return result;
	}
	const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
	if (!codec) {
		result.stage = "missing-h264-decoder";
		return result;
	}

	if (type != AV_HWDEVICE_TYPE_NONE) {
		result.stage = "match-hardware-config";
		for (int index = 0; const auto* config = avcodec_get_hw_config(codec, index); ++index) {
			if (config->device_type == type && (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
				session.hardwareFormat = config->pix_fmt;
				result.registered = true;
				break;
			}
		}
		if (!result.registered) {
			return result;
		}
		result.stage = "create-hardware-device";
		result.error = av_hwdevice_ctx_create(&session.device, type, nullptr, nullptr, 0);
		if (result.error < 0) {
			return result;
		}
		result.deviceCreated = true;
	}

	result.stage = "open-decoder";
	session.decoder = avcodec_alloc_context3(codec);
	if (!session.decoder) {
		return result;
	}
	UINT32 headerSize = 0;
	if (FAILED(result.mediaError = native->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &headerSize)) || headerSize > 1024 * 1024) {
		return result;
	}
	session.decoder->extradata = static_cast<uint8_t*>(av_mallocz(headerSize + AV_INPUT_BUFFER_PADDING_SIZE));
	if (!session.decoder->extradata ||
		FAILED(result.mediaError = native->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, session.decoder->extradata, headerSize, nullptr))) {
		return result;
	}
	session.decoder->extradata_size = static_cast<int>(headerSize);
	session.decoder->width = static_cast<int>(frameWidth);
	session.decoder->height = static_cast<int>(frameHeight);
	session.decoder->thread_count = 1;
	session.decoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
	if (session.device) {
		session.decoder->hw_device_ctx = av_buffer_ref(session.device);
		if (!session.decoder->hw_device_ctx) {
			return result;
		}
		session.decoder->opaque = &session;
		session.decoder->get_format = SelectFormat;
	}
	result.error = avcodec_open2(session.decoder, codec, nullptr);
	if (result.error < 0) {
		return result;
	}

	result.stage = "decode-frames";
	for (int attempts = 0; attempts < 120 && result.frames < ExpectedFrames; ++attempts) {
		ComPtr<IMFSample> sample;
		DWORD flags = 0;
		if (FAILED(result.mediaError = reader->ReadSample(VideoStream, 0, nullptr, &flags, nullptr, &sample))) {
			return result;
		}
		const bool end = (flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0;
		if (!end && !sample) {
			continue;
		}
		if (!end) {
			ComPtr<IMFMediaBuffer> buffer;
			DWORD size = 0;
			if (FAILED(result.mediaError = sample->ConvertToContiguousBuffer(&buffer)) ||
				FAILED(result.mediaError = buffer->GetCurrentLength(&size)) || size > 8 * 1024 * 1024) {
				return result;
			}
			result.error = av_new_packet(session.packet, static_cast<int>(size));
			if (result.error < 0) {
				return result;
			}
			BYTE* data = nullptr;
			if (FAILED(result.mediaError = buffer->Lock(&data, nullptr, nullptr))) {
				return result;
			}
			std::memcpy(session.packet->data, data, size);
			if (FAILED(result.mediaError = buffer->Unlock())) {
				return result;
			}
		}
		result.error = avcodec_send_packet(session.decoder, end ? nullptr : session.packet);
		av_packet_unref(session.packet);
		if (result.error < 0) {
			return result;
		}
		while (result.frames < ExpectedFrames) {
			const int status = avcodec_receive_frame(session.decoder, session.frame);
			if (status == AVERROR(EAGAIN) || status == AVERROR_EOF) {
				break;
			}
			if (status < 0) {
				result.error = status;
				return result;
			}
			if (session.device && (session.frame->format != session.hardwareFormat || !session.frame->hw_frames_ctx)) {
				result.stage = "unexpected-frame-format";
				return result;
			}
			result.width = session.frame->width;
			result.height = session.frame->height;
			++result.frames;
			av_frame_unref(session.frame);
		}
		if (end) {
			break;
		}
	}
	if (result.frames == ExpectedFrames) {
		result.stage = "decoded";
	}
	return result;
}

void Print(const Result& result) {
	std::printf(R"json({"backend":"%s","stage":"%s","config_registered":%s,"device_created":%s,"frames":%d,"width":%d,"height":%d,"av_error":%d,"media_hresult":"%08lx"})json",
		result.name, result.stage, result.registered ? "true" : "false", result.deviceCreated ? "true" : "false",
		result.frames, result.width, result.height, result.error, static_cast<unsigned long>(result.mediaError));
}

}

int main(int argc, char* argv[]) {
	if (argc != 2) {
		std::fputs("Usage: HardwareDecodeCheck <MP4 file on E:>\n", stderr);
		return 2;
	}
	const std::filesystem::path path(argv[1]);
	std::error_code error;
	if (path.root_name() != L"E:" || path.extension() != L".mp4" || !std::filesystem::is_regular_file(path, error)) {
		std::fputs("Provide a local MP4 file on E:\n", stderr);
		return 2;
	}
	if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
		return 1;
	}
	if (FAILED(MFStartup(MF_VERSION))) {
		CoUninitialize();
		return 1;
	}
	const std::array results{
		Decode(path, AV_HWDEVICE_TYPE_NONE, "software"),
		Decode(path, AV_HWDEVICE_TYPE_VULKAN, "vulkan-video"),
		Decode(path, AV_HWDEVICE_TYPE_D3D11VA, "d3d11va")
	};
	MFShutdown();
	CoUninitialize();
	const bool baseline = results.front().frames == ExpectedFrames;
	std::printf(R"json({"status":"%s","libavcodec":%u,"network_protocols_allowed":false,"backends":[)json",
		baseline ? "pass" : "fail", avcodec_version());
	for (size_t index = 0; index < results.size(); ++index) {
		if (index) {
			std::fputc(',', stdout);
		}
		Print(results[index]);
	}
	std::puts("]}");
	return baseline ? 0 : 1;
}
