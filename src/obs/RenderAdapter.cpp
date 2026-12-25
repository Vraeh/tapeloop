// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/RenderAdapter.hpp"

#include <obs.h>

#ifdef _WIN32
#include <util/platform.h>

#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#endif

namespace tapeloop::obs {

#ifdef _WIN32
namespace {

// Null unless OBS renders with Direct3D 11. OBS keeps it.
ID3D11Device *renderDevice() noexcept
{
	return gs_get_device_type() == GS_DEVICE_DIRECT3D_11 ? static_cast<ID3D11Device *>(gs_get_device_obj())
							     : nullptr;
}

Microsoft::WRL::ComPtr<IDXGIAdapter> renderAdapter() noexcept
{
	ID3D11Device *const device = renderDevice();
	Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
	Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
	if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter))) {
		return nullptr;
	}
	return adapter;
}

// Whether the graphics use the memory of the processor. When the device does not say, true:
// the room is then the smaller of two figures.
bool sharesSystemMemory(ID3D11Device *device) noexcept
{
	D3D11_FEATURE_DATA_D3D11_OPTIONS2 options = {};
	return FAILED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &options, sizeof(options))) ||
	       options.UnifiedMemoryArchitecture;
}

std::optional<uint64_t> reportedRoom() noexcept
{
	const Microsoft::WRL::ComPtr<IDXGIAdapter> adapter = renderAdapter();
	Microsoft::WRL::ComPtr<IDXGIAdapter3> reporter;
	DXGI_QUERY_VIDEO_MEMORY_INFO local = {};
	if (!adapter || FAILED(adapter.As(&reporter)) ||
	    FAILED(reporter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))) {
		return std::nullopt;
	}
	// An adapter that has no budget at all is not telling how much it has.
	if (local.Budget == 0) {
		return std::nullopt;
	}
	const uint64_t room = local.Budget > local.CurrentUsage ? local.Budget - local.CurrentUsage : 0;
	if (!sharesSystemMemory(renderDevice())) {
		return room;
	}
	// The budget of memory shared with the processor does not count what programs hold
	// outside the graphics.
	const uint64_t systemFree = os_get_sys_free_size();
	if (systemFree == 0) {
		return std::nullopt;
	}
	return systemFree < room ? systemFree : room;
}

} // namespace
#endif

std::optional<uint64_t> renderAdapterLuid() noexcept
{
#ifdef _WIN32
	const Microsoft::WRL::ComPtr<IDXGIAdapter> adapter = renderAdapter();
	DXGI_ADAPTER_DESC desc = {};
	if (!adapter || FAILED(adapter->GetDesc(&desc))) {
		return std::nullopt;
	}
	return (static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) |
	       desc.AdapterLuid.LowPart;
#else
	return std::nullopt;
#endif
}

std::optional<AdapterMemory> renderAdapterMemory() noexcept
{
#ifdef _WIN32
	ID3D11Device *const device = renderDevice();
	const Microsoft::WRL::ComPtr<IDXGIAdapter> adapter = renderAdapter();
	DXGI_ADAPTER_DESC desc = {};
	D3D11_FEATURE_DATA_D3D11_OPTIONS2 options = {};
	if (!adapter || FAILED(adapter->GetDesc(&desc)) ||
	    FAILED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &options, sizeof(options)))) {
		return std::nullopt;
	}
	return AdapterMemory{desc.DedicatedVideoMemory, options.UnifiedMemoryArchitecture != FALSE};
#else
	return std::nullopt;
#endif
}

std::optional<uint64_t> videoMemoryRoom() noexcept
{
#ifdef _WIN32
	obs_enter_graphics();
	const std::optional<uint64_t> room = reportedRoom();
	obs_leave_graphics();
	return room;
#else
	return std::nullopt;
#endif
}

} // namespace tapeloop::obs
