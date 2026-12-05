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

# Widen the view around its western edge so the viewport reaches the next seam.
xdotool mousemove --window "$window" 32 200 click --repeat 9 --delay 35 5
wait_for_chart 'Ready with 3 ENC cell(s)'
cell_prepared US5BOSCF
test ! -e "$cache/noaa-raster-v1"

xdotool key Escape
deadline=$((SECONDS + 10))
while kill -0 "$plotter_pid" 2>/dev/null; do
    if (( SECONDS >= deadline )); then
        printf '%s\n' 'Chartplotter did not close after Escape.' >&2
        exit 1
    fi
    sleep 0.1
done
wait "$plotter_pid"
plotter_pid=
if grep -Eq 'Validation Error|VUID-[^ ]+|SYNC-HAZARD' "$log"; then
    exit 1
fi
printf '%s\n' 'Native chartplotter rendered neighboring ENC cells after drag and wheel zoom.'
