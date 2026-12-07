# NOAA ENC Chartplotter

Chart Experiment 3 is a C++20 Vulkan chartplotter for NOAA S-57 Electronic Navigational Charts. It downloads selected cells, preprocesses their geometry into a disk cache, and lets you pan, zoom, rotate, and tilt the chart. It targets Debian 13 Trixie on PCs and 64-bit Raspberry Pi 4 and 5 desktops.

## Install on Debian 13 Trixie

Download the `.deb` for `amd64` or `arm64` from the [latest GitHub release](https://github.com/bareboat-necessities/chart-experiment3/releases/latest). Use `dpkg --print-architecture` to check which package matches your system. Install the downloaded file with `apt`, then run `chartplotter`.

```sh
sudo apt install ./chart-experiment3_*_$(dpkg --print-architecture).deb
chartplotter
```

The release workflow builds and installs both packages in Debian Trixie, then runs the chart loading and Vulkan smoke tests. Successful builds on `main` publish the two `.deb` files and their SHA-256 checksums as release assets.

## Build and run

```sh
sudo apt update
sudo apt install build-essential ca-certificates cmake fonts-dejavu-core git glslang-tools ninja-build pkg-config \
  libarchive-dev libcairo2-dev libcurl4-openssl-dev libgdal-dev libgeos-dev liblua5.4-dev libpng-dev librsvg2-dev \
  libsdl2-dev libssl-dev libvulkan-dev libxml2-dev \
  mesa-vulkan-drivers vulkan-tools zlib1g-dev

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/chartplotter
```

The default cell is `US5NYCBG` in New York Lower Bay. Run the plotter from an X11 or Wayland desktop. On a Raspberry Pi, `vulkaninfo --summary` should show the Broadcom V3DV driver. On a PC, use the Vulkan driver for your GPU. See [Mesa’s Raspberry Pi driver documentation](https://docs.mesa3d.org/drivers/v3d.html).

CMake fetches the pinned Experiment 1 and Experiment 2 sources at configure time. For an offline build, check out the two revisions named in CMakeLists.txt and pass `-DFETCHCONTENT_SOURCE_DIR_EXPERIMENT1=/path/to/chart-experiment1` and `-DFETCHCONTENT_SOURCE_DIR_EXPERIMENT2=/path/to/chart-experiment2`.

To install the plotter locally, run `cmake --install build --prefix "$HOME/.local"`. Its shaders are compiled into the executable.

| Control | Action |
| --- | --- |
| One-finger drag or left mouse drag | Pan |
| Two-finger pinch | Zoom around the center of the gesture |
| Mouse wheel | Zoom around the pointer |
| Right mouse drag or three-finger drag | Move horizontally to rotate and vertically to tilt. Drag up to increase tilt. |
| `Q` / `E` | Rotate the chart counterclockwise or clockwise by 15°. |
| `W` / `S` | Increase or decrease tilt by 5°. |
| `R` | Reset rotation and tilt to level north-up. |
| Arrow keys | Pan |
| `+` / `-` | Zoom around the center of the view |
| `Home` | Return to the starting view, including its orientation |
| `F11` | Toggle fullscreen |
| `Esc` | Exit |

## Choose charts and prepare the cache

```sh
# Open a New York Harbor area while its NOAA cells download and prepare in the background.
./build/chartplotter --area=-74.04,40.68,-73.99,40.71

# Reopen the same prepared area with no internet connection.
./build/chartplotter --area=-74.04,40.68,-73.99,40.71 --offline

# Download and open a Boston Harbor cell.
./build/chartplotter --cell US5BOSCD

# Combine a New York Harbor overview with local detail.
./build/chartplotter --cell US4NY1AQ --cell US5NYCBG --cell US5NYCDG

# Import a downloaded exchange-set ZIP, a cell, or a directory of cells.
./build/chartplotter /path/to/NOAA-charts.zip
./build/chartplotter /path/to/US5BOSCD.000
./build/chartplotter /path/to/ENC_ROOT

# Download and preprocess on a machine without a display.
./build/chartplotter --cell US5BOSCD --prepare-only

# Open the prepared chart with no network connection.
./build/chartplotter --cell US5BOSCD --offline

# Fetch the latest available edition and updates, then warm its cache.
./build/chartplotter --cell US5BOSCD --refresh --prepare-only
```

`--area` takes west, south, east and north in decimal degrees. The viewer looks up overlapping cell coverage in the NOAA product catalog and starts fitted to that box. Charts appear as they finish preparing, and you can pan or zoom during loading. The catalog and finished cells remain cached if you close the window during preparation. Add `--prepare-only` to cache an area without a desktop, or `--refresh` to fetch a fresh catalog and chart updates. `--refresh` asks the server whether each cached file has changed and downloads only those that have, so unchanged cells keep their prepared meshes. An interrupted cell download or refresh resumes where it stopped on the next run.

While navigating NOAA charts, the viewer loads ENC cells for the current view and zoom first. It then downloads and prepares cells whose coverage comes within 200 nautical miles of the view center, nearest first. Cells ahead of the direction of travel, and in the scale band you are zooming toward, rank closer. Moving to a new view reprioritizes the queues. Once the view has been still for a moment, downloads and preparation for cells that have left it stop, and visible cells appear as soon as each is ready. Downloaded ZIPs and prepared meshes remain on disk for later visits.

Prepared charts stay in memory after you move away, up to an eighth of physical memory, between 64 MiB and 1 GiB. Beyond that, the charts shown longest ago are released first. They reload from the disk cache when you return.

Launch without `--area`, `--cell`, `--view`, or a local input to restore the last native NOAA view, including zoom, rotation, and tilt. `--offline` reopens its cached cells and prepared meshes. Supplied chart locations override the saved view. Local-only imports and batch snapshots use the supplied inputs.

Use `--rotation DEGREES` for the initial clockwise chart angle and `--tilt DEGREES` for the initial tilt from overhead (0–80°).

## Shaded terrain and sea floor

Tilt past 60° to see three-dimensional shaded relief. The relief view keeps selected names of places such as islands, harbors, and channels. At 4 ground metres per pixel or closer, it shows buoys that fit around other buoys and the selected names. Return to 60° or lower to display soundings, navigation lines, lights, and the full chart symbology.

The relief mesh follows the finest loaded ENC land and water polygons, including small islands and enclosed water. The two surfaces meet at zero display elevation along their shared charted shoreline. Charted drying areas use the seabed colors at their charted heights. Elevation rasters supply inland heights, with finer USGS 3DEP data where available. Land elevation is exaggerated 2× and depth 12×.

ENC soundings, depth contours, and known shoal depths constrain the seabed at their charted positions. In overlapping charts, the larger-scale ENC takes precedence. NOAA ETOPO fills gaps and guides the shape between charted depths to soften interpolation ridges. The shoreline's zero height is a display reference. Soundings retain their charted values. [NOAA ETOPO 2022](https://www.ncei.noaa.gov/products/etopo-global-relief-model) · [USGS 3DEP](https://www.usgs.gov/3d-elevation-program)

The relief queue downloads tiles for the visible view first, then nearby tiles by distance within `--prefetch-nm`. ENC downloads take priority. Relief preparation can use visible ENC sources already on disk while nearby downloads continue. Each relief host has one active transfer at a time. Downloaded elevation grids, prepared ENC terrain and finished relief meshes are cached for offline use. A relief tile whose inputs are unchanged reloads from its cached mesh. NOAA archives, local exchange-set ZIPs, and loose ENC cells all supply detail. The optional NOAA raster portrayal applies through 60°.

```sh
chartplotter --cell US5BOSCD --rotation 35 --tilt 75
chartplotter --cell US5BOSCD --rotation 35 --tilt 75 --prepare-only
```

## Chart portrayal

By default, the chartplotter downloads NOAA ENC cells, prepares their vector geometry locally, and draws it with Vulkan. Local S-57 imports use the same renderer. `--offline` opens downloaded cells and prepared charts from the cache.

Pass `--portrayal noaa` to opt into rendered images from the [NOAA ENC Viewer](https://nauticalcharts.noaa.gov/data/gis-data-and-services.html#enc-display-services). The chartplotter requests these images after the view settles, overlays them on the vector chart, and caches them by extent and pixel dimensions. Each image extends a quarter of the view beyond every edge at the view's exact scale, so pans within that margin need no new request. NOAA's S-52 symbols and text depend on scale, so a zoom requests a new image. With `--offline --portrayal noaa`, a cached image can be reopened with the same view and window size.

Use `--prepare-only --portrayal noaa --size 1280x800` to cache the first official view without opening a window. Open later with the same chart selection and size to reuse it.

The native renderer builds the [Experiment 2 portrayal engine at revision `6903c13`](https://github.com/bareboat-necessities/chart-experiment2/commit/6903c1394c865ce932f063c7910ad3a4119e151c). The signed IHO S-101 2.1.0 catalogue is downloaded and its hash verified on first use. The first use also compiles the catalogue's Lua rules to bytecode and stores them, with its patterns and palettes, in a prepared bundle in the cache. Later runs read the bundle and do not open the catalogue ZIP again. Pass `--catalogue /path/to/Signed101_PC_2.1.0.zip` to prepare with a local copy. Once the default catalogue and charts are cached, native views run offline. Selecting explicit native portrayal or custom portrayal settings requires the catalogue.

To make the one catalogue download and all preparation happen up front, run:

```sh
./build/chartplotter --prepare-catalogue
```

It downloads the catalogue if needed, compiles its rules and builds the symbol atlas for every palette, then exits. After that, portrayal needs no network access, for any palette. Add `--offline` to prepare from a catalogue already in the cache, or `--catalogue FILE` to prepare from a local copy.

| Setting | Effect |
| --- | --- |
| `--palette day\|dusk\|night` | Select the IHO palette. |
| `--symbols traditional\|simplified` | Select buoy and beacon artwork. Traditional is the default. |
| `--label-scale PERCENT` | Bring chart text in at closer zoom levels. Defaults to 100. Use 50 for half the normal scale denominator or 0 to hide atlas text. |
| `--soundings on\|off` | Show depth soundings. Defaults to on. |
| `--boundaries symbolized\|plain` | Select the area boundary style. |
| `--safety-depth M` and `--safety-contour M` | Set the sounding and contour thresholds. |
| `--shallow-contour M`, `--deep-contour M` and `--depth-shades 2\|4` | Set the depth shading. |
| `--shallow-pattern on\|off`, `--contour-labels on\|off` and `--data-quality on\|off` | Select chart overlays. |
| `--shallow-water-dangers on\|off` | Use isolated-danger symbols for hazards in shallow water. |
| `--date-range YYYY-MM-DD,YYYY-MM-DD` | Show date-dependent features active in the inclusive range. |

For a local symbology fixture, open the IHO [corrected S-57 ECDIS Chart 1 archive](https://iho.int/en/encwg7-2022-0), or select one cell from it. Chart 1 uses its own default safety settings and traditional symbols. Use `--date-range 2014-08-27,2014-08-27` with the display panel and `--shallow-water-dangers on` with the topmarks panel when checking the IHO examples.

Keep `.001`, `.002` and other update files beside their `.000` base cell when importing extracted data. GDAL applies available updates during preprocessing. Select cell IDs from the [NOAA individual ENC list](https://charts.noaa.gov/ENCs/ENCsIndv.shtml) or download a ZIP from the [regional download page](https://charts.noaa.gov/ENCs/ENCs.shtml). NOAA publishes the [ENC User Agreement](https://charts.noaa.gov/ENCs/ENC_Agreement.shtml).

For a Raspberry Pi, start with the cells that cover your area. State and district ZIPs can contain hundreds of cells. Memory usage grows with the total size of the decoded chart meshes.

## Performance controls

| Option | Effect |
| --- | --- |
| `--msaa 1\|2\|4` | Limit Vulkan multisampling. The automatic setting uses up to 4 samples for the chart and 1 for steep relief. Set 4 explicitly to retain multisampling in relief. Atlas glyph filtering also works with 1 sample. |
| `--gpu-cache-mib MIB` | Target size of the Vulkan geometry cache. Defaults to 128 MiB. Geometry needed by the current view or in-flight frames can exceed the target. |
| `--present fifo\|mailbox` | Choose Vulkan presentation. The default, `fifo`, shows every frame in order at the display's refresh. `mailbox` shows the newest finished frame at each refresh, which can reduce the lag while dragging but renders frames that are never shown. Falls back to `fifo` when the display does not support it. |
| `--download-jobs COUNT` | Concurrent downloads for missing NOAA cells, from 1 to 8. Defaults to 4. The download queue gives priority to the visible area. |
| `--prepare-jobs COUNT` | Lower the shared CPU worker limit for ENC and relief preparation. By default it uses every logical CPU available to the process except one, with a minimum of one worker. |
| `--prefetch-nm RADIUS` | Radius for nearby ENC and relief downloads. Defaults to 200 NM. Set 0 to fetch only the visible area. |
| `--profile` | Report the preparation worker count, average and slowest Vulkan frame times and draw counts, peak geometry, staging and multisample allocations, and the device wait time at shutdown. Reports GPU render time when the queue supports timestamps. |

For example, to benchmark a cached area at a fixed window size:

```sh
chartplotter --offline --cell US5BOSCD --size 1280x800 --frames 120 --profile
```

HTTP compression is requested whenever the server supports it. NOAA ENC ZIP archives already contain compressed data.

Chart sources and prepared data are stored under `$XDG_CACHE_HOME/chartplotter` or `~/.cache/chartplotter`. Use `--cache-dir DIR` to choose a location. Keep the same directory when reopening a chart offline. Use `--size WIDTHxHEIGHT` to set the initial window size.

## PNG snapshots

`--snapshot` writes a PNG of the fitted Vulkan view after chart loading finishes and then exits. For example, render an overview cell directly from its S-57 vectors:

```sh
./build/chartplotter --cell US1GLBCF --portrayal native --size 1600x1000 --snapshot US1GLBCF.png
```

Use `--view WEST,SOUTH,EAST,NORTH` with explicit cells or imports to frame a controlled comparison without the normal fit margin. The snapshot log reports the axis-aligned EPSG:3857 bounds of the visible chart. With mismatched aspect ratios the viewer expands the footprint to fit the requested area.

Use `xvfb-run -a` on a machine without a desktop. The [NOAA US1 overview renders workflow](.github/workflows/noaa-us1-render.yml) reads NOAA’s individual ENC catalog on each run and renders every listed `US1*` ZIP. Its artifact contains a PNG per cell, a contact sheet, and the source catalog metadata. NOAA’s canceled cells are listed as historical and grouped under `withdrawn/`.

## Compare native and NOAA portrayal

The [native portrayal comparison workflow](https://github.com/bareboat-necessities/chart-experiment3/actions/workflows/native-portrayal-comparison.yml) rerenders the three views after each push to `main` and refreshes the images here after the render checks pass. Each comparison frames the same area at the same resolution, with Experiment 3's Vulkan render on the left and NOAA's S-52 ENC Viewer image on the right. The [source manifest](https://github.com/bareboat-necessities/chart-experiment3/blob/chart-comparisons/manifest.json) records the view extents, data sources, and code revision. Workflow artifacts also include both original images and IHO Chart 1 snapshots.

The shared portrayal engine places encoded channel, anchorage, lighthouse, island and bridge names. It tries nearby positions when names collide with navigation marks or soundings and respects the source `SCAMIN` limits. Long fairways can repeat their names along the channel. Colour values, light-circle dimensions, symbol artwork and label placement can differ between the two portrayal catalogues. A neighboring ENC cell can still obscure part of a label that crosses the cell boundary.

### Boston Outer Harbor

![Boston Outer Harbor, Experiment 3 Vulkan and NOAA ENC Viewer](https://raw.githubusercontent.com/bareboat-necessities/chart-experiment3/chart-comparisons/noaa/boston-outer-harbor-comparison.png)

### New York Harbor

![New York Harbor, Experiment 3 Vulkan and NOAA ENC Viewer](https://raw.githubusercontent.com/bareboat-necessities/chart-experiment3/chart-comparisons/noaa/new-york-harbor-comparison.png)

### Golden Gate

![Golden Gate, Experiment 3 Vulkan and NOAA ENC Viewer](https://raw.githubusercontent.com/bareboat-necessities/chart-experiment3/chart-comparisons/noaa/golden-gate-comparison.png)

## How it works

Preprocessing reads S-57 features and updates, converts their attributes for the S-101 Lua rules, and batches the resulting areas, lines and atlas symbols into local Web Mercator tiles. A shared texture holds catalogue symbols, proportional chart text and sounding digits. The Vulkan renderer culls tiles against the view, uploads visible geometry as needed and redraws on demand. The mesh cache is keyed by the source data, atlas and portrayal settings.

Native views include encoded island and waterway names, light characteristics, fog signal marks and codes, channel and route line styles, quality overlays and isolated-danger symbols. Vulkan multisampling smooths light circles and other narrow geometry on supported devices. A cached official NOAA view remains available through the NOAA portrayal mode. Use an approved navigation system for navigation.
