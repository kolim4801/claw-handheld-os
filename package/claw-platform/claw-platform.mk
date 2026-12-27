CLAW_PLATFORM_SOURCE_DIR = $(BR2_EXTERNAL_CLAW_PATH)/.work/platform-source
CLAW_PLATFORM_VERSION := $(or $(shell test -f "$(CLAW_PLATFORM_SOURCE_DIR)/SHA256SUMS" && sha256sum "$(CLAW_PLATFORM_SOURCE_DIR)/SHA256SUMS" 2>/dev/null | cut -c1-16),0)
CLAW_PLATFORM_SITE = $(CLAW_PLATFORM_SOURCE_DIR)
CLAW_PLATFORM_SITE_METHOD = local
CLAW_PLATFORM_INSTALLED = $(BUILD_DIR)/.claw-platform.installed
CLAW_PLATFORM_DIRS = $(BUILD_DIR)/.claw-platform.dirs
CLAW_PLATFORM_MODES = $(BUILD_DIR)/.claw-platform.modes

define CLAW_PLATFORM_INSTALL_TARGET_CMDS
	cd "$(@D)" && for d in boot lib usr; do test -d "$$d" && test ! -L "$$d" || exit 1; done
	cd "$(@D)" && special=$$(find boot lib usr ! -type f ! -type d ! -type l -print -quit) && test -z "$$special"
	cd "$(@D)" && for m in SHA256SUMS SYMLINKS MODES; do test -f "$$m" && test ! -L "$$m" || exit 1; done
	cd "$(@D)" && bash -o pipefail -c 'bash "$$1" | cmp - SYMLINKS' _ "$(BR2_EXTERNAL_CLAW_PATH)/package/claw-platform/symlinks.sh"
	cd "$(@D)" && LC_ALL=C bash -o pipefail -c 'sed -E "/^[[:xdigit:]]{64}  /!q1; s/^.{66}//" SHA256SUMS | sort | tr "\n" "\0" | cmp - <(find boot lib usr SYMLINKS MODES -type f -print0 | sort -z)'
	cd "$(@D)" && sha256sum --strict --quiet -c SHA256SUMS
	# Buildroot's local rsync adjusts owner permissions. Only compare types and paths.
	cd "$(@D)" && LC_ALL=C bash -o pipefail -c 'sed -E "/^[fd]\t[0-7]{1,4}\t/!q1" MODES | cut -f1,3- | sort | cmp - <(find boot lib usr \( -type f -o -type d \) -printf "%y\t%p\n" | sort)'
	# Record paths directly from the verified tree so link targets are never included.
	cd "$(@D)" && bash -o pipefail -c 'find boot lib usr \( -type f -o -type l \) -print0 | sed -z "/\n/q1" | LC_ALL=C sort -z | tr "\0" "\n"' > "$(CLAW_PLATFORM_INSTALLED).new"
	cd "$(@D)" && bash "$(BR2_EXTERNAL_CLAW_PATH)/package/claw-platform/preflight.sh" "$(TARGET_DIR)" "$(CLAW_PLATFORM_INSTALLED)" "$(CLAW_PLATFORM_DIRS)"
	find "$(BUILD_DIR)" -maxdepth 2 -path "$(BUILD_DIR)/claw-platform-*/.stamp_target_installed" ! -path "$(@D)/.stamp_target_installed" -delete
	cd "$(@D)" && bash "$(BR2_EXTERNAL_CLAW_PATH)/package/claw-platform/install.sh" \
		"$(TARGET_DIR)" "$(CLAW_PLATFORM_INSTALLED)" "$(CLAW_PLATFORM_DIRS)" "$(CLAW_PLATFORM_MODES)"
endef

$(eval $(generic-package))
