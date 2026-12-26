# ZMesh wired agent for CMCC PZ-L8

The IEEE 1905.1, WSC and ZMesh-Ext sources come from
[ZWRT-hx5-9slite commit 3a14869](https://github.com/HX5-9slite/ZWRT-hx5-9slite/tree/3a148690194aaa81eccd320c32afc966392d212c/package/fxfall/zmesh-agent/zmesh-agent),
`package/fxfall/zmesh-agent/zmesh-agent` version 1.2.0-9, GPL-2.0-only.
The package includes the sources so builds need no sibling checkout.

The service automatically discovers HX5 controllers advertising ZMesh-Ext on the wired bridge port `eth0`. Disconnect the old controller and hold MESH for at least 10 seconds to clear the binding and restart discovery.
The first successful WSC exchange stores the controller AL MAC in
`/etc/config/zmesh-agent`. Pair only on a trusted LAN. A MAC binding filters
other controllers but does not authenticate Ethernet senders. There is no
UDP listener, router role, FTTR discovery or SSH adoption.

The board backend uses the two primary LAN APs `default_radio0` / `wlan0`
and `default_radio1` / `wlan1`. It reads telemetry with `iw`, uses hostapd
ubus for neighbor reports and BTM, and removes stale client entries on
the old bridge port. It leaves ath11k, NSS, ECM and the bridge configuration
in place.

## Automatic updates

The HX5 Mesh page saves the network profile and calls `zmesh-ctl sync`.
The agent validates PREPARE without writing UCI. A Renew triggers WSC for
both bands. The agent applies a unified M2 or both per-band credentials in
one UCI commit. A complete profile is validated before a new binding is
saved. If the wireless commit then fails, the pinned controller can retry.
A marker in `/var/run` survives service restarts until `wifi reload` succeeds.
Status distinguishes `configured` (UCI), `reload_pending` and `ft_policy_known`.
The reported radios show what iw can currently observe. Missing FT policy
triggers an earlier search after 15 seconds. It also requests a fresh
profile after startup, after a missed Renew and every 120 seconds. An
unavailable controller leaves the last working configuration in place.

Use the [pairing instructions](../../README.en.md#manage-wi-fi-from-the-hx5).
Check `logread -e zmesh-agent`, `cat /tmp/zmesh-agent/status.json` and
`zmesh-agent --probe`. A successful config write still requires hostapd
to start the APs. DFS channel checks can delay 5 GHz.

## Tests

From the repository root run the standalone tests, or supply an HX5
checkout to compile its actual controller and test split-band messages
and automatic 802.11r selection. It applies the [companion patches](../../compat/hx5/README.md)
to a private copy of the controller sources. It leaves the checkout unchanged.

```sh
feed/zmesh-agent/tests/run.sh
HX5_DIR=/path/to/ZWRT-hx5-9slite feed/zmesh-agent/tests/run.sh
```

The script builds a pinned, checksum-verified libuci in a temporary
directory. Set `UCI_SRC` to a local OpenWrt uci checkout for offline use.
The tests use local datagram sockets, temporary UCI files and substitutes
for `iw`, `ubus`, `bridge` and `wifi`. They do not alter the live network.
Verify button pairing, actual SSIDs and association with new passwords,
DFS recovery and roaming on the two devices before deployment.
