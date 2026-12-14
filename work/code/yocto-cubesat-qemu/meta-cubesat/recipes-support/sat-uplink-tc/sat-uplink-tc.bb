SUMMARY = "Satellite uplink traffic-control emulator script"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

FILESEXTRAPATHS:prepend := "${THISDIR}/../../../../sim-tools:"

SRC_URI = "file://satellite_uplink_tc.sh"

S = "${WORKDIR}"

RDEPENDS:${PN} = "bash iproute2-tc"

do_install() {
    install -d ${D}${sbindir}
    install -m 0755 ${WORKDIR}/satellite_uplink_tc.sh ${D}${sbindir}/satellite-uplink-tc
}
