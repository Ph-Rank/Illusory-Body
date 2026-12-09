#!/bin/sh
# This script runs as the unprivileged test user inside a guest without a NIC.
set -eu
base="$PWD"
export XDG_CONFIG_HOME="$PWD/config"
export XDG_CACHE_HOME="$PWD/cache"
export XDG_RUNTIME_DIR="$PWD/runtime"
export QT_QPA_PLATFORM=xcb
export QT_QUICK_BACKEND=software
export SDL_AUDIODRIVER=dummy
export SDL_VIDEODRIVER=x11
mkdir -p "$XDG_CONFIG_HOME" "$XDG_CACHE_HOME" "$XDG_RUNTIME_DIR" receiver
chmod 700 "$XDG_RUNTIME_DIR"

host_pid=
client_pid=
fixture_display_pid=
receiver_display_pid=
receiver_wm_pid=

finish() {
    code=$?
    if [ "$code" -ne 0 ]; then
        for file in sunshine.log receiver/pair.log receiver/stream.log x11-source.log x11-receiver.log; do
            if [ -f "$base/$file" ]; then
                printf '\nVN_GUEST:diagnostics:%s\n' "$file"
                tail -n 55 "$base/$file" |
                    sed -E 's#(https?://127\.0\.0\.1:[0-9]+/[a-zA-Z0-9_/.-]+)\?[^"]+#\1?[parameters-redacted]#g'
            fi
        done
    fi
    for pid in "$client_pid" "$host_pid" "$receiver_wm_pid" "$receiver_display_pid" "$fixture_display_pid"; do
        if [ -n "$pid" ]; then
            kill "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        fi
    done
}
trap finish EXIT

guest_mouse=${VN_GUEST_MOUSE:-disabled}
case "$guest_mouse" in
    disabled) receiver_width=960 ;;
    enabled) receiver_width=1280 ;;
    *) exit 1 ;;
esac

test "$(ls -1 /sys/class/net)" = lo
test -z "$(ip route show default)"
test -z "$(ip -6 route show default)"
Xvfb :88 -screen 0 640x480x24 -nolisten tcp -noreset >x11-source.log 2>&1 &
fixture_display_pid=$!
Xvfb :89 -screen 0 "${receiver_width}x720x24" -nolisten tcp -noreset >x11-receiver.log 2>&1 &
receiver_display_pid=$!

for display in :88 :89; do
    for attempt in $(seq 1 30); do
        if xdpyinfo -display "$display" >/dev/null 2>&1; then
            break
        fi
        sleep 0.25
    done
    xdpyinfo -display "$display" >/dev/null
done
if [ "$guest_mouse" = enabled ]; then
    DISPLAY=:89 openbox --sm-disable >receiver-wm.log 2>&1 &
    receiver_wm_pid=$!
    for attempt in $(seq 1 40); do
        if DISPLAY=:89 xprop -root _NET_SUPPORTING_WM_CHECK | grep -q 'window id'; then
            break
        fi
        sleep 0.25
    done
    DISPLAY=:89 xprop -root _NET_SUPPORTING_WM_CHECK | grep -q 'window id'
fi
DISPLAY=:88 xsetroot -solid '#db2f2f'
DISPLAY=:89 xsetroot -solid '#3333d9'
echo VN_GUEST:video:two-isolated-x11-displays

cat >sunshine.conf <<EOF
address_family = ipv4
bind_address = 127.0.0.1
upnp = disabled
system_tray = disabled
origin_web_ui_allowed = pc
sunshine_name = VN Loopback Guest
capture = x11
encoder = software
hevc_mode = 1
av1_mode = 1
stream_audio = disabled
mouse = $guest_mouse
keyboard = disabled
controller = disabled
file_apps = $PWD/apps.json
file_state = $PWD/sunshine-state.json
cert = $PWD/host-cert.pem
pkey = $PWD/host-key.pem
EOF
printf '%s\n' '{"env":{},"apps":[{"name":"VN Loopback Fixture"}]}' >apps.json
password=$(python3 -c 'import secrets; print(secrets.token_hex(16))')
sunshine "$PWD/sunshine.conf" --creds vn-probe "$password" >sunshine-creds.log 2>&1
DISPLAY=:88 sunshine "$PWD/sunshine.conf" >sunshine.log 2>&1 &
host_pid=$!
for attempt in $(seq 1 90); do
    if [ -s host-cert.pem ] &&
        curl --noproxy '*' --connect-timeout 1 --max-time 2 -fsS http://127.0.0.1:47989/serverinfo >/dev/null 2>&1; then
        break
    fi
    kill -0 "$host_pid"
    sleep 0.5
