#include "DX12SwapChain.h"

#include <FidelityFX/api/include/dx12/ffx_api_dx12.hpp>
#include <algorithm>
#include <dxgi1_6.h>

#include "../../State.h"
#include "../HDRDisplay.h"
#include "../ScreenshotFeature.h"
#include "../Upscaling.h"
#include "FidelityFX.h"
#include "Streamline.h"
#include "Utils/Logging.h"

void DX12SwapChain::CreateD3D12Device(IDXGIAdapter* a_adapter)
{
	// The DLSS-G probe binds Streamline to this device; a second call from the FSR path
	// must not replace it out from under that binding.
	if (d3d12Device)
		return;

	DX::ThrowIfFailed(D3D12CreateDevice(a_adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d3d12Device)));

	D3D12_COMMAND_QUEUE_DESC queueDesc = {};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
	queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
	queueDesc.NodeMask = 0;

	DX::ThrowIfFailed(d3d12Device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&commandQueue)));

	for (UINT i = 0; i < kMaxBackBuffers; i++) {
		DX::ThrowIfFailed(d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&commandAllocators[i])));
		DX::ThrowIfFailed(d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, commandAllocators[i].get(), nullptr, IID_PPV_ARGS(&commandLists[i])));
		commandLists[i]->Close();
	}
}

bool DX12SwapChain::InitSwapChainDesc(const DXGI_SWAP_CHAIN_DESC& a_swapChainDesc)
{
	// Runtime format negotiation for swap chain
	DXGI_FORMAT attemptedFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
	DXGI_FORMAT negotiatedFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
	bool fallbackUsed = false;

	// Test R10G10B10A2 support for HDR capability
	D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport = { DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_FORMAT_SUPPORT1_RENDER_TARGET, D3D12_FORMAT_SUPPORT2_NONE };
	if (SUCCEEDED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport, sizeof(formatSupport)))) {
		if ((formatSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) == 0) {
			logger::warn("[DX12SwapChain] R10G10B10A2_UNORM not supported as render target, falling back to R8G8B8A8_UNORM");
			negotiatedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
			fallbackUsed = true;
		}
	} else {
		logger::warn("[DX12SwapChain] CheckFeatureSupport failed for R10G10B10A2_UNORM, falling back to R8G8B8A8_UNORM");
		negotiatedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
		fallbackUsed = true;
	}

	logger::info("[DX12SwapChain] Swap chain format negotiation: attempted={}, negotiated={}, fallback={}",
		static_cast<uint32_t>(attemptedFormat),
		static_cast<uint32_t>(negotiatedFormat),
		fallbackUsed ? "true" : "false");

	swapChainDesc = {};
	swapChainDesc.Width = a_swapChainDesc.BufferDesc.Width;
	swapChainDesc.Height = a_swapChainDesc.BufferDesc.Height;
	swapChainDesc.Format = negotiatedFormat;
	swapChainDesc.SampleDesc.Count = 1;
	swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swapChainDesc.SwapEffect = a_swapChainDesc.SwapEffect;
	return fallbackUsed;
}

void DX12SwapChain::ApplyHDRColorSpace(bool a_formatFallback)
{
	// Only set HDR color space if not falling back to SDR format
	auto* hdr = globals::features::hdrDisplay.loaded ? &globals::features::hdrDisplay : nullptr;
	SetColorSpace(hdr && hdr->settings.enableHDR && !a_formatFallback);
}

void DX12SwapChain::CreateSwapChain(IDXGIAdapter* adapter, DXGI_SWAP_CHAIN_DESC a_swapChainDesc)
{
	CreateD3D12Device(adapter);

	winrt::com_ptr<IDXGIFactory4> dxgiFactory;
	DX::ThrowIfFailed(adapter->GetParent(IID_PPV_ARGS(dxgiFactory.put())));

	const bool fallbackUsed = InitSwapChainDesc(a_swapChainDesc);
	backBufferCount = 2;
	swapChainDesc.BufferCount = backBufferCount;
	swapChainDesc.Flags = a_swapChainDesc.Flags;

	ffx::CreateContextDescFrameGenerationSwapChainForHwndDX12 ffxSwapChainDesc{};

	ffxSwapChainDesc.desc = &swapChainDesc;
	ffxSwapChainDesc.dxgiFactory = dxgiFactory.get();
	ffxSwapChainDesc.fullscreenDesc = nullptr;
	ffxSwapChainDesc.gameQueue = commandQueue.get();
	ffxSwapChainDesc.hwnd = a_swapChainDesc.OutputWindow;
	ffxSwapChainDesc.swapchain = &swapChain;

	auto& fidelityFX = globals::features::upscaling.fidelityFX;

	if (ffx::CreateContext(fidelityFX.swapChainContext, nullptr, ffxSwapChainDesc) != ffx::ReturnCode::Ok) {
		logger::critical("[FidelityFX] Failed to create swap chain context!");
	}

	DX::ThrowIfFailed(swapChain->GetBuffer(0, IID_PPV_ARGS(&swapChainBuffers[0])));
	DX::ThrowIfFailed(swapChain->GetBuffer(1, IID_PPV_ARGS(&swapChainBuffers[1])));

	frameIndex = swapChain->GetCurrentBackBufferIndex();

	ApplyHDRColorSpace(fallbackUsed);

	fidelityFX.SetupFrameGeneration();
}

