#!/bin/bash
# Exercise the installed scripts against a disposable filesystem and stub commands.
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export TEST_ROOT="$tmp"
mkdir -p "$tmp"/{etc,run,bin}
cp files/etc/shadow "$tmp/etc/shadow"
# Substitute only paths in copies. No mounts, password changes or live UCI calls.
fixture() {
    sed -e 's@passwd root@"$TEST_ROOT/bin/passwd" root@g' -e 's@/etc/@$TEST_ROOT/etc/@g' -e 's|/var/run/|$TEST_ROOT/run/|g' \
        -e 's|/tmp/|$TEST_ROOT/|g' -e 's|/proc/uptime|$TEST_ROOT/uptime|g' \
        -e 's|/sys/devices/system/cpu/online|$TEST_ROOT/online|g' "$1" > "$tmp/$2"
}
fixture files/www/cgi-bin/pzl8-setup setup
fixture feed/zmesh-agent/files/30-pzl8-zmesh button
fixture files/etc/uci-defaults/95-pzl8-access migrate
fixture files/etc/init.d/nss-failsafe early
fixture files/etc/init.d/nss-offload late
fixture feed/qca-nss-drv/files/qca-nss-drv.init irq
mkdir "$tmp/etc/init.d"
cat > "$tmp/etc/init.d/zmesh-agent" <<'EOF'
#!/bin/sh
echo "$1" >> "$TEST_ROOT/events"
EOF
cat > "$tmp/bin/passwd" <<'EOF'
#!/bin/sh
[ "$1" = root ] && IFS= read -r first && IFS= read -r second &&
    [ "$first" = "$second" ] && [ "$first" = 'sample-test-password' ] || exit 1
echo 'root:configured:' > "$TEST_ROOT/etc/shadow"
EOF
cat > "$tmp/bin/uci" <<'EOF'
#!/bin/sh
echo "$*" >> "$TEST_ROOT/uci.log"
case "$*" in
    '-q get dropbear.@dropbear[0]') echo dropbear ;;
    '-q get wireless.default_radio0.key') echo test-legacy ;;
    '-q get wireless.default_radio1.key') echo test-private ;;
    '-q get '*) exit 1 ;;
esac
EOF
for tool in sleep sync logger; do printf '#!/bin/sh\nexit 0\n' > "$tmp/bin/$tool"; done
chmod +x "$tmp"/bin/* "$tmp/etc/init.d/zmesh-agent"
export PATH="$tmp/bin:$PATH"
cd "$tmp"
echo '100.0 0' > uptime
for event in pressed:0 released:0 released:2 released:3 released:10 released:15 timeout:5 released:bad released:100bad; do
    ACTION=${event%:*} SEEN=${event#*:} busybox ash button
done
[ "$(grep -c '^pair$' events)" -eq 2 ] && [ ! -f run/pzl8-setup.until ] || exit 1
[ "$(grep -c '^forget$' events)" -eq 2 ]
export HTTPS=on SERVER_PORT=443 HTTP_HOST=192.168.77.1 SERVER_ADDR=192.168.77.1
export HTTP_ORIGIN=https://192.168.77.1 REQUEST_METHOD=POST CONTENT_TYPE=text/plain CONTENT_LENGTH=21
submit() { printf 'sample-test-password\n' | busybox ash setup | grep -q "^Status: $1 "; }
landing() { REQUEST_METHOD=GET QUERY_STRING=entry=1 busybox ash setup; }
landing | grep 'PZ-L8 首次设置' >/dev/null
submit 403
ACTION=released SEEN=6 busybox ash button
[ "$(cat run/pzl8-setup.until)" = 220 ]
HTTPS=off submit 403
HTTP_ORIGIN=https://elsewhere.invalid submit 403
echo '221.1 0' > uptime
submit 403
ACTION=released SEEN=5 busybox ash button
submit 200
landing | grep '^Location: /cgi-bin/luci/' >/dev/null
ACTION=released SEEN=9 busybox ash button
submit 403
[ ! -e run/pzl8-setup.until ]
[ "$(grep -c '^pair$' events)" -eq 2 ]
echo 'PASS short press, controller reset, one-time physical setup, TLS, same origin, timeout and locked reentry'

# Exercise legacy migration using artificial values, never a deployed secret.
fingerprint=$(printf 'test-legacy' | sha256sum | cut -d' ' -f1)
sed -E "s/[a-f0-9]{64}/$fingerprint/g" migrate > migrate-fixture
busybox ash migrate-fixture
grep -q '^root:configured:' etc/shadow
grep -q 'delete wireless.default_radio0.key' uci.log
! grep -q 'delete wireless.default_radio1.key' uci.log || exit 1
echo 'root:test-legacy:' > etc/shadow
busybox ash migrate-fixture
grep -q '^root:!pzl8-setup:' etc/shadow
grep -q 'RootPasswordAuth=off' uci.log
grep -q 'redirect_https=1' uci.log
echo 'PASS migrate known defaults and preserve owner credentials'

echo 'options unrelated keep=1' > etc/modules.conf
busybox ash -ec '
    mount() { [ "$1" = -o ] && [ "$2" = bind ] && cp "$3" "$TEST_ROOT/masked"; }
    . ./early
    [ "$START" = 05 ]
    boot
    [ -f "$FLAG" ]
    [ ! -f "$DISABLED" ]
    [ ! -f masked ]
    boot
    [ ! -e "$FLAG" ]
    [ -f "$DISABLED" ]
    grep -q "^options unrelated keep=1" masked
    for name in qca-nss-drv ath11k ath11k_ahb ecm; do
        grep -qx "blacklist $name" masked
    done
    . ./late
    [ "$START" = 99 ]
    nss_load() { touch loaded; }
    nss_confirm() { rm -f "$FLAG"; }
    boot
    [ ! -e loaded ]
    rm -f "$DISABLED" "$TEST_ROOT/pzl8-nss-disabled"
    . ./early
    boot
    . ./late
    nss_load() { touch loaded; }
    nss_confirm() { rm -f "$FLAG"; }
    boot
    [ -e loaded ]
    [ ! -e "$FLAG" ]
    . ./irq
    echo "0-1" > online
    cpus=$(online_cpus)
    [ "$(affinity_mask 2)" = 1 ]
    [ "$(affinity_mask 3)" = 2 ]
    [ "$(affinity_mask 2,3)" = 3 ]
    echo "1,3-4" > online
    cpus=$(online_cpus)
    [ "$(affinity_mask 1)" = 8 ]
    [ "$(affinity_mask 2)" = 10 ]
'
echo 'PASS early NSS guard, wired recovery, rearming and online CPU masks'
