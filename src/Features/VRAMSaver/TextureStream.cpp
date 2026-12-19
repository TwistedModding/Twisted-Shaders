#include "TextureStream.h"

#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Format.h"

#include <DirectXTex.h>

#include <condition_variable>
#include <deque>
#include <unordered_set>

namespace
{
	using namespace std::chrono_literals;
	using Clock = std::chrono::steady_clock;

	constexpr uint64_t kMiB = 1ull << 20;

	// Texels kept per screen pixel an object covers.
	constexpr float kTexelsPerPixel = 2.0f;
	constexpr float kAlwaysFull = 1.0e6f;

	// A texture grows only when it is clearly too small, and shrinks only after several low passes and some time since it
	// last grew; otherwise the two chase each other and keep the disk busy.
	constexpr float kGrowMargin = 1.25f;
	constexpr float kGrowMarginShort = 2.0f;
	constexpr uint32_t kLowPasses = 3;
	constexpr auto kShrinkCooldown = 30s;

	constexpr auto kPassInterval = 500ms;
	constexpr auto kIdlePassInterval = 5s;
	constexpr auto kPassSlice = 300us;
	constexpr auto kPreviewInterval = 250ms;
	constexpr auto kForgetAfter = 120s;

	// Video memory figures lag behind what was just freed or created.
	constexpr auto kSettleTime = 3s;
	constexpr auto kReleaseDelay = 500ms;
	constexpr uint64_t kReleasePerFrame = 32 * kMiB;
	constexpr uint64_t kSwapPerFrame = 48 * kMiB;
	constexpr size_t kMaxPendingReleases = 128;

	// Growing textures back to full size once memory is free again.
	constexpr uint64_t kRefillGap = 1024 * kMiB;
	constexpr uint64_t kRefillPerPass = 512 * kMiB;
	constexpr auto kRefillCalm = 30s;

	// Without room, only this much may be on its way: more for textures needed at four times their size.
	constexpr uint64_t kUrgentInFlight = 128 * kMiB;
	constexpr uint64_t kOtherInFlight = 32 * kMiB;
	constexpr float kUrgentPriority = 4.0f;
	constexpr auto kReloadExpiry = 8s;
	constexpr uint32_t kMaxFailures = 3;

	// Memory looks free during a loading screen, so a recent shortage still counts there.
	constexpr auto kShortageMemory = 10min;

	constexpr uint32_t kMaxMaterialTextures = 128;
	constexpr uint32_t kMaxPreviewNodes = 20000;
	constexpr size_t kDDSHeaderSize = 128;
	constexpr size_t kDDSHeaderSizeDX10 = 148;

	// Parts of paths that always stay at full size.
	constexpr std::array<std::string_view, 12> kExcluded{
		"interface\\", "\\maps\\", "mapmarker", "\\lod\\", "terrain\\", "fonts\\", "book", "\\sky\\", "effects\\", "cubemaps\\",
		// Grass is not part of the walk, so how close it is stays unknown.
		"\\grass",
		// Face, body and hair textures are combined at run time by the game and by RaceMenu.
		"actors\\character\\"
	};

	struct TextureSize
	{
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t mips = 0;

		bool operator==(const TextureSize&) const = default;
		uint32_t Edge() const { return std::max(width, height); }
		TextureSize Drop(uint32_t a_mips) const { return { std::max(1u, width >> a_mips), std::max(1u, height >> a_mips), mips - a_mips }; }
	};

	// Marks a texture the DDS loader or this code made from a file, and survives as long as the resource does.
	constexpr GUID kTagGuid{ 0x8d1f6a34, 0x27c5, 0x4b0e, { 0x9c, 0x61, 0x3e, 0xa2, 0x5d, 0x70, 0xb8, 0x14 } };
	struct Tag
	{
		uint32_t reduced = 0;
		// Size in the file, zero while unknown.
		TextureSize full;
	};

	void SetTag(ID3D11Resource* a_resource, const Tag& a_tag)
	{
		a_resource->SetPrivateData(kTagGuid, sizeof(a_tag), &a_tag);
	}

	std::optional<Tag> GetTag(ID3D11Resource* a_resource)
	{
		Tag tag;
		UINT size = sizeof(tag);
		if (FAILED(a_resource->GetPrivateData(kTagGuid, &size, &tag)) || size != sizeof(tag))
			return std::nullopt;
		return tag;
	}

	struct MipLayout
	{
		size_t rowPitch = 0;
		size_t bytes = 0;
	};

	MipLayout GetMipLayout(DXGI_FORMAT a_format, const TextureSize& a_size, uint32_t a_mip)
	{
		MipLayout layout;
		if (FAILED(DirectX::ComputePitch(a_format, std::max(1u, a_size.width >> a_mip), std::max(1u, a_size.height >> a_mip), layout.rowPitch, layout.bytes)))
			return {};
		return layout;
	}

	/// Bytes of the first a_mips mips.
	uint64_t GetBytes(DXGI_FORMAT a_format, const TextureSize& a_size, uint32_t a_mips)
	{
		uint64_t bytes = 0;
		for (uint32_t mip = 0; mip < a_mips; ++mip)
			bytes += GetMipLayout(a_format, a_size, mip).bytes;
		return bytes;
	}

	uint64_t GetBytes(DXGI_FORMAT a_format, const TextureSize& a_size)
	{
		return GetBytes(a_format, a_size, a_size.mips);
	}

	/// How many top mips can go while the longer edge stays at least a_edge. Block formats need a top mip divisible by four.
	uint32_t GetDroppableMips(DXGI_FORMAT a_format, const TextureSize& a_size, uint32_t a_edge)
	{
		uint32_t drop = 0;
		while (drop + 1 < a_size.mips && (a_size.Edge() >> (drop + 1)) >= a_edge)
			++drop;
		if (DirectX::IsCompressed(a_format)) {
			while (drop && ((a_size.width >> drop) % 4 || (a_size.height >> drop) % 4))
				--drop;
		}
		return drop;
	}

