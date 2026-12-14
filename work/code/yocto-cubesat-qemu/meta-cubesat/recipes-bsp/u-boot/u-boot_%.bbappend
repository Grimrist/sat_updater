FILESEXTRAPATHS:prepend := "${THISDIR}/files:"

SRC_URI:append:genericarm64 = " file://qemuarm64-fat-env.cfg"
DEPENDS:append:genericarm64 = " u-boot-mkenvimage-native"

do_deploy:append:genericarm64() {
    if [ ! -f ${B}/u-boot-initial-env ]; then
        bbfatal "Expected ${B}/u-boot-initial-env for genericarm64 U-Boot environment image"
    fi

    cp ${B}/u-boot-initial-env ${WORKDIR}/sat-uboot-env.txt
    cat >> ${WORKDIR}/sat-uboot-env.txt <<'EOF'
sat_ab_state=active
sat_active_slot=A
sat_good_slot=A
sat_boot_slot=A
sat_attempts_remaining=0
sat_slot_a_root=/dev/vda3
sat_slot_b_root=/dev/vda4
sat_kernel_image=Image
sat_initrd_image=core-image-initramfs-boot-genericarm64.cpio.gz
sat_console=console=ttyAMA0,115200 console=hvc0
EOF

    uboot-mkenvimage -s 0x4000 -o ${DEPLOYDIR}/uboot.env ${WORKDIR}/sat-uboot-env.txt
}
