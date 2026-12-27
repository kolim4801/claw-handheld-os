CLAW_LABWC_VERSION = 0.20.3
CLAW_LABWC_SITE = $(call github,labwc,labwc,$(CLAW_LABWC_VERSION))
CLAW_LABWC_LICENSE = GPL-2.0-or-later
CLAW_LABWC_LICENSE_FILES = LICENSE
CLAW_LABWC_DEPENDENCIES = host-pkgconf host-wayland cairo libglib2 libpng librsvg libsfdo libxml2 pango wlroots xwayland
CLAW_LABWC_CONF_OPTS = -Dxwayland=enabled -Dman-pages=disabled -Dnls=disabled -Dsystemd-session=disabled

$(eval $(meson-package))
