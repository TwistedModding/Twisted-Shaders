#pragma once

#include <d3d11.h>
#include <imgui.h>
#include <optional>

/**
 * @brief Shows the game's and the menu's pointer as a Windows cursor, which moves at the mouse's own rate
 * instead of once per rendered frame.
 *
 * The game's pointer keeps its look: its cursor movie is drawn once off to the side and turned into a cursor
 * image, so cursor replacers work too. Windows draws its pointer over everything, so wherever something covers the
 * game's, the game draws it again. The pointers of other mods' ImGui menus are replaced when they follow the mouse.
 * Whenever Windows does not show the pointer, the drawn ones take over.
 */
namespace HardwareCursor
{
	/** @brief Hooks the game's cursor menu. */
	void InstallHooks();

	/** @brief Starts listening for the game's menus opening and closing. */
	void OnDataLoaded();

	/** @brief Hooks the draw call that other mods' ImGui pointers go through. */
	void InstallD3DHooks(ID3D11DeviceContext* context);

	/** @brief Call after each successful Map of the immediate context. May change where the caller writes to. */
	void OnMap(ID3D11Resource* resource, D3D11_MAP mapType, D3D11_MAPPED_SUBRESOURCE* mapped);

	/** @brief Call before each Unmap of the immediate context. */
	void OnUnmap(ID3D11Resource* resource);

	/**
	 * @brief Sets the pointer the menu shows in this frame. Call once per frame.
	 * @param type Pointer shape, or ImGuiMouseCursor_None when the menu shows none.
	 * @return True when Windows shows it, so the menu must not draw one.
	 */
	bool ShowMenuCursor(ImGuiMouseCursor type);

	/** @brief Settles which pointer shows. Call once per frame, when nothing more will be drawn before it is presented. */
	void EndFrame();

	/**
	 * @brief Handles the window messages that set the pointer's shape and visibility.
	 * @return The result to return from the window procedure, or nothing to pass the message on.
	 */
	std::optional<LRESULT> HandleWindowMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam);

	/** @brief Drops the cursors built from the theme's images; they are rebuilt on the next use. */
	void ReleaseMenuImages();
}