	enum class FileCheck : uint8_t
	{
		Unknown,
		Pending,
		Matches
	};

	struct Entry
	{
		// Set while this pass has seen the texture or a job is using it.
		RE::NiPointer<RE::NiSourceTexture> hold;
		ID3D11Resource* resource = nullptr;
		// Pooled string, compared by address to notice the engine reusing the slot for another file.
		const char* name = nullptr;
		std::string path;
		TextureSize full;
		TextureSize current;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		FileCheck check = FileCheck::Unknown;
		bool eligible = false;
		// The resource is smaller than its file because this code made it so.
		bool reduced = false;
		bool busy = false;
		uint8_t lowPasses = 0;
		uint8_t failures = 0;
		// Last edge passed to SetLoadEdge.
		uint32_t loadEdge = UINT32_MAX;
		uint32_t pass = 0;
		float need = 0.0f;
		Clock::time_point lastSeen{};
		Clock::time_point lastReload{};
		Clock::time_point retryAfter{};

		bool IsReduced() const { return current.Edge() < full.Edge(); }
		float Priority() const { return need / static_cast<float>(std::max(1u, current.Edge())); }
	};

	struct Job
	{
		RE::BSGraphics::Texture* texture = nullptr;
		ID3D11Resource* expected = nullptr;
		std::string path;
		// False reads the header only.
		bool reload = false;
		TextureSize full;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		uint32_t dropMips = 0;
		D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
		uint64_t extraBytes = 0;
		float priority = 0.0f;
		uint32_t generation = 0;
		Clock::time_point queued = Clock::now();
	};

	struct Result
	{
		Job job;
		std::string error;
		bool expired = false;
		TextureSize fileSize;
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> view;
	};

	struct ShrinkJob
	{
		RE::BSGraphics::Texture* texture = nullptr;
		RE::NiPointer<RE::NiSourceTexture> source;
		uint32_t edge = 0;
		float priority = 0.0f;
		uint64_t saving = 0;
	};

	struct PendingRelease
	{
		Clock::time_point time;
		winrt::com_ptr<IUnknown> resource;
		winrt::com_ptr<IUnknown> view;
		uint64_t bytes = 0;
	};

	/// A byte count that fades out once the video memory figures have caught up with it.
	class SettlingBytes
	{
	public:
		void Add(Clock::time_point a_now, uint64_t a_bytes)
		{
			entries.emplace_back(a_now, a_bytes);
			total += a_bytes;
		}
		void Settle(Clock::time_point a_now)
		{
			while (!entries.empty() && a_now - entries.front().first > kSettleTime) {
				total -= entries.front().second;
				entries.pop_front();
			}
		}
		void Clear()
		{
			entries.clear();
			total = 0;
		}
		uint64_t Total() const { return total; }

	private:
		std::deque<std::pair<Clock::time_point, uint64_t>> entries;
		uint64_t total = 0;
	};

	TextureStream::Blocker blocker = TextureStream::Blocker::Unsupported;
	bool fasterTextures = false;
	TextureStream::Options options;
	TextureStream::Status status;

	// Presenting thread only.
	std::unordered_map<RE::BSGraphics::Texture*, Entry> entries;
	std::deque<ShrinkJob> shrinkJobs;
	std::deque<PendingRelease> pendingReleases;
	std::unordered_map<std::string, std::pair<DXGI_FORMAT, TextureSize>> knownFiles;
	SettlingBytes recentlyFreed;
	SettlingBytes recentlyLoaded;
	uint64_t reloadBytesQueued = 0;
	uint64_t videoUsage = 0;
	uint64_t videoBudget = 0;
	Clock::time_point lastShortage{};
	Clock::time_point lastSceneRelease{};
	Clock::time_point lastPreview{};
	bool everReduced = false;

	// The walk.
	std::vector<RE::NiPointer<RE::NiAVObject>> walkStack;
	bool walking = false;
	uint32_t passId = 1;
	Clock::time_point passStart{};
	Clock::time_point passEnd{};
	Clock::time_point now{};
	RE::NiPoint3 cameraPosition;
	float pixelsPerUnit = 1000.0f;

	// Shared with the worker thread.
	std::mutex queueMutex;
	std::condition_variable queueSignal;
	std::vector<Job> jobs;
	std::vector<Result> results;
	std::atomic<uint32_t> generation{ 0 };

	// Shared with the engine's loading threads: the longest edge each file needed when last seen.
	std::mutex loadMutex;
	std::unordered_map<std::string, uint32_t> loadEdges;
	std::unordered_set<std::string> neverLoadReduced;
	std::atomic<bool> loadReduced{ false };
	thread_local RE::NiSourceTexture* loadingTexture = nullptr;

	// ---------------- Loading ----------------

	std::string NormalizePath(const char* a_name)
	{
		std::string path = Util::ToLower(a_name ? a_name : "");
		std::ranges::replace(path, '/', '\\');
		if (path.starts_with("data\\"))
			path.erase(0, 5);
		return path;
	}

	uint32_t GetLoadEdge(std::string& a_path)
	{
		if (!loadReduced.load(std::memory_order_relaxed) || !loadingTexture)
			return 0;
		a_path = NormalizePath(loadingTexture->name.c_str());
		const std::lock_guard lock(loadMutex);
		const auto it = loadEdges.find(a_path);
		return it == loadEdges.end() ? 0 : it->second;
	}

