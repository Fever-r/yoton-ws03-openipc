################################################################################
#
# ws03-userland
#
################################################################################

# Sources in this package are local (SITE_METHOD = local). smolrtsp and the
# four header-only libraries it needs are public MIT tarballs, pinned and
# hashed below, fetched at build time into the download directory. No file
# extracted from a camera is fetched or installed. See README.md.

WS03_USERLAND_SITE = $(WS03_USERLAND_PKGDIR)/src
WS03_USERLAND_SITE_METHOD = local
# The userland is MIT; sensor_sc4336 and sensor_sc3336 are the project's
# GPL-2.0 drivers.
WS03_USERLAND_LICENSE = MIT, GPL-2.0
WS03_USERLAND_LICENSE_FILES = ak_rtsp/LICENSE webui/LICENSE \
	sensor_sc4336/sc4336.c sensor_sc3336/sc3336.c aux/ws03_common.h \
	audio/ws03_audio.c

WS03_USERLAND_DEPENDENCIES = anyka-osdrv-ak3918av130

WS03_USERLAND_SMOLRTSP_URL = https://github.com/OpenIPC/smolrtsp/archive/2d879d3657638bbb55fab3ba6149c86d8a8637da.tar.gz
WS03_USERLAND_SMOLRTSP_SHA = fa2e9cb96d10c5e0c615868e5847b1ff98e7f71cbfcabb8cd1c30ac5548b4476
WS03_USERLAND_SLICE99_URL = https://github.com/hirrolot/slice99/archive/refs/tags/v0.7.8.tar.gz
WS03_USERLAND_SLICE99_SHA = 07b06b29d06eb74798d85e34b2b50af330f5480e96457bcbfd20f5c6f61d1a30
WS03_USERLAND_METALANG99_URL = https://github.com/hirrolot/metalang99/archive/refs/tags/v1.13.5.tar.gz
WS03_USERLAND_METALANG99_SHA = f3d1607d76b4b081d3295661c4c2b8d5fde4d5018b1aa409c84fb3a6660ffb90
WS03_USERLAND_DATATYPE99_URL = https://github.com/hirrolot/datatype99/archive/refs/tags/v1.6.5.tar.gz
WS03_USERLAND_DATATYPE99_SHA = f38c077afdb91b7d754321be5d3c4a43ed5420c1ad51514d1de20023960f9a8e
WS03_USERLAND_INTERFACE99_URL = https://github.com/hirrolot/interface99/archive/refs/tags/v1.0.2.tar.gz
WS03_USERLAND_INTERFACE99_SHA = 8bd007c48cf05436ced60884e8e3a05ede46105f3efae9bf29e0f4d30f938f9e

# Build-host paths stay out of the binaries: assert() in smolrtsp and its
# header-only libraries expands __FILE__, which is an absolute path under
# $(@D) here. GCC rewrites that prefix to ".".
WS03_USERLAND_PREFIX_MAP = -ffile-prefix-map=$(@D)=.

# The kernel banner ("Linux version ... (user@host)") is in every dmesg and
# boot log; give it a fixed name instead of the build host's user and host.
ifeq ($(BR2_PACKAGE_WS03_USERLAND),y)
LINUX_MAKE_ENV += KBUILD_BUILD_USER=openipc KBUILD_BUILD_HOST=openipc
endif

# The tarballs are kept in Buildroot's download directory
# ($(WS03_USERLAND_DL_DIR)) and checked against the pinned sha256 before
# every use, so a rebuild or dirclean does not fetch them again and an
# offline rebuild works once they are there. A cached file with the wrong
# hash is fetched again.
define WS03_USERLAND_FETCH
	mkdir -p $(@D)/dl $(WS03_USERLAND_DL_DIR) && \
	if ! echo "$(3)  $(WS03_USERLAND_DL_DIR)/$(1).tar.gz" | sha256sum -c --status - 2>/dev/null; then \
		wget -q -O $(WS03_USERLAND_DL_DIR)/$(1).tar.gz.tmp $(2) && \
		mv -f $(WS03_USERLAND_DL_DIR)/$(1).tar.gz.tmp $(WS03_USERLAND_DL_DIR)/$(1).tar.gz; \
	fi && \
	echo "$(3)  $(WS03_USERLAND_DL_DIR)/$(1).tar.gz" | sha256sum -c - && \
	tar -xzf $(WS03_USERLAND_DL_DIR)/$(1).tar.gz -C $(@D)/dl
