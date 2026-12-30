#!/usr/bin/env bash
# run-nested.sh BUILD_DIR OUT_DIR [ipr_wayland_smoke arguments]
#
# Runs the smoke test in its own headless Hyprland (1920x1200 at 1.5), inside a bubblewrap sandbox with
# a private home, runtime directory, /tmp, PID and network namespace: it cannot reach the user's session
# or files. The client's working directory is OUT_DIR, where captures and logs land.
#   IPR_RENDER_NODE    render node, /dev/dri/renderD128 by default
#   IPR_VALIDATION     directory with VkLayer_khronos_validation.json and the library it names relatively; adds --validation
#   IPR_SMOKE_ENV      extra NAME=value settings for the client, separated by spaces
#   IPR_SMOKE_RUNS     how often the client runs in the same compositor and home, 1 by default
set -euo pipefail
here=$(dirname "$(realpath "$0")")
build=$(realpath "$1"); out=$(realpath -m "$2"); shift 2
node=${IPR_RENDER_NODE:-/dev/dri/renderD128}
mkdir -p "$out"
cc -shared -fPIC -O1 -o "$out/headless_gpu.so" "$here/headless_gpu.c"

inner='
mkdir -p ~/.config/hypr
cat > ~/.config/hypr/hyprland.lua <<LUA
hl.monitor({ output = "", mode = "1920x1200@60", position = "0x0", scale = 1.5 })
hl.config({
    animations = { enabled = false },
    misc = { disable_hyprland_logo = true, disable_splash_rendering = true, disable_watchdog_warning = true },
    ecosystem = { no_update_news = true, no_donation_nag = true },
    debug = { disable_logs = false },
})
LUA
LD_PRELOAD=/tmp/out/headless_gpu.so Hyprland > /tmp/out/hyprland.log 2>&1 &
compositor=$!
for _ in $(seq 100); do
    socket=$(find "$XDG_RUNTIME_DIR" -maxdepth 1 -name "wayland-*" -type s | head -1)
    [ -n "$socket" ] && break
    sleep 0.1
done
[ -n "$socket" ] || { echo "Hyprland did not start"; tail -30 /tmp/out/hyprland.log; exit 1; }
export WAYLAND_DISPLAY=$(basename "$socket") HYPRLAND_INSTANCE_SIGNATURE=$(ls "$XDG_RUNTIME_DIR/hypr" | head -1)
for _ in $(seq 20); do
    hyprctl monitors | grep -q Monitor && break
    hyprctl output create headless > /dev/null
    sleep 0.3
done
hyprctl monitors | grep -E "@|scale"
code=0
for _ in $(seq "$RUNS"); do env $CLIENT_ENV /tmp/build/ipr_wayland_smoke "$@" || code=$?; done
hyprctl configerrors | grep -v "^$" || true
kill -0 $compositor 2>/dev/null || { echo "Hyprland died"; code=99; }
kill $compositor 2>/dev/null
exit $code
'
# Mount points must exist on the read-only root, so the bound directories live under /tmp.
arguments=(--clearenv --ro-bind / / --dev /dev --dev-bind "$node" "$node" --proc /proc --tmpfs /run --tmpfs /tmp --tmpfs /home
    --dir /home/test --dir /tmp/build --dir /tmp/out --ro-bind "$build/Tests/Wayland" /tmp/build --bind "$out" /tmp/out)
smoke=(--out /tmp/out "$@")
if [ -n "${IPR_VALIDATION:-}" ]; then
    arguments+=(--ro-bind "$(realpath "$IPR_VALIDATION")" /tmp/layers --setenv VK_LAYER_PATH /tmp/layers)
    smoke+=(--validation)
fi
exec timeout "${LIMIT:-90}" bwrap "${arguments[@]}" \
    --unshare-pid --unshare-ipc --unshare-net --die-with-parent --new-session \
    --setenv PATH /usr/bin --setenv HOME /home/test --setenv USER test --setenv LANG C.UTF-8 \
    --perms 0700 --dir /run/user --perms 0700 --dir /run/user/1000 --setenv XDG_RUNTIME_DIR /run/user/1000 \
    --setenv HYPRLAND_NO_SD_VARS 1 --setenv HYPRLAND_NO_SD_NOTIFY 1 --setenv IPR_RENDER_NODE "$node" \
    --setenv CLIENT_ENV "${IPR_SMOKE_ENV:-}" --setenv RUNS "${IPR_SMOKE_RUNS:-1}" --chdir /tmp/out \
    -- bash -c "$inner" bash "${smoke[@]}"
