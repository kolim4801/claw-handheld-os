CLAW_LAUNCHER_VERSION = snapshot
CLAW_LAUNCHER_SITE = $(BR2_EXTERNAL_CLAW_PATH)/launcher
CLAW_LAUNCHER_SITE_METHOD = local
CLAW_LAUNCHER_DEPENDENCIES = host-pkgconf host-wayland libavif libpng libxkbcommon wayland wayland-protocols
CLAW_LAUNCHER_CONF_OPTS = -DCLAW_BUILD_UI=ON -DBUILD_SHARED_LIBS=OFF
CLAW_LAUNCHER_SUPPORTS_IN_SOURCE_BUILD = NO

define CLAW_LAUNCHER_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(CLAW_LAUNCHER_BUILDDIR)/claw-launcher $(TARGET_DIR)/opt/claw-sdl-launcher/build/claw-launcher
	$(INSTALL) -D -m 0755 $(CLAW_LAUNCHER_BUILDDIR)/claw-app-wait $(TARGET_DIR)/opt/claw-sdl-launcher/build/claw-app-wait
	mkdir -p $(TARGET_DIR)/opt/claw-sdl-launcher/assets
	rsync -a $(@D)/assets/ $(TARGET_DIR)/opt/claw-sdl-launcher/assets/
endef

$(eval $(cmake-package))
