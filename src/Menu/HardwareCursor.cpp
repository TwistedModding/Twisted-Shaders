#include "HardwareCursor.h"

#include "CursorLoader.h"
#include "Globals.h"
#include "HardwareCursor/CoverageProbe.h"
#include "HardwareCursor/ImGuiCursorDetector.h"
#include "Menu.h"
#include "Utils/D3D.h"

#include <DirectXTex.h>
#include <d3d11_1.h>
#include <stb_image.h>

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#define STB_IMAGE_RESIZE_STATIC
#pragma warning(push, 0)
#include <stb_image_resize2.h>
#pragma warning(pop)

namespace HardwareCursor
{
	namespace
	{
		constexpr int kFirstCaptureStillFrames = 10;  // the movie follows the pointer a frame late, so capture it at rest
		constexpr int kMaxCaptureStillFrames = 600;
		constexpr int kIdleFrames = 2;              // presents without the cursor menu before its pointer is hidden
		constexpr LONG kCaptureScreenFraction = 8;  // half size of the captured square, as a fraction of the screen height
		constexpr float kMinCoverage = 2.0f / 255.0f;
		constexpr int kRestFrames = 3;  // the pointer must rest this long before a mod's counts as being elsewhere
		constexpr float kSamePlaceDistance = 16.0f;

		struct GameCursor
		{
			HCURSOR image = nullptr;
			RE::BSGraphics::ScreenSize imageScreen{};
			ImVec2 position{};      // last position taken from or sent to Windows, in the game's units
			bool tracking = false;  // Windows' pointer and the game's are kept at the same place
			int stillFrames = 0;
			int captureAfter = kFirstCaptureStillFrames;
			int idleFrames = 0;
		} game;

		/** @brief The pointer another mod's ImGui draws. */
		struct ModCursor
		{
			bool seen = false;       // drawn in this frame
			bool active = false;     // drawn in the last frame
			bool samePlace = false;  // it follows Windows' pointer, so that one can stand in for it
		} mod;

		CoverageProbe coverageProbe;
		ImGuiCursorDetector detector;
		std::atomic<bool> loadingScreen = false;
		POINT lastPointer{};
		int restFrames = 0;
		std::array<ImVec2, 4> pointerTrail{};  // where the pointer was in the last frames, newest first

		std::array<std::optional<HCURSOR>, ImGuiMouseCursor_COUNT> menuImages;
		float menuImageScale = 0.0f;
		bool menuShowsCursor = false;

		std::atomic<HCURSOR> requested = nullptr;

		// Window thread only
		HCURSOR windowCursor = nullptr;
		int raisedCount = 0;

		bool confined = false;
		RECT previousClip{};

		bool Enabled()
		{
			return globals::menu->GetSettings().HardwareCursor && ImGui::GetCurrentContext();
		}

		HWND Window()
		{
			return static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
		}

		UINT ApplyMessage()
		{
			static const UINT message = RegisterWindowMessageA("TwistedShaders.HardwareCursor");
			return message;
		}

		bool IsPointerVisible()
		{
			CURSORINFO info{ .cbSize = sizeof(CURSORINFO) };
			return GetCursorInfo(&info) && info.flags == CURSOR_SHOWING && info.hCursor;
		}

		/** @brief Raises the thread's show count until the pointer is visible. The game and DirectInput each lower it. */
		void RaiseShowCount()
		{
			int count = ShowCursor(TRUE);
			++raisedCount;
			if (count > 0) {
				ShowCursor(FALSE);
				--raisedCount;
			}
			for (; count < 0; ++raisedCount)
				count = ShowCursor(TRUE);
		}

		void RestoreShowCount()
		{
			for (; raisedCount > 0; --raisedCount)
				ShowCursor(FALSE);
		}

		// SetCursor and ShowCursor act on the calling thread's windows. A notify message runs on the window's
		// thread: at once when this is that thread, otherwise without waiting for it.
		void Request(HCURSOR cursor)
		{
			requested = cursor;
			SendNotifyMessageA(Window(), ApplyMessage(), reinterpret_cast<WPARAM>(cursor), 0);
		}

		bool Show(HCURSOR cursor)
		{
			if (requested != cursor || !IsPointerVisible())
				Request(cursor);
			return IsPointerVisible();
		}

