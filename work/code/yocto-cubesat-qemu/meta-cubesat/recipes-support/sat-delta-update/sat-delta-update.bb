SUMMARY = "Differential payload update tool for CubeSat QEMU tests"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

FILESEXTRAPATHS:prepend := "${THISDIR}/../../../../delta-update/src:${THISDIR}/../../../../delta-update/tests:${THISDIR}/../../../../delta-update/examples:"

SRC_URI = "file://sat_delta_updater.c \
           file://sat_delta_bundle_receiver.c \
           file://sat-delta-bundle-receiver.service \
           file://sat-delta-update-smoke-test \
           file://manifest.example"

S = "${WORKDIR}"

inherit systemd

RDEPENDS:${PN} = "bash busybox gzip sat-manifest-signature sat-updater xz"

SYSTEMD_SERVICE:${PN} = "sat-delta-bundle-receiver.service"
SYSTEMD_AUTO_ENABLE:${PN} = "disable"

do_compile() {
    ${CC} ${CFLAGS} ${LDFLAGS} \
        ${WORKDIR}/sat_delta_updater.c \
        -o ${WORKDIR}/sat-delta-updater
    ${CC} ${CFLAGS} ${LDFLAGS} \
        ${WORKDIR}/sat_delta_bundle_receiver.c \
        -o ${WORKDIR}/sat-delta-bundle-receiver
}

do_install() {
    install -d ${D}${sbindir}
    install -m 0755 ${WORKDIR}/sat-delta-updater ${D}${sbindir}/sat-delta-updater
    install -m 0755 ${WORKDIR}/sat-delta-bundle-receiver \
        ${D}${sbindir}/sat-delta-bundle-receiver

    install -d ${D}${systemd_system_unitdir}
    install -m 0644 ${WORKDIR}/sat-delta-bundle-receiver.service \
        ${D}${systemd_system_unitdir}/sat-delta-bundle-receiver.service

    install -d ${D}${bindir}
    install -m 0755 ${WORKDIR}/sat-delta-update-smoke-test \
        ${D}${bindir}/sat-delta-update-smoke-test

    install -d ${D}${datadir}/sat-delta-update
    install -m 0644 ${WORKDIR}/manifest.example \
        ${D}${datadir}/sat-delta-update/manifest.example

    install -d ${D}${localstatedir}/spool/sat-delta-updater/work
    install -d ${D}${localstatedir}/spool/sat-delta-updater/network
}

FILES:${PN} += "${datadir}/sat-delta-update/manifest.example ${systemd_system_unitdir}/sat-delta-bundle-receiver.service"
