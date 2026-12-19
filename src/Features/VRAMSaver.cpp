#include "VRAMSaver.h"

#include "Globals.h"
#include "Menu.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/UI.h"
#include "VRAMSaver/TextureStream.h"

#include <DirectXTex.h>
#include <dxgi1_4.h>

#define I18N_KEY_PREFIX "feature.vram_saver."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	VRAMSaver::Settings,
	ShrinkIdleTargets,
	PurgeCells,
	ReserveMiB,
	PurgeCooldownSeconds,
	StreamTextures,
	StreamOnlyWhenShort,
	StreamMinEdge)

namespace
{
	using RT = RE::RENDER_TARGETS;

	constexpr double kMiB = 1024.0 * 1024.0;
	constexpr size_t kMinTargetBytes = 1024 * 1024;

	constexpr uint32_t kMinReserveMiB = 256;
	constexpr uint32_t kMaxReserveMiB = 8192;
	constexpr uint32_t kMinCooldownSeconds = 30;
	constexpr uint32_t kMaxCooldownSeconds = 1800;
	constexpr uint32_t kMaxBackoff = 16;
	constexpr uint64_t kUsefulPurgeBytes = 64ull << 20;
	constexpr auto kCheckInterval = std::chrono::milliseconds(250);
	constexpr auto kPurgeSettleTime = std::chrono::seconds(10);
	// How long texture streaming gets to free enough before cells are purged.
	constexpr auto kStreamHeadStart = std::chrono::seconds(15);
	constexpr std::array<uint32_t, 4> kStreamEdges{ 256, 512, 1024, 2048 };
	constexpr std::array<const char*, kStreamEdges.size()> kStreamEdgeNames{ "256", "512", "1024", "2048" };

	// Targets this mod reads, replaces or sizes its own resources from. Features cache their pointers
	// and descriptions at setup, so these are never swapped. A feature that starts addressing another
	// engine target by name must add it here.
	constexpr std::array kKeptTargets{
		RT::kFRAMEBUFFER,
		RT::kMAIN,
		RT::kMAIN_COPY,
		RT::kMAIN_ONLY_ALPHA,
		RT::kNORMAL_TAAMASK_SSRMASK,
		RT::kNORMAL_TAAMASK_SSRMASK_SWAP,
		RT::kNORMAL_TAAMASK_SSRMASK_DOWNSAMPLED,
		RT::kMOTION_VECTOR,
		RT::kWATER_REFLECTIONS,
		RT::kUNDERWATER_MASK,
		RT::kREFRACTION_NORMALS,
		RT::kPLAYER_FACEGEN_TINT,
		RT::kSHADOW_MASK,
		RT::kBLURFULL_BUFFER,
		RT::kLDR_BLURSWAP,
		RT::kHDR_BLOOM,
		RT::kLDR_DOWNSAMPLE0,
		RT::kIMAGESPACE_TEMP_COPY,
		RT::kIMAGESPACE_TEMP_COPY2,
		RT::kSAO_CAMERAZ,
		RT::kINDIRECT,
		RT::kINDIRECT_DOWNSCALED,
		RT::kRAWINDIRECT,
		RT::kRAWINDIRECT_DOWNSCALED,
		RT::kRAWINDIRECT_PREVIOUS,
		RT::kRAWINDIRECT_PREVIOUS_DOWNSCALED,
		RT::kTEMPORAL_AA_ACCUMULATION_1,
		RT::kTEMPORAL_AA_ACCUMULATION_2,
		RT::kTEMPORAL_AA_UI_ACCUMULATION_1,
		RT::kTEMPORAL_AA_UI_ACCUMULATION_2,
		RT::kTEMPORAL_AA_MASK,
		RT::kWATER_1,
		RT::kWATER_2,
	};

