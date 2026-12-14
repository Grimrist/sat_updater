SUMMARY = "UDP update receiver bridge for CubeSat QEMU network simulations"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

SRC_URI = "file://sat_net_update_receiver.c \
           file://sat-net-update-receiver.service"

S = "${WORKDIR}"

inherit systemd

RDEPENDS:${PN} = "busybox sat-updater"

SYSTEMD_SERVICE:${PN} = "sat-net-update-receiver.service"
SYSTEMD_AUTO_ENABLE:${PN} = "disable"

do_compile() {
    ${CC} ${CFLAGS} ${LDFLAGS} ${WORKDIR}/sat_net_update_receiver.c \
        -o ${WORKDIR}/sat-net-update-receiver
}

do_install() {
    install -d ${D}${sbindir}
    install -m 0755 ${WORKDIR}/sat-net-update-receiver ${D}${sbindir}/sat-net-update-receiver

    install -d ${D}${systemd_system_unitdir}
    install -m 0644 ${WORKDIR}/sat-net-update-receiver.service \
        ${D}${systemd_system_unitdir}/sat-net-update-receiver.service
}

FILES:${PN} += "${systemd_system_unitdir}/sat-net-update-receiver.service"