void DX12SwapChain::CreateSwapChainDirect(IDXGIAdapter* adapter, DXGI_SWAP_CHAIN_DESC a_swapChainDesc)
{
	CreateD3D12Device(adapter);

	IDXGIFactory4* factoryRaw{};
	DX::ThrowIfFailed(adapter->GetParent(IID_PPV_ARGS(&factoryRaw)));

	// CreateSwapChainForHwnd must go through the SL-upgraded factory (a mandatory manual
	// hook), or Streamline never recognizes the swap chain as its own.
	auto& streamlineDX12 = globals::features::upscaling.streamlineDX12;
	if (streamlineDX12.slUpgradeInterface)
		streamlineDX12.slUpgradeInterface((void**)&factoryRaw);
	winrt::com_ptr<IDXGIFactory4> dxgiFactory;
	dxgiFactory.attach(factoryRaw);

	const bool fallbackUsed = InitSwapChainDesc(a_swapChainDesc);
	// The SL pacer holds one backbuffer for composition while flipping generated frames; a
	// two-buffer chain leaves it no slack. Sized from the hardware multiplier, not the live
	// setting, because this runs before user settings are loaded.
	backBufferCount = std::clamp<UINT>(streamlineDX12.dlssgMaxFramesToGenerate + 2, 3, kMaxBackBuffers);
	swapChainDesc.BufferCount = backBufferCount;
	// No FRAME_LATENCY_WAITABLE_OBJECT: waiting on it serializes presents to one in
	// flight, which makes the SL pacer drop every interpolated frame.
	swapChainDesc.Flags = a_swapChainDesc.Flags & ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

	winrt::com_ptr<IDXGISwapChain1> swapChain1;
	DX::ThrowIfFailed(dxgiFactory->CreateSwapChainForHwnd(
		commandQueue.get(),
		a_swapChainDesc.OutputWindow,
		&swapChainDesc,
		nullptr,
		nullptr,
		swapChain1.put()));

	DX::ThrowIfFailed(swapChain1->QueryInterface(IID_PPV_ARGS(&swapChain)));

	for (UINT i = 0; i < backBufferCount; i++) {
		DX::ThrowIfFailed(swapChain->GetBuffer(i, IID_PPV_ARGS(&swapChainBuffers[i])));
		const std::wstring bufferName = L"DX12SwapChain::DirectBackBuffer[" + std::to_wstring(i) + L"]";
		swapChainBuffers[i]->SetName(bufferName.c_str());
	}

	frameIndex = swapChain->GetCurrentBackBufferIndex();

	ApplyHDRColorSpace(fallbackUsed);

	useDLSSG = true;
	logger::info("[DX12SwapChain] Created direct swap chain for DLSS-G ({}x{}, {} buffers)", swapChainDesc.Width, swapChainDesc.Height, backBufferCount);
}

void DX12SwapChain::CreateInterop()
{
	HANDLE sharedFenceHandle;
	DX::ThrowIfFailed(d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&d3d12Fence)));
	DX::ThrowIfFailed(d3d12Device->CreateSharedHandle(d3d12Fence.get(), nullptr, GENERIC_ALL, nullptr, &sharedFenceHandle));
	DX::ThrowIfFailed(d3d11Device->OpenSharedFence(sharedFenceHandle, IID_PPV_ARGS(&d3d11Fence)));
	CloseHandle(sharedFenceHandle);

	swapChainProxy = new DXGISwapChainProxy(swapChain);

	RecreateWrappedResources(swapChainDesc);
}

