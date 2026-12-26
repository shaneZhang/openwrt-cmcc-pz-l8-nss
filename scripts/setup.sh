#!/bin/bash
# Turn a clean OpenWrt 7.3 (qualcommax-7.3) checkout into a buildable pz-l8 NSS tree.
#
# Usage:  scripts/setup.sh /path/to/openwrt
#
# Everything this project changes falls into five buckets:
#   1. edits to files OpenWrt already ships   -> openwrt/0001-cmcc-pz-l8-nss.patch
#   2. files OpenWrt does not have            -> openwrt/tree/, copied in place
#   3. our own packages                       -> feed/, wired in as a feed
#   4. patches to packages in other feeds     -> openwrt/feeds/, copied once the
#                                                feeds exist
#   5. rootfs overlay + config seed           -> files/, config/
#
# Idempotent: re-running on an already-prepared tree is a no-op for 1 and safe
# for the rest, including .config - an existing one is kept, so a menuconfig
# selection survives.  RESEED=1 goes back to the seed.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
OW=${1:?usage: $0 /path/to/openwrt}
OW=$(cd "$OW" && pwd)

say() { printf '\n\033[1m==> %s\033[0m\n' "$*"; }

[ -f "$OW/rules.mk" ] || { echo "$OW does not look like an OpenWrt tree"; exit 1; }

# ---------------------------------------------------------------- 1. base version
if [ -d "$OW/.git" ]; then
    have=$(git -C "$OW" rev-parse --short HEAD 2>/dev/null || echo "unknown")
    say "OpenWrt base: $have"
    if [ "$(git -C "$OW" rev-parse HEAD 2>/dev/null)" != "906d7fc459735f993b49a68d73c6994ba87685b4" ]; then
        echo "WARNING: this project is developed against 906d7fc459735f993b49a68d73c6994ba87685b4"
        echo "         (Linux 7.3 qualcommax testing-kernel branch of JuliusBairaktaris/openwrt-ppe-nss)."
        echo "         Patch 1 is a plain diff and will likely fail elsewhere."
    fi
fi

# ---------------------------------------------------------------- 2. tracked edits
say "Applying edits to upstream files"
PATCH="$HERE/openwrt/0001-cmcc-pz-l8-nss.patch"
if git -C "$OW" apply --reverse --check "$PATCH" 2>/dev/null; then
    echo "already applied, skipping"
else
    git -C "$OW" apply --verbose "$PATCH"
fi

# ---------------------------------------------------------------- 3. new files
say "Copying files that do not exist upstream"
( cd "$HERE/openwrt/tree" && find . -type f -print0 |
  while IFS= read -r -d '' f; do
      install -Dm644 "$f" "$OW/${f#./}"
      echo "  ${f#./}"
  done )

# ---------------------------------------------------------------- 4. feed
say "Registering the pzl8 package feed"
FEEDS="$OW/feeds.conf"
[ -f "$FEEDS" ] || cp "$OW/feeds.conf.default" "$FEEDS"
grep -q '^src-link pzl8 ' "$FEEDS" ||
    echo "src-link pzl8 $HERE/feed" >> "$FEEDS"
grep '^src-link pzl8 ' "$FEEDS"

( cd "$OW" && ./scripts/feeds update -a >/dev/null && ./scripts/feeds install -a >/dev/null )
echo "feeds updated and installed"

# ---------------------------------------------------------------- 5. feed package patches
# These cannot live in openwrt/tree/: that is copied before the feeds exist, and
# scripts/feeds deletes a feed directory that is not yet a checkout before it
# clones into it.  After an update they are simply copied again.
say "Adding patches to packages from other feeds"
if [ -d "$HERE/openwrt/feeds" ]; then
    ( cd "$HERE/openwrt/feeds" && find . -type f -print0 |
      while IFS= read -r -d '' f; do
          install -Dm644 "$f" "$OW/feeds/${f#./}"
          echo "  feeds/${f#./}"
      done )
else
    echo "  (none)"
fi

# Keep the standard LuCI form and validate only newly chosen passwords.
pw_view="$OW/feeds/luci/modules/luci-mod-system/htdocs/luci-static/resources/view/system/password.js"
if ! grep -qF 'minlength(8)' "$pw_view"; then
    sed -i "/o = s.option(widgets.Password, 'pw',/a\\		o.datatype = 'minlength(8)';" "$pw_view"
    grep -qF 'minlength(8)' "$pw_view"
fi

