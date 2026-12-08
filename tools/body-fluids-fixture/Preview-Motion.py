import argparse
import csv
import math
from collections import defaultdict
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


def read_samples(path):
    samples = defaultdict(dict)
    with path.open(newline="", encoding="utf-8") as csv_file:
        for row in csv.DictReader(csv_file):
            scene, tick, index = row["scene"], int(row["tick"]), int(row["id"])
            samples[scene, tick][index] = tuple(float(row[key]) for key in ("x", "y", "z", "mass", "speed", "connected"))
    return samples


def frame(samples, tick, pulse_scale):
    canvas = Image.new("RGB", (1040, 922), "#101620")
    draw = ImageDraw.Draw(canvas)
    title = ImageFont.load_default(size=29)
    heading = ImageFont.load_default(size=19)
    text = ImageFont.load_default(size=16)
    small = ImageFont.load_default(size=14)
    cyan, green, gold, pink = "#64d9ff", "#7bdfb3", "#ffc578", "#f391bf"
    muted, edge = "#abc0d1", "#41576c"
    colors = (cyan, green, gold, pink)
    draw.text((34, 22), "Body Fluids movement fixture", fill="#f1f8ff", font=title)
    draw.text((35, 63), "Deterministic simulation traces  |  120 Hz solver  |  world-space motion", fill=muted, font=text)
    draw.text((918, 27), f"{tick / 120:04.2f} s", fill=cyan, font=heading)
    draw.rounded_rectangle((36, 96, 1004, 104), radius=4, fill="#2c3e50")
    draw.rounded_rectangle((36, 96, 36 + int(968 * tick / 360), 104), radius=4, fill=cyan)
    panels = (
        (34, 125, "Inclined plate", "Equal starting conditions across three contact settings"),
        (535, 125, "Curved surface", "Tangent motion around the cross-section"),
        (34, 391, "Moving and rotating surface", "The deposit slides, then carries momentum into flight"),
        (535, 391, "Rope separation and merging", "Relative position along the rope"),
    )
    for x, y, name, line in panels:
        draw.rounded_rectangle((x, y, x + 471, y + 246), radius=12, fill="#182333", outline="#2f4256")
        draw.text((x + 18, y + 13), name, fill="#f1f8ff", font=heading)
        draw.text((x + 18, y + 40), line, fill=muted, font=small)

    def dot(point, radius, color):
        x, y = point
        draw.ellipse((x - radius, y - radius, x + radius, y + radius), fill=color, outline="#f1f8ff", width=1)

    for index, row in samples["plate", tick].items():
        px, py = index * 48 + 95, 212 + index * 36
        end = (px + 265, py + 51)
        draw.line(((px, py), end), fill=edge, width=3)
        x, _, z, *_ = row
        travel = math.hypot(x, z)
        dot((px + 260 * travel, py + 50 * travel), 7, colors[index])
    for x, letter, color in zip((55, 193, 331), ("Default", "3x viscosity", "4x adhesion"), colors):
        draw.text((x, 343), letter, fill=color, font=small)

    def arc_at(angle):
        return 731 + math.sin(angle) * 123, 315 - math.cos(angle) * 108

    draw.line([arc_at(i * 0.018) for i in range(-28, 73)], fill=edge, width=3, joint="curve")
    trace = [samples["curve", n][0] for n in range(1, tick + 1, 8)]
    if len(trace) > 1:
        draw.line([arc_at(math.atan2(r[0], r[2])) for r in trace], fill=cyan, width=2)
    x, _, z, _, speed, _ = samples["curve", tick][0]
    dot(arc_at(math.atan2(x, z)), 7, cyan)
    draw.text((553, 343), f"Tangent speed  {speed:.2f} units/s", fill=muted, font=small)

    x, _, z, _, _, attached = samples["moving", tick][0]
    ax, _, az, *_ = samples["anchor", tick][0]
    angle = min(max(tick / 120 - 0.45, 0), 1) * 3
    draw.line(((124 + 85 * ax - 62 * math.cos(angle), 536 - 70 * az - 51 * math.sin(angle)),
               (124 + 85 * ax + 62 * math.cos(angle), 536 - 70 * az + 51 * math.sin(angle))), fill=edge, width=6)
    dot((124 + 85 * ax, 536 - 70 * az), 4, muted)
    if 438 < 536 - 70 * z < 605 and 48 < 124 + 85 * x < 480:
        dot((124 + 85 * x, 536 - 70 * z), 7, gold)
    label = "Attached while the surface turns" if attached else "Released and falling under gravity"
    draw.text((52, 608), label, fill=gold, font=small)

    rope = samples["rope", tick]
    first = rope[0]
    left = (643, 535)
    if 1 in rope:
        second = rope[1]
        right = (left[0] + (second[0] - first[0]) * 59, left[1])
        if first[-1]:
            draw.line((left, right), fill=cyan, width=8)
        dot(right, 8, green)
    dot(left, 8 if 1 in rope else 11, cyan)
    status = "Connected" if first[-1] else "Separated" if 1 in rope else "Merged on contact"
    draw.text((553, 608), status, fill=muted, font=small)
    draw.rounded_rectangle((34, 656, 1006, 865), radius=12, fill="#182333", outline="#2f4256")
    draw.text((52, 669), "Pulse spread", fill="#f1f8ff", font=heading)
    draw.text((52, 696), "Top view of four seeded launch paths and their landing points", fill=muted, font=small)
    draw.line((134, 780, 934, 780), fill=edge, width=1)
    scale_x, scale_y = pulse_scale
    for index, sample in samples["pulse", tick].items():
        points = [samples["pulse", earlier][index] for earlier in range(1, tick + 1, 2)
                  if index in samples["pulse", earlier]]
        color = colors[index]
        if len(points) > 1:
            draw.line([(134, 780)] + [(134 + p[0] * scale_x, 780 - p[1] * scale_y) for p in points], fill=color, width=2)
        x, y, _, mass, _, _ = sample
        dot((134 + x * scale_x, 780 - y * scale_y), 36 * math.sqrt(mass), color)
    draw.text((35, 887), "Standalone diagnostic animation. In-game rendering and actor poses are separate checks.", fill=muted, font=small)
    return canvas


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("trace", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    samples = read_samples(args.trace)
    pulses = [row for (scene, _), values in samples.items() if scene == "pulse" for row in values.values()]
    pulse_scale = (795 / max(p[0] for p in pulses), 55 / max(abs(p[1]) for p in pulses))
    frames = [frame(samples, tick, pulse_scale).convert("P", palette=Image.Palette.ADAPTIVE, colors=128) for tick in range(1, 361, 4)]
    frames[0].save(args.output, save_all=True, append_images=frames[1:], duration=[33] * (len(frames) - 1) + [750], loop=0)


if __name__ == "__main__":
    main()
