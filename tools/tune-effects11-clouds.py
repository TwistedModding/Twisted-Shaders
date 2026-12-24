"""Stage Effects 11 clouds and exponential height fog for Rudy Cathedral Weathers."""

import argparse
import re
from pathlib import Path

PERIODS = ("Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night")

# Coverage, low density, base and depth (m), expansion, middle/ice density, wind (m/s), light, ambient, shadow.
PROFILES = {
    "base": (0.42, 0.68, 650, 1450, 0.14, 0.004, 0.48, 5, 0.83, 1.00, 0.44),
    "clear": (0.16, 0.44, 850, 950, 0.05, 0.001, 0.42, 3, 0.98, 1.05, 0.34),
    "fair": (0.30, 0.58, 730, 1320, 0.12, 0.003, 0.54, 4, 0.92, 1.03, 0.42),
    "cloudy": (0.53, 0.73, 590, 1650, 0.22, 0.008, 0.54, 6, 0.81, 1.04, 0.48),
    "rain": (0.70, 0.85, 435, 1950, 0.38, 0.013, 0.30, 8, 0.67, 1.04, 0.41),
    "overcast": (0.86, 0.94, 350, 1950, 0.44, 0.018, 0.18, 9, 0.55, 1.10, 0.34),
    "storm": (0.97, 1.08, 310, 2650, 0.92, 0.024, 0.10, 16, 0.45, 1.04, 0.30),
    "fog": (0.82, 0.58, 290, 890, 0.02, 0.019, 0.26, 2, 0.66, 1.17, 0.23),
    "snow": (0.65, 0.72, 510, 1400, 0.14, 0.012, 0.60, 6, 0.80, 1.15, 0.38),
    "snowfall": (0.88, 0.83, 390, 1500, 0.20, 0.022, 0.38, 9, 0.71, 1.21, 0.31),
    "blizzard": (0.96, 0.95, 310, 1780, 0.45, 0.030, 0.22, 18, 0.60, 1.18, 0.26),
    "ash": (0.62, 0.77, 560, 1760, 0.32, 0.011, 0.17, 8, 0.63, 0.97, 0.40),
    "ashstorm": (0.95, 1.02, 340, 2220, 0.75, 0.025, 0.08, 16, 0.43, 0.94, 0.27),
    "battle": (0.76, 0.87, 490, 2250, 0.65, 0.015, 0.21, 10, 0.58, 0.96, 0.37),
}
# Keep the authored background for scripted skies and location substitutes.
GROUPS = {
    "clear": "ClearBright Clear_2 Clear_4 ClearSnow",
    "fair": "Clear Clear_3 Clear_5 Clear_6 DLC1_Clear",
    "cloudy": "Cloudy CloudyFallForest CloudyFallForest_2 Marsh_Cloudy",
    "rain": "CloudyRain CloudyRain_2",
    "overcast": "OvercastRain OvercastRain_2 OvercastRainCW Marsh_Rain",
    "storm": "StormRain StormRainTU StormRainCW",
    "fog": "Fog Fog2 FogCW RiftenFog Marsh_Fog",
    "snow": "CloudySnow CloudySnow_2 CloudySnow_3",
    "snowfall": "OvercastSnow",
    "blizzard": "SnowStorm",
    "ash": "DLC2_VolcanicAsh DLC2_VolcanicAsh_2 DLC2_VolcanicAshTundra",
    "ashstorm": "DLC2_VolcanicAshStorm",
    "battle": "OvercastWar HelgenAttack",
    "original": "DLC1_Eclipse DA02Weather",
}
WEATHERS = {name: (group, i) for group, names in GROUPS.items() for i, name in enumerate(names.split())}

