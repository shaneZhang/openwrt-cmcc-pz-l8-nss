include $(TOPDIR)/rules.mk

PKG_NAME:=qca-ssdk
PKG_RELEASE:=1

PKG_SOURCE_URL:=https://github.com/openwrt/qca-ssdk.git
PKG_SOURCE_PROTO:=git
PKG_SOURCE_DATE:=2025-05-30
PKG_SOURCE_VERSION:=446db12b1fd3bca2e61e45cb01c4ad52cfddd95b
PKG_MIRROR_HASH:=d7bf3b83b08c61801e3ee3fe6d18da19c8c774e87f94c494c01f80b52d279589

PKG_FLAGS:=nonshared
PKG_BUILD_PARALLEL:=1
PKG_BUILD_FLAGS:=no-lto

include $(INCLUDE_DIR)/kernel.mk
include $(INCLUDE_DIR)/package.mk

define KernelPackage/qca-ssdk
  SECTION:=kernel
  CATEGORY:=Kernel modules
  SUBMENU:=Network Devices
  TITLE:=Qualcom SSDK switch driver
  DEPENDS:=@(TARGET_qualcommax) +kmod-swconfig
  FILES:=$(PKG_BUILD_DIR)/qca-ssdk.ko
  AUTOLOAD:=$(call AutoLoad,30,qca-ssdk)
endef

define KernelPackage/qca-ssdk/Description
  Driver for Qualcomm Atheros switches.
endef

GCC_VERSION=$(shell echo "$(CONFIG_GCC_VERSION)" | sed 's/[^0-9.]*\([0-9.]*\).*/\1/')

LNX_CONFIG_OPTS = LNX_MAKEOPTS='$(KERNEL_MAKEOPTS) CONFIG_WERROR=n' PRJ_PATH=$(PKG_BUILD_DIR) MODULE_TYPE=KSLIB modules

# OpenWrt backports upstream v6.16's two-argument .match_phy_device into
# kernel 6.12, so LINUX_VERSION_CODE cannot tell the two prototypes apart.
# Ask the kernel tree we are actually building against.  The grep pattern
# must contain no parentheses: make counts them inside $(shell ...), and a
# stray ')' closes the call early and leaks the rest into EXTRA_CFLAGS.
SSDK_MATCH_PHY_DRV := $(shell grep -q 'match_phy_device.*phydev,' \
	$(LINUX_DIR)/include/linux/phy.h 2>/dev/null && echo -DSSDK_MATCH_PHY_DEVICE_HAS_DRV)

EXTRA_CFLAGS:= \
	-fno-stack-protector \
	-Wno-missing-prototypes \
	-Wno-missing-declarations \
	-I$(STAGING_DIR)/usr/include \
	$(SSDK_MATCH_PHY_DRV)

# Per-subtarget SSDK feature selection.
#
# Upstream hard-disables every chip/PHY driver on the make command line,
# which overrides ssdk's own ./config (a command-line variable always wins).
# On ipq50xx that leaves qca-ssdk.ko with zero ISISC symbols, so it cannot
# drive an external QCA8337 at all - boards like cmcc,pz-l8 were forced onto
# the mainline qca8k DSA driver, whose 2-byte tag the NSS firmware cannot
# parse.  Re-enable what ssdk's own config would have selected for MP:
#   ISISC_ENABLE     - AR8327/AR8337 (QCA8337) chip driver
#   SWCONFIG_FEATURE - swconfig/UCI front end (config switch / switch_vlan)
#
# The PHY drivers stay at their upstream FALSE: this board only needs ssdk
# for the *external* QCA8337, and enabling IN_MP_PHY / IN_QCA803X_PHY /
# IN_QCA808X_PHY makes ssdk register phylib drivers that compete with the
# mainline IPQ5018 GE PHY and qca83xx drivers for the same phy_devices.
# (IN_MP_PHY also implies IN_QCA808X_PHY, because src/hsl/phy/mpge_phy.c
# and mpge_led.c call qca808x_phy_* directly - see the qca808x patch.)
SSDK_SWCONFIG = disable
SSDK_ISISC = disable
SSDK_MP_PHY = FALSE
SSDK_QCA803X_PHY = FALSE
SSDK_QCA808X_PHY = FALSE

ifeq ($(CONFIG_TARGET_SUBTARGET), "ipq50xx")
  SSDK_SWCONFIG = enable
  SSDK_ISISC = enable
endif

