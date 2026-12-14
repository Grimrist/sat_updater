SUMMARY = "A/B rootfs installer and boot-state prototype for CubeSat QEMU tests"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

FILESEXTRAPATHS:prepend := "${THISDIR}/../../../../ab-rootfs-update:${THISDIR}/../../../../ab-rootfs-update/tests:${THISDIR}/../../../../ab-rootfs-update/examples:"

SRC_URI = "file://sat-rootfs-ab \
           file://sat-rootfs-ab-firstboot \
           file://run_tests.sh \
           file://slots.conf.example \
           file://slots.conf.genericarm64 \
           file://fw_env.config.example \
           file://fw_env.config.genericarm64 \
           file://uboot-ab-boot.cmd \
           file://sat-rootfs-ab.default \
           file://sat-rootfs-ab.genericarm64.default \
           file://sat-rootfs-ab-firstboot.service"

S = "${WORKDIR}"

inherit systemd

RDEPENDS:${PN} = "bash busybox coreutils libubootenv-bin"

SYSTEMD_SERVICE:${PN} = "sat-rootfs-ab-firstboot.service"
SYSTEMD_AUTO_ENABLE:${PN} = "enable"

do_install() {
    install -d ${D}${bindir}
    install -m 0755 ${WORKDIR}/sat-rootfs-ab ${D}${bindir}/sat-rootfs-ab
    install -m 0755 ${WORKDIR}/sat-rootfs-ab-firstboot ${D}${bindir}/sat-rootfs-ab-firstboot
    install -m 0755 ${WORKDIR}/run_tests.sh ${D}${bindir}/sat-rootfs-ab-smoke-test

    install -d ${D}${sysconfdir}/default
    install -m 0644 ${WORKDIR}/sat-rootfs-ab.default \
        ${D}${sysconfdir}/default/sat-rootfs-ab

    install -d ${D}${sysconfdir}/sat-rootfs-ab
    install -m 0644 ${WORKDIR}/slots.conf.example \
        ${D}${sysconfdir}/sat-rootfs-ab/slots.conf.example

    install -d ${D}${systemd_system_unitdir}
    install -m 0644 ${WORKDIR}/sat-rootfs-ab-firstboot.service \
        ${D}${systemd_system_unitdir}/sat-rootfs-ab-firstboot.service

    install -d ${D}${datadir}/sat-rootfs-ab
    install -m 0644 ${WORKDIR}/fw_env.config.example \
        ${D}${datadir}/sat-rootfs-ab/fw_env.config.example
    install -m 0644 ${WORKDIR}/uboot-ab-boot.cmd \
        ${D}${datadir}/sat-rootfs-ab/uboot-ab-boot.cmd

    install -d ${D}${localstatedir}/lib/sat-rootfs-ab
}

do_install:append:genericarm64() {
    install -m 0644 ${WORKDIR}/sat-rootfs-ab.genericarm64.default \
        ${D}${sysconfdir}/default/sat-rootfs-ab
    install -m 0644 ${WORKDIR}/slots.conf.genericarm64 \
        ${D}${sysconfdir}/sat-rootfs-ab/slots.conf
    install -m 0644 ${WORKDIR}/fw_env.config.genericarm64 \
        ${D}${sysconfdir}/fw_env.config
}

FILES:${PN} += "${sysconfdir}/default/sat-rootfs-ab \
                ${sysconfdir}/fw_env.config \
                ${sysconfdir}/sat-rootfs-ab/slots.conf \
                ${sysconfdir}/sat-rootfs-ab/slots.conf.example \
                ${systemd_system_unitdir}/sat-rootfs-ab-firstboot.service \
                ${datadir}/sat-rootfs-ab/fw_env.config.example \
                ${datadir}/sat-rootfs-ab/uboot-ab-boot.cmd"
