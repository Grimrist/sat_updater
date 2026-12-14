CC ?= gcc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2
BUILD_DIR ?= build

NET_RECEIVER_SRC := ../yocto-cubesat-qemu/meta-cubesat/recipes-support/sat-net-update-receiver/files/sat_net_update_receiver.c
SAT_UPDATER := ../yocto-cubesat-qemu/meta-cubesat/recipes-support/sat-updater/files/sat-updater
SIGNATURE_DIR := ../manifest-signature

.PHONY: all test clean

all: $(BUILD_DIR)/sat-net-update-receiver

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/sat-net-update-receiver: $(NET_RECEIVER_SRC) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@

test: all
	$(MAKE) -C $(SIGNATURE_DIR) all
	RECEIVER_BIN=$(CURDIR)/$(BUILD_DIR)/sat-net-update-receiver \
	SENDER_BIN=$(CURDIR)/host_sat_update_send.py \
	SAT_UPDATER_BIN=$(CURDIR)/$(SAT_UPDATER) \
	SAT_MANIFEST_VERIFY_BIN=$(CURDIR)/$(SIGNATURE_DIR)/build/sat-manifest-verify \
	SAT_MANIFEST_SIGN_BIN=$(CURDIR)/$(SIGNATURE_DIR)/build/sat-manifest-sign \
	SAT_MANIFEST_KEYGEN_BIN=$(CURDIR)/$(SIGNATURE_DIR)/build/sat-manifest-keygen \
	  tests/sat-update-resume-test

clean:
	rm -rf $(BUILD_DIR)
