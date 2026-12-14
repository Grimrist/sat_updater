SUMMARY = "Minimal QEMU image for CubeSat payload-computer update testing"
DESCRIPTION = "Small Linux image for exercising update, watchdog, telemetry, and intermittent-uplink behavior in QEMU."
LICENSE = "MIT"

inherit core-image

IMAGE_FEATURES += "ssh-server-dropbear"

IMAGE_INSTALL += " \
    packagegroup-core-boot \
    packagegroup-cubesat-runtime \
    "

# Keep the image closer to a deployed embedded target than a dev workstation.
IMAGE_LINGUAS = " "
NO_RECOMMENDATIONS = "1"

WKS_FILE:genericarm64 = "cubesat-genericarm64-ab.wks.in"
EXTRA_IMAGEDEPENDS:append:genericarm64 = " u-boot sat-uboot-ab"
IMAGE_EFI_BOOT_FILES:append:genericarm64 = " boot.scr.uimg uboot.env"
QB_MEM:genericarm64 = "-m 1024"

export IMAGE_BASENAME = "cubesat-minimal-image"