MAKE_FLAGS+= \
	TARGET_NAME=$(CONFIG_TARGET_NAME) \
	TOOL_PATH=$(firstword $(TOOLCHAIN_BIN_DIRS)) \
	SYS_PATH=$(LINUX_DIR) \
	TOOLPREFIX=$(TARGET_CROSS) \
	KVER=$(LINUX_VERSION) \
	ARCH=$(LINUX_KARCH) \
	TARGET_SUFFIX=$(CONFIG_TARGET_SUFFIX) \
	GCC_VERSION=$(GCC_VERSION) \
	EXTRA_CFLAGS="$(EXTRA_CFLAGS)" \
	SoC=$(CONFIG_TARGET_SUBTARGET) \
	SHELL="$(BASH)" \
	PTP_FEATURE=disable SWCONFIG_FEATURE=$(SSDK_SWCONFIG) \
	ISISC_ENABLE=$(SSDK_ISISC) MHT_ENABLE=disable \
	IN_QCA803X_PHY=$(SSDK_QCA803X_PHY) IN_QCA808X_PHY=$(SSDK_QCA808X_PHY) \
	IN_MALIBU_PHY=FALSE IN_MP_PHY=$(SSDK_MP_PHY) \
	$(LNX_CONFIG_OPTS)

ifeq ($(CONFIG_TARGET_SUBTARGET), "ipq807x")
    MAKE_FLAGS+= CHIP_TYPE=HPPE
endif

ifeq ($(CONFIG_TARGET_SUBTARGET), "ipq60xx")
    MAKE_FLAGS+= CHIP_TYPE=CPPE \
                 IN_AQUANTIA_PHY=TRUE
endif

ifeq ($(CONFIG_TARGET_SUBTARGET), "ipq50xx")
    MAKE_FLAGS+= CHIP_TYPE=MP
endif

define Build/Compile
	+$(MAKE) $(PKG_JOBS) $(MAKE_FLAGS) -C $(PKG_BUILD_DIR) $(LNX_CONFIG_OPTS)
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include/qca-ssdk
	$(INSTALL_DIR) $(1)/usr/include/qca-ssdk/api
	$(INSTALL_DIR) $(1)/usr/include/qca-ssdk/ref
	$(INSTALL_DIR) $(1)/usr/include/qca-ssdk/fal
	$(INSTALL_DIR) $(1)/usr/include/qca-ssdk/sal
	$(INSTALL_DIR) $(1)/usr/include/qca-ssdk/init
	$(CP) -rf $(PKG_BUILD_DIR)/include/api/sw_ioctl.h $(1)/usr/include/qca-ssdk/api
	if [ -f $(PKG_BUILD_DIR)/include/ref/ref_vsi.h ]; then \
	$(CP) -rf $(PKG_BUILD_DIR)/include/ref/ref_vsi.h $(1)/usr/include/qca-ssdk/ref/; \
	fi
	if [ -f $(PKG_BUILD_DIR)/include/ref/ref_fdb.h ]; then \
	$(CP) -rf $(PKG_BUILD_DIR)/include/ref/ref_fdb.h $(1)/usr/include/qca-ssdk/ref/; \
	fi
	if [ -f $(PKG_BUILD_DIR)/include/ref/ref_port_ctrl.h ]; then \
	$(CP) -rf $(PKG_BUILD_DIR)/include/ref/ref_port_ctrl.h $(1)/usr/include/qca-ssdk/ref/; \
	fi
	if [ -f $(PKG_BUILD_DIR)/include/init/ssdk_init.h ]; then \
	$(CP) -rf $(PKG_BUILD_DIR)/include/init/ssdk_init.h $(1)/usr/include/qca-ssdk/init/; \
	fi
	if [ -f $(PKG_BUILD_DIR)/include/init/ssdk_netlink.h ]; then \
	$(CP) -rf $(PKG_BUILD_DIR)/include/init/ssdk_netlink.h $(1)/usr/include/qca-ssdk/init/; \
	fi
	$(CP) -rf $(PKG_BUILD_DIR)/include/fal $(1)/usr/include/qca-ssdk
	$(CP) -rf $(PKG_BUILD_DIR)/include/common/*.h $(1)/usr/include/qca-ssdk
	$(CP) -rf $(PKG_BUILD_DIR)/include/sal/os/linux/*.h $(1)/usr/include/qca-ssdk
	$(CP) -rf $(PKG_BUILD_DIR)/include/sal/os/*.h $(1)/usr/include/qca-ssdk

endef

$(eval $(call KernelPackage,qca-ssdk))
