CC ?= gcc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2
BUILD_DIR ?= build

.PHONY: all clean test signature-tools

all: $(BUILD_DIR)/sat-delta-updater $(BUILD_DIR)/sat-delta-bundle-receiver

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/sat-delta-updater: src/sat_delta_updater.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD_DIR)/sat-delta-bundle-receiver: src/sat_delta_bundle_receiver.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@

test: all
	$(MAKE) -C ../manifest-signature all
	UPDATER_BIN=$(CURDIR)/$(BUILD_DIR)/sat-delta-updater \
	SAT_UPDATER_BIN=$(CURDIR)/../yocto-cubesat-qemu/meta-cubesat/recipes-support/sat-updater/files/sat-updater \
	SAT_MANIFEST_VERIFY_BIN=$(CURDIR)/../manifest-signature/build/sat-manifest-verify \
	SAT_MANIFEST_SIGN_BIN=$(CURDIR)/../manifest-signature/build/sat-manifest-sign \
	SAT_MANIFEST_KEYGEN_BIN=$(CURDIR)/../manifest-signature/build/sat-manifest-keygen \
	  tests/sat-delta-update-smoke-test
	python3 tests/test_delta_builder.py \
	  --builder $(CURDIR)/tools/sat-delta-build.py \
	  --updater $(CURDIR)/$(BUILD_DIR)/sat-delta-updater
	RECEIVER_BIN=$(CURDIR)/$(BUILD_DIR)/sat-delta-bundle-receiver \
	UPDATER_BIN=$(CURDIR)/$(BUILD_DIR)/sat-delta-updater \
	DELTA_BUILD_BIN=$(CURDIR)/tools/sat-delta-build.py \
	DELTA_SENDER_BIN=$(CURDIR)/../host-tools/host_sat_delta_bundle_send.py \
	SAT_MANIFEST_VERIFY_BIN=$(CURDIR)/../manifest-signature/build/sat-manifest-verify \
	SAT_MANIFEST_SIGN_BIN=$(CURDIR)/../manifest-signature/build/sat-manifest-sign \
	SAT_MANIFEST_KEYGEN_BIN=$(CURDIR)/../manifest-signature/build/sat-manifest-keygen \
	  tests/sat-delta-bundle-admission-test

clean:
	rm -rf $(BUILD_DIR)