void DX12SwapChain::RecreateWrappedResources(const DXGI_SWAP_CHAIN_DESC1& desc)
{
	D3D11_TEXTURE2D_DESC texDesc11{};
	texDesc11.Width = desc.Width;
	texDesc11.Height = desc.Height;
	texDesc11.MipLevels = 1;
	texDesc11.ArraySize = 1;
	texDesc11.Format = desc.Format;
	texDesc11.SampleDesc.Count = 1;
	texDesc11.SampleDesc.Quality = 0;
	texDesc11.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;

	// Build both replacements before releasing the active resources so a failed
	// allocation cannot leave the proxy with only half of its interop textures.
	auto newSwapChainBuffer = std::make_unique<WrappedResource>(texDesc11, d3d11Device.get(), d3d12Device.get());

	// UI buffer uses R8G8B8A8_UNORM - vanilla UI is SDR and 8-bit precision
	texDesc11.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	auto newUiBuffer = std::make_unique<WrappedResource>(texDesc11, d3d11Device.get(), d3d12Device.get());

	delete swapChainBufferWrapped;
	delete uiBufferWrapped;
	for (auto& copy : dlssgInputCopies)
		RetireDLSSGInputCopy(copy);
	swapChainBufferWrapped = newSwapChainBuffer.release();
	uiBufferWrapped = newUiBuffer.release();

	const float clearColor[4]{};
	d3d11Context->ClearRenderTargetView(swapChainBufferWrapped->rtv, clearColor);
	d3d11Context->ClearRenderTargetView(uiBufferWrapped->rtv, clearColor);
}

DXGISwapChainProxy* DX12SwapChain::GetSwapChainProxy()
{
	return swapChainProxy;
}

void DX12SwapChain::SetD3D11Device(ID3D11Device* a_d3d11Device)
{
	DX::ThrowIfFailed(a_d3d11Device->QueryInterface(IID_PPV_ARGS(&d3d11Device)));
}

void DX12SwapChain::SetD3D11DeviceContext(ID3D11DeviceContext* a_d3d11Context)
{
	DX::ThrowIfFailed(a_d3d11Context->QueryInterface(IID_PPV_ARGS(&d3d11Context)));
}

HRESULT DX12SwapChain::GetBuffer(UINT buffer, REFIID riid, void** ppSurface)
{
	if (!ppSurface)
		return E_POINTER;

	*ppSurface = nullptr;
	if (buffer != 0 || !swapChainBufferWrapped || !swapChainBufferWrapped->resource11)
		return DXGI_ERROR_INVALID_CALL;

	// IDXGISwapChain::GetBuffer returns an owned COM reference. Returning the raw
	// pointer here let the caller's Release destroy the shared texture while the
	// D3D12 side still retained and submitted its corresponding resource.
	return swapChainBufferWrapped->resource11->QueryInterface(riid, ppSurface);
}

void DX12SwapChain::RefetchBackBuffers()
{
	for (UINT i = 0; i < backBufferCount; i++)
		swapChain->GetBuffer(i, IID_PPV_ARGS(swapChainBuffers[i].put()));
}