		void Hide()
		{
			if (requested)
				Request(nullptr);
		}

		HCURSOR CreateCursorImage(const uint8_t* rgba, int width, int height, ImVec2 hotspot, ImVec2 scale)
		{
			const int outWidth = std::max(1, static_cast<int>(std::lround(width * scale.x)));
			const int outHeight = std::max(1, static_cast<int>(std::lround(height * scale.y)));

			BITMAPINFO info{};
			info.bmiHeader = { .biSize = sizeof(BITMAPINFOHEADER), .biWidth = outWidth, .biHeight = -outHeight, .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB };
			void* bits = nullptr;
			HBITMAP color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
			if (!color)
				return nullptr;

			HCURSOR cursor = nullptr;
			auto* pixels = static_cast<uint8_t*>(bits);
			if (stbir_resize_uint8_srgb(rgba, width, height, 0, pixels, outWidth, outHeight, 0, STBIR_RGBA)) {
				for (size_t i = 0, count = static_cast<size_t>(outWidth) * outHeight; i < count; ++i)
					std::swap(pixels[i * 4], pixels[i * 4 + 2]);

				// Unused with an alpha channel, but required. Rows are word aligned.
				const std::vector<uint8_t> maskBits(static_cast<size_t>((outWidth + 15) / 16 * 2) * outHeight);
				HBITMAP mask = CreateBitmap(outWidth, outHeight, 1, 1, maskBits.data());
				ICONINFO icon{
					.fIcon = FALSE,
					.xHotspot = static_cast<DWORD>(std::clamp(static_cast<int>(hotspot.x * scale.x), 0, outWidth - 1)),
					.yHotspot = static_cast<DWORD>(std::clamp(static_cast<int>(hotspot.y * scale.y), 0, outHeight - 1)),
					.hbmMask = mask,
					.hbmColor = color
				};
				cursor = CreateIconIndirect(&icon);
				DeleteObject(mask);
			}
			DeleteObject(color);
			return cursor;
		}

		HCURSOR SystemCursor(ImGuiMouseCursor type)
		{
			auto name = IDC_ARROW;
			switch (type) {
			case ImGuiMouseCursor_TextInput:
				name = IDC_IBEAM;
				break;
			case ImGuiMouseCursor_ResizeAll:
				name = IDC_SIZEALL;
				break;
			case ImGuiMouseCursor_ResizeNS:
				name = IDC_SIZENS;
				break;
			case ImGuiMouseCursor_ResizeEW:
				name = IDC_SIZEWE;
				break;
			case ImGuiMouseCursor_ResizeNESW:
				name = IDC_SIZENESW;
				break;
			case ImGuiMouseCursor_ResizeNWSE:
				name = IDC_SIZENWSE;
				break;
			case ImGuiMouseCursor_Hand:
				name = IDC_HAND;
				break;
			case ImGuiMouseCursor_Wait:
				name = IDC_WAIT;
				break;
			case ImGuiMouseCursor_Progress:
				name = IDC_APPSTARTING;
				break;
			case ImGuiMouseCursor_NotAllowed:
				name = IDC_NO;
				break;
			}
			return LoadCursor(nullptr, name);
		}

		HCURSOR LoadMenuImage(ImGuiMouseCursor type, float scale)
		{
			const auto source = Util::CursorLoader::GetImageSource(type);
			if (!source)
				return nullptr;
			int width = 0;
			int height = 0;
			unsigned char* rgba = stbi_load(source->path.string().c_str(), &width, &height, nullptr, 4);
			if (!rgba)
				return nullptr;
			HCURSOR cursor = CreateCursorImage(rgba, width, height, source->hotspot, { scale, scale });
			stbi_image_free(rgba);
			return cursor;
		}

		HCURSOR MenuImage(ImGuiMouseCursor type)
		{
			const float scale = Util::CursorLoader::GetScale(*globals::menu);
			if (scale != menuImageScale) {
				ReleaseMenuImages();
				menuImageScale = scale;
			}
			auto& image = menuImages[type];
			if (!image)
				image = LoadMenuImage(type, scale);
			return *image ? *image : SystemCursor(type);
		}

