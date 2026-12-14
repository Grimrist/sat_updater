SUMMARY = "Ed25519 manifest signature tools for CubeSat update manifests"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

FILESEXTRAPATHS:prepend := "${THISDIR}/../../../../manifest-signature/src:"

SRC_URI = "file://sat_manifest_crypto.c"

S = "${WORKDIR}"

DEPENDS = "openssl"

do_compile() {
    ${CC} ${CFLAGS} ${LDFLAGS} -DSAT_MANIFEST_TOOL_VERIFY \
        ${WORKDIR}/sat_manifest_crypto.c \
        -o ${WORKDIR}/sat-manifest-verify \
        -lcrypto
    ${CC} ${CFLAGS} ${LDFLAGS} -DSAT_MANIFEST_TOOL_SIGN \
        ${WORKDIR}/sat_manifest_crypto.c \
        -o ${WORKDIR}/sat-manifest-sign \
        -lcrypto
    ${CC} ${CFLAGS} ${LDFLAGS} -DSAT_MANIFEST_TOOL_KEYGEN \
        ${WORKDIR}/sat_manifest_crypto.c \
        -o ${WORKDIR}/sat-manifest-keygen \
        -lcrypto
}

do_install() {
    install -d ${D}${bindir}
    install -m 0755 ${WORKDIR}/sat-manifest-verify ${D}${bindir}/sat-manifest-verify
    install -m 0755 ${WORKDIR}/sat-manifest-sign ${D}${bindir}/sat-manifest-sign
    install -m 0755 ${WORKDIR}/sat-manifest-keygen ${D}${bindir}/sat-manifest-keygen

    install -d ${D}${sysconfdir}/sat-updater/trusted.d
}

FILES:${PN} += "${sysconfdir}/sat-updater/trusted.d"