endef

define WS03_USERLAND_BUILD_CMDS
	$(call WS03_USERLAND_FETCH,smolrtsp,$(WS03_USERLAND_SMOLRTSP_URL),$(WS03_USERLAND_SMOLRTSP_SHA))
	$(call WS03_USERLAND_FETCH,slice99,$(WS03_USERLAND_SLICE99_URL),$(WS03_USERLAND_SLICE99_SHA))
	$(call WS03_USERLAND_FETCH,metalang99,$(WS03_USERLAND_METALANG99_URL),$(WS03_USERLAND_METALANG99_SHA))
	$(call WS03_USERLAND_FETCH,datatype99,$(WS03_USERLAND_DATATYPE99_URL),$(WS03_USERLAND_DATATYPE99_SHA))
	$(call WS03_USERLAND_FETCH,interface99,$(WS03_USERLAND_INTERFACE99_URL),$(WS03_USERLAND_INTERFACE99_SHA))
	set -e; smol=$(@D)/dl/smolrtsp-2d879d3657638bbb55fab3ba6149c86d8a8637da; \
	inc="-I$(@D)/ak_rtsp -I$$smol/include \
		-I$(@D)/dl/slice99-0.7.8 \
		-I$(@D)/dl/datatype99-1.6.5 \
		-I$(@D)/dl/interface99-1.0.2 \
		-I$(@D)/dl/metalang99-1.13.5/include"; \
	cflags="-std=gnu99 -mcpu=arm926ej-s -mfloat-abi=soft -Os -Wall -DSMOLRTSP_WITH_H264 \
		$(WS03_USERLAND_PREFIX_MAP) $$inc"; \
	ts="$${SOURCE_DATE_EPOCH:+$$(date -u -d "@$$SOURCE_DATE_EPOCH" +%F\ %T)}"; \
	ts=$${ts:-reproducible}; \
	printf '#pragma once\n#define BUILD_NUMBER 2\n#define BUILD_TIMESTAMP "%s"\n#define GIT_HASH "%s"\n' \
		"$$ts" "ws03-userland" > $(@D)/ak_rtsp/version_info.h; \
	srcs="$(@D)/ak_rtsp/main.c $(@D)/ak_rtsp/isp.c $(@D)/ak_rtsp/vi.c \
		$(@D)/ak_rtsp/venc.c $(@D)/ak_rtsp/audio.c $(@D)/ak_rtsp/g711.c \
		$(@D)/ak_rtsp/jpeg_enc.c $(@D)/ak_rtsp/rtsp.c $(@D)/ak_rtsp/rtsp_auth.c $(@D)/ak_rtsp/nal_split.c \
		$(@D)/ak_rtsp/ircut.c \
		$(@D)/ak_rtsp/ae.c \
		$(@D)/ak_rtsp/night_engine.c $(@D)/ak_rtsp/night.c \
		$(@D)/ak_rtsp/control.c $(@D)/ak_rtsp/version.c \
		$$smol/src/*.c $$smol/src/types/*.c $$smol/src/writer/*.c \
		$$smol/src/transport/*.c $$smol/src/nal/h264.c"; \
	$(TARGET_CC) $$cflags -o $(@D)/ak_rtsp/ak_rtsp $$srcs -pthread; \
	$(TARGET_CC) $$cflags -o $(@D)/ak_rtsp/check-password \
		$(@D)/ak_rtsp/check_password.c $(@D)/ak_rtsp/rtsp_auth.c; \
	$(TARGET_CC) -mcpu=arm926ej-s -Os -Wall -Wextra -Werror $(WS03_USERLAND_PREFIX_MAP) \
		-o $(@D)/webui/ws03-ctrl $(@D)/webui/ws03_ctrl.c; \
	$(TARGET_CC) -mcpu=arm926ej-s -Os -Wall -Wextra -Werror -pthread \
		$(WS03_USERLAND_PREFIX_MAP) -o $(@D)/aux/ws03-motor $(@D)/aux/ws03_motor.c; \
	$(TARGET_CC) -mcpu=arm926ej-s -Os -Wall -Wextra -Werror \
		$(WS03_USERLAND_PREFIX_MAP) -o $(@D)/aux/ws03-io $(@D)/aux/ws03_io.c; \
	$(TARGET_CC) -mcpu=arm926ej-s -Os -Wall -Wextra -Werror \
		$(WS03_USERLAND_PREFIX_MAP) -o $(@D)/audio/ws03-audio $(@D)/audio/ws03_audio.c -lm
	$(LINUX_MAKE_ENV) $(MAKE) -C $(LINUX_DIR) $(LINUX_MAKE_FLAGS) \
		KBUILD_EXTRA_SYMBOLS=$(@D)/sensor_sc4336/ak_i2c.symvers \
		PWD=$(@D)/sensor_sc4336 M=$(@D)/sensor_sc4336 modules
	$(LINUX_MAKE_ENV) $(MAKE) -C $(LINUX_DIR) $(LINUX_MAKE_FLAGS) \
		KBUILD_EXTRA_SYMBOLS=$(@D)/sensor_sc3336/ak_i2c.symvers \
		PWD=$(@D)/sensor_sc3336 M=$(@D)/sensor_sc3336 modules
