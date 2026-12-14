SUMMARY = "Podman-backed container update tools for CubeSat QEMU tests"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

FILESEXTRAPATHS:prepend := "${THISDIR}/../../../../podman-container-update/src:${THISDIR}/../../../../podman-container-update/tests:${THISDIR}/../../../../podman-container-update/examples:"

SRC_URI = "file://sat_container_common.c \
           file://sat_container_common.h \
           file://sat_container_updater.c \
           file://sat_container_activator.c \
           file://sat-container-update-smoke-test \
           file://manifest.example"

S = "${WORKDIR}"

RDEPENDS:${PN} = "bash busybox podman sat-manifest-signature"

do_compile() {
    ${CC} ${CFLAGS} ${LDFLAGS} \
        ${WORKDIR}/sat_container_updater.c \
        ${WORKDIR}/sat_container_common.c \
        -o ${WORKDIR}/sat-container-updater

    ${CC} ${CFLAGS} ${LDFLAGS} \
        ${WORKDIR}/sat_container_activator.c \
        ${WORKDIR}/sat_container_common.c \
        -o ${WORKDIR}/sat-container-activator
}

do_install() {
    install -d ${D}${sbindir}
    install -m 0755 ${WORKDIR}/sat-container-updater ${D}${sbindir}/sat-container-updater
    install -m 0755 ${WORKDIR}/sat-container-activator ${D}${sbindir}/sat-container-activator

    install -d ${D}${bindir}
    install -m 0755 ${WORKDIR}/sat-container-update-smoke-test \
        ${D}${bindir}/sat-container-update-smoke-test

    install -d ${D}${datadir}/sat-container-update
    install -m 0644 ${WORKDIR}/manifest.example \
        ${D}${datadir}/sat-container-update/manifest.example

    install -d ${D}${localstatedir}/lib/sat-container-updater/staged
    install -d ${D}${localstatedir}/lib/sat-container-activator
}

FILES:${PN} += "${datadir}/sat-container-update/manifest.example"
