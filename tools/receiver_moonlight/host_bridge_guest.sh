#!/bin/sh
# Run as a disposable guest user. The host owns the bounded QEMU process.
set -eu
base="$PWD"
export XDG_CONFIG_HOME="$base/config"
export XDG_CACHE_HOME="$base/cache"
export XDG_RUNTIME_DIR="$base/runtime"
export DISPLAY=:88
mkdir -m 700 "$XDG_CONFIG_HOME" "$XDG_CACHE_HOME" "$XDG_RUNTIME_DIR"

host_pid=
display_pid=
relay_pid=

finish() {
    code=$?
    for pid in "$relay_pid" "$host_pid" "$display_pid"; do
        if [ -n "$pid" ]; then
            kill "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        fi
    done
    if [ "$code" -ne 0 ] || [ "${VN_PAIR_ONLY:-0}" = 0 ]; then
        for file in x11.log sunshine.log relay.log; do
            if [ -f "$base/$file" ]; then
                printf '\nVN_WIN_GUEST:diagnostics:%s\n' "$file"
                tail -n 32 "$base/$file" | sed -E 's#([a-zA-Z0-9_/.-]+)\?[^"]+#\1?[parameters-redacted]#g'
            fi
        done
    fi
}
trap finish EXIT

test -z "$(ip route show default)"
test -z "$(ip -6 route show default)"
test -z "$(ip route get 192.0.2.1 2>/dev/null || true)"
Xvfb :88 -screen 0 640x480x24 -nolisten tcp -noreset >x11.log 2>&1 &
display_pid=$!
for attempt in $(seq 1 40); do
    if xdpyinfo >/dev/null 2>&1; then
        break
    fi
    kill -0 "$display_pid"
    sleep 0.25
done
xdpyinfo >/dev/null
xsetroot -solid '#db2f2f'

guest_mouse=disabled
if [ "${VN_WINDOW_MOUSE:-0}" = 1 ]; then
    guest_mouse=enabled
fi
cat >sunshine.conf <<EOF
address_family = ipv4
bind_address = 10.0.2.15
port = 57889
upnp = disabled
system_tray = disabled
origin_web_ui_allowed = lan
sunshine_name = VN Windows Loopback Guest
capture = x11
encoder = software
hevc_mode = 1
av1_mode = 1
stream_audio = disabled
mouse = $guest_mouse
keyboard = disabled
controller = disabled
file_apps = $base/apps.json
file_state = $base/sunshine-state.json
cert = $base/host-cert.pem
pkey = $base/host-key.pem
EOF
printf '%s\n' '{"env":{},"apps":[{"name":"VN Loopback Fixture"}]}' >apps.json
password=$(python3 -c 'import secrets; print(secrets.token_hex(16))')
sunshine "$base/sunshine.conf" --creds vn-probe "$password" >sunshine-creds.log 2>&1
sunshine "$base/sunshine.conf" >sunshine.log 2>&1 &
host_pid=$!
python3 -B /mnt/vn-bridge/host_bridge_guest.py "$base/relay.key" >relay.log 2>&1 &
relay_pid=$!

for attempt in $(seq 1 70); do
    if [ -s host-cert.pem ] && grep -q '^VN_WIN_GUEST:relay-listening' relay.log &&
        curl --noproxy '*' --connect-timeout 1 --max-time 2 -fsS http://10.0.2.15:57889/serverinfo >/dev/null 2>&1; then
        break
    fi
    kill -0 "$host_pid" "$relay_pid"
    sleep 0.5
done
curl --noproxy '*' --connect-timeout 2 --max-time 5 -fsS http://10.0.2.15:57889/serverinfo >/dev/null
host_pin=$(openssl x509 -in host-cert.pem -pubkey -noout | openssl pkey -pubin -outform der | openssl dgst -sha256 -binary | openssl base64 -A)
test -n "$host_pin"
echo VN_WIN_GUEST:guest-host-and-relay-ready

api() {
    endpoint=$1
    shift
    curl --noproxy '*' --max-time 20 --connect-timeout 3 -fsSk \
        --pinnedpubkey "sha256//$host_pin" -u "vn-probe:$password" "$@" \
        "https://10.0.2.15:57890/api/$endpoint"
}

pairing=
for attempt in $(seq 1 100); do
    response=$(api pin)
    pairing=$(printf '%s' "$response" | python3 -c '
import json, sys
rows = json.load(sys.stdin)["pairings"]
if rows:
    assert len(rows) == 1 and rows[0]["address"] in ("10.0.2.2", "::ffff:10.0.2.2")
    print(rows[0]["id"])
')
    if [ -n "$pairing" ]; then
        break
    fi
    kill -0 "$host_pid"
    sleep 0.5
done
test -n "$pairing"
token=$(api csrf-token | python3 -c 'import json,sys; print(json.load(sys.stdin)["csrf_token"])')
api pin -X POST -H 'Origin: https://10.0.2.15:57890' -H "X-CSRF-Token: $token" \
    -H 'Content-Type: application/json' \
    -d "{\"pairing_id\":\"$pairing\",\"pin\":\"5173\",\"name\":\"VN Windows Receiver Lab\"}" \
    | python3 -c 'import json,sys; assert json.load(sys.stdin)["status"] is True'
echo VN_WIN_GUEST:approved-one-isolated-pairing
if [ "${VN_PAIR_ONLY:-0}" = 1 ]; then
    echo VN_WIN_GUEST:PASS-PAIR-ONLY
    exit 0
fi

for attempt in $(seq 1 120); do
    if grep -q 'CLIENT CONNECTED' sunshine.log; then
        break
    fi
    kill -0 "$host_pid" "$relay_pid"
    sleep 0.5
done
grep -q 'CLIENT CONNECTED' sunshine.log
grep -q '^VN_WIN_GUEST:relay-authenticated-three' relay.log
printf 'VN_WIN_GUEST:connected-guest-uptime:%s\n' "$(cut -d' ' -f1 /proc/uptime)"
ss -H -tunap | awk '/sunshine/ && ($2 == "LISTEN" || ($1 == "udp" && $2 == "UNCONN")) {
    print "VN_WIN_GUEST:sunshine-endpoint:" $1, $2, $5
    if ($5 !~ /^10\.0\.2\.15:(57884|57889|57890|57898|57899|57900|57910)$/) bad=1
    count++
} END {exit bad || count != 7}'
echo VN_WIN_GUEST:source:red
if [ "$guest_mouse" = enabled ]; then
    python3 -B /mnt/vn-bridge/guest_bridge_mouse.py
else
    sleep 2
    xsetroot -solid '#2fdb2f'
    printf 'VN_WIN_GUEST:source:green:%s\n' "$(cut -d' ' -f1 /proc/uptime)"
    sleep 2
    xsetroot -solid '#2f2fdb'
    printf 'VN_WIN_GUEST:source:blue:%s\n' "$(cut -d' ' -f1 /proc/uptime)"
    sleep 2
    xsetroot -solid '#db2f2f'
    printf 'VN_WIN_GUEST:source:red:%s\n' "$(cut -d' ' -f1 /proc/uptime)"
fi
for attempt in $(seq 1 32); do
    if grep -q 'CLIENT DISCONNECTED' sunshine.log; then
        break
    fi
    kill -0 "$host_pid"
    sleep 0.5
done
grep -q 'CLIENT DISCONNECTED' sunshine.log
grep -E '^VN_WIN_GUEST:relay-(summary|authenticated)' relay.log
echo VN_WIN_GUEST:PASS
