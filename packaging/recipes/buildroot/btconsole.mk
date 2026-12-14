################################################################################
#
# btconsole: from the release's source tarballs (packaging/recipes/README.md)
#
################################################################################

BTCONSOLE_VERSION = 0.7.0
BTCONSOLE_SOURCE = btconsole-v$(BTCONSOLE_VERSION)-src.tar.gz
BTCONSOLE_SITE = https://github.com/remcovanmook/bt-console/releases/download/v$(BTCONSOLE_VERSION)
BTCONSOLE_BASU = v0.2.1
BTCONSOLE_EXTRA_DOWNLOADS = basu-$(BTCONSOLE_BASU)-src.tar.gz
BTCONSOLE_LICENSE = GPL-2.0+, LGPL-2.1+ (basu), BSD-2-Clause (micro-ecc), BSD-2-Clause or CC0-1.0 (Monocypher)
BTCONSOLE_LICENSE_FILES = LICENSE src/vendor/monocypher/LICENCE.md src/vendor/uecc/LICENSE.txt
# meson and ninja build basu (sd-bus without systemd), which btconsole links in
BTCONSOLE_DEPENDENCIES = host-meson host-gperf

define BTCONSOLE_EXTRACT_BASU
	$(call suitable-extractor,$(BTCONSOLE_EXTRA_DOWNLOADS)) \
		$(BTCONSOLE_DL_DIR)/$(BTCONSOLE_EXTRA_DOWNLOADS) | \
		$(TAR) -C $(@D) $(TAR_OPTIONS) -
endef
BTCONSOLE_POST_EXTRACT_HOOKS += BTCONSOLE_EXTRACT_BASU

# basu for the target, with a meson cross file made as meson packages make theirs; then
# btconsole, linked dynamically as the rest of the image is. tools/basu.sh in 0.7.0 asks for git,
# though it doesn't use it here.
define BTCONSOLE_BUILD_CMDS
	mkdir -p $(@D)/build/target
	sed $(call PKG_MESON_CROSSCONFIG_SED,TARGET_CFLAGS,TARGET_CXXFLAGS,TARGET_LDFLAGS,TARGET_FCFLAGS) \
		> $(@D)/build/target/cross.conf
	cd $(@D) && PATH=$(BR_PATH) BASU_SRC=$(@D)/basu-$(BTCONSOLE_BASU) \
		tools/basu.sh $(@D)/build/target/prefix $(@D)/build/target/cross.conf
	$(TARGET_MAKE_ENV) $(MAKE) -C $(@D) CC="$(TARGET_CC)" CFLAGS="$(TARGET_CFLAGS)" \
		LDFLAGS="$(TARGET_LDFLAGS)" BASU=$(@D)/build/target/prefix \
		VERSION=v$(BTCONSOLE_VERSION) btconsole
endef

define BTCONSOLE_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/btconsole $(TARGET_DIR)/usr/bin/btconsole
	$(INSTALL) -D -m 0644 $(@D)/init/conf/btconsole.conf $(TARGET_DIR)/etc/btconsole/btconsole.conf
endef

define BTCONSOLE_INSTALL_INIT_SYSV
	sed 's|/usr/local/bin/btconsole|/usr/bin/btconsole|' $(@D)/init/sysvinit/btconsole > $(@D)/S50btconsole
	$(INSTALL) -D -m 0755 $(@D)/S50btconsole $(TARGET_DIR)/etc/init.d/S50btconsole
endef

define BTCONSOLE_INSTALL_INIT_SYSTEMD
	sed 's|@PREFIX@|/usr|' $(@D)/init/systemd/btconsole.service > $(@D)/btconsole.service
	$(INSTALL) -D -m 0644 $(@D)/btconsole.service $(TARGET_DIR)/usr/lib/systemd/system/btconsole.service
endef

$(eval $(generic-package))
