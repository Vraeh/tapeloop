// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/RenderAdapter.hpp"

#include <obs.h>

#ifdef _WIN32
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#endif

namespace tapeloop::obs {
#ifdef _WIN32
namespace {

ID3D11Device *renderDevice() noexcept
{
	return gs_get_device_type() == GS_DEVICE_DIRECT3D_11 ? static_cast<ID3D11Device *>(gs_get_device_obj())
							     : nullptr;
}

std::optional<DXGI_ADAPTER_DESC> adapterOf(ID3D11Device *device) noexcept
{
	Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
	Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
	DXGI_ADAPTER_DESC desc = {};
	if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) ||
	    FAILED(adapter->GetDesc(&desc))) {
		return std::nullopt;
	}
	return desc;
}

} // namespace
#endif

std::optional<uint64_t> renderAdapterLuid() noexcept
{
#ifdef _WIN32
	const std::optional<DXGI_ADAPTER_DESC> desc = adapterOf(renderDevice());
	if (!desc) {
		return std::nullopt;
	}
	return (static_cast<uint64_t>(static_cast<uint32_t>(desc->AdapterLuid.HighPart)) << 32) |
	       desc->AdapterLuid.LowPart;
#else
	return std::nullopt;
#endif
}

std::optional<AdapterMemory> renderAdapterMemory() noexcept
{
#ifdef _WIN32
	ID3D11Device *device = renderDevice();
	const std::optional<DXGI_ADAPTER_DESC> desc = adapterOf(device);
	D3D11_FEATURE_DATA_D3D11_OPTIONS2 options = {};
	if (!desc || FAILED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &options, sizeof(options)))) {
		return std::nullopt;
	}
	return AdapterMemory{desc->DedicatedVideoMemory, options.UnifiedMemoryArchitecture != FALSE};
#else
	return std::nullopt;
#endif
}

} // namespace tapeloop::obs
