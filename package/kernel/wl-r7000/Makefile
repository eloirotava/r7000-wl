include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=wl-r7000
PKG_VERSION:=7.14.164.18
PKG_RELEASE:=1

include $(INCLUDE_DIR)/package.mk

define KernelPackage/wl-r7000
  SUBMENU:=Wireless Drivers
  TITLE:=Broadcom wl 7.14 (BCM4360) com nucleo binario do DD-WRT
  DEPENDS:=@TARGET_bcm53xx +kmod-nf-conntrack +kmod-cfg80211 +@DRIVER_11AC_SUPPORT
  FILES:=$(PKG_BUILD_DIR)/wl.ko
endef

# cfg80211 do backports (pacote mac80211), como os drivers de fora da
# arvore do OpenWrt (mt76): os headers dele passam na frente dos do kernel
NOSTDINC_FLAGS = \
	$(KERNEL_NOSTDINC_FLAGS) \
	-I$(PKG_BUILD_DIR) \
	-I$(STAGING_DIR)/usr/include/mac80211-backport/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211-backport \
	-I$(STAGING_DIR)/usr/include/mac80211/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211 \
	-include backport/autoconf.h \
	-include backport/backport.h

define KernelPackage/wl-r7000/description
  Driver wl da Broadcom para os BCM4360 do Netgear R7000.  A arvore
  Broadcom (src/brcm) e o nucleo juntado (src/core/wl_core.o) sao
  preparados fora daqui por scripts/fetch-brcm.sh e scripts/prep-core.sh.
  Roda em kernel sem patch: o nucleo opera numa imitacao do sk_buff
  (struct wl_pkt, src/wl_pkt.h).
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	test -f $(PKG_BUILD_DIR)/core/wl_core.o || \
		{ echo "falta src/core/wl_core.o (rode scripts/prep-core.sh)"; false; }
endef

define Build/Compile
	$(KERNEL_MAKE) M=$(PKG_BUILD_DIR) NOSTDINC_FLAGS="$(NOSTDINC_FLAGS)" modules
endef

$(eval $(call KernelPackage,wl-r7000))