HRESULT DX12SwapChain::ResizeBuffers(UINT bufferCount, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
	if (!swapChain)
		return DXGI_ERROR_INVALID_CALL;

	// The game never sees these buffers, so the proxy keeps the count it was created with.
	// Forwarding zero is not an option either: FidelityFX's frame-generation swap chain
	// stores the value verbatim as its replacement-buffer count.
	if (bufferCount && bufferCount != backBufferCount)
		logger::debug("[DX12SwapChain] Keeping {} buffers on resize (requested {})", backBufferCount, bufferCount);
	const UINT effectiveBufferCount = backBufferCount;

	// Streamline uses the resize arguments verbatim when allocating its proxy textures,
	// so implicit (zero) dimensions after a focus regain must be resolved here.
	if (useDLSSG && (!width || !height)) {
		HWND hwnd{};
		const HRESULT hr = swapChain->GetHwnd(&hwnd);
		if (FAILED(hr))
			return hr;
		RECT client{};
		if (!GetClientRect(hwnd, &client))
			return HRESULT_FROM_WIN32(GetLastError());
		if (!width)
			width = static_cast<UINT>(std::max(1L, client.right));
		if (!height)
			height = static_cast<UINT>(std::max(1L, client.bottom));
	}

	// These references are to the provider's replacement buffers. They must not keep
	// the old generation alive across the provider's resize, and must be refreshed
	// before CS records another copy.
	for (UINT i = 0; i < backBufferCount; i++)
		swapChainBuffers[i] = nullptr;
	const HRESULT result = swapChain->ResizeBuffers(effectiveBufferCount, width, height, format, flags);
	if (FAILED(result)) {
		// The pre-resize buffers are still valid unless the device is gone, in which
		// case this fails too and Present's copy has nothing to target.
		RefetchBackBuffers();
		return result;
	}

	DXGI_SWAP_CHAIN_DESC1 resizedDesc{};
	const HRESULT descResult = swapChain->GetDesc1(&resizedDesc);
	if (FAILED(descResult)) {
		// The resize succeeded; re-fetch the resized buffers so Present is not left with nulls.
		RefetchBackBuffers();
		return descResult;
	}

	const bool wrappedResourcesChanged = resizedDesc.Width != swapChainDesc.Width ||
	                                     resizedDesc.Height != swapChainDesc.Height ||
	                                     resizedDesc.Format != swapChainDesc.Format;
	if (wrappedResourcesChanged)
		RecreateWrappedResources(resizedDesc);
	swapChainDesc = resizedDesc;

	for (UINT i = 0; i < backBufferCount; i++)
		DX::ThrowIfFailed(swapChain->GetBuffer(i, IID_PPV_ARGS(swapChainBuffers[i].put())));
	frameIndex = swapChain->GetCurrentBackBufferIndex();
	return S_OK;
}

