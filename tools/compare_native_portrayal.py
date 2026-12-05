#!/usr/bin/env python3
"""Capture Experiment 3 native Vulkan frames and matching NOAA WMS references."""

import argparse
from dataclasses import dataclass
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shlex
import subprocess
import urllib.parse
import zipfile

from PIL import Image, ImageChops, ImageDraw, ImageFont, PngImagePlugin


SIZE = (1200, 800)
EARTH_RADIUS = 6378137.0
# Comparable controls from the NOAA ENC Online display service. The two
# portrayal catalogues still differ in artwork, filters, and placement.
NOAA_COMPARISON_PROFILE = (
    "--palette", "day", "--symbols", "traditional", "--boundaries", "symbolized",
    "--safety-depth", "30", "--safety-contour", "30", "--shallow-contour", "2",
    "--deep-contour", "30", "--depth-shades", "4", "--contour-labels", "off",
)
NOAA_MARITIME_SERVICE = (
    "https://gis.charttools.noaa.gov/arcgis/rest/services/MCS/ENCOnline/"
    "MapServer/exts/MaritimeChartService"
)
CHART1_URL = (
    "https://iho.int/uploads/user/Services%20and%20Standards/ENCWG/ENCWG7/"
    "ENCWG7-5.2_2022_EN_ECDIS_CHART1_Corrected_SevenCs.zip"
)
CHART1_SHA256 = "727a6e896c929ba14cb4caf26acedd765684d7649ac475f40697910a6f2b8c8f"
CHART1_PANELS = {
    "AA5C1AB2": ("Chart updates and unknown objects", ()),
    "AA5C1HIO": ("Depths, currents and soundings", ("--data-quality", "on", "--shallow-pattern", "on")),
    "AA5C1PRS": ("Aids to navigation, light characteristics and fog signals", ("--symbols", "simplified")),
    "AA5C1QO1": ("Buoys, beacons and daymarks", ("--symbols", "traditional")),
}


@dataclass(frozen=True)
class Area:
    name: str
    title: str
    longitude: float
    latitude: float
    projected_metres_per_pixel: float

    def viewport(self):
        x = EARTH_RADIUS * math.radians(self.longitude)
        y = EARTH_RADIUS * math.asinh(math.tan(math.radians(self.latitude)))
        dx = SIZE[0] * self.projected_metres_per_pixel / 2
        dy = SIZE[1] * self.projected_metres_per_pixel / 2
        projected = (x - dx, y - dy, x + dx, y + dy)
        lonlat = (
            math.degrees((x - dx) / EARTH_RADIUS),
            math.degrees(math.atan(math.sinh((y - dy) / EARTH_RADIUS))),
            math.degrees((x + dx) / EARTH_RADIUS),
            math.degrees(math.atan(math.sinh((y + dy) / EARTH_RADIUS))),
        )
        return projected, lonlat


AREAS = (
    Area("boston-outer-harbor", "Boston Outer Harbor", -70.899, 42.348, 8.8),
    Area("new-york-harbor", "New York Harbor", -74.022, 40.695, 4.8),
    Area("golden-gate", "Golden Gate", -122.456, 37.817, 7.2),
)


def coordinate_list(bounds):
    return ",".join(format(value, ".17g") for value in bounds)


def getmap_url(bounds):
    return NOAA_MARITIME_SERVICE + "/WMSServer?" + urllib.parse.urlencode({
        "SERVICE": "WMS", "VERSION": "1.3.0", "REQUEST": "GetMap",
        "LAYERS": "0,1,2,3,4,5,6,7", "STYLES": "", "CRS": "EPSG:3857",
        "FORMAT": "image/png", "BBOX": coordinate_list(bounds),
        "WIDTH": SIZE[0], "HEIGHT": SIZE[1],
    })


