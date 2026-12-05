#!/usr/bin/env python3
"""Validate and arrange the native Vulkan snapshots from a NOAA US1 catalog."""

import argparse
import json
import math
from pathlib import Path
import re
import sys

from PIL import Image, ImageDraw, ImageFont, PngImagePlugin

CELL_ID = re.compile(r"US1[A-Z0-9]{5}")
FONT_DIR = Path("/usr/share/fonts/truetype/dejavu")


def catalog_entries(manifest):
    checked = {}
    for cell in manifest["cells"]:
        cell_id, status = cell["id"], cell["status"]
        if not CELL_ID.fullmatch(cell_id) or status not in ("active", "cancelled"):
            raise ValueError(f"Invalid NOAA US1 catalog entry: {cell_id} ({status})")
        if cell_id in checked:
            raise ValueError(f"Duplicate NOAA US1 cell {cell_id}")
        expected = f"withdrawn/{cell_id}.png" if status == "cancelled" else f"{cell_id}.png"
        if cell["render_path"] != expected:
            raise ValueError(f"Unexpected PNG filename for {cell_id}")
        checked[cell_id] = cell
    if not checked:
        raise ValueError("No US1 cells in the catalog")
    return sorted(checked.values(), key=lambda cell: (cell["status"], cell["id"]))


def font(size, bold=False):
    name = "DejaVuSans-Bold.ttf" if bold else "DejaVuSans.ttf"
    return ImageFont.truetype(str(FONT_DIR / name), size)


def fit_title(draw, title, title_font, width):
    lines = []
    current = ""
    for word in title.split():
        trial = f"{current} {word}" if current else word
        if current and draw.textlength(trial, font=title_font) > width:
            lines.append(current)
            current = word
        else:
            current = trial
    if current:
        lines.append(current)
    if len(lines) > 2:
        lines = [lines[0], lines[1] + "…"]
    for i, line in enumerate(lines):
        if draw.textlength(line, font=title_font) > width:
            line = line.rstrip("…")
            while draw.textlength(line + "…", font=title_font) > width:
                line = line[:-1]
            lines[i] = line.rstrip() + "…"
    return lines


def png_thumbnail(path, maximum, expected_size):
    with Image.open(path) as original:
        if original.format != "PNG":
            raise ValueError(f"PNG expected: {path}")
        if expected_size is not None and original.size != expected_size:
            raise ValueError(f"{path} has {original.size}, expected {expected_size}")
        resolution = original.size
        image = original.convert("RGB")
    if all(low == high for low, high in image.getextrema()):
        raise ValueError(f"Blank ENC render: {path}")
    image.thumbnail(maximum, Image.Resampling.LANCZOS)
    return image, resolution


def make_sheet(manifest, image_dir, output):
    entries = catalog_entries(manifest)
    expected = {Path(cell["render_path"]) for cell in entries}
    discovered = {
        path.relative_to(image_dir) for path in image_dir.rglob("US1*.png")
        if CELL_ID.fullmatch(path.stem)
    }
    if expected != discovered:
        details = []
        if missing := expected - discovered:
            details.append("missing " + ", ".join(map(str, sorted(missing))))
        if extra := discovered - expected:
            details.append("unexpected " + ", ".join(map(str, sorted(extra))))
        raise ValueError("ENC PNG coverage mismatch: " + "; ".join(details))
    if output.resolve() in {(image_dir / path).resolve() for path in expected}:
        raise ValueError("The contact sheet output overlaps a source PNG")

    margin = 32
    gap = 18
    columns = 3
    card_width = 451
    image_width = card_width - 24
    image_height = 265
    card_height = image_height + 104
    header = 158
    rows = math.ceil(len(entries) / columns)
    width = 2 * margin + columns * card_width + (columns - 1) * gap
    height = header + rows * (card_height + gap) - gap + margin
    sheet = Image.new("RGB", (width, height), "#edf2f4")
    draw = ImageDraw.Draw(sheet)
    heading = font(42, bold=True)
    subtitle = font(23)
    cell_font = font(25, bold=True)
    name_font = font(17)
    status_font = font(16, bold=True)

    current = sum(cell["status"] == "active" for cell in entries)
    released = manifest["retrieved_at_utc"][:10]
    draw.text((margin, 24), "NOAA US1 ENC cells", fill="#142d40", font=heading)
    draw.text(
        (margin, 78),
        f"{current} active · {len(entries) - current} withdrawn · Native Vulkan renders · NOAA catalog {released} UTC",
        fill="#324e62",
        font=subtitle,
    )
    draw.text(
        (margin, 113),
        "Withdrawn cells are historical. They are labeled in the gallery and stored under withdrawn/.",
        fill="#7a4023",
        font=name_font,
    )

    resolution = None
    for index, cell in enumerate(entries):
        row, col = divmod(index, columns)
        left = margin + col * (card_width + gap)
        top = header + row * (card_height + gap)
        draw.rounded_rectangle(
            (left, top, left + card_width - 1, top + card_height - 1),
            radius=10,
            fill="#ffffff",
            outline="#c4d1d9",
        )
        draw.text((left + 12, top + 9), cell["id"], fill="#142d40", font=cell_font)
        if cell["status"] == "cancelled":
            withdrawn = "WITHDRAWN"
            text_x = left + card_width - 12 - draw.textlength(withdrawn, font=status_font)
            draw.text((text_x, top + 16), withdrawn, fill="#7a4023", font=status_font)

        path = image_dir / cell["render_path"]
        thumbnail, resolution = png_thumbnail(path, (image_width, image_height), resolution)
        image_left, image_top = left + 12, top + 47
        draw.rectangle(
            (image_left, image_top, image_left + image_width - 1, image_top + image_height - 1),
            fill="#d9e2e7",
        )
        sheet.paste(
            thumbnail,
            (image_left + (image_width - thumbnail.width) // 2,
             image_top + (image_height - thumbnail.height) // 2),
        )
        title = cell.get("title", cell["id"])
        for line_number, line in enumerate(fit_title(draw, title, name_font, image_width)):
            draw.text(
                (image_left, image_top + image_height + 7 + 20 * line_number),
                line,
                fill="#324e62",
                font=name_font,
            )

    provenance = PngImagePlugin.PngInfo()
    provenance.add_text("Source", manifest["source"])
    provenance.add_text("Catalog retrieved", manifest["retrieved_at_utc"])
    provenance.add_text("Renderer", "chart-experiment3 native Vulkan")
    output.parent.mkdir(parents=True, exist_ok=True)
    sheet.save(output, pnginfo=provenance)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("catalog", type=Path)
    parser.add_argument("image_directory", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    try:
        manifest = json.loads(args.catalog.read_text(encoding="utf-8"))
        make_sheet(manifest, args.image_directory, args.output or args.image_directory / "contact-sheet.png")
    except (KeyError, OSError, TypeError, ValueError) as error:
        print(f"NOAA US1 contact sheet: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
