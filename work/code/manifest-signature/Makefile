CC ?= gcc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2
LDFLAGS ?=
LDLIBS ?= -lcrypto
BUILD_DIR ?= build

.PHONY: all clean test

all: $(BUILD_DIR)/sat-manifest-verify \
     $(BUILD_DIR)/sat-manifest-sign \
     $(BUILD_DIR)/sat-manifest-keygen

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/sat-manifest-verify: src/sat_manifest_crypto.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -DSAT_MANIFEST_TOOL_VERIFY $< -o $@ $(LDLIBS)

$(BUILD_DIR)/sat-manifest-sign: src/sat_manifest_crypto.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -DSAT_MANIFEST_TOOL_SIGN $< -o $@ $(LDLIBS)

$(BUILD_DIR)/sat-manifest-keygen: src/sat_manifest_crypto.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -DSAT_MANIFEST_TOOL_KEYGEN $< -o $@ $(LDLIBS)

test: all
	VERIFY_BIN=$(CURDIR)/$(BUILD_DIR)/sat-manifest-verify \
	SIGN_BIN=$(CURDIR)/$(BUILD_DIR)/sat-manifest-sign \
	KEYGEN_BIN=$(CURDIR)/$(BUILD_DIR)/sat-manifest-keygen \
	  tests/run_tests.sh

clean:
	rm -rf $(BUILD_DIR)
