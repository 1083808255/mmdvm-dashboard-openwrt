include $(TOPDIR)/rules.mk

PKG_NAME:=dmrstream
PKG_VERSION:=1.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-or-later

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/cmake.mk

define Package/dmrstream
  SECTION:=net
  CATEGORY:=Network
  TITLE:=DMR live audio WebSocket server (dmrstreamd)
  DEPENDS:=+libstdcpp
endef

define Package/dmrstream/description
 dmrstreamd 旁路抓取 MMDVMHost 与 DMRGateway 之间的 DMRD 语音包，
 用 md380-emu 解码为 8kHz PCM，通过 WebSocket 62040 推给仪表盘。
 仪表盘可按 PTT 发送语音：浏览器采集 8kHz PCM → md380-emu 编码 →
 以 DMRD 注入 DMRGateway。仅在需要时启动编解码子进程。
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(call Build/Compile/Default)
	$(TARGET_CROSS)strip --strip-unneeded $(PKG_BUILD_DIR)/dmrstreamd
endef

define Package/dmrstream/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dmrstreamd $(1)/usr/sbin/dmrstreamd
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/dmrstreamd $(1)/etc/init.d/dmrstreamd
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/etc/uci-defaults/88-dmrstream $(1)/etc/uci-defaults/88-dmrstream
	$(INSTALL_DIR) $(1)/usr/lib/md380
	$(INSTALL_BIN) ./files/usr/lib/md380/md380-emu $(1)/usr/lib/md380/md380-emu
	$(INSTALL_BIN) ./files/usr/lib/md380/qemu-arm-static $(1)/usr/lib/md380/qemu-arm-static
endef

$(eval $(call BuildPackage,dmrstream))
