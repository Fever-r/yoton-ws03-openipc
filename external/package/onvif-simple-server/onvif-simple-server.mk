################################################################################
#
# onvif-simple-server
#
################################################################################

ONVIF_SIMPLE_SERVER_SITE = $(call github,roleoroleo,onvif_simple_server,$(ONVIF_SIMPLE_SERVER_VERSION))
ONVIF_SIMPLE_SERVER_VERSION = c2994f84e7816a22d37e415dfb065251a5942e62

ONVIF_SIMPLE_SERVER_DEPENDENCIES = json-c zlib
ifeq ($(BR2_PACKAGE_MBEDTLS_OPENIPC),y)
ONVIF_SIMPLE_SERVER_DEPENDENCIES += mbedtls-openipc
else
ONVIF_SIMPLE_SERVER_DEPENDENCIES += mbedtls
endif
# GPL-3.0: the package's own LICENSE is the GPLv3 text, conf.c says "version
# 3", and the upstream README says GPLv3. This was "MIT" until the legal audit
# (P0-2), which copied the wrong value into legal-info/manifest.csv. Both
# binaries the package installs are GPLv3.
ONVIF_SIMPLE_SERVER_LICENSE = GPL-3.0
ONVIF_SIMPLE_SERVER_LICENSE_FILES = LICENSE

# The WS03's port-80 WebUI must not serve the ONVIF CGI or its XML templates.
ONVIF_SIMPLE_SERVER_WWW = $(if $(BR2_PACKAGE_WS03_USERLAND),/usr/share/ws03/onvif-http,/var/www)/onvif
ONVIF_SIMPLE_SERVER_CGI = $(if $(BR2_PACKAGE_WS03_USERLAND),/usr/lib/ws03/onvif-cgi,/usr/sbin/onvif_simple_server)
ONVIF_SIMPLE_SERVER_SERVICES = device_service deviceio_service events_service media_service \
	media2_service ptz_service imaging_service analytics_service

define ONVIF_SIMPLE_SERVER_BUILD_CMDS
	$(TARGET_CONFIGURE_OPTS) $(MAKE) -C $(@D) HAVE_MBEDTLS=1 USE_ZLIB=1 \
		onvif_simple_server wsd_simple_server
endef

define ONVIF_SIMPLE_SERVER_INSTALL_TARGET_CMDS
	$(INSTALL) -m 0755 -d $(TARGET_DIR)/usr/sbin
	$(INSTALL) -m 0755 -t $(TARGET_DIR)/usr/sbin $(@D)/onvif_simple_server
	$(INSTALL) -m 0755 -t $(TARGET_DIR)/usr/sbin $(@D)/wsd_simple_server
	$(INSTALL) -m 0755 -d $(TARGET_DIR)/etc
	$(INSTALL) -m 0644 -t $(TARGET_DIR)/etc $(ONVIF_SIMPLE_SERVER_PKGDIR)/files/onvif.conf
	$(INSTALL) -m 0755 -d $(TARGET_DIR)/etc/init.d
	$(INSTALL) -m 0755 -t $(TARGET_DIR)/etc/init.d $(ONVIF_SIMPLE_SERVER_PKGDIR)/files/S96onvifserver
	set -e; for d in $(ONVIF_SIMPLE_SERVER_SERVICES:%=%_files) generic_files wsd_files; do \
		$(INSTALL) -m 0755 -d "$(TARGET_DIR)$(ONVIF_SIMPLE_SERVER_WWW)/$$d"; \
		$(INSTALL) -m 0644 -t "$(TARGET_DIR)$(ONVIF_SIMPLE_SERVER_WWW)/$$d" $(@D)/$$d/*.xml; \
	done
	set -e; for s in $(ONVIF_SIMPLE_SERVER_SERVICES); do \
		ln -sf "$(ONVIF_SIMPLE_SERVER_CGI)" "$(TARGET_DIR)$(ONVIF_SIMPLE_SERVER_WWW)/$$s"; \
	done
endef

$(eval $(generic-package))
