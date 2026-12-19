include $(TOPDIR)/rules.mk

PKG_NAME:=mmdvmhost
PKG_VERSION:=2025-09-25
PKG_RELEASE:=3

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/g4klx/MMDVMHost.git
PKG_SOURCE_VERSION:=05b10ac544b0e19a7e9827653fd0709648b7aa73
PKG_MIRROR_HASH:=skip

PKG_LICENSE:=GPL-2.0-or-later
PKG_LICENSE_FILES:=LICENCE
PKG_MAINTAINER:=OpenWrt MMDVM build
PKG_BUILD_PARALLEL:=1

include $(INCLUDE_DIR)/package.mk

define Package/mmdvmhost
  SECTION:=net
  CATEGORY:=Network
  TITLE:=MMDVM Host (G4KLX official)
  URL:=https://github.com/g4klx/MMDVMHost
  DEPENDS:=+libstdcpp +libpthread +dmrgateway
endef

define Package/mmdvmhost/description
MMDVMHost is the host program for MMDVM/DVMega multi-mode digital
voice modems. It supports D-Star, DMR, P25 Phase 1, NXDN, System
Fusion, POCSAG and FM. This package uses the unmodified official
G4KLX source, except for UserDB which is replaced by an mmap based
implementation to fit the 128MB RAM of MT7628 boards.
endef

define Package/mmdvmhost/conffiles
/etc/config/mmdvmhost
/etc/mmdvm/MMDVM.ini
endef

# 替换一份文件 + 打一个补丁：
#   UserDB.cpp/h —— 上游把整份 CSV 解析进 unordered_map，32 万条约 57MB 堆内存，
#                   128MB 的 7628 会被拖死，换成 mmap 版本。
#   Modem.cpp    —— 由 patches/003-dash-channel-0x82.patch 在 Build/Patch 阶段打：
#                   新增 0x82 仪表盘通道的上行转发分支（case MMDVM_DASH_DATA）。
#                   STM32 常态把屏幕所有主动上报封成 0x82，上游的 switch 没有这个
#                   case，会落到 default 打一句 "Unknown message" 后丢弃，
#                   仪表盘就收不到触摸事件和配置回传。
#                   下行方向不用改：0x82 & 0xE0 == 0x80，writeTransparentData()
#                   的 sendFrameType 过滤会原样放过。
define Build/Prepare
	$(call Build/Prepare/Default)
	$(CP) ./src/UserDB.cpp ./src/UserDB.h $(PKG_BUILD_DIR)/
endef

define Package/mmdvmhost/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/MMDVMHost $(1)/usr/bin/MMDVMHost
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/RemoteCommand $(1)/usr/bin/RemoteCommand
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/mmdvmhost.init $(1)/etc/init.d/mmdvmhost
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/mmdvmhost.config $(1)/etc/config/mmdvmhost
	$(INSTALL_DIR) $(1)/etc/mmdvm
	$(INSTALL_CONF) ./files/MMDVM.ini $(1)/etc/mmdvm/MMDVM.ini
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/DMRIds.dat $(1)/etc/mmdvm/DMRIds.dat
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/NXDN.csv $(1)/etc/mmdvm/NXDN.csv
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/RSSI.dat $(1)/etc/mmdvm/RSSI.dat
endef

$(eval $(call BuildPackage,mmdvmhost))