		/** @brief Window pixels per unit of the game's cursor position, which counts back buffer pixels. */
		std::optional<ImVec2> WindowScale()
		{
			const auto screen = RE::BSGraphics::Renderer::GetScreenSize();
			RECT client{};
			if (!screen.width || !screen.height || !GetClientRect(Window(), &client) || client.right <= 0 || client.bottom <= 0)
				return std::nullopt;
			return ImVec2{ static_cast<float>(client.right) / screen.width, static_cast<float>(client.bottom) / screen.height };
		}

		void MovePointer(const ImVec2& position)
		{
			const auto scale = WindowScale();
			if (!scale || GetForegroundWindow() != Window())
				return;
			POINT point{ std::lround(position.x * scale->x), std::lround(position.y * scale->y) };
			if (ClientToScreen(Window(), &point))
				SetCursorPos(point.x, point.y);
		}

		std::optional<ImVec2> ReadPointer()
		{
			const auto scale = WindowScale();
			POINT point{};
			if (!scale || !GetCursorPos(&point) || !ScreenToClient(Window(), &point))
				return std::nullopt;
			return ImVec2{ point.x / scale->x, point.y / scale->y };
		}

		/** @brief Keeps the pointer inside the game window, as the game does with the one it draws. */
		void ConfinePointer(bool confine)
		{
			RECT window{};
			RECT current{};
			if (!GetClientRect(Window(), &window) || !GetClipCursor(&current))
				return;
			MapWindowPoints(Window(), nullptr, reinterpret_cast<POINT*>(&window), 2);
			const bool isConfined = EqualRect(&current, &window);
			if (confine && !isConfined) {
				if (!confined)
					previousClip = current;
				confined = ClipCursor(&window);
			} else if (!confine && confined) {
				// Windows drops the confinement itself when the game loses focus
				if (isConfined)
					ClipCursor(&previousClip);
				confined = false;
			}
		}

		void ReleaseGameImage()
		{
			if (!game.image)
				return;
			if (requested == game.image)
				Hide();
			DestroyIcon(std::exchange(game.image, nullptr));
		}

		struct MappedTexture
		{
			explicit MappedTexture(ID3D11Texture2D* a_texture) :
				texture(a_texture) { valid = SUCCEEDED(globals::d3d::context->Map(texture, 0, D3D11_MAP_READ, 0, &data)); }
			~MappedTexture()
			{
				if (valid)
					globals::d3d::context->Unmap(texture, 0);
			}
			MappedTexture(const MappedTexture&) = delete;
			MappedTexture& operator=(const MappedTexture&) = delete;

			ID3D11Texture2D* texture;
			D3D11_MAPPED_SUBRESOURCE data{};
			bool valid = false;
		};

		bool ReadPixels(ID3D11Texture2D* texture, DXGI_FORMAT format, UINT size, DirectX::ScratchImage& out)
		{
			const MappedTexture mapped(texture);
			if (!mapped.valid)
				return false;
			const DirectX::Image source{ size, size, DirectX::MakeLinear(format), mapped.data.RowPitch, static_cast<size_t>(mapped.data.RowPitch) * size, static_cast<uint8_t*>(mapped.data.pData) };
			return SUCCEEDED(DirectX::Convert(source, DXGI_FORMAT_R32G32B32A32_FLOAT, DirectX::TEX_FILTER_FORCE_NON_WIC, DirectX::TEX_THRESHOLD_DEFAULT, out));
		}

