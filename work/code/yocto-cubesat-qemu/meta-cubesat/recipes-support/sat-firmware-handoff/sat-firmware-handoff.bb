SUMMARY = "Process-level firmware handoff activator for CubeSat QEMU tests"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

FILESEXTRAPATHS:prepend := "${THISDIR}/../../../../target-prototypes:"

SRC_URI = "file://firmware_handoff_prototype.c"

S = "${WORKDIR}"

RDEPENDS:${PN} = "busybox"

do_compile() {
    ${CC} ${CFLAGS} ${LDFLAGS} \
        ${WORKDIR}/firmware_handoff_prototype.c \
        -o ${WORKDIR}/firmware-handoff
}

do_install() {
    install -d ${D}${sbindir}
    install -m 0755 ${WORKDIR}/firmware-handoff ${D}${sbindir}/firmware-handoff
}
