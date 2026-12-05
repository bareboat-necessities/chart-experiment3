#!/usr/bin/env python3
"""List NOAA's active US1 ENC downloads and describe the source catalog."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
from html.parser import HTMLParser
import json
import math
from pathlib import Path
import re
import sys
import time
from urllib.error import HTTPError, URLError
from urllib.parse import urljoin, urlsplit
from urllib.request import Request, urlopen
from xml.etree import ElementTree

SOURCE = "https://www.charts.noaa.gov/ENCs/ENCsIndv.shtml"
CELL_ID = re.compile(r"US1[A-Z0-9]{5}")
NOAA_HOSTS = {"charts.noaa.gov", "www.charts.noaa.gov"}
GML = "{http://www.opengis.net/gml/3.2}"
GMD = "{http://www.isotc211.org/2005/gmd}"
GCO = "{http://www.isotc211.org/2005/gco}"


def download(url, limit):
    headers = {"User-Agent": "chart-experiment3 NOAA ENC catalog (+https://github.com/bareboat-necessities/chart-experiment3)"}
    for attempt in range(3):
        try:
            with urlopen(Request(url, headers=headers), timeout=25) as response:
                final = urlsplit(response.geturl())
                if final.scheme != "https" or final.netloc not in NOAA_HOSTS:
                    raise ValueError(f"Unexpected NOAA file redirect to {response.geturl()}")
                content = response.read(limit + 1)
                if len(content) > limit:
                    raise ValueError(f"NOAA file exceeds {limit} bytes: {url}")
                return content
        except HTTPError as error:
            if attempt == 2 or error.code not in (429, 500, 502, 503, 504):
                raise
        except (URLError, TimeoutError, ConnectionError):
            if attempt == 2:
                raise
        time.sleep(2 ** attempt)


class CatalogRows(HTMLParser):
    def __init__(self):
        super().__init__()
        self._open_rows = []
        self.cells = {}

    def handle_starttag(self, tag, attrs):
        if tag == "tr":
            self._open_rows.append([])
        elif self._open_rows:
            row = self._open_rows[-1]
            if tag in ("td", "th"):
                row.append(("", []))
            elif tag == "a" and row:
                href = dict(attrs).get("href")
                if href is not None:
                    row[-1][1].append(href)

    def handle_data(self, data):
        if self._open_rows and self._open_rows[-1]:
            row = self._open_rows[-1]
            text, links = row[-1]
            row[-1] = (text + data, links)

    def handle_endtag(self, tag):
        if tag == "tr" and self._open_rows:
            self.record(self._open_rows.pop())

    def record(self, row):
        if len(row) < 2:
            return
        cell_id = row[1][0].strip()
        if not CELL_ID.fullmatch(cell_id):
            return
        if len(row) != 9:
            raise ValueError(f"Unexpected number of catalog columns for {cell_id}")

        status = row[0][0].strip().lower()
        if status == "cxl":
            status = "cancelled"
        elif status.isascii() and status.isdecimal() and int(status) > 0:
            status = "active"
        else:
            raise ValueError(f"Unexpected status for {cell_id}: {status}")
        if cell_id in self.cells:
            raise ValueError(f"Duplicate NOAA catalog entry: {cell_id}")

        def relevant_link(index, filename):
            for href in row[index][1]:
                url = urljoin(SOURCE, href)
                parsed = urlsplit(url)
                if (parsed.scheme == "https" and parsed.netloc in NOAA_HOSTS
                        and parsed.path == f"/ENCs/{filename}"
                        and not parsed.query and not parsed.fragment):
                    return url
            raise ValueError(f"No official NOAA link for {filename}")

        self.cells[cell_id] = {
            "id": cell_id,
            "status": status,
            "render_path": f"withdrawn/{cell_id}.png" if status == "cancelled" else f"{cell_id}.png",
            "zip_url": relevant_link(1, cell_id + ".zip"),
            "metadata_url": relevant_link(2, cell_id + "_19115.xml"),
            "edition": int(row[3][0].strip()),
            "update_application_date": datetime.strptime(row[4][0].strip(), "%m/%d/%Y").date().isoformat(),
            "update_number": int(row[5][0].strip()),
            "issue_date": datetime.strptime(row[6][0].strip(), "%m/%d/%Y").date().isoformat(),
            # NOAA's catalog footnote specifies Coordinated Universal Time.
            "zip_timestamp": datetime.strptime(row[7][0].strip(), "%m/%d/%Y %H:%M:%S").isoformat() + "Z",
        }


def load_catalog(html):
    parser = CatalogRows()
    parser.feed(html)
    parser.close()
    cells = sorted(parser.cells.values(), key=lambda cell: cell["id"])
    if not cells:
        raise ValueError("NOAA's catalog returned no US1 ENC downloads.")
    return cells


def add_coverage(cell):
    root = ElementTree.fromstring(download(cell["metadata_url"], 1024 * 1024))
    identification = root.find(f"{GMD}identificationInfo/{GMD}MD_DataIdentification")
    if identification is None:
        raise ValueError(f"NOAA metadata lacks an identification record for {cell['id']}")
    citation = identification.find(f"{GMD}citation/{GMD}CI_Citation")
    if citation is None or citation.findtext(f"{GMD}title/{GCO}CharacterString") != cell["id"]:
        raise ValueError(f"NOAA metadata cell ID does not match {cell['id']}")

    bounds = []
    for ring in identification.findall(f".//{GML}exterior/{GML}LinearRing"):
        coordinates = []
        for node in ring:
            if node.tag in (GML + "pos", GML + "posList"):
                coordinates.extend(map(float, (node.text or "").split()))
        if len(coordinates) < 8 or len(coordinates) % 2:
            raise ValueError(f"Invalid NOAA coverage ring for {cell['id']}")
        latitude = coordinates[::2]
        raw_longitude = coordinates[1::2]
        if not all(-90 <= value <= 90 for value in latitude) or not all(
            -360 <= value <= 360 for value in raw_longitude
        ):
            raise ValueError(f"Out-of-range NOAA coverage coordinates for {cell['id']}")
        longitude = [raw_longitude[0]]
        for value in raw_longitude[1:]:
            longitude.append(longitude[-1] + math.remainder(value - longitude[-1], 360))
        # A continuous ring keeps its geographic width at the antimeridian.
        bounds.append([min(longitude), min(latitude), max(longitude), max(latitude)])
    if not bounds and cell["status"] == "active":
        raise ValueError(f"NOAA metadata lacks coverage for {cell['id']}")

    title = citation.findtext(f"{GMD}alternateTitle/{GCO}CharacterString", "").strip()
    return {**cell, "title": title or cell["id"], "coverage_bounds": bounds}


def describe_cell(cell):
    try:
        return add_coverage(cell)
    except (OSError, ValueError, ElementTree.ParseError) as error:
        # The ZIP is the source for rendering. An unavailable descriptive XML
        # record cannot prevent producing the chart.
        return {**cell, "title": cell["id"], "coverage_bounds": [], "metadata_error": str(error)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, help="Write the source manifest JSON.")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--list", action="store_true", help="Print active IDs, one per line.")
    group.add_argument("--list-all", action="store_true", help="Print all IDs, including withdrawn cells.")
    args = parser.parse_args()
    try:
        cells = load_catalog(download(SOURCE, 8 * 1024 * 1024).decode("utf-8"))
        retrieved = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        if args.output:
            with ThreadPoolExecutor(max_workers=4) as workers:
                cells = list(workers.map(describe_cell, cells))
            for cell in cells:
                if "metadata_error" in cell:
                    print(f"NOAA metadata for {cell['id']}: {cell['metadata_error']}", file=sys.stderr)
            manifest = {
                "source": SOURCE,
                "retrieved_at_utc": retrieved,
                "coverage_bounds_order": ["west", "south", "east", "north"],
                "coverage_bounds_crs": "EPSG:4326 (continuous longitudes within each ring)",
                "cells": cells,
            }
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        if args.list or args.list_all or not args.output:
            for cell in cells:
                if args.list_all or cell["status"] == "active":
                    print(cell["id"])
    except (OSError, UnicodeError, ValueError, ElementTree.ParseError) as error:
        print(f"NOAA US1 catalog: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
