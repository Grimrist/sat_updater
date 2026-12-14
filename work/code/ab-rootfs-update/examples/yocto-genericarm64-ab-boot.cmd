# U-Boot boot script for the CubeSat genericarm64 A/B rootfs image.
#
# This script is packaged as boot.scr.uimg for MACHINE=genericarm64. It is run
# by U-Boot's distro boot flow from the EFI boot partition.

if test -z "${loadaddr}"; then
  setenv loadaddr ${kernel_addr_r}
fi

setenv sat_env_interface ${devtype}
setenv sat_env_devpart ${devnum}:${distro_bootpart}
setenv sat_env_file /uboot.env
setenv sat_env_size 0x4000

if load ${sat_env_interface} ${sat_env_devpart} ${loadaddr} ${sat_env_file}; then
  if env import -c ${loadaddr} ${filesize}; then
    echo sat-rootfs-ab: imported environment ${sat_env_file}
  else
    echo sat-rootfs-ab: ignoring invalid environment ${sat_env_file}
  fi
else
  echo sat-rootfs-ab: no environment file ${sat_env_file}
fi

setenv sat_env_interface ${devtype}
setenv sat_env_devpart ${devnum}:${distro_bootpart}
setenv sat_env_file /uboot.env
setenv sat_env_size 0x4000
setenv sat_save_env "env export -c -s ${sat_env_size} ${loadaddr} && fatwrite ${sat_env_interface} ${sat_env_devpart} ${loadaddr} ${sat_env_file} ${sat_env_size}"

if test -z "${sat_kernel_image}"; then
  setenv sat_kernel_image Image
fi

if test -z "${sat_initrd_image}"; then
  setenv sat_initrd_image core-image-initramfs-boot-genericarm64.cpio.gz
fi

if test -z "${sat_console}"; then
  setenv sat_console "console=ttyAMA0,115200 console=hvc0"
fi

if test -z "${sat_good_slot}"; then
  setenv sat_good_slot A
fi

if test -z "${sat_slot_a_root}"; then
  setenv sat_slot_a_root /dev/vda3
fi

if test -z "${sat_slot_b_root}"; then
  setenv sat_slot_b_root /dev/vda4
fi

echo sat-rootfs-ab: state=${sat_ab_state} good=${sat_good_slot} pending=${sat_pending_slot} attempts=${sat_attempts_remaining}

if test -n "${sat_pending_slot}"; then
  if test -z "${sat_attempts_remaining}"; then
    setenv sat_attempts_remaining 0
  fi

  if test ${sat_attempts_remaining} -gt 0; then
    setexpr sat_attempts_remaining ${sat_attempts_remaining} - 1
    setenv sat_boot_slot ${sat_pending_slot}
    if run sat_save_env; then
      echo sat-rootfs-ab: persisted candidate boot state
    else
      echo sat-rootfs-ab: failed to persist candidate boot state
    fi
  else
    echo sat-rootfs-ab: candidate attempts exhausted, falling back to good slot ${sat_good_slot}
    setenv sat_pending_slot
    setenv sat_boot_slot ${sat_good_slot}
    setenv sat_ab_state rolled_back
    if run sat_save_env; then
      echo sat-rootfs-ab: persisted rollback state
    else
      echo sat-rootfs-ab: failed to persist rollback state
    fi
  fi
fi

if test -z "${sat_boot_slot}"; then
  setenv sat_boot_slot ${sat_good_slot}
fi

if test "${sat_boot_slot}" = "A"; then
  setenv sat_root ${sat_slot_a_root}
elif test "${sat_boot_slot}" = "B"; then
  setenv sat_root ${sat_slot_b_root}
else
  echo sat-rootfs-ab: invalid slot ${sat_boot_slot}, falling back to ${sat_good_slot}
  setenv sat_boot_slot ${sat_good_slot}
  if test "${sat_good_slot}" = "A"; then
    setenv sat_root ${sat_slot_a_root}
  else
    setenv sat_root ${sat_slot_b_root}
  fi
fi

echo sat-rootfs-ab: booting slot ${sat_boot_slot} root=${sat_root}
setenv bootargs "${sat_console} root=${sat_root} rootwait rw rootfstype=ext4 sat_boot_slot=${sat_boot_slot}"

if load ${devtype} ${devnum}:${distro_bootpart} ${kernel_addr_r} /${sat_kernel_image}; then
  echo sat-rootfs-ab: loaded kernel /${sat_kernel_image}
else
  echo sat-rootfs-ab: failed to load kernel /${sat_kernel_image}
  exit
fi

setenv sat_initrd_spec -
if test -n "${sat_initrd_image}"; then
  if load ${devtype} ${devnum}:${distro_bootpart} ${ramdisk_addr_r} /${sat_initrd_image}; then
    setenv sat_initrd_spec ${ramdisk_addr_r}:${filesize}
    echo sat-rootfs-ab: loaded initrd /${sat_initrd_image}
  else
    echo sat-rootfs-ab: no initrd loaded from /${sat_initrd_image}
  fi
fi

if test -n "${fdtcontroladdr}"; then
  setenv sat_fdt_addr ${fdtcontroladdr}
else
  setenv sat_fdt_addr ${fdt_addr_r}
fi

booti ${kernel_addr_r} ${sat_initrd_spec} ${sat_fdt_addr}
