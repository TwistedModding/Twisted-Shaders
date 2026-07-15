// Public, header-only C/C++ interface for TargetFocusNG.
// Copy this file into your own project. Functions resolve from TargetFocusNG.dll
// via GetProcAddress at runtime — no import library, no hard dependency: if the
// plugin is not installed, Init() returns false and every wrapper is a safe no-op.
//
// Producer quick start (make the camera focus on something):
//   #include "TargetFocusNG_API.h"
//   if (TFNG::API::Init()) {
//       // follow a reference (re-resolved every frame; auto-suspends while its 3D is unloaded)
//       TFNG::API::SetFocusRef("MyMod:cutscene", targetRef->GetFormID(), 200, 0.0f);
//       ...
//       TFNG::API::ClearFocus("MyMod:cutscene");
//   }
//
// Consumer quick start (a DOF implementation):
//   if (TFNG::API::Init()) {
//       // Single focal plane: the primary (highest-priority) target.
//       float blend = TFNG::API::GetFocusBlend();      // 0..1 smoothed activation
//       if (blend > 0.0f) {
//           float dist = TFNG::API::GetFocusDistance();  // game units, camera -> target
//           // pull your focal plane toward `dist`, weighted by `blend`
//       }
//
//       // Multi-plane (API v2, e.g. split-diopter DOF): every active source at once,
//       // highest priority first, each with its own blend. Returns 0 on a v1 DLL —
//       // fall back to the single-target getters above.
//       float dists[8], blends[8];
//       std::uint32_t n = TFNG::API::GetFocusTargets(dists, blends, 8);
//   }
//
// Semantics:
//  - Keys identify your source ("MyMod:reason"); setting the same key replaces it.
//  - ALL sources that resolve are published simultaneously (each fades in/out with
//    its own blend). priority orders the list and picks the primary target; it is
//    not exclusive. Built-in providers: TDM lock-on = 100, dialogue = 50. Use
//    distinct priorities so the primary designation is stable.
//  - durationSec: > 0 auto-expires after that many seconds of unpaused game time;
//    <= 0 persists until ClearFocus.
//  - Distance is measured to an actor's head (or the reference origin otherwise).
//  - Distances hold their last value while a source blends out, so focus racks
//    back smoothly from where the target was.
//  - At most 8 targets are published; lower-priority sources beyond that wait for
//    a free slot.
//  - Setters/getters are thread-safe; getters are lock-free and safe to call from
//    a render thread.

#pragma once
#include <cstdint>

#ifdef _WIN32
	#include <windows.h>
#endif

#ifndef TFNG_DLL_NAME
	#define TFNG_DLL_NAME "TargetFocusNG.dll"
#endif

namespace TFNG
{
	namespace API
	{
		// ===========================
		// C-ABI function signatures
		// ===========================
		// These match the exported DLL functions exactly. Prefer the safe inline
		// wrappers below.

		using PFN_GetAPIVersion = std::uint32_t(__cdecl*)();
		using PFN_SetFocusRef = void(__cdecl*)(const char*, std::uint32_t, std::int32_t, float);
		using PFN_SetFocusPosition = void(__cdecl*)(const char*, float, float, float, std::int32_t, float);
		using PFN_SetFocusDistance = void(__cdecl*)(const char*, float, std::int32_t, float);
		using PFN_ClearFocus = void(__cdecl*)(const char*);
		using PFN_IsFocusActive = bool(__cdecl*)();
		using PFN_GetFocusDistance = float(__cdecl*)();
		using PFN_GetFocusBlend = float(__cdecl*)();
		using PFN_GetFocusSourceKey = std::uint32_t(__cdecl*)(char*, std::uint32_t);
		using PFN_GetFocusTargetCount = std::uint32_t(__cdecl*)();
		using PFN_GetFocusTargets = std::uint32_t(__cdecl*)(float*, float*, std::uint32_t);

		// Resolved at runtime by Init() / LoadFromModule().
		inline PFN_GetAPIVersion pGetAPIVersion = nullptr;
		inline PFN_SetFocusRef pSetFocusRef = nullptr;
		inline PFN_SetFocusPosition pSetFocusPosition = nullptr;
		inline PFN_SetFocusDistance pSetFocusDistance = nullptr;
		inline PFN_ClearFocus pClearFocus = nullptr;
		inline PFN_IsFocusActive pIsFocusActive = nullptr;
		inline PFN_GetFocusDistance pGetFocusDistance = nullptr;
		inline PFN_GetFocusBlend pGetFocusBlend = nullptr;
		inline PFN_GetFocusSourceKey pGetFocusSourceKey = nullptr;
		inline PFN_GetFocusTargetCount pGetFocusTargetCount = nullptr;  // v2+, null on a v1 DLL
		inline PFN_GetFocusTargets pGetFocusTargets = nullptr;          // v2+, null on a v1 DLL

		// ===========================
		// Loader helpers
		// ===========================

