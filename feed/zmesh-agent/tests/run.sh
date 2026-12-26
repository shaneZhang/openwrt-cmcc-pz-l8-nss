#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
pkg=$(cd "$(dirname "$0")/.." && pwd)
repo=$(cd "$pkg/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cc=${CC:-cc}
if [ -n "${HX5_DIR:-}" ]; then HX5_DIR=$(cd "$HX5_DIR" && pwd); fi
if [ -n "${UCI_SRC:-}" ]; then UCI_SRC=$(cd "$UCI_SRC" && pwd); fi
cd "$tmp"
mkdir bin config uci
# Simulate a retained LuCI configuration with both physical radios disabled.
sed "/^config wifi-device/a\\	option disabled '1'" "$repo/files/etc/config/wireless" >config/wireless
cp "$pkg/files/zmesh-agent.config" config/zmesh-agent
cat >>config/wireless <<'CFG'

config wifi-iface 'unmanaged'
	option device 'radio1'
	option mode 'ap'
	option network 'lan'
	option ssid 'Do not change'
CFG
if [ -n "${UCI_SRC:-}" ]; then
    cp -R "$UCI_SRC/." uci/
else
    curl -fsSL --retry 2 https://codeload.github.com/openwrt/uci/tar.gz/74f6277aabffc943d026f406df57c22595134c42 -o uci.tar.gz
    if command -v sha256sum >/dev/null; then
        checksum=(sha256sum)
    else
        checksum=(shasum -a 256)
    fi
    echo 'cb6d18d21b23f9416e8ebbfb5ee1f598ca8ff3f127da8f4ca2008b4e06b77ed5  uci.tar.gz' | "${checksum[@]}" -c -
    tar -xzf uci.tar.gz -C uci --strip-components=1
fi
touch uci/uci_config.h
"$cc" -std=gnu11 -O2 -Iuci -c uci/{libuci,file,util,delta,parse}.c
cat >bin/iw <<'SH'
#!/bin/sh
case "$2/$3" in
wlan0/info) printf 'Interface wlan0\n\taddr 02:10:00:00:00:01\n\tssid \\xe5\\xae\\xb6 Home\n\ttype AP\n\twiphy 1\n\tchannel 11 (2462 MHz), width: 40 MHz\n' ;;
wlan1/info) printf 'Interface wlan1\n\taddr 02:10:00:00:00:02\n\tssid HX5 Home\n\ttype AP\n\twiphy 0\n\tchannel 36 (5180 MHz), width: 160 MHz\n' ;;
wlan0/survey) printf 'frequency: 2412 MHz\nnoise: -80 dBm\nfrequency: 2462 MHz [in use]\nnoise: -94 dBm\nchannel active time: 1000 ms\nchannel busy time: 400 ms\nchannel receive time: 200 ms\nchannel transmit time: 100 ms\nchannel BSS receive time: 100 ms\n' ;;
wlan1/station) printf 'Station 02:20:00:00:00:01 (on wlan1)\n\tsignal: -65 dBm\n\tauthorized: yes\n' ;;
esac
SH
for tool in ubus wifi bridge; do
    cat >"bin/$tool" <<'SH'
#!/bin/sh
echo "${0##*/} $*" >>calls
[ ! -f "fail-${0##*/}" ]
SH
done
chmod +x bin/*
export PATH="$tmp/bin:$PATH"
export ZMESH_STATE_DIR="$tmp"
if [ -n "${HX5_DIR:-}" ]; then
    (
        src=package/fxfall/zmesh/zmesh
        mkdir -p "$src"
        cp -R "$HX5_DIR/$src/." "$src/"
        for patch in "$repo"/compat/hx5/*.patch; do
            if ! git apply -R --check "$patch" 2>/dev/null; then
                git apply "$patch"
            fi
        done
        cd "$src"
        "$cc" -std=gnu11 -O1 -Iinclude -Isrc/daemon -DZMESH_MOD_BUILTIN \
            -DZMESH_BUILTIN_MOD_EASYMESH -DZMESH_BUILTIN_MOD_ZMESH_EXT \
            src/common/*.c src/translator/*.c src/modules/proto_{easymesh,zmesh_ext}.c \
            src/daemon/zmeshd_{net,datapath,local_hapd,roam}.c "$pkg/tests/hx5_peer.c" -ldl -o "$tmp/hx5"
    )
fi
"$cc" -std=gnu11 -O2 -Wall -Wextra -Werror -Iuci -I"$pkg/src" \
    "-DPZL8_RELOAD_MARKER=\"$tmp/reload.pending\"" \
    "-DPZL8_CONFIG_DIR=\"$tmp/config\"" "$pkg"/src/{zmesh_*,pzl8_config,pzl8_radio}.c \
    "$pkg/tests/test_agent.c" ./*.o -o test-agent
./test-agent
grep -q 'ubus call hostapd.wlan1 bss_transition_request' calls
grep -q 'ubus call hostapd.wlan0 rrm_nr_set' calls
grep -q 'ubus call hostapd.wlan1 rrm_nr_set' calls
grep -q 'bridge fdb del 02:20:00:00:00:01 dev wlan1 master' calls
[ "$(grep -c '^wifi reload$' calls)" -eq 4 ]  # failed reload, retry, recovered FT, password change
[ "$(grep -c '"ban_time":2000' calls)" -eq 4 ]
grep -q 'hostapd.wlan0 del_client .*"ban_time":0,"ban_only":true' calls
echo 'PASS hostapd BTM and neighbor reports, Wi-Fi reload, targeted FDB deletion'
