# NOAA ENC Chartplotter

Chart Experiment 3 is a C++20 Vulkan chartplotter for NOAA S-57 Electronic Navigational Charts. It downloads selected cells, preprocesses their geometry into a disk cache, and opens a north-up chart you can explore using a touchscreen or mouse. It targets Debian 13 Trixie on PCs and 64-bit Raspberry Pi 4 and 5 desktops.

## Build and run

```sh
sudo apt update
sudo apt install build-essential ca-certificates cmake glslang-tools ninja-build pkg-config \
  libarchive-dev libcurl4-openssl-dev libgdal-dev libgeos-dev libsdl2-dev libssl-dev libvulkan-dev libxml2-dev \
  mesa-vulkan-drivers vulkan-tools zlib1g-dev

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/chartplotter
```

The default cell is `US5NYCBG` in New York Lower Bay. Run the plotter from an X11 or Wayland desktop. On a Raspberry Pi, `vulkaninfo --summary` should show the Broadcom V3DV driver. On a PC, use the Vulkan driver for your GPU. See [Mesa’s Raspberry Pi driver documentation](https://docs.mesa3d.org/drivers/v3d.html).

To install the plotter locally, run `cmake --install build --prefix "$HOME/.local"`. Its shaders are compiled into the executable.

| Control | Action |
| --- | --- |
| One-finger drag or left mouse drag | Pan |
| Two-finger pinch | Zoom around the center of the gesture |
| Mouse wheel | Zoom around the pointer |
| Arrow keys | Pan |
| `+` / `-` | Zoom around the center of the view |
| `Home` | Fit the loaded charts in the window |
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

`--area` takes west, south, east and north in decimal degrees. The viewer looks up overlapping cell coverage in the NOAA product catalog and starts fitted to that box. Charts appear as they finish preparing, and you can pan or zoom during loading. The catalog and finished cells remain cached if you close the window during preparation. Add `--prepare-only` to cache an area without a desktop, or `--refresh` to fetch a fresh catalog and chart updates.

Keep `.001`, `.002` and other update files beside their `.000` base cell when importing extracted data. GDAL applies available updates during preprocessing. Select cell IDs from the [NOAA individual ENC list](https://charts.noaa.gov/ENCs/ENCsIndv.shtml) or download a ZIP from the [regional download page](https://charts.noaa.gov/ENCs/ENCs.shtml). NOAA publishes the [ENC User Agreement](https://charts.noaa.gov/ENCs/ENC_Agreement.shtml).

For a Raspberry Pi, start with the cells that cover your area. State and district ZIPs can contain hundreds of cells. Memory usage grows with the total size of the decoded chart meshes.

Chart sources and prepared data are stored under `$XDG_CACHE_HOME/chartplotter` or `~/.cache/chartplotter`. Use `--cache-dir DIR` to choose a location. Keep the same directory when reopening a chart offline. Use `--size WIDTHxHEIGHT` to set the initial window size.

## How it works

Preprocessing reads S-57 features with GDAL, projects them to Web Mercator, and converts chart areas, lines and point marks into Vulkan-ready triangles. Spatial tiles keep coordinates local for precision and let the renderer skip geometry outside the current view. Changes to local sources or their numbered updates invalidate the cached meshes. Downloaded NOAA cells use the last prepared edition until you request `--refresh`. On a warm start the prepared triangles can go straight to Vulkan, and the viewer redraws when the view or window changes.

The basic day portrayal includes land and shorelines, depth areas and contours, soundings, buoys, beacons, lights and hazards such as wrecks and rocks. The plotter follows the NOAA ENC ingestion and cache approach in [Chart Experiment 1](https://github.com/bareboat-necessities/chart-experiment1) and the 2D Vulkan viewer in [Chart Experiment 2](https://github.com/bareboat-necessities/chart-experiment2). Full S-52/S-101 portrayal, GPS integration and route planning are outside its scope. Use an approved navigation system for navigation.
