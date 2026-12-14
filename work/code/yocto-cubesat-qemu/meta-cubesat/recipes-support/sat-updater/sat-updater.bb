SUMMARY = "Minimal update receiver/state machine for CubeSat QEMU testing"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

SRC_URI = "file://sat-updater \
           file://sat-updater.service \
           file://update.manifest.example"

S = "${WORKDIR}"

inherit systemd

RDEPENDS:${PN} = "bash busybox sat-manifest-signature util-linux"

SYSTEMD_SERVICE:${PN} = "sat-updater.service"
SYSTEMD_AUTO_ENABLE:${PN} = "enable"

do_install() {
    install -d ${D}${sbindir}
    install -m 0755 ${WORKDIR}/sat-updater ${D}${sbindir}/sat-updater

    install -d ${D}${systemd_system_unitdir}
    install -m 0644 ${WORKDIR}/sat-updater.service \
        ${D}${systemd_system_unitdir}/sat-updater.service

    install -d ${D}${datadir}/sat-updater
    install -m 0644 ${WORKDIR}/update.manifest.example \
        ${D}${datadir}/sat-updater/update.manifest.example

    install -d ${D}${localstatedir}/lib/sat-updater/staged
    install -d ${D}${localstatedir}/spool/sat-updater/incoming
}

FILES:${PN} += "${systemd_system_unitdir}/sat-updater.service \
                ${datadir}/sat-updater/update.manifest.example"
