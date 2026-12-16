#pragma once

#include "Utils/Serialize.h"

#include <algorithm>
#include <cstdint>

namespace FurShellLimits
{
	/** @brief Inclusive bounds of a setting, shared by its slider and its clamp. */
	struct Range
	{
		float minimum;
		float maximum;
	};

	inline constexpr Range LengthRange{ 0.05f, 6.0f };
	inline constexpr Range BodyLengthRange{ 0.05f, 3.0f };
	inline constexpr Range DroopRange{ 0.0f, 2.0f };
	inline constexpr Range RootThresholdRange{ 0.0f, 1.0f };
	inline constexpr Range TipThresholdRange{ 0.0f, 1.0f };
	inline constexpr Range RootDarkeningRange{ 0.0f, 1.0f };
	inline constexpr Range ShellColorRange{ 0.0f, 1.0f };
	inline constexpr Range FadeStartRange{ 0.0f, 8000.0f };
	inline constexpr Range FadeEndRange{ 0.0f, 8000.0f };
	inline constexpr Range MinFurPixelsRange{ 0.0f, 16.0f };
	/** @brief Lowest length the global slider offers; loaded files and overrides may go down to LengthRange. */
	inline constexpr float kMinGlobalSliderLength = 0.1f;

	/** @brief Clamps a value into a range, taking the fallback in place of NaN and infinity. */
	inline float Clamp(float a_value, const Range& a_range, float a_fallback)
	{
		return Util::ClampFinite(a_value, a_fallback, a_range.minimum, a_range.maximum);
	}

	/** @brief Clamps the values shared by the global settings and a per-texture override to the ranges the renderer accepts. */
	template <class T>
	void ClampShellValues(T& a_values, uint32_t a_maxShells)
	{
		a_values.ShellCount = std::clamp(a_values.ShellCount, 1u, a_maxShells);
		const T defaults{};
		a_values.Length = Clamp(a_values.Length, LengthRange, defaults.Length);
		a_values.Droop = Clamp(a_values.Droop, DroopRange, defaults.Droop);
		a_values.RootThreshold = Clamp(a_values.RootThreshold, RootThresholdRange, defaults.RootThreshold);
		a_values.TipThreshold = Clamp(a_values.TipThreshold, TipThresholdRange, defaults.TipThreshold);
		a_values.RootDarkening = Clamp(a_values.RootDarkening, RootDarkeningRange, defaults.RootDarkening);
		a_values.ShellColor = Clamp(a_values.ShellColor, ShellColorRange, defaults.ShellColor);
		a_values.FadeStart = Clamp(a_values.FadeStart, FadeStartRange, defaults.FadeStart);
		a_values.FadeEnd = Clamp(a_values.FadeEnd, FadeEndRange, defaults.FadeEnd);
	}

	/** @brief ClampShellValues plus the values only the global settings have. */
	template <class T>
	void ClampSettings(T& a_settings, uint32_t a_maxShells)
	{
		ClampShellValues(a_settings, a_maxShells);
		const T defaults{};
		a_settings.BodyLength = Clamp(a_settings.BodyLength, BodyLengthRange, defaults.BodyLength);
		a_settings.MinFurPixels = Clamp(a_settings.MinFurPixels, MinFurPixelsRange, defaults.MinFurPixels);
	}
}