HRESULT DX12SwapChain::Present(UINT SyncInterval, UINT Flags)
{
	auto& upscaling = globals::features::upscaling;
	auto* ui = globals::game::ui;
	const bool presenting = !(Flags & DXGI_PRESENT_TEST);
	const bool worldRendered = globals::state->worldRenderedThisFrame;
	const bool loadingScreen = presenting && !worldRendered && ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
	if (presenting && lastPresentWasLoadingScreen && worldRendered && ui) {
		const auto fader = ui->GetMenu<RE::FaderMenu>();
		if (fader && fader->GetRuntimeData().isActive) {
			// The departing world can reach the proxy before the destination's black fade is drawn,
			// so clear that frame and keep frame generation from interpolating towards it.
			constexpr float black[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
			d3d11Context->ClearRenderTargetView(swapChainBufferWrapped->rtv, black);
			upscaling.frameGenerationPrepared = false;
		}
	}

	// Scale UI brightness BEFORE fence sync so the D3D11 UIBrightnessCS dispatch
	// is covered by the D3D11→D3D12 fence. Without this, FidelityFX may read
	// uiBufferWrapped on D3D12 before the PQ encoding completes on D3D11.
	// Only runs when HDR Display feature is loaded (UIBrightnessCS may not exist otherwise)
	auto* hdr = globals::features::hdrDisplay.loaded ? &globals::features::hdrDisplay : nullptr;
	if (hdr)
		hdr->ScaleUIBrightnessForFG();

	globals::features::screenshotFeature.ProcessCaptureRequest();

	bool isHDR = hdr && hdr->settings.enableHDR;

	// Wait for D3D11 to finish (includes ApplyHDR scene encoding AND UIBrightnessCS)
	fenceValue++;
	DX::ThrowIfFailed(d3d11Context->Signal(d3d11Fence.get(), fenceValue));
	DX::ThrowIfFailed(commandQueue->Wait(d3d12Fence.get(), fenceValue));

	// New frame, reset
	if (frameFenceValues[frameIndex])
		DX::ThrowIfFailed(d3d12Fence->SetEventOnCompletion(frameFenceValues[frameIndex], nullptr));
	DX::ThrowIfFailed(commandAllocators[frameIndex]->Reset());
	DX::ThrowIfFailed(commandLists[frameIndex]->Reset(commandAllocators[frameIndex].get(), nullptr));
	ReleaseRetiredDLSSGInputCopies();

	// Copy shared texture to swap chain buffer
	{
		auto fakeSwapChain = swapChainBufferWrapped->resource.get();
		auto realSwapChain = swapChainBuffers[frameIndex].get();
		{
			const D3D12_RESOURCE_BARRIER barriers[] = {
				CD3DX12_RESOURCE_BARRIER::Transition(fakeSwapChain, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
				CD3DX12_RESOURCE_BARRIER::Transition(realSwapChain, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)
			};
			commandLists[frameIndex]->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);
		}

		commandLists[frameIndex]->CopyResource(realSwapChain, fakeSwapChain);

		{
			const D3D12_RESOURCE_BARRIER barriers[] = {
				CD3DX12_RESOURCE_BARRIER::Transition(fakeSwapChain, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
				CD3DX12_RESOURCE_BARRIER::Transition(realSwapChain, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT)
			};
			commandLists[frameIndex]->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);
		}
	}

	if (useDLSSG) {
		auto& streamlineDX12 = upscaling.streamlineDX12;
		streamlineDX12.EnsureFrameToken();
		// The full per-frame PCL marker sequence is structural for interpolation
		// (eSimulationStart is emitted at the Reflex sleep site).
		streamlineDX12.EmitPCLMarker(sl::PCLMarker::eSimulationEnd);
		streamlineDX12.EmitPCLMarker(sl::PCLMarker::eRenderSubmitStart);
		// Without valid per-frame constants DLSS-G would interpolate against stale camera data.
		bool dlssgEnabled = false;
		if (streamlineDX12.CheckFrameConstants(streamlineDX12.viewport)) {
			if (const auto inputs = CopyDLSSGInputs(commandLists[frameIndex].get())) {
				streamlineDX12.TagDX12Resources(commandLists[frameIndex].get(),
					(*inputs)[kDLSSGDepth], (*inputs)[kDLSSGMotionVectors], (*inputs)[kDLSSGHUDLessColor], (*inputs)[kDLSSGUIColorAndAlpha],
					swapChainDesc.Width, swapChainDesc.Height);
				dlssgEnabled = upscaling.ShouldUseFrameGenerationThisFrame();
			}
		}
		streamlineDX12.ConfigureDLSSG(dlssgEnabled);
	} else {
		upscaling.fidelityFX.Present(upscaling.ShouldUseFrameGenerationThisFrame(), isHDR);
	}

	DX::ThrowIfFailed(commandLists[frameIndex]->Close());

	if (useDLSSG)
		upscaling.streamlineDX12.QueueWaitForDLSSGInputs(commandQueue.get());

	ID3D12CommandList* commandListsToExecute[] = { commandLists[frameIndex].get() };
	commandQueue->ExecuteCommandLists(1, commandListsToExecute);

	if (useDLSSG) {
		upscaling.streamlineDX12.EmitPCLMarker(sl::PCLMarker::eRenderSubmitEnd);
		upscaling.streamlineDX12.EmitPCLMarker(sl::PCLMarker::ePresentStart);
	}

	// Present the frame
	DX::ThrowIfFailed(swapChain->Present(SyncInterval, Flags));
	if (presenting)
		lastPresentWasLoadingScreen = loadingScreen;

	if (useDLSSG) {
		upscaling.streamlineDX12.EmitPCLMarker(sl::PCLMarker::ePresentEnd);
		upscaling.streamlineDX12.TrackDLSSGInputFence();
	}

	// Wait for D3D12 to finish
	fenceValue++;
	DX::ThrowIfFailed(commandQueue->Signal(d3d12Fence.get(), fenceValue));
	frameFenceValues[frameIndex] = fenceValue;
	DX::ThrowIfFailed(d3d11Context->Wait(d3d11Fence.get(), fenceValue));

	// Update the frame index
	frameIndex = swapChain->GetCurrentBackBufferIndex();

	float clearColor[4]{ 0, 0, 0, 0 };
	d3d11Context->ClearRenderTargetView(uiBufferWrapped->rtv, clearColor);

	// If VSync is disabled, use frame limiter to prevent tearing and optimise pacing
	if (SyncInterval == 0)
		upscaling.FrameLimiter();

	// The next frame decides frame generation again in Main_PostProcessing.
	upscaling.frameGenerationPrepared = false;

	return S_OK;
}

HRESULT DX12SwapChain::GetDevice(REFIID uuid, void** ppDevice)
{
	if (uuid == __uuidof(ID3D11Device) || uuid == __uuidof(ID3D11Device1) || uuid == __uuidof(ID3D11Device2) || uuid == __uuidof(ID3D11Device3) || uuid == __uuidof(ID3D11Device4) || uuid == __uuidof(ID3D11Device5)) {
		// COM out-pointers carry a reference the caller releases
		d3d11Device->AddRef();
		*ppDevice = d3d11Device.get();
		return S_OK;
	}

	return swapChain->GetDevice(uuid, ppDevice);
}

HANDLE DX12SwapChain::GetFrameLatencyWaitableObject()
{
	return swapChain->GetFrameLatencyWaitableObject();
}

WrappedResource::WrappedResource(D3D11_TEXTURE2D_DESC a_texDesc, ID3D11Device5* a_d3d11Device, ID3D12Device* a_d3d12Device)
{
	// Create D3D11 shared texture directly instead of wrapping D3D12 resource
	a_texDesc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	DX::ThrowIfFailed(a_d3d11Device->CreateTexture2D(&a_texDesc, nullptr, &resource11));

	// Get shared handle from D3D11 texture to enable D3D12 access
	winrt::com_ptr<IDXGIResource1> dxgiResource;
	DX::ThrowIfFailed(resource11->QueryInterface(IID_PPV_ARGS(dxgiResource.put())));
	HANDLE sharedHandle = nullptr;
	DX::ThrowIfFailed(dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sharedHandle));

	// Open the shared D3D11 texture as D3D12 resource
	DX::ThrowIfFailed(a_d3d12Device->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(resource.put())));
	CloseHandle(sharedHandle);

	if (a_texDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = a_texDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MostDetailedMip = 0;
		srvDesc.Texture2D.MipLevels = 1;

		DX::ThrowIfFailed(a_d3d11Device->CreateShaderResourceView(resource11, &srvDesc, &srv));
	}

	if (a_texDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
		if (a_texDesc.ArraySize > 1) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
			uavDesc.Format = a_texDesc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			uavDesc.Texture2DArray.FirstArraySlice = 0;
			uavDesc.Texture2DArray.ArraySize = a_texDesc.ArraySize;

			DX::ThrowIfFailed(a_d3d11Device->CreateUnorderedAccessView(resource11, &uavDesc, &uav));
		} else {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
			uavDesc.Format = a_texDesc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0;

			DX::ThrowIfFailed(a_d3d11Device->CreateUnorderedAccessView(resource11, &uavDesc, &uav));
		}
	}

	if (a_texDesc.BindFlags & D3D11_BIND_RENDER_TARGET) {
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
		rtvDesc.Format = a_texDesc.Format;
		rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rtvDesc.Texture2D.MipSlice = 0;
		DX::ThrowIfFailed(a_d3d11Device->CreateRenderTargetView(resource11, &rtvDesc, &rtv));
	}
}