	bool IsKept(int a_index)
	{
		if (a_index >= RT::kHDR_DOWNSAMPLE0 && a_index <= RT::kHDR_DOWNSAMPLE13)
			return true;
		return std::ranges::find(kKeptTargets, static_cast<RT::RENDER_TARGET>(a_index)) != kKeptTargets.end();
	}

	struct IdleTarget
	{
		int index = 0;
		size_t bytes = 0;
		D3D11_TEXTURE2D_DESC desc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		// The stand-in. Held after the rebuild so a pointer cached elsewhere stays valid.
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11RenderTargetView> rtv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		std::array<float, 4> clearColor{};
	};

	std::vector<IdleTarget> targets;
	// Stand-in pointers by position in `targets`, null once rebuilt. Every hooked call scans these,
	// so they are kept dense and apart from the records.
	std::vector<const void*> idleTextures;
	std::vector<const void*> idleRTVs;
	std::vector<const void*> idleUAVs;
	uint32_t idleCount = 0;
	uint32_t rebuiltCount = 0;
	size_t idleBytes = 0;

	template <class T, class U>
	void Replace(T*& a_slot, U* a_new)
	{
		if (a_new)
			a_new->AddRef();
		if (a_slot)
			a_slot->Release();
		a_slot = REX::W32::AsW32(a_new);
	}

	RE::BSGraphics::RenderTargetData& EngineTarget(int a_index)
	{
		return globals::game::renderer->GetRuntimeData().renderTargets[a_index];
	}

	IdleTarget* Find(const std::vector<const void*>& a_pointers, const void* a_pointer)
	{
		if (!idleCount || !a_pointer)
			return nullptr;
		const auto it = std::ranges::find(a_pointers, a_pointer);
		return it == a_pointers.end() ? nullptr : &targets[it - a_pointers.begin()];
	}

	/// Puts the full-size target back in the engine's slot. On failure the stand-in stays.
	void Rebuild(IdleTarget& a_target)
	{
		const auto slot = &a_target - targets.data();
		idleTextures[slot] = idleRTVs[slot] = idleUAVs[slot] = nullptr;
		--idleCount;
		idleBytes -= a_target.bytes;

		auto& data = EngineTarget(a_target.index);
		if (REX::W32::AsReal(data.texture) != a_target.texture.get())
			return;

		auto* device = globals::d3d::device;
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11RenderTargetView> rtv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;

		bool ok = SUCCEEDED(device->CreateTexture2D(&a_target.desc, nullptr, texture.put()));
		ok = ok && (!a_target.srv || SUCCEEDED(device->CreateShaderResourceView(texture.get(), &a_target.srvDesc, srv.put())));
		ok = ok && (!a_target.rtv || SUCCEEDED(device->CreateRenderTargetView(texture.get(), &a_target.rtvDesc, rtv.put())));
		ok = ok && (!a_target.uav || SUCCEEDED(device->CreateUnorderedAccessView(texture.get(), &a_target.uavDesc, uav.put())));
		if (!ok) {
			logger::error("[VRAM Saver] Could not rebuild render target {} at {}x{}; it stays at one pixel", a_target.index, a_target.desc.Width, a_target.desc.Height);
			return;
		}

		// The stand-in held zeros or its last clear, so the full-size target starts the same.
		if (rtv)
			globals::d3d::context->ClearRenderTargetView(rtv.get(), a_target.clearColor.data());

		Util::SetResourceName(texture.get(), "VRAMSaver::Target[%d]", a_target.index);
		Util::SetResourceName(srv.get(), "VRAMSaver::Target[%d] SRV", a_target.index);
		Util::SetResourceName(rtv.get(), "VRAMSaver::Target[%d] RTV", a_target.index);
		Util::SetResourceName(uav.get(), "VRAMSaver::Target[%d] UAV", a_target.index);

		Replace(data.UAV, uav.get());
		Replace(data.RTV, rtv.get());
		Replace(data.SRV, srv.get());
		Replace(data.texture, texture.get());

		++rebuiltCount;
		logger::info("[VRAM Saver] Render target {} ({}) is in use; rebuilt at {}x{}",
			a_target.index, magic_enum::enum_name(static_cast<RT::RENDER_TARGET>(a_target.index)), a_target.desc.Width, a_target.desc.Height);
	}