def identify_url(bounds):
    return NOAA_MARITIME_SERVICE + "/MapServer/identifyDatasets?" + urllib.parse.urlencode({
        "mapExtent": coordinate_list(bounds), "insr": "3857", "imageDisplay": f"{SIZE[0]},{SIZE[1]},96",
        "returnGeometry": "false", "full": "true", "outFields": "dsnm,edtn,updn,isdt,uadt,cscl", "f": "json",
    })


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def run(args, log):
    args = [str(arg) for arg in args]
    with log.open("w", encoding="utf-8") as stream:
        print(shlex.join(args), file=stream, flush=True)
        result = subprocess.run(args, stdout=stream, stderr=subprocess.STDOUT, timeout=360, check=False)
    text = log.read_text(encoding="utf-8")
    if result.returncode:
        raise RuntimeError(f"Command failed with status {result.returncode}\n{text}")
    return text


def download(url, path, log):
    run(["curl", "--fail", "--location", "--silent", "--show-error", "--retry", "3", "--retry-max-time", "120",
         "--connect-timeout", "15", "--max-time", "45", "--output", path, url], log)


def read_png(path):
    with Image.open(path) as image:
        if image.format != "PNG" or image.size != SIZE:
            raise RuntimeError(f"{path.name} has {image.format} {image.size}, expected PNG {SIZE}")
        rgb = image.convert("RGB")
    if all(low == high for low, high in rgb.getextrema()):
        raise RuntimeError(f"{path.name} is blank")
    return rgb


def capture(viewer, path, log_path, cells, args):
    log = run([*viewer, "--portrayal", "native", "--size", f"{SIZE[0]}x{SIZE[1]}",
               "--snapshot", path, *args], log_path)
    if f"Ready with {cells} ENC cell(s)" not in log or "Saved Vulkan snapshot" not in log:
        raise RuntimeError(f"Expected {cells} ENC cells and a Vulkan snapshot in {log_path}")
    if re.search(r"Validation Error|VUID-[^ ]+|SYNC-HAZARD", log):
        raise RuntimeError(f"Vulkan validation reported a problem in {log_path}")
    return read_png(path), log


def snapshot_bounds(log, expected):
    matches = re.findall(r"^Snapshot EPSG:3857 extent ([^\n]+)$", log, flags=re.MULTILINE)
    if len(matches) != 1:
        raise RuntimeError("The native snapshot did not report exactly one EPSG:3857 extent")
    actual = tuple(float(value) for value in matches[0].split(","))
    if len(actual) != 4 or any(not math.isclose(a, b, rel_tol=0, abs_tol=1e-4) for a, b in zip(actual, expected)):
        raise RuntimeError(f"Expected native snapshot extent {expected}, got {actual}")
    return actual


def visible_noaa_cells(identification):
    datasets = json.loads(identification.read_text(encoding="utf-8"))["charts"]
    cell_data = {}
    for entry in datasets:
        if entry["visible"] is not True:
            continue
        dsid = entry["dsid"]
        name = dsid["dsnm"]["value"]
        if not re.fullmatch(r"US[1-6][A-Z0-9]{5}\.000", name):
            raise RuntimeError(f"Unexpected visible NOAA dataset name {name}")
        cell_data[name.removesuffix(".000")] = {field: dsid[field]["value"] for field in dsid if field != "description"}
    if not cell_data:
        raise RuntimeError(f"NOAA identifies no visible ENC datasets for {identification.name}")
    return cell_data


def compose(area, native, reference, bbox, reference_url, output):
    edge, gap, header = 18, 18, 88
    sheet = Image.new("RGB", (SIZE[0] * 2 + edge * 2 + gap, SIZE[1] + header + edge), "#f3f6f7")
    draw = ImageDraw.Draw(sheet)
    title_font = ImageFont.truetype("DejaVuSans-Bold.ttf", 28)
    label_font = ImageFont.truetype("DejaVuSans.ttf", 20)
    draw.text((edge, 11), area.title, font=title_font, fill="#182f3d")
    for index, (title, panel) in enumerate((("Experiment 3 native Vulkan", native), ("NOAA ENC Viewer", reference))):
        x = edge + index * (SIZE[0] + gap)
        draw.text((x, 53), title, font=label_font, fill="#182f3d")
        sheet.paste(panel, (x, header))
    metadata = PngImagePlugin.PngInfo()
    metadata.add_text("CRS", "EPSG:3857")
    metadata.add_text("BBOX", coordinate_list(bbox))
    metadata.add_text("Reference", reference_url)
    sheet.save(output, pnginfo=metadata)