WrappedResource::~WrappedResource()
{
	if (resource11) {
		resource11->Release();
		resource11 = nullptr;
	}
	if (srv) {
		srv->Release();
		srv = nullptr;
	}
	if (uav) {
		uav->Release();
		uav = nullptr;
	}
	if (rtv) {
		rtv->Release();
		rtv = nullptr;
	}
	// resource (winrt::com_ptr) will be automatically released
}

DXGISwapChainProxy::DXGISwapChainProxy(IDXGISwapChain4* a_swapChain)
{
	swapChain = a_swapChain;
}

/****IUknown****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::QueryInterface(REFIID riid, void** ppvObj)
{
	if (!ppvObj)
		return E_POINTER;

	// The proxy only implements IDXGISwapChain; handing it out for IDXGISwapChain1+ would expose a short vtable
	*ppvObj = nullptr;
	if (riid != __uuidof(IUnknown) && riid != __uuidof(IDXGIObject) && riid != __uuidof(IDXGIDeviceSubObject) && riid != __uuidof(IDXGISwapChain))
		return E_NOINTERFACE;

	AddRef();
	*ppvObj = this;
	return S_OK;
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::AddRef()
{
	return swapChain->AddRef();
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::Release()
{
	return swapChain->Release();
}

/****IDXGIObject****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateData(_In_ REFGUID Name, UINT DataSize, _In_reads_bytes_(DataSize) const void* pData)
{
	return swapChain->SetPrivateData(Name, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateDataInterface(_In_ REFGUID Name, _In_opt_ const IUnknown* pUnknown)
{
	return swapChain->SetPrivateDataInterface(Name, pUnknown);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetPrivateData(_In_ REFGUID Name, _Inout_ UINT* pDataSize, _Out_writes_bytes_(*pDataSize) void* pData)
{
	return swapChain->GetPrivateData(Name, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetParent(_In_ REFIID riid, _COM_Outptr_ void** ppParent)
{
	return swapChain->GetParent(riid, ppParent);
}

/****IDXGIDeviceSubObject****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDevice(_In_ REFIID riid, _COM_Outptr_ void** ppDevice)
{
	return globals::features::upscaling.dx12SwapChain.GetDevice(riid, ppDevice);
}

/****IDXGISwapChain****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::Present(UINT SyncInterval, UINT Flags)
{
	return globals::features::upscaling.dx12SwapChain.Present(SyncInterval, Flags);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetBuffer(UINT buffer, _In_ REFIID riid, _COM_Outptr_ void** ppSurface)
{
	return globals::features::upscaling.dx12SwapChain.GetBuffer(buffer, riid, ppSurface);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetFullscreenState(BOOL Fullscreen, _In_opt_ IDXGIOutput* pTarget)
{
	return swapChain->SetFullscreenState(Fullscreen, pTarget);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFullscreenState(_Out_opt_ BOOL* pFullscreen, _COM_Outptr_opt_result_maybenull_ IDXGIOutput** ppTarget)
{
	return swapChain->GetFullscreenState(pFullscreen, ppTarget);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDesc(_Out_ DXGI_SWAP_CHAIN_DESC* pDesc)
{
	return swapChain->GetDesc(pDesc);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
	return globals::features::upscaling.dx12SwapChain.ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeTarget(_In_ const DXGI_MODE_DESC* pNewTargetParameters)
{
	return swapChain->ResizeTarget(pNewTargetParameters);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetContainingOutput(_COM_Outptr_ IDXGIOutput** ppOutput)
{
	return swapChain->GetContainingOutput(ppOutput);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFrameStatistics(_Out_ DXGI_FRAME_STATISTICS* pStats)
{
	return swapChain->GetFrameStatistics(pStats);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetLastPresentCount(_Out_ UINT* pLastPresentCount)
{
	return swapChain->GetLastPresentCount(pLastPresentCount);
}

void DX12SwapChain::SetColorSpace(bool enableHDR)
{
	if (!swapChain)
		return;

	if (enableHDR) {
		swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
		logger::info("[DX12SwapChain] Set color space to HDR10 (PQ/BT.2020)");
	} else {
		swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
		logger::info("[DX12SwapChain] Set color space to SDR (sRGB)");
	}
}

void DX12SwapChain::RetireDLSSGInputCopy(winrt::com_ptr<ID3D12Resource>& a_copy)
{
	if (!a_copy)
		return;
	const auto& streamline = globals::features::upscaling.streamlineDX12;
	retiredDLSSGInputCopies.push_back({ std::move(a_copy), *std::max_element(std::begin(frameFenceValues), std::end(frameFenceValues)),
		streamline.dlssgInputFence.GetFence(), streamline.dlssgInputFence.GetTarget(), streamline.dlssgInputTargetsTracked, streamline.dlssgInputTargetStale });
}

void DX12SwapChain::ReleaseRetiredDLSSGInputCopies()
{
	if (retiredDLSSGInputCopies.empty() || !d3d12Fence)
		return;
	const uint64_t presentDone = d3d12Fence->GetCompletedValue();
	const auto& streamline = globals::features::upscaling.streamlineDX12;
	auto* inputFence = streamline.dlssgInputFence.GetFence();
	const uint64_t dlssgDone = inputFence ? inputFence->GetCompletedValue() : 0;
	// Latch the first target tracked after a stale retirement; waiting on the newest one never ends while DLSS-G lags.
	for (auto& retired : retiredDLSSGInputCopies) {
		if (retired.dlssgTargetStale && inputFence && streamline.dlssgInputTargetsTracked > retired.dlssgTargetsTracked) {
			retired.dlssgFence = inputFence;
			retired.dlssgFenceValue = streamline.dlssgInputFence.GetTarget();
			retired.dlssgTargetStale = false;
		}
	}
	std::erase_if(retiredDLSSGInputCopies, [&](const RetiredDLSSGInputCopy& a_retired) {
		if (presentDone < a_retired.presentFenceValue)
			return false;
		if (!streamline.dlssgResourcesRetained)
			return true;
		if (!a_retired.dlssgFence || a_retired.dlssgFence != inputFence)
			return true;
		return dlssgDone >= a_retired.dlssgFenceValue;
	});
}

std::optional<std::array<ID3D12Resource*, DX12SwapChain::kDLSSGInputCount>> DX12SwapChain::CopyDLSSGInputs(ID3D12GraphicsCommandList* a_commandList)
{
	static constexpr const wchar_t* kCopyNames[kDLSSGInputCount] = {
		L"DX12SwapChain::DLSSGDepthCopy",
		L"DX12SwapChain::DLSSGMotionVectorCopy",
		L"DX12SwapChain::DLSSGHUDLessColorCopy",
		L"DX12SwapChain::DLSSGUIColorAndAlphaCopy",
	};
	const WrappedResource* sources[kDLSSGInputCount] = { depthBufferShared12, motionVectorBufferShared12, swapChainBufferWrapped, uiBufferWrapped };

	std::array<ID3D12Resource*, kDLSSGInputCount> copies{};
	std::array<D3D12_RESOURCE_BARRIER, kDLSSGInputCount * 2> toCopy{};
	std::array<D3D12_RESOURCE_BARRIER, kDLSSGInputCount * 2> toCommon{};
	uint32_t barrierCount = 0;
	for (uint32_t i = 0; i < kDLSSGInputCount; ++i) {
		auto* source = sources[i] ? sources[i]->resource.get() : nullptr;
		if (!source)
			continue;
		auto sourceDesc = source->GetDesc();
		auto& copy = dlssgInputCopies[i];
		if (copy) {
			const auto copyDesc = copy->GetDesc();
			if (copyDesc.Width != sourceDesc.Width || copyDesc.Height != sourceDesc.Height || copyDesc.Format != sourceDesc.Format)
				RetireDLSSGInputCopy(copy);
		}
		if (!copy) {
			sourceDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
			sourceDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
			sourceDesc.Alignment = 0;
			const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
			if (FAILED(d3d12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &sourceDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(copy.put())))) {
				static Util::OnceFlag errorLogged;
				if (errorLogged.First())
					logger::error("[DX12SwapChain] Could not allocate a DLSS-G input copy; frame generation is skipped this frame");
				return std::nullopt;
			}
			copy->SetName(kCopyNames[i]);
		}
		copies[i] = copy.get();
		toCopy[barrierCount] = CD3DX12_RESOURCE_BARRIER::Transition(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
		toCommon[barrierCount++] = CD3DX12_RESOURCE_BARRIER::Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
		toCopy[barrierCount] = CD3DX12_RESOURCE_BARRIER::Transition(copies[i], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
		toCommon[barrierCount++] = CD3DX12_RESOURCE_BARRIER::Transition(copies[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
	}
	if (!barrierCount)
		return copies;

	a_commandList->ResourceBarrier(barrierCount, toCopy.data());
	const auto extent = Streamline::GetDLSSGRenderExtent();
	const D3D12_BOX box{ 0, 0, 0, extent.width, extent.height, 1 };
	const bool subrect = extent.width && extent.height &&
	                     extent.width < swapChainDesc.Width && extent.height < swapChainDesc.Height;
	for (uint32_t i = 0; i < kDLSSGInputCount; ++i) {
		if (!copies[i])
			continue;
		auto* source = sources[i]->resource.get();
		if (subrect && (i == kDLSSGDepth || i == kDLSSGMotionVectors)) {
			const CD3DX12_TEXTURE_COPY_LOCATION src(source, 0u);
			const CD3DX12_TEXTURE_COPY_LOCATION dst(copies[i], 0u);
			a_commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
		} else {
			a_commandList->CopyResource(copies[i], source);
		}
	}
	a_commandList->ResourceBarrier(barrierCount, toCommon.data());
	return copies;
}

DX12SwapChain::BlurResources DX12SwapChain::GetBlurResources() const
{
	BlurResources res;
	if (swapChainBufferWrapped) {
		res.backbufferTex = swapChainBufferWrapped->resource11;
		res.backbufferRTV = swapChainBufferWrapped->rtv;
		res.backbufferSRV = swapChainBufferWrapped->srv;
	}
	if (uiBufferWrapped) {
		res.uiBufferSRV = uiBufferWrapped->srv;
		res.uiBufferRTV = uiBufferWrapped->rtv;
	}
	return res;
}

void DX12SwapChain::CreateSharedResources()
{
	auto renderer = globals::game::renderer;

	// Create depth buffer
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC texDesc{};
	REX::W32::AsReal(main.texture)->GetDesc(&texDesc);
	texDesc.Format = DXGI_FORMAT_R32_FLOAT;
	depthBufferShared12 = new WrappedResource(texDesc, d3d11Device.get(), d3d12Device.get());

	// Create motion vector buffer
	auto& motionVector = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
	REX::W32::AsReal(motionVector.texture)->GetDesc(&texDesc);
	motionVectorBufferShared12 = new WrappedResource(texDesc, d3d11Device.get(), d3d12Device.get());
}