done
curl --noproxy '*' --connect-timeout 2 --max-time 5 -fsS http://127.0.0.1:47989/serverinfo >/dev/null
host_pin=$(openssl x509 -in host-cert.pem -pubkey -noout | openssl pkey -pubin -outform der | openssl dgst -sha256 -binary | openssl base64 -A)
test -n "$host_pin"
echo VN_GUEST:video:sunshine-https-and-serverinfo

api() {
    endpoint=$1
    shift
    curl --noproxy '*' --max-time 35 --connect-timeout 3 -fsSk \
        --pinnedpubkey "sha256//$host_pin" -u "vn-probe:$password" "$@" \
        "https://127.0.0.1:47990/api/$endpoint"
}

cd receiver
touch portable.dat
cp /mnt/vn-seed/moonlight.AppImage ./moonlight.AppImage
chmod 700 moonlight.AppImage
./moonlight.AppImage --appimage-extract >extract.log
runner="$PWD/squashfs-root/AppRun"
DISPLAY=:89 "$runner" pair 127.0.0.1 --pin 5173 >pair.log 2>&1 &
client_pid=$!
pairing=
for attempt in $(seq 1 60); do
    response=$(api pin)
    pairing=$(printf '%s' "$response" | python3 -c '
import json, sys
rows = json.load(sys.stdin)["pairings"]
if rows:
    assert len(rows) == 1 and rows[0]["address"] in ("127.0.0.1", "::ffff:127.0.0.1")
    print(rows[0]["id"])
')
    if [ -n "$pairing" ]; then
        break
    fi
    kill -0 "$client_pid"
    sleep 0.5
done
test -n "$pairing"
token=$(api csrf-token | python3 -c 'import json,sys; print(json.load(sys.stdin)["csrf_token"])')
api pin -X POST -H 'Origin: https://127.0.0.1:47990' -H "X-CSRF-Token: $token" \
    -H 'Content-Type: application/json' \
    -d "{\"pairing_id\":\"$pairing\",\"pin\":\"5173\",\"name\":\"VN Guest Moonlight\"}" \
    | python3 -c 'import json,sys; assert json.load(sys.stdin)["status"] is True'
echo VN_GUEST:video:moonlight-paired
# The upstream CLI leaves a Qt confirmation open after persisting the pairing.
# SIGTERM is handled by Moonlight's own graceful exit path on Linux.
sleep 1
kill -TERM "$client_pid"
for attempt in $(seq 1 45); do
    if ! kill -0 "$client_pid" 2>/dev/null; then
        break
    fi
    sleep 0.25
done
if kill -0 "$client_pid" 2>/dev/null; then
    echo 'Moonlight pairing UI did not exit'
    exit 1
fi
wait "$client_pid"
client_pid=

set -- stream 127.0.0.1 'VN Loopback Fixture' \
    --resolution 640x480 --fps 15 --bitrate 3000 --video-codec H.264 --video-decoder software \
    --no-keep-awake --no-game-optimization --no-vsync
if [ "$guest_mouse" = enabled ]; then
    set -- "$@" --display-mode borderless --absolute-mouse
else
    set -- "$@" --display-mode borderless
fi
DISPLAY=:89 "$runner" "$@" >stream.log 2>&1 &
client_pid=$!
echo VN_GUEST:video:receiver-started
python3 /mnt/vn-seed/guest_pixels.py "$client_pid"
echo VN_GUEST:video:h264-loopback-pixels-verified
grep -Ei 'H\.264|libx264|video stream|SDL renderer|FFmpeg' stream.log |
    grep -vi 'request:' | head -n 20 | sed 's/^/VN_GUEST:receiver:/'
if [ "$guest_mouse" = enabled ]; then
    python3 /mnt/vn-seed/guest_input_events.py "$client_pid"
fi
ss -H -tunap | awk '/sunshine/ {print "VN_GUEST:endpoint:" $1, $2, $5, $6; count++; if ($5 !~ /^127\.0\.0\.1:/) bad=1} END {exit bad || count < 4}'
test "$(ls -1 /sys/class/net)" = lo
if [ "$guest_mouse" = enabled ]; then
    echo VN_GUEST:input:PASS
else
    echo VN_GUEST:video:PASS
fi
