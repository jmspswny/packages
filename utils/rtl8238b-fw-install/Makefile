# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=rtl8238b-fw-install
PKG_RELEASE:=1

PKG_MAINTAINER:=James Sweeney <github@jmspswny.com>
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/rtl8238b-fw-install
  SECTION:=utils
  CATEGORY:=Utilities
  DEPENDS:=+liblzma
  TITLE:=Install RTL8238B PSE firmware from a Ubiquiti firmware image
endef

define Package/rtl8238b-fw-install/description
 Extracts the Realtek RTL8238B PoE PSE firmware from a Ubiquiti UniFi
 Switch Flex (USF5P) firmware image and installs it to
 /lib/firmware/rtl8238b-pse.bin, where it is kept across sysupgrade.
 The firmware is not redistributable; download the USF5P switch
 firmware from Ubiquiti and pass it to rtl8238b-fw-install.
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		CC="$(TARGET_CC)" \
		CFLAGS="$(TARGET_CFLAGS)" \
		LDFLAGS="$(TARGET_LDFLAGS)"
endef

define Package/rtl8238b-fw-install/install
	$(INSTALL_DIR) $(1)/usr/bin $(1)/usr/sbin $(1)/lib/upgrade/keep.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/rtl8238b-fw-extract $(1)/usr/bin/
	$(INSTALL_BIN) ./files/rtl8238b-fw-install $(1)/usr/sbin/
	$(INSTALL_DATA) ./files/rtl8238b-fw-install.keep \
		$(1)/lib/upgrade/keep.d/rtl8238b-fw-install
endef

$(eval $(call BuildPackage,rtl8238b-fw-install))
