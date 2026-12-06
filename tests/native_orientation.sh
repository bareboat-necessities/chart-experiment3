#!/usr/bin/env bash
set -euo pipefail

plotter=$(realpath "${1:?usage: native_orientation.sh PLOTTER SEED_CACHE RELIEF_TESTS}")
seed=$(realpath "${2:?pass a cache with US5BOSCD.zip and the IHO catalogue}")
relief_fixture=$(realpath "${3:?pass the relief-tests executable to generate a DEM fixture}")
work=$(mktemp -d)
cache="$work/cache"
plotter_pid=
cleanup() {
    local status=$?
    if [[ -n "$plotter_pid" ]]; then
        kill "$plotter_pid" 2>/dev/null || true
        wait "$plotter_pid" 2>/dev/null || true
    fi
    if (( status != 0 )); then
        cat "$work/"*.log >&2
    fi
    rm -rf -- "$work"
}
trap cleanup EXIT

mkdir -p "$cache/noaa"
cp "$seed/noaa/US5BOSCD.zip" "$cache/noaa/"
cp -a "$seed/portrayal" "$cache/"
cat > "$cache/noaa/catalog-v1.txt" <<'EOF'
NOAA-ENC-COVERAGE-1 1
US5BOSCD -71.025 42.300 -70.950 42.375
EOF

snapshot() {
    local name=$1
    shift
    "$plotter" --offline --cell US5BOSCD --cache-dir "$cache" --size 640x400 --frames 2 \
        --view=-71.016,42.326,-70.973,42.350 --snapshot "$work/$name.png" "$@" \
        > "$work/$name.log" 2>&1
    grep -Fq 'Ready with 1 ENC cell(s)' "$work/$name.log"
    test "$(od -An -N8 -tx1 "$work/$name.png" | tr -d '[:space:]')" = 89504e470d0a1a0a
}

snapshot default
snapshot level --rotation 0 --tilt 0
snapshot rotated --rotation 40
snapshot tilted --tilt 45
cmp "$work/default.png" "$work/level.png"
if cmp -s "$work/default.png" "$work/rotated.png" || cmp -s "$work/default.png" "$work/tilted.png"; then
    printf '%s\n' 'Vulkan rendered the same image after rotation or tilt.' >&2
    exit 1
fi

snapshot without_dem_at_60 --tilt 60
snapshot without_dem_at_80 --tilt 80
"$relief_fixture" --write-boston-dem "$cache"
snapshot with_dem_at_60 --tilt 60
snapshot with_dem_at_80 --tilt 80
cmp "$work/without_dem_at_60.png" "$work/with_dem_at_60.png"
if cmp -s "$work/without_dem_at_80.png" "$work/with_dem_at_80.png"; then
    printf '%s\n' 'A cached elevation model did not affect Vulkan output at 80 degrees.' >&2
    exit 1
fi

if "$plotter" --tilt 80.01 > "$work/out-of-range.log" 2>&1 ||
   ! grep -Fq -- '--tilt requires an angle from 0 to 80 degrees' "$work/out-of-range.log"; then
    printf '%s\n' 'An angle above 80 degrees was accepted.' >&2
    exit 1
fi

wait_for() {
    local description=$1 deadline=$((SECONDS + 20))
    shift
    until "$@"; do
        if (( SECONDS >= deadline )) || ! kill -0 "$plotter_pid" 2>/dev/null; then
            printf 'Chartplotter did not report %s.\n' "$description" >&2
            return 1
        fi
        sleep 0.1
    done
}

open_plotter() {
    local name=$1
    shift
    "$plotter" --offline --size 640x400 --cache-dir "$cache" "$@" > "$work/$name.log" 2>&1 &
    plotter_pid=$!
    wait_for 'the prepared chart' grep -Fq 'Ready with 1 ENC cell(s)' "$work/$name.log"
    window=$(timeout 10s xdotool search --sync --limit 1 --onlyvisible --name '^NOAA ENC Chartplotter')
    xdotool windowfocus --sync "$window"
}

title_matches() {
    local title
    title=$(xdotool getwindowname "$window") && [[ $title =~ $1 ]]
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
}

open_plotter interactive --area=-71.013,42.329,-70.989,42.343
wait_for 'a level starting view' title_matches ' m/px$'
xdotool key e w
wait_for 'clockwise rotation and upward tilt' title_matches ' \| Rotation 15° \| Tilt 5°$'
xdotool key q s
wait_for 'the reversed keyboard changes' title_matches ' m/px$'
xdotool key q w
wait_for 'counterclockwise rotation' title_matches ' \| Rotation -15° \| Tilt 5°$'
xdotool key r
wait_for 'the level view after reset' title_matches ' m/px$'
xdotool mousemove --sync --window "$window" 280 240 mousedown 3
xdotool mousemove --sync --window "$window" 364 160 mouseup 3
wait_for 'the rotated and tilted mouse view' title_matches ' \| Rotation 24° \| Tilt 18°$'
xdotool key --repeat 20 w
wait_for 'keyboard tilt clamped at 80 degrees' title_matches ' \| Rotation 24° \| Tilt 80°'
close_plotter

open_plotter restart
wait_for 'the saved 80-degree tilt after restart' title_matches ' \| Rotation 24° \| Tilt 80°'
xdotool key r
wait_for 'the level view after resetting 80-degree tilt' title_matches ' m/px$'
close_plotter

if grep -Eq 'Validation Error|VUID-[^ ]+|SYNC-HAZARD' "$work/"*.log; then
    exit 1
fi
