.PHONY: test test-signature test-delta test-ab test-container test-resume clean

test: test-signature test-delta test-ab test-container test-resume

test-signature:
	$(MAKE) -C work/code/manifest-signature test

test-delta:
	$(MAKE) -C work/code/delta-update test

test-ab:
	$(MAKE) -C work/code/ab-rootfs-update test

test-container:
	$(MAKE) -C work/code/podman-container-update test

test-resume:
	$(MAKE) -C work/code/host-tools test

clean:
	$(MAKE) -C work/code/manifest-signature clean
	$(MAKE) -C work/code/delta-update clean
	$(MAKE) -C work/code/ab-rootfs-update clean
	$(MAKE) -C work/code/podman-container-update clean
	$(MAKE) -C work/code/host-tools clean
