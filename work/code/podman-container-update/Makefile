CC ?= gcc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2
LDFLAGS ?=

BUILD_DIR := build
COMMON := src/sat_container_common.c

.PHONY: all clean test

all: $(BUILD_DIR)/sat-container-updater $(BUILD_DIR)/sat-container-activator

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/sat-container-updater: src/sat_container_updater.c $(COMMON) src/sat_container_common.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) src/sat_container_updater.c $(COMMON) -o $@

$(BUILD_DIR)/sat-container-activator: src/sat_container_activator.c $(COMMON) src/sat_container_common.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) src/sat_container_activator.c $(COMMON) -o $@

test: all
	$(MAKE) -C ../manifest-signature all
	SAT_MANIFEST_VERIFY_BIN=$(CURDIR)/../manifest-signature/build/sat-manifest-verify \
	SAT_MANIFEST_SIGN_BIN=$(CURDIR)/../manifest-signature/build/sat-manifest-sign \
	SAT_MANIFEST_KEYGEN_BIN=$(CURDIR)/../manifest-signature/build/sat-manifest-keygen \
	  tests/run_tests.sh

clean:
	rm -rf $(BUILD_DIR)
