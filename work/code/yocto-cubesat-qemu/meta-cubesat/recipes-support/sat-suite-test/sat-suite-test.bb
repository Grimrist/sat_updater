SUMMARY = "One-shot smoke test for CubeSat QEMU update tooling"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

SRC_URI = "file://sat-suite-smoke-test"

S = "${WORKDIR}"

RDEPENDS:${PN} = "bash busybox iproute2 iproute2-tc sat-delta-update sat-manifest-signature sat-rootfs-ab sat-updater sat-uplink-tc sat-update-watchdog"

do_install() {
    install -d ${D}${sbindir}
    install -m 0755 ${WORKDIR}/sat-suite-smoke-test ${D}${sbindir}/sat-suite-smoke-test
}