def compare_area(area, viewer, cache, output):
    print(f"Capturing {area.title}", flush=True)
    native_path = output / "noaa" / f"{area.name}-native.png"
    reference_path = output / "noaa" / f"{area.name}-noaa.png"
    comparison_path = output / "noaa" / f"{area.name}-comparison.png"
    requested_bbox, lonlat = area.viewport()
    identification = output / "noaa" / f"{area.name}-datasets.json"
    dataset_url = identify_url(requested_bbox)
    download(dataset_url, identification, output / "logs" / f"{area.name}-datasets.log")
    cells = visible_noaa_cells(identification)
    args = ["--view", coordinate_list(lonlat), *NOAA_COMPARISON_PROFILE]
    for cell in cells:
        args.extend(["--cell", cell])
    native, log = capture(viewer, native_path, output / "logs" / f"{area.name}-vulkan.log", len(cells), args)
    plot_bbox = snapshot_bounds(log, requested_bbox)
    url = getmap_url(plot_bbox)
    download(url, reference_path, output / "logs" / f"{area.name}-noaa.log")
    reference = read_png(reference_path)
    if ImageChops.difference(native, reference).getbbox() is None:
        raise RuntimeError(f"{area.title} native and NOAA images are identical")
    compose(area, native, reference, plot_bbox, url, comparison_path)
    return {
        "id": area.name, "title": area.title, "crs": "EPSG:3857", "image_size": SIZE,
        "view_lonlat": lonlat, "bbox_epsg_3857": plot_bbox,
        "native_profile": NOAA_COMPARISON_PROFILE,
        "projected_metres_per_pixel": area.projected_metres_per_pixel,
        "noaa_identify_datasets_url": dataset_url, "noaa_datasets": str(identification.relative_to(output)),
        "noaa_getmap_url": url, "retrieved_utc": datetime.now(timezone.utc).isoformat(),
        "native": {"path": str(native_path.relative_to(output)), "sha256": sha256(native_path)},
        "noaa": {"path": str(reference_path.relative_to(output)), "sha256": sha256(reference_path)},
        "comparison": str(comparison_path.relative_to(output)),
        "cells": [{"id": cell, "zip_sha256": sha256(cache / "noaa" / f"{cell}.zip"), "noaa_service_dsid": dsid}
                  for cell, dsid in cells.items()],
    }


def check_chart_update_strokes(image):
    # The fixed AA5C1AB2 viewport has two magenta connecting strokes over area fills.
    # Sample columns between their endpoint markers so isolated marks cannot pass.
    for top, bottom in ((482, 507), (654, 680)):
        stroke_columns = set()
        crop = image.crop((450, top, 620, bottom))
        for index, (red, green, blue) in enumerate(crop.getdata()):
            if red > 130 and min(red, blue) > green + 35:
                stroke_columns.add(index % crop.width)
        if len(stroke_columns) < 60:
            raise RuntimeError("AA5C1AB2 has a missing or obscured chart update stroke")


def chart1_cells(archive, viewer, cache, output):
    if sha256(archive) != CHART1_SHA256:
        raise RuntimeError("The corrected IHO ECDIS Chart 1 fixture failed SHA-256 verification")
    results = []
    with zipfile.ZipFile(archive) as source:
        cells = [path for path in source.namelist() if path.endswith(".000")]
        if len(cells) != 14 or len(set(cells)) != 14:
            raise RuntimeError("Expected 14 S-57 cells in the corrected Chart 1 fixture")
        (output / "chart1" / "source-readme.txt").write_text(
            source.read("ENC_ROOT/README.TXT").decode("cp1252").replace("\r\n", "\n"), encoding="utf-8",
        )

        fixture = cache / "iho-chart1-2022" / CHART1_SHA256[:16]
        fixture.mkdir(parents=True, exist_ok=True)
        for cell, (title, settings) in CHART1_PANELS.items():
            print(f"Capturing Chart 1 {cell}", flush=True)
            target = output / "chart1" / f"{cell}.png"
            member = f"ENC_ROOT/{cell}.000"
            content = source.read(member)
            cell_source = fixture / Path(member).name
            if not cell_source.is_file() or cell_source.read_bytes() != content:
                cell_source.write_bytes(content)
            image, log = capture(viewer, target, output / "logs" / f"{cell}-vulkan.log", 1,
                                 ["--offline", *settings, cell_source])
            if cell == "AA5C1AB2":
                check_chart_update_strokes(image)
            if f"Preprocessing {cell}.000" in log:
                stats = re.search(r"S-101 mapped (\d+) points and (\d+) soundings "
                                  r"\((\d+) unsupported points, (\d+) rule errors, (\d+) missing symbols\)", log)
                if stats is None:
                    raise RuntimeError(f"Chart 1 {cell} preprocessing bypassed S-101 portrayal")
                mapped, soundings, *errors = map(int, stats.groups())
                if not mapped or (cell == "AA5C1HIO" and not soundings) or any(errors):
                    raise RuntimeError(f"Incomplete S-101 portrayal for Chart 1 {cell}; see its Vulkan log")
            results.append({"id": cell, "title": title, "settings": settings,
                            "member": member, "cell_sha256": sha256(cell_source),
                            "snapshot": str(target.relative_to(output)), "sha256": sha256(target)})
    return results


