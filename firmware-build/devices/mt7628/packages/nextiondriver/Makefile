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
	# 先删旧二进制：$(CP) 带 -p 会保留源文件时间戳，源内容变了但时间戳没变时
	# make 会认为 -o 目标已是最新而跳过编译，产物里留下的还是上一版二进制
	rm -f $(PKG_BUILD_DIR)/NextionDriver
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
	# ipkg 暂存目录里的旧二进制必须先删：OpenWrt 复制 .pkgdir 到 ipkg-* 时按文件
	# 时间戳增量覆盖，$(INSTALL_BIN) 装进去的新文件若与旧文件时间戳不对齐，
	# 打出的 ipk 里留下的还是上一版（实测 20261216 构建的 ipk 里仍是 11-23 的旧文件）。
	rm -f $(1)/usr/bin/NextionDriver
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/NextionDriver $(1)/usr/bin/NextionDriver
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/nextiondriver $(1)/etc/init.d/nextiondriver
	$(INSTALL_DIR) $(1)/etc/NextionDriver
	$(INSTALL_CONF) ./files/etc/NextionDriver.ini $(1)/etc/NextionDriver.ini
	$(INSTALL_DATA) ./files/etc/NextionDriver/groups.txt $(1)/etc/NextionDriver/groups.txt
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/etc/uci-defaults/99-mmdvm-nextion-ids $(1)/etc/uci-defaults/99-mmdvm-nextion-ids
endef

$(eval $(call BuildPackage,nextiondriver))
