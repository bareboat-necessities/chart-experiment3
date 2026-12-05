#!/usr/bin/env bash
set -euo pipefail

plotter=$(realpath "${1:?usage: native_navigation.sh PLOTTER SEED_CACHE [--offline]}")
seed=$(realpath "${2:?pass a cache with US5BOSCD.zip and the IHO catalogue}")
options=()
if [[ ${3:-} == --offline ]]; then
    options+=(--offline)
elif [[ $# -gt 2 ]]; then
    printf '%s\n' 'Expected --offline or no third argument.' >&2
    exit 1
fi

work=$(mktemp -d)
cache="$work/cache"
log="$work/plotter.log"
plotter_pid=
cleanup() {
    local status=$?
    if [[ -n "$plotter_pid" ]]; then
        kill "$plotter_pid" 2>/dev/null || true
        wait "$plotter_pid" 2>/dev/null || true
    fi
    if (( status != 0 )) && [[ -f "$log" ]]; then
        cat "$log" >&2
    fi
    rm -rf -- "$work"
}
trap cleanup EXIT

mkdir -p "$cache/noaa" "$cache/portrayal"
cp "$seed/noaa/US5BOSCD.zip" "$cache/noaa/"
cp -a "$seed/portrayal/." "$cache/portrayal/"
if [[ ${3:-} == --offline ]]; then
    cp "$seed/noaa/US5BOSCE.zip" "$seed/noaa/US5BOSCF.zip" "$cache/noaa/"
fi
cat > "$cache/noaa/catalog-v1.txt" <<'EOF'
NOAA-ENC-COVERAGE-1 3
US5BOSCD -71.025 42.300 -70.950 42.375
US5BOSCE -70.950 42.300 -70.875 42.375
US5BOSCF -70.875 42.300 -70.800 42.375
EOF

wait_for() {
    local expected=$1 deadline=$((SECONDS + 70))
    shift
    until "$@"; do
        if (( SECONDS >= deadline )) || ! kill -0 "$plotter_pid" 2>/dev/null; then
            printf 'Chartplotter did not report %s\n' "$expected" >&2
            return 1
        fi
        sleep 0.1
    done
}

wait_for_chart() {
    wait_for "$1" grep -Fq "$1" "$log"
}

cell_prepared() {
    [[ -s "$cache/noaa/$1.zip" ]] && compgen -G "$cache/meshes/*/*/noaa-$1-*.mesh" >/dev/null
}

cache_fingerprints() (
    shopt -s nullglob
    for cell in US5BOSCD US5BOSCE US5BOSCF; do
        meshes=("$cache"/meshes/*/*/noaa-"$cell"-*.mesh)
        (( ${#meshes[@]} != 0 )) || return 1
        sha256sum "$cache/noaa/$cell.zip" "${meshes[@]}"
    done
)

read_view_title() {
    local candidate
    candidate=$(xdotool getwindowname "$window") || return 1
    [[ $candidate == 'NOAA ENC Chartplotter | '*" m/px" ]] || return 1
    view_title=$candidate
}

close_plotter() {
    xdotool key Escape
    local deadline=$((SECONDS + 10))
    while kill -0 "$plotter_pid" 2>/dev/null; do
        if (( SECONDS >= deadline )); then
            printf '%s\n' 'Chartplotter did not close after Escape.' >&2
            return 1
        fi
        sleep 0.1
    done
    wait "$plotter_pid"
    plotter_pid=
    if grep -Eq 'Validation Error|VUID-[^ ]+|SYNC-HAZARD' "$log"; then
        return 1
    fi
}

: > "$log"
"$plotter" --portrayal native --area=-71.017,42.329,-70.997,42.339 --size 640x400 \
    --cache-dir "$cache" "${options[@]}" > "$log" 2>&1 &
plotter_pid=$!
wait_for_chart 'Ready with 1 ENC cell(s)'
if [[ ${3:-} != --offline ]]; then
    wait_for 'a prepared US5BOSCE archive and mesh' cell_prepared US5BOSCE
    wait_for 'a prepared US5BOSCF archive and mesh' cell_prepared US5BOSCF
    printf '%s\n' 'Neighboring NOAA ENC archives and meshes were cached before moving.'
fi
if grep -Eq 'Ready with [23] ENC cell\(s\)' "$log"; then
    printf '%s\n' 'Prewarming attached a neighboring cell to the renderer.' >&2
    exit 1
fi

window=$(timeout 10s xdotool search --sync --limit 1 --onlyvisible --name '^NOAA ENC Chartplotter')
xdotool windowfocus --sync "$window"

# Drag east until the viewport straddles the -70.950 seam.
for (( drag=0; drag<3; ++drag )); do
    xdotool mousemove --sync --window "$window" 580 200 mousedown 1
    xdotool mousemove --sync --window "$window" 100 200 mouseup 1
done
wait_for_chart 'Ready with 2 ENC cell(s)'
cell_prepared US5BOSCE
if grep -Fq 'Ready with 3 ENC cell(s)' "$log"; then
    printf '%s\n' 'The eastern cell loaded before the viewport zoomed out.' >&2
    exit 1
fi
wait_for 'the settled view before zooming' read_view_title
before_zoom_title=$view_title

# Widen the view around its western edge so the viewport reaches the next seam.
xdotool mousemove --window "$window" 32 200 click --repeat 9 --delay 35 5
wait_for_chart 'Ready with 3 ENC cell(s)'
cell_prepared US5BOSCF
test ! -e "$cache/noaa-raster-v1"

zoom_changed() { read_view_title && [[ $view_title != "$before_zoom_title" ]]; }
wait_for 'the settled zoomed view' zoom_changed
saved_view_title=$view_title
close_plotter
cache_fingerprints > "$work/before-restart"

# The saved chart IDs must be sufficient to reopen the prepared view without the index.
mv "$cache/noaa/catalog-v1.txt" "$work/catalog-v1.txt"
log="$work/restart.log"
: > "$log"
"$plotter" --portrayal native --offline --size 640x400 --cache-dir "$cache" > "$log" 2>&1 &
plotter_pid=$!
wait_for_chart 'Ready with 3 ENC cell(s)'
window=$(timeout 10s xdotool search --sync --limit 1 --onlyvisible --name '^NOAA ENC Chartplotter')
xdotool windowfocus --sync "$window"
view_restored() { read_view_title && [[ $view_title == "$saved_view_title" ]]; }
wait_for 'the previous view scale after restart' view_restored
close_plotter
if grep -Fq 'Preprocessing ' "$log"; then
    printf '%s\n' 'Chartplotter rebuilt a prepared ENC mesh after restarting.' >&2
    exit 1
fi
cache_fingerprints > "$work/after-restart"
cmp "$work/before-restart" "$work/after-restart"
test ! -e "$cache/noaa-raster-v1"

# Simulate an upgrade from a version that cached charts before saving views.
fallback="$work/cache-without-view"
mkdir -p "$fallback/noaa"
cp -a "$cache/portrayal" "$cache/meshes" "$fallback/"
cp -a "$cache/noaa/"US5BOSC{D,E,F}.zip "$fallback/noaa/"
log="$work/cached-start.log"
: > "$log"
"$plotter" --portrayal native --offline --size 640x400 --cache-dir "$fallback" > "$log" 2>&1 &
plotter_pid=$!
wait_for 'cached ENC cells at startup' grep -Eq 'Ready with [123] ENC cell\(s\)' "$log"
window=$(timeout 10s xdotool search --sync --limit 1 --onlyvisible --name '^NOAA ENC Chartplotter')
xdotool windowfocus --sync "$window"
view_on_cached_chart() {
    read_view_title || return 1
    local scale=${view_title#* | }
    LC_ALL=C awk -v scale="${scale% m/px}" 'BEGIN { exit !(scale > 0 && scale < 100) }'
}
wait_for 'a chart-scale view of the cached harbor' view_on_cached_chart
close_plotter
if grep -Eq 'Preprocessing |No downloaded NOAA cell available offline for US5NYCBG' "$log"; then
    printf '%s\n' 'Chartplotter ignored its prepared charts on an offline launch with no saved view.' >&2
    exit 1
fi
test ! -e "$fallback/noaa-raster-v1"
printf '%s\n' 'Native chartplotter reused prepared ENC coverage in both offline startup cases.'
