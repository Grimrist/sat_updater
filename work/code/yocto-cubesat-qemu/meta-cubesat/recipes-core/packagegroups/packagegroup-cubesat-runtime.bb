SUMMARY = "Runtime tools for a minimal CubeSat-like QEMU image"
LICENSE = "MIT"

inherit packagegroup

RDEPENDS:${PN} = " \
    bash \
    busybox \
    dropbear \
    e2fsprogs \
    ethtool \
    iproute2 \
    iproute2-tc \
    iputils \
    kernel-module-sch-netem \
    kernel-module-sch-tbf \
    kmod \
    podman \
	    procps \
	    sat-manifest-signature \
	    sat-container-update \
    sat-delta-update \
    sat-firmware-handoff \
    sat-net-update-receiver \
    sat-rootfs-ab \
    sat-suite-test \
    sat-updater \
    sat-uplink-tc \
    sat-update-watchdog \
    strace \
    tzdata \
    util-linux \
    "

RDEPENDS:${PN}:append:genericarm64 = " sat-uboot-ab"