# Density, full-density height, falloff, clear foreground distance, weather color weight, directional light.
FOG = {
    "base":     (0.007,  300, 0.17,  850, 0.80, 0.45),
    "clear":    (0.004,    0, 0.15, 1500, 0.75, 0.58),
    "fair":     (0.006,  100, 0.17, 1200, 0.78, 0.52),
    "cloudy":   (0.011,  500, 0.18,  800, 0.80, 0.41),
    "rain":     (0.020, 1100, 0.16,  550, 0.81, 0.30),
    "overcast": (0.029, 1400, 0.15,  400, 0.83, 0.22),
    "storm":    (0.043, 2100, 0.12,  280, 0.86, 0.16),
    "fog":      (0.068, 1000, 0.36,  240, 0.76, 0.24),
    "snow":     (0.015, 2200, 0.12,  750, 0.77, 0.38),
    "snowfall": (0.037, 3200, 0.10,  360, 0.79, 0.28),
    "blizzard": (0.095, 5000, 0.07,  150, 0.88, 0.12),
    "ash":      (0.024, 1400, 0.14,  550, 0.93, 0.32),
    "ashstorm": (0.082, 2800, 0.10,  180, 0.96, 0.14),
    "battle":   (0.027, 1200, 0.18,  480, 0.90, 0.25),
    "original": (0.010,  600, 0.20,  800, 0.96, 0.16),
}


def section(text, name):
    match = re.search(rf"(?im)^\[{name}\]\r?\n([^\[]*)", text)
    if not match:
        raise ValueError(f"Missing [{name}]")
    return dict(re.findall(r"(?m)^([\w]+)=(.+?)\r?$", match[1]))


def weather_section(name, group):
    lines = [f"[{name}]"]
    if group == "base":
        lines.extend(["IgnoreWeatherSystem=false", "IgnoreWeatherSystemInterior=true"])
    return lines


def height_fog(text, group, variant):
    lines = weather_section("EXPONENTIALHEIGHTFOG", group)
    environment = section(text, "ENVIRONMENT")
    density, height, falloff, start, color, light = FOG[group]
    for i, period in enumerate(PERIODS):
        # Keep Rudy's relative weather variation while limiting extremes in the new extinction model.
        amount = float(environment["FogAmountMultiplier" + period])
        variation = 1 + (min(2.5, amount) - 1) * (0.45 if group == "original" else 0.16)
        mist = (1.38, 1.20, 1, 1.06, 1.19, 1.12)[i]
        if group in ("storm", "ashstorm", "blizzard", "original"):
            mist = 1 + (mist - 1) * 0.35
        values = {
            "FogDensity": density * variation * mist * (1 + 0.04 * variant),
            "FogHeight": height + (300, 150, 0, 50, 180, 120)[i],
            "FogHeightFalloff": falloff * (1.24, 1.12, 1, 1.03, 1.15, 1.20)[i],
            "StartDistance": round(start / mist),
            "WeatherColorAmount": color + (0.01, 0.02, 0, 0.03, 0.02, 0.03)[i],
            "DirectionalInscattering": light * (0.52, 1.05, 1, 1.08, 0.56, 0.20)[i],
        }
        lines.extend(f"{key}{period}={v:.4f}" for key, v in values.items())
    return lines