# ---------------------------------------------------------------- 6. rootfs overlay
say "Installing the rootfs overlay"
mkdir -p "$OW/files"
# Remove only known legacy overlays from a previous run of this setup script.
for legacy in etc/config/prplmesh etc/init.d/prplmesh etc/rc.wps/30-pzl8-easymesh www/index.html www/cgi-bin/pzl8-setup; do
    [ -f "$OW/files/$legacy" ] || continue
    case "$(git hash-object "$OW/files/$legacy")" in
        8862fb08d529e924a78e158c8e451c18fec0d363|756f4f410ccc1c949107c3512dbd2f47dfa238c0|a1374698a1d2e97792fd33bd243d778cec1bee14|\
        2e87857f1edbd9eb3ad781993616639f918f238b|3729a53bfb47c940a3ed01f5345799fdd6ff2ef6|7dff22e7ede74caa177250a0f0845428bc741d70)
            rm -f "$OW/files/$legacy" ;;
        *) echo "WARNING: keeping modified legacy file $OW/files/$legacy" ;;
    esac
done
cp -a "$HERE/files/." "$OW/files/"
find "$OW/files" -type f | sed "s|$OW/|  |"
# init scripts, WPS/button hooks and uci-defaults must stay executable
chmod +x "$OW"/files/etc/init.d/* "$OW"/files/etc/rc.wps/* "$OW"/files/etc/uci-defaults/* 2>/dev/null || true
# rpcd runs these as programs; a 644 plugin never registers its ubus object
chmod +x "$OW"/files/usr/libexec/rpcd/* 2>/dev/null || true
# Protect stored Wi-Fi keys and the root password hash.
chmod 600 "$OW"/files/etc/config/wireless "$OW"/files/etc/shadow 2>/dev/null || true

# ---------------------------------------------------------------- 7. config
# Preserve menuconfig choices, except for migrating the old mesh stack.
# RESEED=1 throws it away and starts from the seed again.
if [ -f "$OW/.config" ] && [ "${RESEED:-0}" != 1 ]; then
    say "Keeping the existing .config  (RESEED=1 to replace it with the seed)"
    if grep -q '^CONFIG_PACKAGE_prplmesh=y' "$OW/.config"; then
        say "Replacing the legacy prplMesh selection with the wired ZMesh agent"
        sed -i -e '/^CONFIG_PACKAGE_prplmesh=/d' -e '/^CONFIG_PACKAGE_zmesh-agent=/d' \
            -e '/^# CONFIG_PACKAGE_zmesh-agent is not set/d' "$OW/.config"
        printf '\n# CONFIG_PACKAGE_prplmesh is not set\nCONFIG_PACKAGE_zmesh-agent=y\n' >> "$OW/.config"
    fi
else
    say "Seeding .config"
    cp "$HERE/config/cmcc_pz-l8.config" "$OW/.config"
fi

# The first-login page must be available when reusing older build trees.
for sym in CONFIG_PACKAGE_px5g-mbedtls CONFIG_PACKAGE_libustream-mbedtls; do
    if ! grep -q "^${sym}=y" "$OW/.config"; then
        sed -i -e "/^$sym=/d" -e "/^# $sym is not set/d" "$OW/.config"
        printf '%s=y\n' "$sym" >> "$OW/.config"
    fi
done

# Always run this: it fills in defaults for anything new since the config was
# written, which is the point of re-running setup.sh at all.
( cd "$OW" && make defconfig >/dev/null )
for sym in CONFIG_PACKAGE_px5g-mbedtls CONFIG_PACKAGE_libustream-mbedtls; do
    grep -q "^${sym}=y" "$OW/.config" || { echo "Missing HTTPS dependency: $sym"; exit 1; }
done
grep -E '^CONFIG_TARGET_(BOARD|SUBTARGET|PROFILE)' "$OW/.config" || true

# These are not packages, so nothing reminds you about them in menuconfig, and
# make defconfig will not put them back if they get turned off.  The workflow
# checks the same list.
missing=0
for sym in \
    CONFIG_NSS_DRV_WIFIOFFLOAD_ENABLE \
    CONFIG_NSS_FIRMWARE_VERSION_12_5 \
    CONFIG_PACKAGE_kmod-qca-nss-drv \
    CONFIG_PACKAGE_nss-firmware-ipq50xx
do
    grep -q "^${sym}=y" "$OW/.config" || { echo "  MISSING: $sym"; missing=1; }
done
if [ "$missing" != 0 ]; then
    echo
    echo "WARNING: the above are required by the NSS offload in this tree."
    echo "         Without WIFIOFFLOAD, qca-nss-drv is built with no wifili and"
    echo "         ath11k.ko fails to link.  Without the 12.5 firmware choice the"
    echo "         build succeeds and the wifili peer-stats ABI is silently wrong."
    echo "         Re-enable them in menuconfig, or run RESEED=1 $0 $OW"
fi

say "Ready.  Build with:  cd $OW && make -j\$(nproc)"
echo "        Pick packages with:  cd $OW && make menuconfig"
echo "        Keep your selection: cd $OW && ./scripts/diffconfig.sh > $HERE/config/cmcc_pz-l8.config"