	ID3D11RenderTargetView* Live(ID3D11RenderTargetView* a_view)
	{
		if (auto* target = Find(idleRTVs, a_view)) {
			Rebuild(*target);
			return REX::W32::AsReal(EngineTarget(target->index).RTV);
		}
		return a_view;
	}

	ID3D11UnorderedAccessView* Live(ID3D11UnorderedAccessView* a_view)
	{
		if (auto* target = Find(idleUAVs, a_view)) {
			Rebuild(*target);
			return REX::W32::AsReal(EngineTarget(target->index).UAV);
		}
		return a_view;
	}

	ID3D11Resource* Live(ID3D11Resource* a_resource)
	{
		if (auto* target = Find(idleTextures, a_resource)) {
			Rebuild(*target);
			return REX::W32::AsReal(EngineTarget(target->index).texture);
		}
		return a_resource;
	}

	template <class View, size_t N>
	View* const* Live(UINT a_count, View* const* a_views, std::array<View*, N>& a_live)
	{
		if (!idleCount || !a_views || a_count > N)
			return a_views;
		for (UINT i = 0; i < a_count; ++i)
			a_live[i] = Live(a_views[i]);
		return a_live.data();
	}

	using LiveRTVs = std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT>;
	using LiveUAVs = std::array<ID3D11UnorderedAccessView*, D3D11_1_UAV_SLOT_COUNT>;

	// Every way a target gets written: bound for output, cleared, or copied into. A clear of the
	// render target view goes to the stand-in and is replayed on rebuild; the rest rebuild at once.