		/**
		 * @brief Builds the cursor image from the movie drawn over black and over white.
		 *
		 * What the movie lets through of the background is the difference between the two, which gives its coverage
		 * whatever the render target's alpha holds. Over black, the colour is already multiplied by the coverage.
		 */
		HCURSOR BuildGameImage(const DirectX::Image& black, const DirectX::Image& white, LONG tip)
		{
			const LONG size = static_cast<LONG>(black.width);
			std::vector<uint8_t> rgba(static_cast<size_t>(size) * size * 4);
			RECT bounds{ size, size, -1, -1 };
			for (LONG y = 0; y < size; ++y) {
				const auto* onBlack = reinterpret_cast<const float*>(black.pixels + y * black.rowPitch);
				const auto* onWhite = reinterpret_cast<const float*>(white.pixels + y * white.rowPitch);
				for (LONG x = 0; x < size; ++x, onBlack += 4, onWhite += 4) {
					const float through = (onWhite[0] - onBlack[0] + onWhite[1] - onBlack[1] + onWhite[2] - onBlack[2]) / 3.0f;
					const float coverage = std::clamp(1.0f - through, 0.0f, 1.0f);
					if (coverage < kMinCoverage)
						continue;
					uint8_t* pixel = &rgba[(static_cast<size_t>(y) * size + x) * 4];
					for (int channel = 0; channel < 3; ++channel)
						pixel[channel] = static_cast<uint8_t>(std::lround(std::clamp(onBlack[channel] / coverage, 0.0f, 1.0f) * 255.0f));
					pixel[3] = static_cast<uint8_t>(std::lround(coverage * 255.0f));
					bounds = { std::min(bounds.left, x), std::min(bounds.top, y), std::max(bounds.right, x), std::max(bounds.bottom, y) };
				}
			}

			// Nothing drawn, or more than a cursor
			if (bounds.right < 0 || bounds.left == 0 || bounds.top == 0 || bounds.right == size - 1 || bounds.bottom == size - 1)
				return nullptr;

			bounds = { std::min(bounds.left, tip), std::min(bounds.top, tip), std::max(bounds.right, tip), std::max(bounds.bottom, tip) };
			const int width = bounds.right - bounds.left + 1;
			const int height = bounds.bottom - bounds.top + 1;
			std::vector<uint8_t> cropped(static_cast<size_t>(width) * height * 4);
			for (int y = 0; y < height; ++y)
				std::memcpy(&cropped[static_cast<size_t>(y) * width * 4], &rgba[(static_cast<size_t>(bounds.top + y) * size + bounds.left) * 4], static_cast<size_t>(width) * 4);

			const auto scale = WindowScale();
			if (!scale)
				return nullptr;
			const ImVec2 hotspot{ static_cast<float>(tip - bounds.left), static_cast<float>(tip - bounds.top) };
			coverageProbe.SetShape(cropped, width, height, static_cast<int>(hotspot.x), static_cast<int>(hotspot.y));
			logger::info("[Hardware Cursor] Captured the game's cursor: {}x{}, hotspot {},{}", width, height, hotspot.x, hotspot.y);
			return CreateCursorImage(cropped.data(), width, height, hotspot, *scale);
		}

		/**
		 * @brief Draws the cursor movie over black and over white, reads both back and restores the target.
		 * @param draw Draws the movie; the target it last drew to must still be bound.
		 */
		HCURSOR CaptureGameImage(const std::function<void()>& draw)
		{
			auto* context = globals::d3d::context;
			winrt::com_ptr<ID3D11DeviceContext1> context1;
			winrt::com_ptr<ID3D11RenderTargetView> target;
			context->OMGetRenderTargets(1, target.put(), nullptr);
			if (!target || FAILED(context->QueryInterface(__uuidof(ID3D11DeviceContext1), context1.put_void())))
				return nullptr;

			winrt::com_ptr<ID3D11Resource> resource;
			target->GetResource(resource.put());
			const auto texture = resource.try_as<ID3D11Texture2D>();
			const auto screen = RE::BSGraphics::Renderer::GetScreenSize();
			if (!texture)
				return nullptr;
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
			target->GetDesc(&viewDesc);
			if (desc.Width != screen.width || desc.Height != screen.height || desc.SampleDesc.Count != 1)
				return nullptr;

			const LONG half = static_cast<LONG>(desc.Height) / kCaptureScreenFraction;
			const LONG left = static_cast<LONG>(game.position.x) - half;
			const LONG top = static_cast<LONG>(game.position.y) - half;
			const D3D11_RECT area{ left, top, left + half * 2, top + half * 2 };
			if (left < 0 || top < 0 || area.right > static_cast<LONG>(desc.Width) || area.bottom > static_cast<LONG>(desc.Height))
				return nullptr;

			desc.Width = desc.Height = static_cast<UINT>(half * 2);
			desc.MipLevels = desc.ArraySize = 1;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			desc.MiscFlags = 0;
			winrt::com_ptr<ID3D11Texture2D> original, onBlack, onWhite;
			for (auto [copy, name] : { std::pair{ &original, "Original" }, std::pair{ &onBlack, "OnBlack" }, std::pair{ &onWhite, "OnWhite" } }) {
				if (FAILED(globals::d3d::device->CreateTexture2D(&desc, nullptr, copy->put())))
					return nullptr;
				Util::SetResourceName(copy->get(), "HardwareCursor::%s", name);
			}

			const D3D11_BOX box{ static_cast<UINT>(area.left), static_cast<UINT>(area.top), 0, static_cast<UINT>(area.right), static_cast<UINT>(area.bottom), 1 };
			const auto drawOver = [&](float level, ID3D11Texture2D* copy) {
				const float color[4] = { level, level, level, level };
				context1->ClearView(target.get(), color, &area, 1);
				draw();
				context->CopySubresourceRegion(copy, 0, 0, 0, 0, texture.get(), 0, &box);
			};
			context->CopySubresourceRegion(original.get(), 0, 0, 0, 0, texture.get(), 0, &box);
			drawOver(0.0f, onBlack.get());
			drawOver(1.0f, onWhite.get());
			context->CopySubresourceRegion(texture.get(), 0, box.left, box.top, 0, original.get(), 0, nullptr);

			DirectX::ScratchImage black, white;
			if (!ReadPixels(onBlack.get(), viewDesc.Format, desc.Width, black) || !ReadPixels(onWhite.get(), viewDesc.Format, desc.Width, white))
				return nullptr;
			return BuildGameImage(*black.GetImage(0, 0, 0), *white.GetImage(0, 0, 0), half);
		}