	void SetLoadEdge(Entry& a_entry, uint32_t a_edge)
	{
		if (std::exchange(a_entry.loadEdge, a_edge) == a_edge)
			return;
		// The loader drops mips until both sides fit, with no check that the result is a valid size.
		const uint32_t drop = GetDroppableMips(a_entry.format, a_entry.full, a_edge);
		const bool valid = drop && a_entry.full.Drop(drop).Edge() <= a_edge;

		const std::lock_guard lock(loadMutex);
		if (valid && !neverLoadReduced.contains(a_entry.path))
			loadEdges[a_entry.path] = a_edge;
		else
			loadEdges.erase(a_entry.path);
	}

	/// The engine's DDS loader. a_maxEdge drops top mips until the texture fits; the engine always passes 0, no limit.
	struct LoadDDS
	{
		static HRESULT thunk(ID3D11Device* a_device, void* a_stream, RE::BSGraphics::Texture** a_out, void* a_header, uint32_t a_maxEdge, uint32_t a_arg6)
		{
			std::string path;
			const uint32_t edge = a_maxEdge ? 0 : GetLoadEdge(path);
			const HRESULT result = func(a_device, a_stream, a_out, a_header, edge ? edge : a_maxEdge, a_arg6);

			// Another mod's limit is left alone, and so is the texture it limited.
			if (SUCCEEDED(result) && !a_maxEdge && a_out && *a_out && (*a_out)->texture) {
				SetTag(REX::W32::AsReal((*a_out)->texture), { .reduced = edge ? 1u : 0u });
			} else if (FAILED(result) && edge) {
				const std::lock_guard lock(loadMutex);
				loadEdges.erase(path);
				neverLoadReduced.insert(path);
				logger::warn("[VRAM Saver] {} did not load at {} pixels; it loads whole from now on", path, edge);
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateTexture
	{
		static void thunk(void* a_this, RE::NiSourceTexture* a_texture)
		{
			const auto previous = std::exchange(loadingTexture, a_texture);
			func(a_this, a_texture);
			loadingTexture = previous;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// ---------------- Worker thread ----------------

	/// Skips ahead. Compressed archive entries cannot seek, so those are read and discarded from a fresh stream.
	bool Skip(std::unique_ptr<RE::BSResourceNiBinaryStream>& a_stream, const std::string& a_path, uint64_t a_offset)
	{
		const uint32_t start = a_stream->tell();
		a_stream->seek(static_cast<int32_t>(a_offset - start));
		if (a_stream->tell() == a_offset)
			return true;

		a_stream = std::make_unique<RE::BSResourceNiBinaryStream>(a_path);
		std::vector<std::byte> discard(std::min<uint64_t>(a_offset, 8 * kMiB));
		for (uint64_t left = a_offset; left;) {
			const auto count = static_cast<uint32_t>(std::min<uint64_t>(left, discard.size()));
			if (!a_stream->good() || !a_stream->read(discard.data(), count))
				return false;
			left -= count;
		}
		return true;
	}

	void RunJob(Result& a_result)
	{
		const auto& job = a_result.job;
		const auto fail = [&](const char* a_error) { a_result.error = a_error; };

		auto stream = std::make_unique<RE::BSResourceNiBinaryStream>(job.path);
		std::array<std::byte, kDDSHeaderSizeDX10> header{};
		if (!stream->good() || !stream->read(header.data(), static_cast<uint32_t>(header.size())))
			return fail("file not readable");

		DirectX::TexMetadata info{};
		if (FAILED(DirectX::GetMetadataFromDDSMemory(reinterpret_cast<const uint8_t*>(header.data()), header.size(), DirectX::DDS_FLAGS_NO_LEGACY_EXPANSION, info)))
			return fail("unsupported DDS format");
		if (info.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || info.arraySize != 1 || info.IsCubemap())
			return fail("not a plain 2D texture");
		if (DirectX::MakeTypeless(info.format) != DirectX::MakeTypeless(job.format))
			return fail("the game uses another format than the file");

		a_result.fileSize = { static_cast<uint32_t>(info.width), static_cast<uint32_t>(info.height), static_cast<uint32_t>(info.mipLevels) };
		if (!job.reload)
			return;
		if (a_result.fileSize != job.full)
			return fail("the file has changed");

		constexpr uint32_t kFourCCOffset = 84;
		constexpr uint32_t kFourCCDX10 = 0x30315844;
		uint32_t fourCC;
		std::memcpy(&fourCC, header.data() + kFourCCOffset, sizeof(fourCC));
		const uint64_t dataStart = (fourCC == kFourCCDX10 ? kDDSHeaderSizeDX10 : kDDSHeaderSize) + GetBytes(job.format, job.full, job.dropMips);
		// Without a DX10 header the read above already took the first texels.
		if (dataStart < stream->tell())
			stream = std::make_unique<RE::BSResourceNiBinaryStream>(job.path);
		if (!Skip(stream, job.path, dataStart))
			return fail("read error");

		const auto size = job.full.Drop(job.dropMips);
		std::vector<std::byte> data(GetBytes(job.format, size));
		for (uint64_t done = 0; done < data.size();) {
			const auto count = static_cast<uint32_t>(std::min<uint64_t>(data.size() - done, 16 * kMiB));
			if (!stream->read(data.data() + done, count))
				return fail("the file is too short");
			done += count;
		}

		std::vector<D3D11_SUBRESOURCE_DATA> mips(size.mips);
		size_t offset = 0;
		for (uint32_t mip = 0; mip < size.mips; ++mip) {
			const auto layout = GetMipLayout(job.format, size, mip);
			mips[mip] = { data.data() + offset, static_cast<UINT>(layout.rowPitch), static_cast<UINT>(layout.bytes) };
			offset += layout.bytes;
		}

		const CD3D11_TEXTURE2D_DESC desc(job.format, size.width, size.height, 1, size.mips, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE);
		auto* device = globals::d3d::device;
		if (FAILED(device->CreateTexture2D(&desc, mips.data(), a_result.texture.put())))
			return fail("the texture could not be created");
		if (FAILED(device->CreateShaderResourceView(a_result.texture.get(), &job.viewDesc, a_result.view.put())))
			return fail("the texture's view could not be created");
	}

	void RunWorker()
	{
		for (;;) {
			Result result;
			{
				std::unique_lock lock(queueMutex);
				queueSignal.wait(lock, [] { return !jobs.empty(); });
				// Headers are quick and decide what may be shrunk, so they go first; then whatever is needed most.
				const auto next = std::ranges::max_element(jobs, {}, [](const Job& a_job) { return std::pair(!a_job.reload, a_job.priority); });
				result.job = std::move(*next);
				jobs.erase(next);
			}
			if (result.job.reload && Clock::now() - result.job.queued > kReloadExpiry) {
				result.expired = true;
			} else {
				try {
					RunJob(result);
				} catch (const std::exception& e) {
					result.error = e.what();
				}
			}
			const std::lock_guard lock(queueMutex);
			results.push_back(std::move(result));
		}
	}

	void Queue(Job a_job)
	{
		static std::once_flag started;
		std::call_once(started, [] { std::thread(RunWorker).detach(); });

		a_job.generation = generation.load(std::memory_order_relaxed);
		{
			const std::lock_guard lock(queueMutex);
			jobs.push_back(std::move(a_job));
		}
		queueSignal.notify_one();
	}

	// ---------------- Memory ----------------

	uint64_t Free(uint64_t a_credit = 0)
	{
		return videoBudget + a_credit > videoUsage ? videoBudget + a_credit - videoUsage : 0;
	}

	/// Whether textures should shrink now. What was just freed counts as free although the figures do not show it yet.
	bool IsShort()
	{
		return !options.onlyWhenShort || (videoBudget && Free(recentlyFreed.Total()) <= options.reserve);
	}

	uint64_t GetReloadBytesInFlight()
	{
		return reloadBytesQueued + recentlyLoaded.Total();
	}

	// ---------------- Replacing textures ----------------

	/// Guards the engine's immediate context and texture pointers. Never waits: the owner may be waiting for this thread.
	class RendererLock
	{
	public:
		RendererLock() :
			section(reinterpret_cast<CRITICAL_SECTION*>(&globals::game::renderer->GetLock())), owned(TryEnterCriticalSection(section) != FALSE) {}
		~RendererLock()
		{
			if (owned)
				LeaveCriticalSection(section);
		}
		RendererLock(const RendererLock&) = delete;
		RendererLock& operator=(const RendererLock&) = delete;
		explicit operator bool() const { return owned; }

	private:
		CRITICAL_SECTION* section;
		bool owned;
	};

	void Replace(Entry& a_entry, RE::BSGraphics::Texture* a_texture, winrt::com_ptr<ID3D11Texture2D> a_resource, winrt::com_ptr<ID3D11ShaderResourceView> a_view, const TextureSize& a_size)
	{
		// The engine skips binding a view whose address it already has, and a new view can reuse a freed one's address.
		auto& shadowState = globals::game::shadowState->GetRuntimeData();
		for (uint32_t slot = 0; slot < std::size(shadowState.PSTexture); ++slot) {
			if (shadowState.PSTexture[slot] == a_texture->resourceView) {
				shadowState.PSTexture[slot] = nullptr;
				shadowState.PSResourceModifiedBits |= 1u << slot;
			}
		}

		const bool reduced = a_size.Edge() < a_entry.full.Edge();
		SetTag(a_resource.get(), { .reduced = reduced, .full = a_entry.full });
		Util::SetResourceName(a_resource.get(), "VRAMSaver::Streamed");
		Util::SetResourceName(a_view.get(), "VRAMSaver::Streamed SRV");

		// Render jobs may still hold the old pointers, and freeing many large textures at once stalls the driver.
		PendingRelease old;
		old.time = now;
		old.bytes = GetBytes(a_entry.format, a_entry.current);
		old.resource.attach(REX::W32::AsReal(a_texture->texture));
		old.view.attach(REX::W32::AsReal(a_texture->resourceView));
		pendingReleases.push_back(std::move(old));

		a_entry.resource = a_resource.get();
		a_entry.current = a_size;
		a_entry.reduced = reduced;
		everReduced |= reduced;
		a_texture->texture = REX::W32::AsW32(static_cast<ID3D11Resource*>(a_resource.detach()));
		a_texture->resourceView = REX::W32::AsW32(a_view.detach());
	}

	void ReleaseReplaced()
	{
		uint64_t released = 0;
		while (!pendingReleases.empty() && now - pendingReleases.front().time >= kReleaseDelay) {
			if (released && released + pendingReleases.front().bytes > kReleasePerFrame)
				break;
			released += pendingReleases.front().bytes;
			pendingReleases.pop_front();
		}
	}

	std::optional<D3D11_SHADER_RESOURCE_VIEW_DESC> GetWholeViewDesc(const RE::BSGraphics::Texture* a_texture)
	{
		if (!a_texture->resourceView)
			return std::nullopt;
		D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
		REX::W32::AsReal(a_texture->resourceView)->GetDesc(&desc);
		if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
			return std::nullopt;
		desc.Texture2D = { 0, UINT_MAX };
		return desc;
	}

	uint32_t GetNeededEdge(const Entry& a_entry, float a_pixels)
	{
		const float texels = std::max(a_pixels * kTexelsPerPixel, static_cast<float>(options.minEdge));
		const uint32_t full = a_entry.full.Edge();
		return texels >= static_cast<float>(full) ? full : std::min(std::bit_ceil(static_cast<uint32_t>(std::ceil(texels))), full);
	}

	bool IsTooSmall(const Entry& a_entry)
	{
		return GetNeededEdge(a_entry, a_entry.need / (IsShort() ? kGrowMarginShort : kGrowMargin)) > a_entry.current.Edge();
	}

	void QueueCheck(Entry& a_entry, RE::BSGraphics::Texture* a_texture)
	{
		a_entry.check = FileCheck::Pending;
		a_entry.busy = true;
		Queue({ .texture = a_texture, .expected = a_entry.resource, .path = a_entry.path, .format = a_entry.format });
	}

	void QueueReload(Entry& a_entry, RE::BSGraphics::Texture* a_texture, uint32_t a_edge, float a_priority)
	{
		if (now < a_entry.retryAfter)
			return;
		const auto viewDesc = GetWholeViewDesc(a_texture);
		if (!viewDesc) {
			a_entry.eligible = false;
			return;
		}
		const uint32_t drop = GetDroppableMips(a_entry.format, a_entry.full, a_edge);
		const uint64_t before = GetBytes(a_entry.format, a_entry.current);
		const uint64_t after = GetBytes(a_entry.format, a_entry.full.Drop(drop));
		if (after <= before)
			return;

		const uint64_t extra = after - before;
		const uint64_t inFlight = GetReloadBytesInFlight();
		const bool noRoom = options.enabled && options.onlyWhenShort && Free() < options.reserve + inFlight + extra;
		if (noRoom && inFlight >= (a_priority >= kUrgentPriority ? kUrgentInFlight : kOtherInFlight))
			return;

		reloadBytesQueued += extra;
		a_entry.busy = true;
		Queue({ .texture = a_texture,
			.expected = a_entry.resource,
			.path = a_entry.path,
			.reload = true,
			.full = a_entry.full,
			.format = a_entry.format,
			.dropMips = drop,
			.viewDesc = *viewDesc,
			.extraBytes = extra,
			.priority = a_priority });
	}

	/// Asks for a larger version when the texture is too small for what uses it, with one size to spare while memory allows.
	void GrowIfNeeded(Entry& a_entry, RE::BSGraphics::Texture* a_texture)
	{
		if (!a_entry.IsReduced() || a_entry.busy || a_entry.check != FileCheck::Matches || !IsTooSmall(a_entry))
			return;
		const uint32_t edge = GetNeededEdge(a_entry, a_entry.need);
		QueueReload(a_entry, a_texture, IsShort() ? edge : std::min(edge * 2, a_entry.full.Edge()), a_entry.Priority());
	}

	/// Returns the bytes freed, zero when nothing was done.
	uint64_t Shrink(const ShrinkJob& a_job)
	{
		const auto it = entries.find(a_job.texture);
		if (it == entries.end())
			return 0;
		auto& entry = it->second;
		entry.busy = false;
		if (!entry.eligible || a_job.source->rendererTexture != a_job.texture || REX::W32::AsReal(a_job.texture->texture) != entry.resource)
			return 0;
		// It may have come closer while waiting its turn.
		if (entry.pass == passId && GetNeededEdge(entry, entry.need) >= entry.current.Edge())
			return 0;

		const auto viewDesc = GetWholeViewDesc(a_job.texture);
		const uint32_t drop = GetDroppableMips(entry.format, entry.current, a_job.edge);
		if (!viewDesc || !drop)
			return 0;

		const auto size = entry.current.Drop(drop);
		const CD3D11_TEXTURE2D_DESC desc(entry.format, size.width, size.height, 1, size.mips);
		auto* device = globals::d3d::device;
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		if (FAILED(device->CreateTexture2D(&desc, nullptr, texture.put())) || FAILED(device->CreateShaderResourceView(texture.get(), &*viewDesc, view.put()))) {
			entry.eligible = false;
			return 0;
		}
		for (uint32_t mip = 0; mip < size.mips; ++mip)
			globals::d3d::context->CopySubresourceRegion(texture.get(), mip, 0, 0, 0, entry.resource, mip + drop, nullptr);

		const uint64_t freed = GetBytes(entry.format, entry.current, drop);
		Replace(entry, a_job.texture, std::move(texture), std::move(view), size);
		return freed;
	}

	void RunShrinkJobs()
	{
		if (shrinkJobs.empty())
			return;
		if (!options.enabled || !IsShort()) {
			for (const auto& job : shrinkJobs) {
				if (const auto it = entries.find(job.texture); it != entries.end())
					it->second.busy = false;
			}
			shrinkJobs.clear();
			return;
		}
		const RendererLock lock;
		if (!lock)
			return;
		uint64_t freed = 0;
		while (!shrinkJobs.empty() && freed < kReleasePerFrame && pendingReleases.size() < kMaxPendingReleases) {
			const auto job = std::move(shrinkJobs.front());
			shrinkJobs.pop_front();
			freed += Shrink(job);
		}
		if (freed)
			recentlyFreed.Add(now, freed);
	}

	void GiveUp(Entry& a_entry, const std::string& a_reason)
	{
		a_entry.eligible = false;
		logger::debug("[VRAM Saver] {} is left alone: {}", a_entry.path, a_reason);
	}

	/// Takes over what the file says. False when the texture in the game is not some lower part of the file's mips.
	bool ApplyFileSize(Entry& a_entry, const TextureSize& a_file)
	{
		const uint32_t missing = a_file.mips > a_entry.current.mips ? a_file.mips - a_entry.current.mips : 0;
		// Smaller than its file but not by this code: another mod's doing.
		if (a_file.mips < a_entry.current.mips || a_file.Drop(missing) != a_entry.current || (missing && !a_entry.reduced))
			return false;
		a_entry.full = a_file;
		a_entry.check = FileCheck::Matches;
		return true;
	}

	void ApplyResult(Result& a_result)
	{
		const auto& job = a_result.job;
		if (job.reload) {
			reloadBytesQueued -= std::min(reloadBytesQueued, job.extraBytes);
			if (a_result.texture)
				recentlyLoaded.Add(now, job.extraBytes);
		}

		const auto it = entries.find(job.texture);
		if (it == entries.end())
			return;
		auto& entry = it->second;
		entry.busy = false;
		// The hold keeps job.texture valid, so it comes before anything that reads it.
		if (!entry.hold || entry.hold->rendererTexture != job.texture || entry.resource != job.expected || REX::W32::AsReal(job.texture->texture) != job.expected)
			return;
		if (a_result.expired)
			return;

		if (!job.reload) {
			if (!a_result.error.empty()) {
				GiveUp(entry, a_result.error);
			} else if (ApplyFileSize(entry, a_result.fileSize)) {
				knownFiles.insert_or_assign(entry.path, std::pair(entry.format, a_result.fileSize));
			} else {
				GiveUp(entry, "it differs from its file");
			}
			return;
		}

		if (!a_result.error.empty()) {
			++status.failed;
			entry.retryAfter = now + 10s * ++entry.failures;
			if (entry.failures >= kMaxFailures) {
				entry.eligible = false;
				logger::warn("[VRAM Saver] {} could not be reloaded: {}", entry.path, a_result.error);
			}
			return;
		}
		Replace(entry, job.texture, std::move(a_result.texture), std::move(a_result.view), job.full.Drop(job.dropMips));
		entry.failures = 0;
		entry.lastReload = now;
		++status.reloaded;
	}

	void ApplyResults()
	{
		const RendererLock lock;
		if (!lock)
			return;
		std::vector<Result> ready;
		{
			const std::lock_guard queueLock(queueMutex);
			ready.swap(results);
		}
		const uint32_t currentGeneration = generation.load(std::memory_order_relaxed);
		uint64_t swapped = 0;
		auto it = ready.begin();
		for (; it != ready.end() && swapped < kSwapPerFrame; ++it) {
			// From before the last scene release: the pointers in it mean nothing now.
			if (it->job.generation != currentGeneration)
				continue;
			if (it->texture)
				swapped += GetBytes(it->job.format, it->job.full.Drop(it->job.dropMips));
			ApplyResult(*it);
		}
		if (it != ready.end()) {
			const std::lock_guard queueLock(queueMutex);
			results.insert(results.begin(), std::make_move_iterator(it), std::make_move_iterator(ready.end()));
		}
	}

	// ---------------- Walking the scene ----------------

	void StartTracking(Entry& a_entry, RE::NiSourceTexture* a_source)
	{
		const auto* texture = a_source->rendererTexture;
		const bool busy = a_entry.busy;
		a_entry = {};
		a_entry.busy = busy;
		a_entry.resource = REX::W32::AsReal(texture->texture);
		a_entry.name = a_source->name.c_str();

		const auto tag = GetTag(a_entry.resource);
		D3D11_RESOURCE_DIMENSION dimension;
		a_entry.resource->GetType(&dimension);
		if (!tag || dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
			return;

		D3D11_TEXTURE2D_DESC desc;
		static_cast<ID3D11Texture2D*>(a_entry.resource)->GetDesc(&desc);
		a_entry.path = NormalizePath(a_entry.name);
		a_entry.format = desc.Format;
		a_entry.full = a_entry.current = { desc.Width, desc.Height, desc.MipLevels };
		a_entry.reduced = tag->reduced != 0;
		a_entry.eligible = desc.ArraySize == 1 && desc.SampleDesc.Count == 1 && desc.MipLevels > 1 && !desc.MiscFlags && !desc.CPUAccessFlags &&
		                   desc.BindFlags == D3D11_BIND_SHADER_RESOURCE && GetMipLayout(desc.Format, a_entry.full, 0).bytes &&
		                   a_entry.path.starts_with("textures\\") && a_entry.path.ends_with(".dds") &&
		                   std::ranges::none_of(kExcluded, [&](std::string_view a_part) { return a_entry.path.contains(a_part); });
		if (!a_entry.eligible)
			return;

		if (a_entry.reduced && tag->full.mips)
			ApplyFileSize(a_entry, tag->full);
		else if (const auto known = knownFiles.find(a_entry.path); known != knownFiles.end() && known->second.first == a_entry.format)
			ApplyFileSize(a_entry, known->second.second);
	}

	void See(RE::NiSourceTexture* a_source, float a_pixels)
	{
		auto* texture = a_source ? a_source->rendererTexture : nullptr;
		if (!texture || !texture->texture)
			return;
		auto [it, added] = entries.try_emplace(texture);
		auto& entry = it->second;
		if (added || entry.resource != REX::W32::AsReal(texture->texture) || entry.name != a_source->name.c_str())
			StartTracking(entry, a_source);

		entry.lastSeen = now;
		if (entry.pass != passId) {
			entry.pass = passId;
			entry.need = 0.0f;
		}
		entry.need = std::max(entry.need, a_pixels);
		if (!entry.eligible)
			return;
		if (!entry.hold)
			entry.hold.reset(a_source);
		// Loaded smaller than its file: the file's size is needed before it can grow.
		if (entry.reduced && entry.check == FileCheck::Unknown && !entry.busy)
			QueueCheck(entry, texture);
		if (options.enabled)
			GrowIfNeeded(entry, texture);
	}

	float GetPixels(const RE::NiBound& a_bound)
	{
		const float distance = a_bound.center.GetDistance(cameraPosition) - a_bound.radius;
		// No radius yet: just loaded, so its size is unknown.
		return distance <= 1.0f || a_bound.radius <= 0.0f ? kAlwaysFull : 2.0f * a_bound.radius / distance * pixelsPerUnit;
	}

	void VisitGeometry(RE::BSGeometry* a_geometry, float a_pixels)
	{
		const auto& data = a_geometry->GetGeometryRuntimeData();
		auto* property = data.shaderProperty.get();
		if (!property || !property->material)
			return;
		// An animated mesh's bound lags behind it, so characters and what they wear stay whole.
		const float pixels = a_pixels > 0.0f ? a_pixels : data.skinInstance ? kAlwaysFull :
		                                                                      GetPixels(a_geometry->worldBound);

		if (netimmerse_cast<RE::BSLightingShaderProperty*>(property)) {
			std::array<RE::NiSourceTexture*, kMaxMaterialTextures> textures{};
			const uint32_t count = static_cast<RE::BSLightingShaderMaterialBase*>(property->material)->GetTextures(textures.data());
			for (uint32_t i = 0; i < std::min(count, kMaxMaterialTextures); ++i)
				See(textures[i], pixels);
		} else if (netimmerse_cast<RE::BSEffectShaderProperty*>(property)) {
			const auto* material = static_cast<RE::BSEffectShaderMaterial*>(property->material);
			See(material->sourceTexture.get(), pixels);
			See(material->greyscaleTexture.get(), pixels);
		}
	}

	void Visit(RE::NiAVObject* a_object, std::vector<RE::NiPointer<RE::NiAVObject>>& a_stack, float a_pixels = 0.0f)
	{
		if (auto* node = a_object->AsNode()) {
			for (const auto& child : node->GetChildren()) {
				if (child)
					a_stack.push_back(child);
			}
		} else if (auto* geometry = a_object->AsGeometry()) {
			VisitGeometry(geometry, a_pixels);
		}
	}

	/// Items shown in menus are close to the eye wherever their textures are used in the world.
	void VisitPreviews(RE::UI* a_ui)
	{
		static constexpr std::array kMenus{ RE::InventoryMenu::MENU_NAME, RE::ContainerMenu::MENU_NAME, RE::BarterMenu::MENU_NAME,
			RE::GiftMenu::MENU_NAME, RE::CraftingMenu::MENU_NAME, RE::MagicMenu::MENU_NAME };
		if (!everReduced || now - lastPreview < kPreviewInterval)
			return;
		lastPreview = now;
		auto* manager = RE::Inventory3DManager::GetSingleton();
		if (!manager || std::ranges::none_of(kMenus, [&](const auto& a_name) { return a_ui->IsMenuOpen(a_name); }))
			return;

		std::vector<RE::NiPointer<RE::NiAVObject>> stack;
		for (const auto& model : manager->GetRuntimeData().loadedModels) {
			if (model.spModel)
				stack.push_back(model.spModel);
		}
		for (uint32_t visited = 0; !stack.empty() && visited < kMaxPreviewNodes; ++visited) {
			const auto object = std::move(stack.back());
			stack.pop_back();
			Visit(object.get(), stack, kAlwaysFull);
		}
	}

	void UpdateCamera()
	{
		if (const auto* camera = RE::PlayerCamera::GetSingleton(); camera && camera->cameraRoot)
			cameraPosition = camera->cameraRoot->world.translate;

		float halfHeight = 0.6f;
		if (auto* camera = RE::Main::WorldRootCamera()) {
			if (const float top = camera->GetRuntimeData2().viewFrustum.fTop; top > 0.01f && top < 5.0f)
				halfHeight = top;
		}
		pixelsPerUnit = static_cast<float>(globals::game::graphicsState->screenHeight) / (2.0f * halfHeight);
	}

	/// Grows textures back to full size, most needed first, up to halfway into the gap above the reserve.
	void Refill(std::vector<std::pair<RE::BSGraphics::Texture*, Entry*>>& a_candidates)
	{
		const uint64_t keep = options.reserve + kRefillGap / 2 + GetReloadBytesInFlight();
		uint64_t room = Free() > keep ? std::min(Free() - keep, kRefillPerPass) : 0;
		std::ranges::sort(a_candidates, std::greater{}, [](const auto& a_candidate) { return a_candidate.second->Priority(); });
		for (const auto& [texture, entry] : a_candidates) {
			const uint64_t bytes = GetBytes(entry->format, entry->full) - GetBytes(entry->format, entry->current);
			if (bytes > room)
				break;
			room -= bytes;
			QueueReload(*entry, texture, entry->full.Edge(), std::min(entry->Priority(), kUrgentPriority - 0.1f));
		}
	}

	/// Every texture's need is known now: decide what changes size.
	void FinishPass()
	{
		const bool isShort = IsShort();
		const bool veryShort = options.onlyWhenShort && isShort && Free(recentlyFreed.Total()) <= options.reserve / 2;
		if (options.onlyWhenShort && isShort)
			lastShortage = now;
		const bool refill = options.onlyWhenShort && !isShort && now - lastShortage >= kRefillCalm && now - lastSceneRelease >= kRefillCalm &&
		                    Free() >= options.reserve + kRefillGap;

		std::vector<ShrinkJob> shrink;
		std::vector<std::pair<RE::BSGraphics::Texture*, Entry*>> refillCandidates;
		status.reduced = 0;
		status.savedBytes = 0;

		for (auto& [texture, entry] : entries) {
			if (entry.eligible && entry.IsReduced()) {
				++status.reduced;
				status.savedBytes += GetBytes(entry.format, entry.full) - GetBytes(entry.format, entry.current);
			}
			if (entry.pass != passId || !entry.eligible || entry.busy || !entry.hold)
				continue;

			if (entry.check == FileCheck::Matches)
				SetLoadEdge(entry, GetNeededEdge(entry, entry.need));

			if (entry.IsReduced() && entry.check == FileCheck::Matches) {
				if (!options.enabled)
					QueueReload(entry, texture, entry.full.Edge(), 1.0f);
				else if (IsTooSmall(entry))
					GrowIfNeeded(entry, texture);
				else if (refill)
					refillCandidates.emplace_back(texture, &entry);
			}
			if (!options.enabled || !isShort || entry.busy)
				continue;

			const uint32_t edge = GetNeededEdge(entry, entry.need);
			if (edge * 2 > entry.current.Edge() || now - entry.lastReload < kShrinkCooldown) {
				entry.lowPasses = 0;
			} else if (entry.check == FileCheck::Unknown) {
				QueueCheck(entry, texture);
			} else if (entry.check == FileCheck::Matches && ++entry.lowPasses >= (veryShort ? 1 : kLowPasses)) {
				entry.lowPasses = 0;
				const uint32_t drop = GetDroppableMips(entry.format, entry.current, edge);
				if (!drop)
					continue;
				entry.busy = true;
				shrink.push_back({ texture, entry.hold, edge, entry.Priority(), GetBytes(entry.format, entry.current, drop) });
			}
		}

		if (!refillCandidates.empty())
			Refill(refillCandidates);

		// Least needed first; among equals, the one that frees most.
		std::ranges::sort(shrink, [](const ShrinkJob& a_left, const ShrinkJob& a_right) {
			return std::abs(a_left.priority - a_right.priority) > 0.01f ? a_left.priority < a_right.priority : a_left.saving > a_right.saving;
		});
		std::ranges::move(shrink, std::back_inserter(shrinkJobs));

		// References outlive the pass only for work in progress.
		std::erase_if(entries, [](auto& a_item) {
			auto& entry = a_item.second;
			if (entry.busy)
				return false;
			entry.hold.reset();
			return now - entry.lastSeen > kForgetAfter;
		});
	}

	void Walk()
	{
		if (!walking) {
			// Textures shrunk earlier can turn up again after a cell load, so passes go on at a slow pace once any were.
			if (!everReduced && !(options.enabled && IsShort()))
				return;
			const bool idle = !status.reduced && !(options.enabled && IsShort());
			// Resting as long as the last pass took keeps the cost down in large scenes.
			if (now - passStart < (idle ? Clock::duration(kIdlePassInterval) : Clock::duration(kPassInterval)) || now - passEnd < passEnd - passStart)
				return;
			auto* root = RE::Main::WorldRootNode();
			if (!root)
				return;
			walking = true;
			passStart = now;
			++passId;
			walkStack.emplace_back(root);
		}

		UpdateCamera();
		const auto start = Clock::now();
		for (uint32_t visited = 1; !walkStack.empty(); ++visited) {
			const auto object = std::move(walkStack.back());
			walkStack.pop_back();
			Visit(object.get(), walkStack);
			if (!(visited % 32) && Clock::now() - start >= kPassSlice)
				return;
		}
		walking = false;
		passEnd = now;
		FinishPass();
	}
}

void TextureStream::InstallLoaderHook()
{
	if (REL::Module::IsVR())
		return;
	fasterTextures = GetModuleHandleW(L"FasterTextures.dll") != nullptr;
	if (GetModuleHandleW(L"SPS.dll")) {
		blocker = Blocker::PerformanceSolution;
		return;
	}
	if (GetModuleHandleW(L"TextureDownscaler.dll")) {
		blocker = Blocker::TextureDownscaler;
		return;
	}

	// The loader compares the file's first bytes with "DDS ". Anything else at this address is not the loader.
	constexpr std::array<uint8_t, 4> kMagic{ 'D', 'D', 'S', ' ' };
	constexpr size_t kSearchLength = 0x400;
	const REL::RelocationID loader(75721, 77533);
	const std::span code(reinterpret_cast<const uint8_t*>(loader.address()), kSearchLength);
	if (std::ranges::search(code, kMagic).empty()) {
		logger::error("[VRAM Saver] The game's DDS loader was not found; textures are not streamed");
		return;
	}
	stl::detour_thunk<LoadDDS>(loader);
	if (LoadDDS::func.address())
		blocker = Blocker::None;
}

void TextureStream::InstallTextureHook()
{
	// Faster Textures loads a small version first and swaps the rest in itself; a limit of ours would come between.
	if (blocker == Blocker::None && !fasterTextures)
		stl::write_vfunc<0x1A, CreateTexture>(RE::VTABLE_BSShaderResourceManager[0]);
}

void TextureStream::Update(const Options& a_options, uint64_t a_usage, uint64_t a_budget)
{
	if (blocker != Blocker::None)
		return;

	now = Clock::now();
	options = a_options;
	videoUsage = a_usage;
	videoBudget = a_budget;
	recentlyFreed.Settle(now);
	recentlyLoaded.Settle(now);
	loadReduced.store(!fasterTextures && options.enabled && (IsShort() || (lastShortage != Clock::time_point{} && now - lastShortage < kShortageMemory)), std::memory_order_relaxed);

	ReleaseReplaced();

	auto* ui = globals::game::ui;
	// The race menu rebuilds the player's head and skin.
	if (!ui || globals::state->IsMainOrLoadingMenuOpen(ui) || ui->IsMenuOpen(RE::RaceSexMenu::MENU_NAME)) {
		ReleaseScene();
		return;
	}

	ApplyResults();
	RunShrinkJobs();
	VisitPreviews(ui);
	Walk();
}

void TextureStream::ReleaseScene()
{
	if (entries.empty() && walkStack.empty())
		return;
	{
		const std::lock_guard lock(queueMutex);
		jobs.clear();
		results.clear();
	}
	generation.fetch_add(1, std::memory_order_relaxed);
	walkStack.clear();
	walking = false;
	shrinkJobs.clear();
	entries.clear();
	recentlyLoaded.Clear();
	reloadBytesQueued = 0;
	status.reduced = 0;
	status.savedBytes = 0;
	lastSceneRelease = Clock::now();
}

TextureStream::Blocker TextureStream::GetBlocker()
{
	return blocker;
}

bool TextureStream::SharesWithFasterTextures()
{
	return fasterTextures;
}

const TextureStream::Status& TextureStream::GetStatus()
{
	return status;
}