endef

define WS03_USERLAND_INSTALL_TARGET_CMDS
	$(INSTALL) -m 0755 -d $(TARGET_DIR)/usr/bin $(TARGET_DIR)/ak
	$(INSTALL) -m 0755 -D $(@D)/ak_rtsp/ak_rtsp $(TARGET_DIR)/usr/bin/ak_rtsp
	ln -sf /usr/bin/ak_rtsp $(TARGET_DIR)/ak/ak_rtsp
	$(INSTALL) -m 0755 -D $(@D)/webui/ws03-ctrl $(TARGET_DIR)/usr/bin/ws03-ctrl
	# Auxiliary tools: PTZ stepper daemon, the LED / reset-button / PWM multi-call
	# binary (one file, three argv[0] names), sensor telemetry, and audio. All MIT,
	# built from src/aux and src/audio; S95ws03 starts each only if it is present,
	# so the image keeps working when one is not. ws03-pwm needs ak_pwm_char.ko,
	# which this tree does not carry, so it reports that instead of a PWM value.
	$(INSTALL) -m 0755 -D $(@D)/aux/ws03-motor $(TARGET_DIR)/usr/bin/ws03-motor
	$(INSTALL) -m 0755 -D $(@D)/aux/ws03-io $(TARGET_DIR)/usr/bin/ws03-io
	ln -sf ws03-io $(TARGET_DIR)/usr/bin/ws03-led
	ln -sf ws03-io $(TARGET_DIR)/usr/bin/ws03-buttond
	ln -sf ws03-io $(TARGET_DIR)/usr/bin/ws03-pwm
	ln -sf ws03-io $(TARGET_DIR)/usr/bin/ws03-dnsd
	$(INSTALL) -m 0755 -D $(WS03_USERLAND_PKGDIR)/files/claim-commit \
		$(TARGET_DIR)/usr/lib/ws03/claim-commit
	$(INSTALL) -m 0755 -D $(@D)/ak_rtsp/check-password $(TARGET_DIR)/usr/lib/ws03/check-password
	$(INSTALL) -m 0755 -D $(@D)/aux/ws03-hwinfo $(TARGET_DIR)/usr/bin/ws03-hwinfo
	$(INSTALL) -m 0755 -D $(@D)/audio/ws03-audio $(TARGET_DIR)/usr/bin/ws03-audio
	$(INSTALL) -m 0755 -d $(TARGET_DIR)/etc/sensor
	# ISP tuning: the public Anyka AV130 SDK image's SC2331X 2-lane profile.
	# Extracted from ANYKA_130L.IMG (16,777,728 B, image sha256 c04d0f1e..00ed),
	# member /etc/isp_sc2331x_mipi_2lane_av130_tri_fsync.conf (188,272 B, sha256
	# 3a9e369b.., md5 e2f9a502..), unmodified, and not taken from a camera. The
	# SDK mirror declares no licence, so the image discloses this file rather
	# than warranting it: see /usr/share/licenses/THIRD_PARTY_NOTICES.md 4.2.
	# ak_rtsp reads it from /etc/sensor when no live /tmp/sensor_isp.conf
	# override exists, so a flash boot has video with nothing staged on an SD
	# card.
	$(INSTALL) -m 0644 -D \
		$(WS03_USERLAND_PKGDIR)/files/etc/sensor/isp_sc2331x_mipi_2lane_av130_tri_fsync.conf \
		$(TARGET_DIR)/etc/sensor/isp_sc2331x_mipi_2lane_av130_tri_fsync.conf
	# Per-sensor clean-room profiles: the same public-SDK file with day-subfile
	# edits only, made with the project's isp_conf_tuner.py, never taken from a
	# camera. The whole night subfile (94,132 B, sha256 0cd14f3f..) is
	# byte-identical to the SDK file, so the Option 1 IR fingerprints are
	# unaffected. Each SensorProfile row in ak_rtsp names its own file, so the
	# SC4336 and SC3336 units load different tuning while the unmodified SDK
	# profile above stays as the last fallback.
	#  isp_sc4336.conf  md5 bd7a0fe8.. sha256 26e48970..  415 bytes changed
	#  isp_sc3336.conf  md5 537764f8.. sha256 af1e668f..   69 bytes changed
	# See /usr/share/licenses/THIRD_PARTY_NOTICES.md 4.2.
	$(INSTALL) -m 0644 -D \
		$(WS03_USERLAND_PKGDIR)/files/etc/sensor/isp_sc4336.conf \
		$(TARGET_DIR)/etc/sensor/isp_sc4336.conf
	$(INSTALL) -m 0644 -D \
		$(WS03_USERLAND_PKGDIR)/files/etc/sensor/isp_sc3336.conf \
		$(TARGET_DIR)/etc/sensor/isp_sc3336.conf
	$(INSTALL) -m 0755 -d $(TARGET_DIR)/lib/modules/$(LINUX_VERSION_PROBED)/anyka
	$(INSTALL) -m 0644 $(@D)/sensor_sc4336/sensor_sc4336.ko \
		$(TARGET_DIR)/lib/modules/$(LINUX_VERSION_PROBED)/anyka/
	$(INSTALL) -m 0644 $(@D)/sensor_sc3336/sensor_sc3336.ko \
		$(TARGET_DIR)/lib/modules/$(LINUX_VERSION_PROBED)/anyka/
endef

# Shell, HTML and the claim page are applied by late-overlays.list, after the
# shared overlay, so this package's S85ws03httpd (claim mode) wins. The overlay
# also carries S50dropbear with -B dropped: -B makes dropbear accept an empty
# root password, and an unclaimed camera's is empty, so the stock script leaves
# root reachable over the network before the owner claims the camera. Claiming
# uses the setup page (an SD-card Wi-Fi file only puts that page on the home
# network) or the serial console; claimed SSH is unchanged.

$(eval $(generic-package))