		/** @brief Notes the pixels under Windows' pointer, now that everything below it is drawn. */
		void BeginCoverage()
		{
			const auto pointer = ReadPointer();
			auto* target = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kFRAMEBUFFER].RTV;
			if (!pointer || !target)
				return;
			winrt::com_ptr<ID3D11Resource> resource;
			REX::W32::AsReal(target)->GetResource(resource.put());
			if (const auto texture = resource.try_as<ID3D11Texture2D>())
				coverageProbe.Begin(texture.get(), static_cast<int>(pointer->x), static_cast<int>(pointer->y));
		}

		/** @brief The game's own pointer for an arrow, so every menu shows the same one. */
		HCURSOR ModImage(ImGuiMouseCursor type)
		{
			return type == ImGuiMouseCursor_Arrow && game.image ? game.image : MenuImage(type);
		}

		/** @brief Whether a position lies on the pointer's recent path. A mod reads the mouse earlier in the frame or a frame behind. */
		bool OnPointerTrail(const ImVec2& position)
		{
			const auto pointer = ReadPointer();
			if (!pointer)
				return false;
			ImVec2 to = *pointer;
			for (const auto& from : pointerTrail) {
				const ImVec2 path{ to.x - from.x, to.y - from.y };
				const ImVec2 offset{ position.x - from.x, position.y - from.y };
				const float lengthSquared = path.x * path.x + path.y * path.y;
				const float along = lengthSquared > 0.0f ? std::clamp((offset.x * path.x + offset.y * path.y) / lengthSquared, 0.0f, 1.0f) : 0.0f;
				if (std::hypot(offset.x - path.x * along, offset.y - path.y * along) < kSamePlaceDistance)
					return true;
				to = from;
			}
			return false;
		}

		bool UsesGamepad()
		{
			auto* input = RE::BSInputDeviceManager::GetSingleton();
			return !input || input->IsGamepadEnabled();
		}

		bool UsesBackgroundMouse()
		{
			auto* input = RE::BSInputDeviceManager::GetSingleton();
			return input && input->IsMouseBackground();
		}

