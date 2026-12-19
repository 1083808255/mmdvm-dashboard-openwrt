include $(TOPDIR)/rules.mk

PKG_NAME:=mmdvm-dashboard
PKG_VERSION:=1.0
PKG_RELEASE:=1
PKG_LICENSE:=MIT
PKG_MAINTAINER:=MMDVM Dashboard

include $(INCLUDE_DIR)/package.mk

define Package/mmdvm-dashboard
  SECTION:=net
  CATEGORY:=Network
  TITLE:=MMDVM Dashboard (ucode CGI web UI)
  URL:=https://github.com/1083808255/mmdvm-dashboard-openwrt
  DEPENDS:=+ucode +ucode-mod-fs +uhttpd +uclient-fetch +ca-bundle +libustream-openssl +curl
  PKGARCH:=all
endef

define Package/mmdvm-dashboard/description
  MMDVM Dashboard for OpenWrt: uhttpd + ucode CGI backend with a
  single-page front end for MMDVMHost and DMRGateway.
endef

define Build/Prepare
	$(INSTALL_DIR) $(PKG_BUILD_DIR)
	$(CP) ./files/* $(PKG_BUILD_DIR)/
endef

define Build/Configure
endef

define Build/Compile
endef

DASH_ENDPOINTS:=auth basic calibration configs duplex fw ids lastheard lhclear live livecfg log luci page ports screen screeninfo services status system tg wifi xlxhosts

define Package/mmdvm-dashboard/install
	$(INSTALL_DIR) $(1)/www-dash/api
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/www-dash/app.html $(1)/www-dash/app.html
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/www-dash/index.html $(1)/www-dash/index.html
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/www-dash/VERSION $(1)/www-dash/VERSION
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/www-dash/api/api.uc $(1)/www-dash/api/api.uc
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/www-dash/api/api.uc.src $(1)/www-dash/api/api.uc.src
	$(foreach e,$(DASH_ENDPOINTS),$(LN) api.uc $(1)/www-dash/api/$(e);)
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/usr/bin/mmdvm-ids-github-sync $(1)/usr/bin/mmdvm-ids-github-sync
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/usr/bin/mmdvm-net-wait $(1)/usr/bin/mmdvm-net-wait
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/usr/bin/mmdvm-log-clean $(1)/usr/bin/mmdvm-log-clean
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/usr/bin/mmdvm-luci $(1)/usr/bin/mmdvm-luci
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/usr/bin/mmdvm-dashboard-bc-guard $(1)/usr/bin/mmdvm-dashboard-bc-guard
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/usr/bin/mmdvm-wifi-select $(1)/usr/bin/mmdvm-wifi-select
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/usr/bin/mmdvm-boardinfo $(1)/usr/bin/mmdvm-boardinfo
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/usr/bin/mmdvm-memguard $(1)/usr/bin/mmdvm-memguard
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/usr/bin/mmdvm-linkguard $(1)/usr/bin/mmdvm-linkguard
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/init.d/mmdvm-ids $(1)/etc/init.d/mmdvm-ids
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/init.d/mmdvm-ch341 $(1)/etc/init.d/mmdvm-ch341
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/init.d/mmdvm-wifi-guard $(1)/etc/init.d/mmdvm-wifi-guard
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/init.d/mmdvm-memguard $(1)/etc/init.d/mmdvm-memguard
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/83-mmdvm-logdir $(1)/etc/uci-defaults/83-mmdvm-logdir
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/84-mmdvm-rootpass $(1)/etc/uci-defaults/84-mmdvm-rootpass
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/85-mmdvm-wifi-base $(1)/etc/uci-defaults/85-mmdvm-wifi-base
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/86-mmdvm-memguard $(1)/etc/uci-defaults/86-mmdvm-memguard
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/87-mmdvm-sysupgrade-keep $(1)/etc/uci-defaults/87-mmdvm-sysupgrade-keep
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/88-mmdvm-firewall-forward $(1)/etc/uci-defaults/88-mmdvm-firewall-forward
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/89-mmdvm-dashboard-bc $(1)/etc/uci-defaults/89-mmdvm-dashboard-bc
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/90-mmdvm-dashboard $(1)/etc/uci-defaults/90-mmdvm-dashboard
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/91-mmdvm-log-clean $(1)/etc/uci-defaults/91-mmdvm-log-clean
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/92-mmdvm-disable-unused $(1)/etc/uci-defaults/92-mmdvm-disable-unused
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/93-mmdvm-zram-size $(1)/etc/uci-defaults/93-mmdvm-zram-size
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/94-mmdvm-luci $(1)/etc/uci-defaults/94-mmdvm-luci
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/95-mmdvm-autostart $(1)/etc/uci-defaults/95-mmdvm-autostart
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/96-mmdvm-defaults $(1)/etc/uci-defaults/96-mmdvm-defaults
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/97-mmdvm-ids-sync $(1)/etc/uci-defaults/97-mmdvm-ids-sync
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/98-mmdvm-cn-sync $(1)/etc/uci-defaults/98-mmdvm-cn-sync
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/uci-defaults/99-mmdvm-host-ids $(1)/etc/uci-defaults/99-mmdvm-host-ids
	$(INSTALL_DIR) $(1)/etc/hotplug.d/net
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/etc/hotplug.d/net/40-mmdvm-4g $(1)/etc/hotplug.d/net/40-mmdvm-4g
endef

$(eval $(call BuildPackage,mmdvm-dashboard))
