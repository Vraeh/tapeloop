// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "ObsFixture.hpp"
#include "PlayerClips.hpp"

#include "core/Clip.hpp"
#include "decode/FFmpegDecoder.hpp"

#include <catch2/catch_test_macros.hpp>

// Apart from the other tests, since these headers define words such as small as macros.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <dxgi.h>
#include <wrl/client.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using tapeloop::Clip;
using tapeloop::CodecConfig;
using tapeloop::DecodedFrame;
using tapeloop::DecodeStatus;
using tapeloop::Gop;
using tapeloop::decode::FFmpegDecoder;
using tapeloop::decode::GpuRefusal;
using tapeloop::decode::Picture;
using tapeloop::test::ObsFixture;

TEST_CASE_METHOD(ObsFixture, "the FFmpeg decoder says why its pictures are not on the GPU", "[decode]")
{
	const Clip clip = tapeloop::test::captureClip(1);
	const Gop &source = *clip.gops().front();
	const CodecConfig *config = source.codecConfig();
	REQUIRE(config);
	// The adapters of this machine, and one it does not have.
	std::vector<uint64_t> adapters{0x7fffffff7fffffff};
	Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
	REQUIRE(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
	Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
	for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf())); ++i) {
		DXGI_ADAPTER_DESC1 desc = {};
		REQUIRE(SUCCEEDED(adapter->GetDesc1(&desc)));
		adapters.push_back((uint64_t{static_cast<uint32_t>(desc.AdapterLuid.HighPart)} << 32) |
				   desc.AdapterLuid.LowPart);
	}
	for (const uint64_t luid : adapters) {
		CAPTURE(luid);
		FFmpegDecoder decoder({.adapterLuid = luid});
		DecodedFrame frame;
		REQUIRE(decoder.open(source.codec(), *config) == DecodeStatus::Ok);
		REQUIRE(decoder.send(source.packetData(0), 0, 0) == DecodeStatus::Ok);
		// A decoder with several threads gives its first frame late, or at the end.
		REQUIRE(decoder.flush() == DecodeStatus::Ok);
		REQUIRE(decoder.receive(frame) == DecodeStatus::Ok);
		// The planner opens other streams while it holds the pictures of this one.
		REQUIRE(decoder.open(source.codec(), *config) == DecodeStatus::Ok);
		const std::optional<Picture> picture = decoder.picture(frame);
		REQUIRE(picture);
		const GpuRefusal &refusal = picture->refusal;
		CAPTURE(refusal.call, refusal.error);
		if (luid == adapters.front()) {
			CHECK(refusal.kind == GpuRefusal::Kind::NoDevice);
			CHECK(std::string(refusal.call) == "EnumAdapterByLuid");
			CHECK(FAILED(refusal.error));
			CHECK(picture->texture == nullptr);
		} else if (!decoder.hasDevice()) {
			CHECK(refusal.kind == GpuRefusal::Kind::NoDevice);
			CHECK(FAILED(refusal.error));
			CHECK(picture->texture == nullptr);
		} else {
			CHECK(refusal.kind == (picture->texture ? GpuRefusal::Kind::None : GpuRefusal::Kind::Stream));
		}
		decoder.release(frame);
	}
}
