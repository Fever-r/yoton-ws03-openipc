# SPDX-License-Identifier: MIT
# Path A build wrapper: a stock OpenIPC/firmware checkout at the pinned commit, plus this layer.
#
#   make firmware   clone OpenIPC/firmware into build/firmware and check out the pin
#   make apply      apply the layer (scripts/apply_layer.sh) to build/firmware
#   make image      make BOARD=ak3918av130_ws03_lite in build/firmware (long; needs network)
#   make legal-info Buildroot's licence/source bundle for the built image
#   make check      flasher selftest + unit tests (no hardware, no network)
#
# A full clean-room build from a fresh clone has not been run end to end by the project yet
# [UNVERIFIED]: the layer was proven to reproduce the v1.0.0 source tree exactly (see
# docs/BUILD.md), and v1.0.0 itself was built from that tree.

include upstream.lock

BUILD ?= build
FW    := $(BUILD)/firmware
PY    ?= python3

.PHONY: firmware apply image legal-info check clean

firmware:
	@test -d $(FW)/.git || git clone $(FIRMWARE_URL) $(FW)
	git -C $(FW) checkout --detach $(FIRMWARE_PIN)

apply: firmware
	scripts/apply_layer.sh $(FW)

image:
	$(MAKE) -C $(FW) BOARD=$(DEFCONFIG)

legal-info:
	$(MAKE) -C $(FW)/output legal-info

check:
	cd tools/ws03-flasher && $(PY) -I -B ws03_flasher.py selftest
	cd tools/ws03-flasher && $(PY) -I -B -m unittest discover -s tests

clean:
	rm -rf $(BUILD)
