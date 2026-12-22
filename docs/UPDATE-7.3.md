# Linux 7.3 + AP / Wi-Fi EasyMesh update

This branch updates the PZ-L8 NSS firmware from the original OpenWrt 25.12.5
(Linux 6.12) base to OpenWrt's `qualcommax` Linux 7.3 bring-up, and switches
the default image from a router-oriented build to a high-performance AP with
Wi-Fi EasyMesh.

## Base

- OpenWrt tree: `JuliusBairaktaris/openwrt-ppe-nss`, branch `qualcommax-7.3`
  (PR `openwrt/openwrt#27228`), pinned at
  `906d7fc459735f993b49a68d73c6994ba87685b4`.
- Linux: **7.3.10** (`LINUX_VERSION-7.3 = .10`), selected with
  `KERNEL_PATCHVER:=7.3` in `target/linux/qualcommax/Makefile`.
- The generic 7.3 patch `736-v7.4-net-ethernet-mtk_eth_soc-reset-dma_addr-for-every-RX.patch`
  is dropped because 7.3.10 already contains that fix; the remaining generic
  and qualcommax NSS/ECM patches are applied and refreshed.
- `qca-ssdk` + `qca-nss-dp` are kept from OpenWrt 25.12 for the external
  QCA8337 switch and twin GMAC data plane. QSDK 14 `qca-nss-drv` (with
  `NSS_DRV_WIFIOFFLOAD_ENABLE`) and `qca-nss-ecm` remain the acceleration
  path; ath11k NSS wifili offload (`991-ath11k-nss-wifili-offload.patch`) is
  rebased onto backports 7.2 (used by the 7.3 target). The Rx coalesce patch
  `994` is dropped because backports 7.2 already contains that fix.

## Default image

- AP mode: all four front-panel ports (LAN1-3 + WAN) are on switch VLAN 1
  and reach the CPU through the working `port 5 -> eth0` path; both radios are
  bridged into `br-lan`. The QCA8337 `port 6 <-> eth1` SGMII segment reports
  link up but carries no valid frames (CRC errors, zero good bytes), so it is
  not used. There is no `wan` interface, DHCP server, DNS, firewall,
  UPnP, PPP/PPPoE, WireGuard or SQM.
- Management: `192.168.77.1/24` static on `br-lan`, no gateway. Clients need a
  static address in `192.168.77.0/24` because no DHCP server is shipped.
- Web/SSH: uhttpd + LuCI (Chinese, Bootstrap theme) with the LuCI package
  manager (`apk`) for changing Wi-Fi SSID/key and optionally installing packages;
  dropbear root password is preserved from the device (`15810499872`).
- Default AP identity/timezone: hostname `PZ-L8-AP`, timezone `Asia/Shanghai`
  (`98-pzl8-system` only replaces upstream defaults, preserving user choices
  across sysupgrade); WPS device name `PZ-L8 AP`, manufacturer `CMCC`.
- Wi-Fi: 2.4 GHz HE40/ACS and 5 GHz HE160/ch36, both WPA2-CCMP, separate default SSIDs `PZ-L8-<last4 MAC>` (2.4G) and `PZ-L8-<last4 MAC>-5G`
  (5G), same key `15810499872` (dual-band unified/band steering off); 802.11k/v/r hooks enabled for
  PrplMesh steering. The SSID/key can be changed together in LuCI. The 5 GHz DT frequency limit is raised to 5850 MHz so the non-DFS CN channels 149-165 can be selected explicitly; the default remains 36/HE160.
- EasyMesh: `prplmesh` runs as `Multi-AP-Controller-and-Agent` with
  `wired_backhaul=1` on `br-lan`, `mandatory_interfaces='wlan0,wlan1'`, and
  `use_explicit_bss_profiles=0` so it reads the normal `/etc/config/wireless`
  sections. This keeps the LuCI Wi-Fi settings authoritative.
- Hardware MESH/WPS button: DTS `wps` key (GPIO34) invokes
  `/etc/rc.button/wps`; `/etc/rc.wps/30-pzl8-easymesh` starts WPS PBC on the
  local hostapd BSSes and asks the prplMesh controller to start WPS onboarding
  (`beerocks_cli -c bml_wps_onboarding`). Reset key keeps OpenWrt reset/failsafe.
- Memory/size: USB, ext4, loop and routing services are omitted; LuCI and the
  package manager stay. NSS memory tuning (`vm.min_free_kbytes=8192`,
  `n2h_empty_pool_buf_core0=4096`, `n2h_high_water_core0=16336`,
  `extra_pbuf_core0=800000`) is retained.

## Flashing / recovery

Use the same images and procedures as `README.md`: `sysupgrade -n` from
OpenWrt, `sysupgrade -n -F` for the factory `.ubi`, or the U-Boot web recovery
with the generated `.fit` (see `docs/RECOVERY.md`).


## Runtime fixes found during bring-up on PZ-L8

The first 7.3 images built cleanly but exposed several board/kernel-integration
issues, now fixed in this tree:

- **ECM bridge hooks require bridge netfilter.** The slim config removed
  firewall4/kmod-nft-bridge, and generic 7.3 config has
  `# CONFIG_BRIDGE_NETFILTER is not set`. On PZ-L8 ECM then failed at
  `nf_register_net_hooks(..., PF_BRIDGE)` with `-EINVAL` and never accelerated
  bridged AP traffic. `target/linux/qualcommax/config-7.3` now sets
  `CONFIG_BRIDGE_NETFILTER=y` (which selects `NETFILTER_FAMILY_BRIDGE`).
- **`swconfig` userspace tool is required.** `kmod-swconfig` alone does not apply
  the `/etc/config/network` switch VLANs; the image now includes the `swconfig`
  package. QCA8337 `switch1` ports/VLANs come up and LAN clients work.
- **Upstream DHCP on the WAN port was dead because of the `eth1` SGMII link.**
  With LAN1-3 on VLAN 1 (`eth0`) and WAN on VLAN 2 (`eth1`), `eth1` reported
  carrier up but `rx_packets=0`, rising `rx_errors`, while QCA8337 port 6 showed
  `RxGoodByte=0`, `RxFcsErr`/`RxBadByte` climbing: the port 6 <-> IPQ5018
  uniphy SGMII segment never carried valid frames, so upstream DHCP/ARP was
  lost and every wired or Wi-Fi client failed to obtain a lease. All four
  front-panel ports now share VLAN 1 through the working port 5 -> `eth0` path
  (`br-lan` contains `eth0`, `wlan0`, `wlan1`); verified with `udhcpc -i br-lan`
  getting a lease from the upstream router and with client ARP/DHCP broadcast
  forwarding through the bridge.
- **Full WPS-capable hostapd is required.** `wpad-basic-mbedtls` does not compile
  WPS support and rejects the generated `wps_state` / `eap_server` options, so
  `wlan0`/`wlan1` stayed down. The seed now uses `wpad-mbedtls` (full) and removes
  `wpad-basic-mbedtls`; WPS PBC works on both radios.
- **Device 0 MDIO lookup.** The restored `ipq5018-ess.dtsi` switch node did not
  name its MDIO bus; qca-ssdk looked for `qcom,ipq40xx-mdio`/`qca-mdio` while
  7.3 DTS uses `qcom,ipq5018-mdio`. ssdk device 0 therefore failed parse,
  `fal_mib_port_flush_counters` ran with no allocated MIB table, and
  `qca-nss-dp` crashed during probe. The DTS now sets
  `mdio-bus = <&mdio0>;`, qca-ssdk also falls back to `qcom,ipq5018-mdio`, and
  the MIB flush path guards a missing allocation.
- **Linux 7.3 API/warning fixes**: qca-ssdk gained an `<linux/of_gpio.h>`
  compatibility shim (`fwnode_gpiod_get_index`), `phy_drivers_register`/
  `phy_drivers_unregister`, `phydev->enable_tx_lpi`, the three-argument
  `unlocked_ioctl` signature, and Kbuild warning-flag handling; qca-nss-dp uses
  the 7.3 tagged RPS flow table API and `.remove` platform-driver op;
  qca-nss-drv/ecm have GCC15/Linux 7.3 warning and header compatibility fixes.
- **Missing DT binding header.** `include/dt-bindings/net/qcom-ipq-ess.h`
  (from OpenWrt 25.12) is restored so the DTS builds.

## Verified on the PZ-L8

Flashed the final image over U-Boot web recovery (HTTP upload of the generated
recovery FIT, `nand write` of the UBI to `0x900000`) and verified through
serial/SSH:

- `uname -a`: Linux 7.3.10 aarch64; OpenWrt SNAPSHOT `r0-906d7fc`.
- NSS firmware `NSS.FW.12.5-210-MP.R` booted; both ath11k radios log
  `nss: data path handed over` and `slot 0/1 data path is NSS-owned`.
- ECM logs `Bridge firewalling registered` and `ECM init complete` with
  `selected_front_end=1, register_ip_post_routing=1, register_br_post_routing=1`;
  `nss-offload: confirmed: NSS core up, eth0 up with carrier - offload kept`.
- QCA8337 managed by `swconfig` (`switch1 - QCA AR8337`), LAN1-3 + WAN on
  VLAN 1 via the working `port 5 -> eth0` CPU link (`eth0`/`wlan0`/`wlan1`
  bridged in `br-lan`, `eth1`/port 6 unused); upstream DHCP verified with
  `udhcpc -i br-lan` receiving a lease from the upstream router.
- `wlan0` AP (`PZ-L8-7571`, WPA2-CCMP) and `wlan1` AP (`PZ-L8-7571-5G`, WPA2-CCMP, HE160 ch36 160 MHz); both
  hostapd interfaces have `wps_start`/`wps_cancel`; invoking the hardware WPS
  hook entered `WPS-PBC-ACTIVE` on both radios and `beerocks_cli -c
  bml_wps_onboarding` returned OK.
- prplMesh `ieee1905_transport`, `beerocks_controller`, `beerocks_agent` and two
  `beerocks_fronthaul` processes run; BML network map shows `GW_BRIDGE:
  GW_MASTER` active with both radios and the expected SSID.
- LuCI/uhttpd HTTP responds on port 80, `luci-app-package-manager` is present,
  `apk-tools 3.0.10` is installed, SSH dropbear works, management address is
  `192.168.77.1/24`; root password remains `15810499872`.
