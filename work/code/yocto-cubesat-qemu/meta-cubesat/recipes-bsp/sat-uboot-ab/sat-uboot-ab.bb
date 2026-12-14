SUMMARY = "U-Boot A/B boot script for the CubeSat genericarm64 QEMU image"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

FILESEXTRAPATHS:prepend := "${THISDIR}/../../../../ab-rootfs-update/examples:"

SRC_URI = "file://yocto-genericarm64-ab-boot.cmd"

S = "${WORKDIR}"

inherit deploy

DEPENDS = "u-boot-mkimage-native"

do_compile() {
    install -d ${B}
    uboot-mkimage -A arm64 -O linux -T script -C none \
        -n "CubeSat genericarm64 A/B boot" \
        -d ${WORKDIR}/yocto-genericarm64-ab-boot.cmd \
        ${B}/boot.scr.uimg
}

do_install() {
    install -d ${D}${datadir}/sat-uboot-ab
    install -m 0644 ${WORKDIR}/yocto-genericarm64-ab-boot.cmd \
        ${D}${datadir}/sat-uboot-ab/yocto-genericarm64-ab-boot.cmd
}

do_deploy() {
    install -m 0644 ${B}/boot.scr.uimg ${DEPLOYDIR}/boot.scr.uimg
}
addtask deploy after do_compile before do_build

FILES:${PN} = "${datadir}/sat-uboot-ab/yocto-genericarm64-ab-boot.cmd"
