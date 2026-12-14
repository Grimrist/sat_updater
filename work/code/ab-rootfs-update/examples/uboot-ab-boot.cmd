# U-Boot A/B rootfs boot fragment for sat-rootfs-ab.
#
# This is a template, not a complete board boot script. Integrate it into the
# board's normal bootcmd after storage, kernel, initrd, and FDT loading are
# defined.
#
# Userspace writes these variables through fw_setenv:
#   sat_ab_state
#   sat_active_slot
#   sat_good_slot
#   sat_boot_slot
#   sat_pending_slot
#   sat_previous_slot
#   sat_attempts_remaining
#   sat_slot_a_root
#   sat_slot_b_root

echo sat-rootfs-ab: state=${sat_ab_state} good=${sat_good_slot} pending=${sat_pending_slot} attempts=${sat_attempts_remaining}

if test -n "${sat_pending_slot}"; then
  if test -z "${sat_attempts_remaining}"; then
    setenv sat_attempts_remaining 0
  fi

  if test ${sat_attempts_remaining} -gt 0; then
    setexpr sat_attempts_remaining ${sat_attempts_remaining} - 1
    setenv sat_boot_slot ${sat_pending_slot}
    saveenv
  else
    echo sat-rootfs-ab: candidate attempts exhausted, falling back to good slot ${sat_good_slot}
    setenv sat_pending_slot
    setenv sat_boot_slot ${sat_good_slot}
    setenv sat_ab_state rolled_back
    saveenv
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
setenv bootargs "${bootargs_base} root=${sat_root} rootwait rw sat_boot_slot=${sat_boot_slot}"

# Continue with the board-specific boot command, for example:
# booti ${kernel_addr_r} ${ramdisk_addr_r}:${filesize} ${fdt_addr_r}
