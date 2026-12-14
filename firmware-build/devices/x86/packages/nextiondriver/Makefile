include $(TOPDIR)/rules.mk

PKG_NAME:=nextiondriver
PKG_VERSION:=1.26
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-or-later
PKG_MAINTAINER:=OpenWrt MMDVM build

include $(INCLUDE_DIR)/package.mk

define Package/nextiondriver
  SECTION:=net
  CATEGORY:=Network
  TITLE:=NextionDriver (ON7LDS) serial screen bridge
  DEPENDS:=+mmdvmhost
endef

define Package/nextiondriver/description
 NextionDriver sits between MMDVMHost and a Nextion/TJC serial display.
 It translates the commands sent by MMDVMHost, adds extra information
 (temperature, talkgroup names, caller names) and forwards button
 commands from the display back to the host.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) -D_GNU_SOURCE -Wall -O2 \
		-o $(PKG_BUILD_DIR)/NextionDriver \
		$(PKG_BUILD_DIR)/NextionDriver.c \
		$(PKG_BUILD_DIR)/basicFunctions.c \
		$(PKG_BUILD_DIR)/processCommands.c \
		$(PKG_BUILD_DIR)/processButtons.c \
		$(PKG_BUILD_DIR)/helpers.c \
		$(TARGET_LDFLAGS)
	$(TARGET_CROSS)strip --strip-unneeded $(PKG_BUILD_DIR)/NextionDriver
endef

define Package/nextiondriver/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/NextionDriver $(1)/usr/sbin/NextionDriver
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) ./files/usr/bin/mmdvm-nextion-users $(1)/usr/bin/mmdvm-nextion-users
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/nextiondriver $(1)/etc/init.d/nextiondriver
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/etc/uci-defaults/89-nextiondriver $(1)/etc/uci-defaults/89-nextiondriver
	$(INSTALL_DIR) $(1)/etc/mmdvm/NextionDriver
	$(INSTALL_DATA) ./files/etc/mmdvm/NextionDriver/groups.txt $(1)/etc/mmdvm/NextionDriver/groups.txt
endef

$(eval $(call BuildPackage,nextiondriver))