		/**
		 * @brief Hides the pointer when the game takes its own away.
		 *
		 * These events come on the window's thread. Once a load has begun that thread is busy, and a request from
		 * the thread that draws the loading screen would wait until the load is over.
		 */
		class MenuEvents : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (!event)
					return RE::BSEventNotifyControl::kContinue;
				const bool loading = event->menuName == RE::LoadingMenu::MENU_NAME;
				if (loading)
					loadingScreen = event->opening;
				if ((loading && event->opening) || (event->menuName == RE::CursorMenu::MENU_NAME && !event->opening && !mod.active && !menuShowsCursor))
					Hide();
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		struct CursorMenu_PostDisplay
		{
			static void thunk(RE::IMenu* self)
			{
				auto* cursor = RE::MenuCursor::GetSingleton();
				if (!Enabled()) {
					ReleaseGameImage();
					game = {};
					return func(self);
				}
				// With a gamepad the movie decides whether a pointer shows at all
				if (!cursor || UsesGamepad() || loadingScreen) {
					game.tracking = false;
					return func(self);
				}
				if (menuShowsCursor)
					return;

				game.idleFrames = 0;
				const auto& data = cursor->GetRuntimeData();
				const ImVec2 position{ data.cursorPosX, data.cursorPosY };
				if (!game.tracking || position.x != game.position.x || position.y != game.position.y) {
					// The game placed its pointer: a menu opened, or it kept the position within its safe zone
					if (!game.tracking)
						coverageProbe.Reset();
					game.position = position;
					game.tracking = true;
					game.stillFrames = 0;
					MovePointer(position);
				} else {
					++game.stillFrames;
				}

				const auto screen = RE::BSGraphics::Renderer::GetScreenSize();
				if (game.image && (screen.width != game.imageScreen.width || screen.height != game.imageScreen.height))
					ReleaseGameImage();
				if (mod.active) {
					if (!mod.samePlace)
						func(self);
					return;
				}
				if (game.image) {
					if (coverageProbe.IsCovered() || !Show(game.image))
						func(self);
					BeginCoverage();
					return;
				}

				func(self);
				if (game.stillFrames < game.captureAfter)
					return;
				game.image = CaptureGameImage([self] { func(self); });
				game.imageScreen = screen;
				game.stillFrames = 0;
				// Capturing waits for the GPU, so try less often each time it fails
				game.captureAfter = game.image ? kFirstCaptureStillFrames : std::min(game.captureAfter * 2, kMaxCaptureStillFrames);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct CursorMenu_ProcessMouseMove
		{
			static bool thunk(RE::MenuEventHandler* self, RE::MouseMoveEvent* event)
			{
				auto* cursor = RE::MenuCursor::GetSingleton();
				if (!game.tracking || !cursor || !event)
					return func(self, event);

				game.stillFrames = 0;
				auto& data = cursor->GetRuntimeData();
				const auto pointer = UsesBackgroundMouse() ? std::nullopt : ReadPointer();
				if (!pointer) {
					// With a background mouse the game reads Windows' pointer itself
					const bool result = func(self, event);
					game.position = { data.cursorPosX, data.cursorPosY };
					return result;
				}

				// The game adds the movement to its position and tells the movies, so give it the position with no movement left
				game.position = *pointer;
				data.cursorPosX = pointer->x;
				data.cursorPosY = pointer->y;
				const auto moveX = std::exchange(event->mouseInputX, 0);
				const auto moveY = std::exchange(event->mouseInputY, 0);
				const bool result = func(self, event);
				event->mouseInputX = moveX;
				event->mouseInputY = moveY;
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct ID3D11DeviceContext_DrawIndexed
		{
			static void WINAPI thunk(ID3D11DeviceContext* context, UINT indexCount, UINT startIndex, INT baseVertex)
			{
				if (indexCount != ImGuiCursorDetector::kIndexCount || context != globals::d3d::context || !ReplaceModCursor(context, baseVertex))
					func(context, indexCount, startIndex, baseVertex);
			}

			/** @brief Shows Windows' pointer in place of the one another mod's ImGui is about to draw. */
			static bool ReplaceModCursor(ID3D11DeviceContext* context, INT baseVertex)
			{
				if (!Enabled() || menuShowsCursor || loadingScreen || UsesGamepad())
					return false;
				const auto cursor = detector.Find(context, baseVertex);
				if (!cursor)
					return false;
				mod.seen = true;
				if (OnPointerTrail(cursor->position))
					mod.samePlace = true;
				else if (restFrames >= kRestFrames)
					mod.samePlace = false;
				return mod.samePlace && Show(ModImage(cursor->type));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallHooks()
	{
		logger::info("[Hardware Cursor] Hooking CursorMenu");
		stl::write_vfunc<0x6, CursorMenu_PostDisplay>(RE::VTABLE_CursorMenu[0]);
		// 1.7.99 added two virtual functions before this one
		REL::Relocation<std::uintptr_t> handler{ RE::VTABLE_CursorMenu[1] };
		CursorMenu_ProcessMouseMove::func = handler.write_vfunc(REL::VersionShift(0x4, RE::MenuEventHandler::kAE1799AddedVFuncCount, SKSE::RUNTIME_SSE_1_7_99), CursorMenu_ProcessMouseMove::thunk);
	}

	void OnDataLoaded()
	{
		static MenuEvents events;
		if (auto* ui = RE::UI::GetSingleton())
			ui->AddEventSink<RE::MenuOpenCloseEvent>(&events);
	}

	void InstallD3DHooks(ID3D11DeviceContext* context)
	{
		stl::detour_vfunc<12, ID3D11DeviceContext_DrawIndexed>(context);
	}

	void OnMap(ID3D11Resource* resource, D3D11_MAP mapType, D3D11_MAPPED_SUBRESOURCE* mapped)
	{
		detector.OnMap(resource, mapType, mapped);
	}

	void OnUnmap(ID3D11Resource* resource)
	{
		detector.OnUnmap(resource);
	}

	bool ShowMenuCursor(ImGuiMouseCursor type)
	{
		menuShowsCursor = Enabled() && type > ImGuiMouseCursor_None && type < ImGuiMouseCursor_COUNT;
		if (!menuShowsCursor)
			return false;
		game.tracking = false;
		return Show(MenuImage(type));
	}

	void EndFrame()
	{
		if (!ImGui::GetCurrentContext() || !Window())
			return;

		POINT pointer{};
		GetCursorPos(&pointer);
		restFrames = pointer.x == lastPointer.x && pointer.y == lastPointer.y ? restFrames + 1 : 0;
		lastPointer = pointer;
		if (const auto position = ReadPointer()) {
			std::shift_right(pointerTrail.begin(), pointerTrail.end(), 1);
			pointerTrail.front() = *position;
		}

		mod.active = std::exchange(mod.seen, false);
		if (!mod.active)
			mod.samePlace = false;
		coverageProbe.End();

		if (++game.idleFrames > kIdleFrames)
			game.tracking = false;
		const bool modShown = mod.active && mod.samePlace;
		const bool gameShown = !mod.active && game.tracking && game.image && !coverageProbe.IsCovered();
		if (!menuShowsCursor && !modShown && !gameShown)
			Hide();

		ConfinePointer(game.tracking && GetForegroundWindow() == Window() && !UsesBackgroundMouse());

		// The ImGui backend would set its own pointer shape over this one
		auto& flags = ImGui::GetIO().ConfigFlags;
		flags = requested.load() ? flags | ImGuiConfigFlags_NoMouseCursorChange : flags & ~ImGuiConfigFlags_NoMouseCursorChange;
	}

	std::optional<LRESULT> HandleWindowMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
	{
		if (message == ApplyMessage()) {
			windowCursor = reinterpret_cast<HCURSOR>(wParam);
			SetCursor(windowCursor ? windowCursor : LoadCursor(nullptr, IDC_ARROW));
			if (windowCursor)
				RaiseShowCount();
			else
				RestoreShowCount();
			return 0;
		}
		if (!windowCursor)
			return std::nullopt;

		switch (message) {
		case WM_ACTIVATE:
			// The game keeps its own record of the show count and changes it here
			RestoreShowCount();
			break;
		case WM_NCHITTEST:
			// The game hides the pointer when it is over the client area
			return DefWindowProcA(window, message, wParam, lParam);
		case WM_SETCURSOR:
			if (LOWORD(lParam) == HTCLIENT) {
				SetCursor(windowCursor);
				return TRUE;
			}
			break;
		}
		return std::nullopt;
	}

	void ReleaseMenuImages()
	{
		if (requested && requested != game.image)
			Hide();
		for (auto& image : menuImages) {
			if (image && *image)
				DestroyIcon(*image);
			image.reset();
		}
	}
}
