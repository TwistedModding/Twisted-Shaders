import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw


def load_capture(directory, width, height):
    targets = [
        np.fromfile(directory / f"reference-target{index}.rgba32f", dtype="<f4").reshape(height, width, 4)
        for index in range(4)
    ]
    if any(not np.isfinite(target).all() for target in targets):
        raise ValueError(f"Nonfinite capture values in {directory}")
    return targets


def metrics(targets, width, height):
    _, material, water, optics = targets
    thickness, _, specular, coverage = water.transpose(2, 0, 1)
    opacity, substrate, surface, _ = optics.transpose(2, 0, 1)
    covered = coverage >= 0.99

    # Sample the main rivulet between the pool and its tapered tip.
    rows = np.arange(height)
    trail_v = 0.5 + ((rows + 0.5) / height - 0.5) * 0.87
    rows = rows[(trail_v >= 0.43) & (trail_v <= 0.72)]
    along = (trail_v[rows] - 0.22) / (0.86 - 0.22)
    trail_u = 0.494 + 0.020 * np.sin(9.0 * along + 0.5) + 0.007 * np.sin(18.0 * along + 0.5)
    cols = np.rint((0.5 + (trail_u - 0.5) / 0.65) * width - 0.5).astype(int)
    centerline = thickness[rows, cols]
    trend = np.polyval(np.polyfit(along, centerline, 1), along)

    padded = np.pad(specular, 1)
    neighbors = np.maximum.reduce([
        padded[y:y + height, x:x + width]
        for y in range(3) for x in range(3) if (y, x) != (1, 1)
    ])
    normal = material[:, :, :3]
    dot_x = np.sum(normal[:, :-1] * normal[:, 1:], axis=2)
    angle_x = np.degrees(np.arccos(np.clip(dot_x, -1, 1)))
    return {
        "covered_pixels": int(covered.sum()),
        "centerline_detrended_rms": float(np.sqrt(np.mean((centerline - trend)**2))),
        "covered_horizontal_normal_angle_p95_degrees": float(np.percentile(angle_x[covered[:, :-1] & covered[:, 1:]], 95)),
        "isolated_specular_pixels": int(((specular > 0.03) & (specular > 2 * neighbors)).sum()),
        "peak_specular": float(specular.max()),
        "peak_opacity": float(opacity.max()),
        "peak_relief": float((substrate - surface).max()),
    }


def montage(before, after, destination):
    views = ["color", "thickness", "normals", "specular", "relief", "opacity"]
    cell = (420, 248)
    panel = Image.new("RGB", (cell[0] * len(views) // 2, cell[1] * 4), (26, 28, 31))
    labels = ImageDraw.Draw(panel)
    for index, view in enumerate(views):
        x = index % 3 * cell[0]
        for revision, (label, source) in enumerate((("Before", before), ("After", after))):
            y = (index // 3 * 2 + revision) * cell[1]
            labels.text((x + 8, y + 6), f"{label}  |  {view.title()}", fill=(235, 238, 242))
            with Image.open(source / f"reference-{view}.ppm") as image:
                image.thumbnail((cell[0] - 4, cell[1] - 25))
                panel.paste(image, (x + (cell[0] - image.width) // 2, y + 21))
    panel.save(destination)


def main():
    parser = argparse.ArgumentParser(description="Compare two matched Body Fluids fixture captures")
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("--montage", type=Path)
    args = parser.parse_args()
    with Image.open(args.before / "reference-color.ppm") as before, Image.open(args.after / "reference-color.ppm") as after:
        if before.size != after.size:
            parser.error("Render dimensions must match")
        width, height = before.size
    if all((directory / "capture.json").exists() for directory in (args.before, args.after)):
        metadata = [json.loads((directory / "capture.json").read_text(encoding="utf-8-sig")) for directory in (args.before, args.after)]
        if any(metadata[0][key] != metadata[1][key] for key in ("width", "height", "surface", "light", "camera", "device")):
            parser.error("Fixture settings must match")
    report = {label: metrics(load_capture(path, width, height), width, height)
              for label, path in (("before", args.before), ("after", args.after))}
    print(json.dumps(report, indent=2))
    if args.montage:
        montage(args.before, args.after, args.montage)


if __name__ == "__main__":
    main()
