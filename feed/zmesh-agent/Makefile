# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=zmesh-agent
PKG_VERSION:=1.2.0
PKG_RELEASE:=10
PKG_LICENSE:=GPL-2.0-only
PKG_FILE_DEPENDS:=$(CURDIR)/src $(CURDIR)/files
PKG_BUILD_FLAGS:=gc-sections

include $(INCLUDE_DIR)/package.mk

define Package/zmesh-agent
  SECTION:=net
  CATEGORY:=Network
  SUBMENU:=Wireless
  TITLE:=ZMesh wired agent for CMCC PZ-L8
  DEPENDS:=+libuci +ubus +iw +ip-bridge
  CONFLICTS:=prplmesh
endef

define Package/zmesh-agent/conffiles
/etc/config/zmesh-agent
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) -std=gnu11 -Wall -Wextra \
		$(PKG_BUILD_DIR)/*.c $(TARGET_LDFLAGS) -luci -o $(PKG_BUILD_DIR)/zmesh-agent
endef

define Package/zmesh-agent/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d $(1)/etc/config $(1)/etc/rc.wps
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zmesh-agent $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/zmesh-agent.init $(1)/etc/init.d/zmesh-agent
	$(INSTALL_CONF) ./files/zmesh-agent.config $(1)/etc/config/zmesh-agent
	$(INSTALL_BIN) ./files/30-pzl8-zmesh $(1)/etc/rc.wps/
endef

$(eval $(call BuildPackage,zmesh-agent))