def write_report(output, viewer, revision, geographic, chart1):
    manifest = {
        "revision": revision, "plotter_sha256": sha256(viewer),
        "capture_backend": "Experiment 3 native Vulkan framebuffer",
        "noaa_comparisons": geographic,
        "iho_chart1": {"source_url": CHART1_URL, "zip_sha256": CHART1_SHA256, "cells": chart1},
    }
    (output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    entries = [f"- [{area['title']}]({area['comparison']})" for area in geographic]
    entries += [f"- [{cell['id']} · {cell['title']}]({cell['snapshot']})" for cell in chart1]
    (output / "summary.md").write_text(
        "## Native ENC snapshots and NOAA references\n\n"
        "The geographic pairs use the same north-up Web Mercator viewport and pixel dimensions. "
        "NOAA images were fetched directly from the ENC Viewer WMS, and its visible dataset list selects the ENC "
        "cells for the native snapshots. The two renderers can differ in portrayal, "
        "display settings, and ENC update timing. This workflow verifies the render inputs and outputs, "
        "and supplies images for visual review.\n\n"
        "The IHO snapshots use representative cells from the corrected 2022 ECDIS Chart 1 fixture.\n\n"
        + "\n".join(entries) + "\n\nThe manifest records source URLs, extents, and checksums.\n",
        encoding="utf-8",
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("viewer", type=Path, help="Built chartplotter executable")
    parser.add_argument("output", type=Path, help="Directory for native snapshots, references and logs")
    parser.add_argument("--cache-dir", type=Path, help="Working ENC source and mesh cache")
    parser.add_argument("--chart1-archive", type=Path, help="Local copy of the pinned corrected Chart 1 ZIP")
    parser.add_argument("--catalogue", type=Path, help="Local copy of the pinned S-101 portrayal catalogue")
    parser.add_argument("--revision", default=os.environ.get("GITHUB_SHA", "Unspecified"))
    args = parser.parse_args()

    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if any(output.iterdir()):
        parser.error("use an empty output directory")
    for subdirectory in ("noaa", "chart1", "logs"):
        (output / subdirectory).mkdir(parents=True, exist_ok=True)
    viewer = args.viewer.resolve(strict=True)
    cache = (args.cache_dir or Path.home() / ".cache" / "chartplotter" / "comparison").resolve()
    cache.mkdir(parents=True, exist_ok=True)
    command = [viewer, "--cache-dir", cache]
    if args.catalogue:
        command.extend(["--catalogue", args.catalogue.resolve(strict=True)])
    archive = args.chart1_archive
    if archive is None:
        archive = cache / Path(CHART1_URL).name
        if not archive.is_file() or sha256(archive) != CHART1_SHA256:
            download(CHART1_URL, archive, output / "logs" / "download-chart1.log")
    geographic = [compare_area(area, command, cache, output) for area in AREAS]
    chart1 = chart1_cells(archive.resolve(strict=True), command, cache, output)
    write_report(output, viewer, args.revision, geographic, chart1)


if __name__ == "__main__":
    main()