	struct OMSetRenderTargets
	{
		static void WINAPI thunk(ID3D11DeviceContext* a_this, UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth)
		{
			LiveRTVs views;
			func(a_this, a_count, Live(a_count, a_views, views), a_depth);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct OMSetRenderTargetsAndUnorderedAccessViews
	{
		static void WINAPI thunk(ID3D11DeviceContext* a_this, UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth,
			UINT a_uavStart, UINT a_uavCount, ID3D11UnorderedAccessView* const* a_uavs, const UINT* a_initialCounts)
		{
			LiveRTVs views;
			LiveUAVs uavs;
			func(a_this, a_count, Live(a_count, a_views, views), a_depth, a_uavStart, a_uavCount, Live(a_uavCount, a_uavs, uavs), a_initialCounts);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CSSetUnorderedAccessViews
	{
		static void WINAPI thunk(ID3D11DeviceContext* a_this, UINT a_start, UINT a_count, ID3D11UnorderedAccessView* const* a_uavs, const UINT* a_initialCounts)
		{
			LiveUAVs uavs;
			func(a_this, a_start, a_count, Live(a_count, a_uavs, uavs), a_initialCounts);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CopySubresourceRegion
	{
		static void WINAPI thunk(ID3D11DeviceContext* a_this, ID3D11Resource* a_dst, UINT a_dstSubresource, UINT a_x, UINT a_y, UINT a_z,
			ID3D11Resource* a_src, UINT a_srcSubresource, const D3D11_BOX* a_box)
		{
			func(a_this, Live(a_dst), a_dstSubresource, a_x, a_y, a_z, Live(a_src), a_srcSubresource, a_box);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CopyResource
	{
		static void WINAPI thunk(ID3D11DeviceContext* a_this, ID3D11Resource* a_dst, ID3D11Resource* a_src)
		{
			func(a_this, Live(a_dst), Live(a_src));
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct ClearRenderTargetView
	{
		static void WINAPI thunk(ID3D11DeviceContext* a_this, ID3D11RenderTargetView* a_view, const FLOAT a_color[4])
		{
			if (auto* target = Find(idleRTVs, a_view); target && a_color)
				std::copy_n(a_color, 4, target->clearColor.begin());
			func(a_this, a_view, a_color);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct ClearUnorderedAccessViewUint
	{
		static void WINAPI thunk(ID3D11DeviceContext* a_this, ID3D11UnorderedAccessView* a_view, const UINT a_values[4])
		{
			func(a_this, Live(a_view), a_values);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct ClearUnorderedAccessViewFloat
	{
		static void WINAPI thunk(ID3D11DeviceContext* a_this, ID3D11UnorderedAccessView* a_view, const FLOAT a_values[4])
		{
			func(a_this, Live(a_view), a_values);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void InstallHooks()
	{
		auto* context = globals::d3d::context;
		stl::detour_vfunc<33, OMSetRenderTargets>(context);
		stl::detour_vfunc<34, OMSetRenderTargetsAndUnorderedAccessViews>(context);
		stl::detour_vfunc<46, CopySubresourceRegion>(context);
		stl::detour_vfunc<47, CopyResource>(context);
		stl::detour_vfunc<50, ClearRenderTargetView>(context);
		stl::detour_vfunc<51, ClearUnorderedAccessViewUint>(context);
		stl::detour_vfunc<52, ClearUnorderedAccessViewFloat>(context);
		stl::detour_vfunc<68, CSSetUnorderedAccessViews>(context);
	}

	/// Builds the one-pixel stand-in for an engine target. False leaves the target untouched.
	bool MakeStandIn(const RE::BSGraphics::RenderTargetData& a_data, IdleTarget& a_target)
	{
		REX::W32::AsReal(a_data.texture)->GetDesc(&a_target.desc);
		const auto& desc = a_target.desc;
		if (desc.MipLevels != 1 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || desc.Usage != D3D11_USAGE_DEFAULT || desc.MiscFlags || desc.CPUAccessFlags)
			return false;

		// One zeroed texel of the widest render target format.
		static constexpr std::array<std::byte, 16> zeroTexel{};
		const size_t bits = DirectX::BitsPerPixel(desc.Format);
		a_target.bytes = static_cast<size_t>(desc.Width) * desc.Height * bits / 8;
		if (!bits || bits > zeroTexel.size() * 8 || a_target.bytes < kMinTargetBytes)
			return false;

		auto standIn = desc;
		standIn.Width = standIn.Height = 1;
		const D3D11_SUBRESOURCE_DATA zero{ zeroTexel.data(), static_cast<UINT>(zeroTexel.size()), 0 };

		auto* device = globals::d3d::device;
		if (FAILED(device->CreateTexture2D(&standIn, &zero, a_target.texture.put())))
			return false;
		if (a_data.SRV) {
			REX::W32::AsReal(a_data.SRV)->GetDesc(&a_target.srvDesc);
			if (FAILED(device->CreateShaderResourceView(a_target.texture.get(), &a_target.srvDesc, a_target.srv.put())))
				return false;
		}
		if (a_data.RTV) {
			REX::W32::AsReal(a_data.RTV)->GetDesc(&a_target.rtvDesc);
			if (FAILED(device->CreateRenderTargetView(a_target.texture.get(), &a_target.rtvDesc, a_target.rtv.put())))
				return false;
		}
		if (a_data.UAV) {
			REX::W32::AsReal(a_data.UAV)->GetDesc(&a_target.uavDesc);
			if (FAILED(device->CreateUnorderedAccessView(a_target.texture.get(), &a_target.uavDesc, a_target.uav.put())))
				return false;
		}

		Util::SetResourceName(a_target.texture.get(), "VRAMSaver::StandIn[%d]", a_target.index);
		Util::SetResourceName(a_target.srv.get(), "VRAMSaver::StandIn[%d] SRV", a_target.index);
		Util::SetResourceName(a_target.rtv.get(), "VRAMSaver::StandIn[%d] RTV", a_target.index);
		Util::SetResourceName(a_target.uav.get(), "VRAMSaver::StandIn[%d] UAV", a_target.index);
		return true;
	}

	void ShrinkIdleTargets()
	{
		if (!targets.empty())
			return;

		for (int index = 0; index < RT::kTOTAL; ++index) {
			auto& data = EngineTarget(index);
			if (IsKept(index) || !data.texture || data.textureCopy || data.SRVCopy)
				continue;

			IdleTarget target;
			target.index = index;
			if (!MakeStandIn(data, target))
				continue;

			Replace(data.UAV, target.uav.get());
			Replace(data.RTV, target.rtv.get());
			Replace(data.SRV, target.srv.get());
			Replace(data.texture, target.texture.get());

			idleTextures.push_back(target.texture.get());
			idleRTVs.push_back(target.rtv.get());
			idleUAVs.push_back(target.uav.get());
			idleBytes += target.bytes;
			targets.push_back(std::move(target));
		}

		idleCount = static_cast<uint32_t>(targets.size());
		logger::info("[VRAM Saver] {} render targets held at one pixel, {:.0f} MiB released until they are used", idleCount, idleBytes / kMiB);
		if (idleCount)
			InstallHooks();
	}

	void RebuildAll()
	{
		for (auto& target : targets) {
			if (idleTextures[&target - targets.data()])
				Rebuild(target);
		}
	}

	bool QueryVideoMemory(uint64_t& a_usage, uint64_t& a_budget)
	{
		const auto adapter = globals::menu ? globals::menu->GetDXGIAdapter3() : nullptr;
		DXGI_QUERY_VIDEO_MEMORY_INFO info{};
		if (!adapter || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || !info.Budget)
			return false;
		a_usage = info.CurrentUsage;
		a_budget = info.Budget;
		return true;
	}
}

namespace
{
	/// Lets go of the scene as soon as a loading screen opens, before the world behind it is taken apart.
	struct LoadingScreenEvents : RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (a_event && a_event->opening && a_event->menuName == RE::LoadingMenu::MENU_NAME)
				TextureStream::ReleaseScene();
			return RE::BSEventNotifyControl::kContinue;
		}
	} loadingScreenEvents;
}

void VRAMSaver::PostPostLoad()
{
	TextureStream::InstallLoaderHook();
}

void VRAMSaver::DataLoaded()
{
	TextureStream::InstallTextureHook();
	if (auto* ui = RE::UI::GetSingleton())
		ui->AddEventSink<RE::MenuOpenCloseEvent>(&loadingScreenEvents);
}

void VRAMSaver::GameReset()
{
	TextureStream::ReleaseScene();
}

void VRAMSaver::PostSetupResources()
{
	if (settings.ShrinkIdleTargets)
		ShrinkIdleTargets();
}

void VRAMSaver::QueuePurge(Clock::time_point a_now)
{
	SKSE::GetTaskInterface()->AddTask([] {
		if (auto* tes = RE::TES::GetSingleton())
			tes->PurgeBufferedCells();
	});
	usageBeforePurge = videoUsage;
	lastPurge = a_now;
	measureAt = a_now + kPurgeSettleTime;
	purgePending = true;
}

void VRAMSaver::Reset()
{
	const auto now = Clock::now();
	if (now >= nextCheck) {
		nextCheck = now + kCheckInterval;
		if (QueryVideoMemory(videoUsage, videoBudget))
			UpdatePurge(now);
	}

	TextureStream::Update({ .enabled = settings.StreamTextures,
							  .onlyWhenShort = settings.StreamOnlyWhenShort,
							  .minEdge = settings.StreamMinEdge,
							  .reserve = static_cast<uint64_t>(settings.ReserveMiB) << 20 },
		videoUsage, videoBudget);
}

void VRAMSaver::UpdatePurge(Clock::time_point a_now)
{
	if (videoBudget >= videoUsage + (static_cast<uint64_t>(settings.ReserveMiB) << 20))
		shortSince = {};
	else if (shortSince == Clock::time_point{})
		shortSince = a_now;

	if (purgePending) {
		if (a_now < measureAt)
			return;
		purgePending = false;
		const uint64_t freed = usageBeforePurge > videoUsage ? usageBeforePurge - videoUsage : 0;
		lastFreedMiB = static_cast<float>(freed / kMiB);
		backoff = freed < kUsefulPurgeBytes ? std::min(backoff * 2, kMaxBackoff) : 1;
		logger::info("[VRAM Saver] Cell purge freed {:.0f} MiB", lastFreedMiB);
	}

	if (!settings.PurgeCells || globals::state->IsMainOrLoadingMenuOpen())
		return;
	if (shortSince == Clock::time_point{})
		return;
	if (settings.StreamTextures && TextureStream::GetBlocker() == TextureStream::Blocker::None && a_now - shortSince < kStreamHeadStart)
		return;
	if (lastPurge != Clock::time_point{} && a_now - lastPurge < std::chrono::seconds(settings.PurgeCooldownSeconds) * backoff)
		return;

	logger::info("[VRAM Saver] {:.0f} of {:.0f} MiB in use; purging buffered cells", videoUsage / kMiB, videoBudget / kMiB);
	QueuePurge(a_now);
}

void VRAMSaver::ClampSettings()
{
	if (std::ranges::find(kStreamEdges, settings.StreamMinEdge) == kStreamEdges.end())
		settings.StreamMinEdge = Settings{}.StreamMinEdge;
	settings.ReserveMiB = std::clamp(settings.ReserveMiB, kMinReserveMiB, kMaxReserveMiB);
	settings.PurgeCooldownSeconds = std::clamp(settings.PurgeCooldownSeconds, kMinCooldownSeconds, kMaxCooldownSeconds);
}

void VRAMSaver::RestoreDefaultSettings()
{
	settings = {};
}

void VRAMSaver::LoadSettings(json& o_json)
{
	settings = o_json;
	ClampSettings();
}

void VRAMSaver::SaveSettings(json& o_json)
{
	o_json = settings;
}

void VRAMSaver::DrawStreamSettings()
{
	using TextureStream::Blocker;
	const auto blocker = TextureStream::GetBlocker();
	{
		auto _ = Util::DisableGuard(blocker != Blocker::None);
		ImGui::Checkbox(T(TKEY("stream_textures"), "Stream textures"), &settings.StreamTextures);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("stream_textures_tooltip"), "Textures of far objects are held at a smaller size in video memory and reloaded from your files in the background as you come closer. Files are never changed. Menus, maps, distant terrain, sky, effects, books, grass, characters and what they wear always stay at full size.\n\nBased on Skyrim Performance Solution by dnai92."));
	}
	switch (blocker) {
	case Blocker::PerformanceSolution:
		ImGui::TextWrapped("%s", T(TKEY("stream_blocked_sps"), "Off: Skyrim Performance Solution is installed and streams textures itself."));
		return;
	case Blocker::TextureDownscaler:
		ImGui::TextWrapped("%s", T(TKEY("stream_blocked_downscaler"), "Off: Texture Downscaler is installed, and the two together can turn textures black."));
		return;
	case Blocker::Unsupported:
		ImGui::TextWrapped("%s", T(TKEY("stream_blocked_version"), "Off: not supported on this game version."));
		return;
	case Blocker::None:
		break;
	}
	if (TextureStream::SharesWithFasterTextures())
		ImGui::TextWrapped("%s", T(TKEY("stream_faster_textures"), "Faster Textures is installed. The textures it loads in two steps are left to it, so less can be freed here."));

	if (settings.StreamTextures) {
		ImGui::Checkbox(T(TKEY("stream_only_when_short"), "Only when video memory is short"), &settings.StreamOnlyWhenShort);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("stream_only_when_short_tooltip"), "Shrink textures only while less than the reserve is free, and grow them back once there is room. Turn this off to always shrink by distance."));
		}

		int edge = static_cast<int>(std::ranges::find(kStreamEdges, settings.StreamMinEdge) - kStreamEdges.begin());
		if (ImGui::Combo(T(TKEY("stream_min_edge"), "Smallest texture size"), &edge, kStreamEdgeNames.data(), static_cast<int>(kStreamEdgeNames.size())))
			settings.StreamMinEdge = kStreamEdges[edge];
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("stream_min_edge_tooltip"), "No texture is shrunk below this many pixels along its longer side."));
		}
	}

	const auto& status = TextureStream::GetStatus();
	if (settings.StreamTextures || status.reduced)
		ImGui::Text(T(TKEY("stream_status"), "%u textures shrunk, %.0f MiB saved; %u reloaded, %u failed"), status.reduced, status.savedBytes / kMiB, status.reloaded, status.failed);
}

void VRAMSaver::DrawSettings()
{
	if (videoBudget)
		ImGui::Text(T(TKEY("video_memory"), "Video memory: %.1f of %.1f GiB"), videoUsage / (kMiB * 1024.0), videoBudget / (kMiB * 1024.0));

	{
		auto _ = Util::DisableGuard(!settings.PurgeCells && !settings.StreamTextures);
		int reserve = static_cast<int>(settings.ReserveMiB);
		if (ImGui::SliderInt(T(TKEY("reserve"), "Reserve (MiB)"), &reserve, kMinReserveMiB, kMaxReserveMiB))
			settings.ReserveMiB = static_cast<uint32_t>(reserve);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("reserve_tooltip"), "Video memory to keep free. Below this, far textures are shrunk first, if texture streaming is on, and buffered cells are released if that is not enough."));
		}
	}

	DrawStreamSettings();

	ImGui::Checkbox(T(TKEY("shrink_idle_targets"), "Hold idle render targets at one pixel"), &settings.ShrinkIdleTargets);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("shrink_idle_targets_tooltip"), "Game render targets nothing draws to are kept at one pixel and rebuilt at full size on first use. Turning this on takes effect after a restart; turning it off rebuilds them all now."));
	}
	if (!settings.ShrinkIdleTargets)
		RebuildAll();
	if (!targets.empty())
		ImGui::Text(T(TKEY("idle_targets_status"), "%u targets at one pixel, %.0f MiB saved; %u rebuilt on first use"), idleCount, idleBytes / kMiB, rebuiltCount);

	ImGui::Checkbox(T(TKEY("purge_cells"), "Release buffered cells when video memory is short"), &settings.PurgeCells);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("purge_cells_tooltip"), "Cells the game keeps loaded but is not drawing are released when free video memory falls under the reserve. Walking back into one loads it again."));
	}
	{
		auto _ = Util::DisableGuard(!settings.PurgeCells);
		int cooldown = static_cast<int>(settings.PurgeCooldownSeconds);
		if (ImGui::SliderInt(T(TKEY("purge_cooldown"), "Shortest time between purges (s)"), &cooldown, kMinCooldownSeconds, kMaxCooldownSeconds))
			settings.PurgeCooldownSeconds = static_cast<uint32_t>(cooldown);
		ClampSettings();
	}

	{
		auto _ = Util::DisableGuard(purgePending);
		if (Util::Button(T(TKEY("purge_now"), "Release buffered cells now")))
			QueuePurge(Clock::now());
	}
	if (lastFreedMiB >= 0.0f)
		ImGui::Text(T(TKEY("last_purge"), "Last purge freed %.0f MiB"), lastFreedMiB);
}

#undef I18N_KEY_PREFIX