		/// Resolve all TFNG_* exports from a module handle.
		/// Returns true if the core functions were found.
		inline bool LoadFromModule(HMODULE a_module)
		{
#ifdef _WIN32
			if (!a_module) {
				return false;
			}
			auto gp = [&](const char* a_name) { return GetProcAddress(a_module, a_name); };

			pGetAPIVersion = (PFN_GetAPIVersion)gp("TFNG_GetAPIVersion");
			pSetFocusRef = (PFN_SetFocusRef)gp("TFNG_SetFocusRef");
			pSetFocusPosition = (PFN_SetFocusPosition)gp("TFNG_SetFocusPosition");
			pSetFocusDistance = (PFN_SetFocusDistance)gp("TFNG_SetFocusDistance");
			pClearFocus = (PFN_ClearFocus)gp("TFNG_ClearFocus");
			pIsFocusActive = (PFN_IsFocusActive)gp("TFNG_IsFocusActive");
			pGetFocusDistance = (PFN_GetFocusDistance)gp("TFNG_GetFocusDistance");
			pGetFocusBlend = (PFN_GetFocusBlend)gp("TFNG_GetFocusBlend");
			pGetFocusSourceKey = (PFN_GetFocusSourceKey)gp("TFNG_GetFocusSourceKey");
			pGetFocusTargetCount = (PFN_GetFocusTargetCount)gp("TFNG_GetFocusTargetCount");
			pGetFocusTargets = (PFN_GetFocusTargets)gp("TFNG_GetFocusTargets");

			// The multi-target functions are v2 additions and deliberately not part of
			// the core check, so this header still works against a v1 DLL.
			return pGetAPIVersion && pIsFocusActive && pGetFocusDistance && pGetFocusBlend;
#else
			(void)a_module;
			return false;
#endif
		}

		/// One-shot init: finds TargetFocusNG.dll and resolves exports.
		/// Safe to call repeatedly; call it any time after SKSE kPostLoad.
		inline bool Init(HMODULE a_override = nullptr)
		{
#ifdef _WIN32
			HMODULE handle = a_override ? a_override : GetModuleHandleA(TFNG_DLL_NAME);
			return LoadFromModule(handle);
#else
			(void)a_override;
			return false;
#endif
		}

		/// True once Init() has succeeded.
		inline bool IsAvailable()
		{
			return pGetFocusDistance != nullptr;
		}

		// ===========================
		// Safe convenience wrappers
		// ===========================

		/// API version of the loaded TargetFocusNG.dll (0 if unavailable).
		inline std::uint32_t GetAPIVersion()
		{
			return pGetAPIVersion ? pGetAPIVersion() : 0u;
		}

		/// Register/refresh a focus source following a TESObjectREFR by FormID.
		inline void SetFocusRef(const char* a_key, std::uint32_t a_formID, std::int32_t a_priority, float a_durationSec)
		{
			if (pSetFocusRef) {
				pSetFocusRef(a_key, a_formID, a_priority, a_durationSec);
			}
		}

		/// Register/refresh a focus source at a fixed world position.
		inline void SetFocusPosition(const char* a_key, float a_x, float a_y, float a_z, std::int32_t a_priority, float a_durationSec)
		{
			if (pSetFocusPosition) {
				pSetFocusPosition(a_key, a_x, a_y, a_z, a_priority, a_durationSec);
			}
		}

		/// Register/refresh a focus source at an explicit camera distance (game units).
		inline void SetFocusDistance(const char* a_key, float a_distance, std::int32_t a_priority, float a_durationSec)
		{
			if (pSetFocusDistance) {
				pSetFocusDistance(a_key, a_distance, a_priority, a_durationSec);
			}
		}

		/// Remove your focus source.
		inline void ClearFocus(const char* a_key)
		{
			if (pClearFocus) {
				pClearFocus(a_key);
			}
		}

		/// True while any focus source is active (before blend-out completes).
		inline bool IsFocusActive()
		{
			return pIsFocusActive ? pIsFocusActive() : false;
		}

		/// Camera-to-target distance in game units (last value is held during blend-out).
		inline float GetFocusDistance()
		{
			return pGetFocusDistance ? pGetFocusDistance() : 0.0f;
		}

		/// Smoothed activation blend in [0..1]; 0 when unavailable.
		inline float GetFocusBlend()
		{
			return pGetFocusBlend ? pGetFocusBlend() : 0.0f;
		}

		/// Key of the winning source (e.g. "TargetFocusNG:LockOn"). Returns the full
		/// key length; copies at most a_bufferLen-1 chars + NUL.
		inline std::uint32_t GetFocusSourceKey(char* a_buffer, std::uint32_t a_bufferLen)
		{
			return pGetFocusSourceKey ? pGetFocusSourceKey(a_buffer, a_bufferLen) : 0u;
		}

		/// Number of simultaneously published targets (0 when idle or on a v1 DLL).
		inline std::uint32_t GetFocusTargetCount()
		{
			return pGetFocusTargetCount ? pGetFocusTargetCount() : 0u;
		}

		/// Copy up to a_maxCount (distance, blend) pairs, highest priority first.
		/// Entry 0 matches GetFocusDistance()/GetFocusBlend(). Returns the number
		/// written; 0 on a v1 DLL (use the single-target getters then).
		inline std::uint32_t GetFocusTargets(float* a_outDistances, float* a_outBlends, std::uint32_t a_maxCount)
		{
			return pGetFocusTargets ? pGetFocusTargets(a_outDistances, a_outBlends, a_maxCount) : 0u;
		}
	}
}
