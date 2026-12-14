SUMMARY = "Template Linux watchdog daemon for satellite update-chain testing"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

FILESEXTRAPATHS:prepend := "${THISDIR}/../../../../target-prototypes:"

SRC_URI = "file://linux_update_watchdog_template.c \
           file://sat-update-watchdog.service"

S = "${WORKDIR}"

inherit systemd

SYSTEMD_SERVICE:${PN} = "sat-update-watchdog.service"
SYSTEMD_AUTO_ENABLE:${PN} = "disable"

do_compile() {
    ${CC} ${CFLAGS} ${LDFLAGS} -std=c11 -Wall -Wextra -O2 \
        -o sat-update-watchdog linux_update_watchdog_template.c
}

do_install() {
    install -d ${D}${sbindir}
    install -m 0755 sat-update-watchdog ${D}${sbindir}/sat-update-watchdog

    install -d ${D}${systemd_system_unitdir}
    install -m 0644 ${WORKDIR}/sat-update-watchdog.service \
        ${D}${systemd_system_unitdir}/sat-update-watchdog.service

}

FILES:${PN} += "${systemd_system_unitdir}/sat-update-watchdog.service"
