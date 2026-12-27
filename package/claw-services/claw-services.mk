CLAW_SERVICES_VERSION = snapshot
CLAW_SERVICES_SITE = $(BR2_EXTERNAL_CLAW_PATH)/services
CLAW_SERVICES_SITE_METHOD = local
CLAW_SERVICES_DEPENDENCIES = cairo host-pkgconf host-wayland libxkbcommon wayland

CLAW_SERVICES_PROGRAMS = \
	claw-home-keyd claw-low-battery claw-usb-controller-recover claw-miracast-panel \
	claw-idle-power claw-display-output claw-audio-output claw-hdmi-edid \
	claw-launch claw-game-session claw-panels claw-screencast-backend \
	claw-eden-controllers claw-dolphin-controllers claw-openbor-sor4-profile \
	claw-home-reset claw-dictation claw-activity-check claw-boot-timeline \
	claw-s6-generate claw-wait-signals claw-ai-terminal claw-power-mode

define CLAW_SERVICES_ADAPT_TOOLCHAIN
	patch -d "$(@D)" -p1 --dry-run -R -f -s < "$(CLAW_SERVICES_PKGDIR)/buildroot-hdmi.patch" >/dev/null 2>&1 || \
		patch -d "$(@D)" -p1 -N < "$(CLAW_SERVICES_PKGDIR)/buildroot-hdmi.patch"
	sed -i 's|^[[:blank:]]*strip \$$@|\t$(TARGET_STRIP) $$@|' $(@D)/services/Makefile
	sed -i '/^#include <linux\/close_range\.h>$$/d; s/syscall(SYS_close_range, /close_range(/' \
		$(@D)/services/claw-launch.c $(@D)/services/claw-game-session.c \
		$(@D)/services/claw-home-reset.c $(@D)/services/claw-dictation.c
	sed -i -E 's/^CFLAGS \+?= /override CFLAGS += /' $(@D)/keyboard/config.mk
endef
CLAW_SERVICES_POST_RSYNC_HOOKS += CLAW_SERVICES_ADAPT_TOOLCHAIN

define CLAW_SERVICES_BUILD_CMDS
	$(TARGET_MAKE_ENV) $(MAKE1) $(TARGET_CONFIGURE_OPTS) -C $(@D)/services \
		CFLAGS="$(TARGET_CFLAGS) -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror" \
		BUILD=buildroot-out \
		PROGRAMS="$(CLAW_SERVICES_PROGRAMS)"
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) -std=c17 -Wall -Wextra -Werror \
		$(BR2_EXTERNAL_CLAW_PATH)/runtime/sudo/claw-sudo.c $(TARGET_LDFLAGS) -o $(@D)/claw-sudo
	$(TARGET_MAKE_ENV) $(TARGET_CONFIGURE_OPTS) $(MAKE1) -C $(@D)/keyboard wvkbd-claw
endef

define CLAW_SERVICES_INSTALL_TARGET_CMDS
	$(INSTALL) -d $(TARGET_DIR)/opt/claw-sdl-launcher/services/build
	for program in claw-bridge $(CLAW_SERVICES_PROGRAMS); do \
		$(INSTALL) -m 0755 $(@D)/services/buildroot-out/$$program \
			$(TARGET_DIR)/opt/claw-sdl-launcher/services/build/$$program || exit; \
	done
	$(INSTALL) -D -m 0755 $(@D)/services/buildroot-out/claw-hdmi-edid $(TARGET_DIR)/usr/local/bin/claw-hdmi-edid
	$(INSTALL) -D -m 0755 $(@D)/claw-sudo $(TARGET_DIR)/usr/local/bin/sudo
	$(INSTALL) -D -m 0755 $(@D)/services/buildroot-out/claw-power-mode $(TARGET_DIR)/usr/local/bin/claw-power-mode
	$(INSTALL) -D -m 0755 $(@D)/keyboard/wvkbd-claw $(TARGET_DIR)/opt/claw-sdl-launcher/keyboard/wvkbd-claw
endef

define CLAW_SERVICES_PERMISSIONS
	/usr/local/bin/claw-hdmi-edid f 4750 0 1000 - - - - -
	/usr/local/bin/sudo f 4750 0 1000 - - - - -
	/usr/local/bin/claw-power-mode f 4755 0 0 - - - - -
endef

$(eval $(generic-package))
