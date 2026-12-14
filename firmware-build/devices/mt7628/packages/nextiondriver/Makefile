include $(TOPDIR)/rules.mk

PKG_NAME:=nextiondriver
PKG_VERSION:=1.26
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-or-later

include $(INCLUDE_DIR)/package.mk

define Package/nextiondriver
  SECTION:=net
  CATEGORY:=Network
  TITLE:=NextionDriver 1.26 (modem mode)
  URL:=https://github.com/on7lds/NextionDriver
  PKGARCH:=mipsel_24kc
endef

define Package/nextiondriver/description
  NextionDriver for Nextion serial displays. This build talks to the
  display through the MMDVM serial passthrough (Port=modem): MMDVMHost
  keeps /dev/ttyS1 for the STM32 duplex board, and the display bytes
  travel as 0x80 SERIAL frames over UART1 -> STM32 -> UART2 -> display.
endef

define Package/nextiondriver/conffiles
/etc/NextionDriver.ini
/etc/NextionDriver/groups.txt
endef

define Build/Prepare
	$(INSTALL_DIR) $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Configure
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) -O2 -Wall -D_GNU_SOURCE \
		-o $(PKG_BUILD_DIR)/NextionDriver \
		$(PKG_BUILD_DIR)/NextionDriver.c \
		$(PKG_BUILD_DIR)/basicFunctions.c \
		$(PKG_BUILD_DIR)/processCommands.c \
		$(PKG_BUILD_DIR)/processButtons.c \
		$(PKG_BUILD_DIR)/helpers.c \
		$(TARGET_LDFLAGS)
endef

define Package/nextiondriver/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/NextionDriver $(1)/usr/bin/NextionDriver
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/nextiondriver $(1)/etc/init.d/nextiondriver
	$(INSTALL_DIR) $(1)/etc/NextionDriver
	$(INSTALL_CONF) ./files/etc/NextionDriver.ini $(1)/etc/NextionDriver.ini
	$(INSTALL_DATA) ./files/etc/NextionDriver/groups.txt $(1)/etc/NextionDriver/groups.txt
endef

$(eval $(call BuildPackage,nextiondriver))