def tune(text, group, variant):
    if any(f"[{name}]" in text.upper() for name in ("VOLUMETRICCLOUDS", "EXPONENTIALHEIGHTFOG")):
        raise ValueError("Input already has volumetric clouds or exponential height fog")
    lines = weather_section("VOLUMETRICCLOUDS", group)
    if group == "base":
        effect = "[EFFECT]\r\nEnableVolumetricClouds=true\r\nEnableExponentialHeightFog=true\r\n"
        text, count = re.subn(r"(?im)^\[EFFECT\]\r?\n", effect, text)
        if count != 1 or "EnableMultipleWeathers=true" not in text:
            raise ValueError("Expected a single [EFFECT] and multiple weathers enabled")
    sky = section(text, "SKY")
    cover, density, height, depth, expansion, middle, ice, wind, light, ambient, shadow = PROFILES.get(group, PROFILES["base"])
    for i, period in enumerate(PERIODS):
        if group == "original":
            lines.extend(f"{key}{period}=0" for key in ("Density", "MiddleDensity", "CirrusDensity"))
            continue
        # Morning mist persists after sunrise. Convective clouds build through the day.
        cycle = (0.98, 0.96, 1, 1.04, 1.01, 0.93)[i] if group == "fog" else (0.95, 0.98, 1, 1.035, 0.99, 0.91)[i]
        tint = [float(x) for x in sky["CloudsColorFilter" + period].split(",")]
        intensity = float(sky["CloudsIntensity" + period])
        opacity = float(sky["CloudsOpacity" + period])
        # Use the preset's chromaticity with the physical light supplying most of the colour.
        strength = 0.65 if group.startswith("ash") else 0.38
        peak = max(max(tint), 0.001)
        rgb = [1 - strength * (1 - c / peak) for c in tint]
        values = {
            "Coverage": min(1, (cover + variant * 0.015) * cycle),
            "Density": density * cycle * (0.90 + 0.1 * min(1.5, opacity)),
            "BaseHeight": round(height * (0.90, 0.95, 1, 1.02, 0.98, 0.96)[i] + variant * 25),
            "Thickness": round(depth * cycle),
            "TopExpansion": min(1, expansion * cycle),
            "MiddleDensity": middle * cycle,
            "CirrusDensity": ice * (1.08, 1.16, 1, 1.20, 1.03, 0.76)[i],
            "WindSpeed": wind * (0.84, 0.94, 1, 1.05, 0.93, 0.80)[i],
            "Brightness": light * (0.85, 0.99, 1, 0.97, 0.78, 0.64)[i] * (0.86 + 0.14 * min(intensity, 1.5)),
            "AmbientStrength": ambient * (1.08, 1.04, 1, 1.02, 1.06, 0.94)[i],
        }
        lines.extend(f"{key}{period}={v:.4f}" for key, v in values.items())
        lines.append(f"ColorFilter{period}=" + ", ".join(f"{c:.4f}" for c in rgb))
        amount = shadow * (0.53, 0.78, 1, 0.81, 0.51, 0.28)[i]
        text, count = re.subn(rf"(?im)(^\[CLOUDSHADOWS\][^\[]*?^Amount{period}=)[^\r\n]+", rf"\g<1>{amount:.3f}", text)
        if count != 1:
            raise ValueError(f"Missing cloud shadow amount for {period}")
    lines.append("")
    lines.extend(height_fog(text, group, variant))
    return text.rstrip("\r\n") + "\r\n\r\n" + "\r\n".join(lines) + "\r\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="Rudy Root folder containing enbseries.ini")
    parser.add_argument("output", type=Path, help="New output folder for the root override")
    args = parser.parse_args()
    listing = (args.root / "enbseries/_weatherlist.ini").read_text(encoding="cp1252")
    files = {Path("enbseries.ini"): ("base", 0)}
    for filename in re.findall(r"(?m)^FileName=(.+)$", listing):
        if Path(filename).name != filename:
            raise ValueError(filename)
        name = Path(filename).stem.removeprefix("!_SKYRIM_").removeprefix("!_S_")
        files[Path("enbseries") / filename] = ("original", 0) if name.startswith("!_L_") else WEATHERS[name]
    payload = {}
    for path, profile in files.items():
        try:
            payload[path] = tune((args.root / path).read_bytes().decode("cp1252"), *profile).encode("cp1252")
        except (ValueError, KeyError) as error:
            raise ValueError(f"{path}: {error}") from error
    args.output.mkdir(parents=True)
    (args.output / "enbseries").mkdir()
    for path, data in payload.items():
        (args.output / path).write_bytes(data)
    print(f"Staged base and {len(files) - 1} weather overrides in {args.output}")


if __name__ == "__main__":
    main()
