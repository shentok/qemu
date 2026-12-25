#!/usr/bin/env python3
#
# Boot NXP's LS1043A-RDB on the arm-dtb machine from its NOR flash
#
# OpenWrt publishes an image of the board's NOR flash that holds the whole
# boot chain: the reset configuration word and pre-boot initialization
# commands of the SoC, TF-A, U-Boot, the board's device tree, Linux and
# the root file system.  Given that device tree, the machine emulates the
# board, plays the SoC's pre-boot loader at reset and boots the image as
# the real board does.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import struct

from qemu_test import Asset, LinuxKernelTest, \
    exec_command_and_wait_for_pattern, \
    interrupt_interactive_console_until_pattern


class ArmDtbTest(LinuxKernelTest):

    ASSET_LS1043ARDB_OPENWRT = Asset(
        'https://downloads.openwrt.org/releases/24.10.4/targets/layerscape/'
        'armv8_64b/openwrt-24.10.4-layerscape-armv8_64b-fsl_ls1043a-rdb-'
        'squashfs-firmware.bin',
        '5bafe85db9fdb39901a99850430e39ae8293de908eaeaebb9e66cc858fad01f0')

    # The image's partition of the board's device tree
    DTB_OFFSET = 0xf00000

    def test_ls1043ardb_openwrt_nor(self):
        self.set_machine('arm-dtb')
        self.require_accelerator('tcg')

        with open(self.ASSET_LS1043ARDB_OPENWRT.fetch(), 'rb') as f:
            firmware = f.read()

        dtb = self.scratch_file('fsl-ls1043a-rdb.dtb')
        _, size = struct.unpack('>II', firmware[self.DTB_OFFSET:
                                                self.DTB_OFFSET + 8])
        with open(dtb, 'wb') as f:
            f.write(firmware[self.DTB_OFFSET:self.DTB_OFFSET + size])

        # The image goes to the start of the erased 128 MiB flash, which
        # the machine creates from the nor@0,0 node of the device tree
        nor = self.scratch_file('nor.img')
        with open(nor, 'wb') as f:
            f.write(firmware)
            f.write(b'\xff' * (128 * 1024 * 1024 - len(firmware)))

        self.vm.set_console()
        self.vm.add_args('-dtb', dtb,
                         '-blockdev', 'driver=file,filename=%s,node-name=nor'
                                      % nor,
                         '-object', 'id=nor.0.0,drive=nor',
                         '-nic', 'none')
        self.vm.launch()

        self.wait_for_console_pattern('BL2: Booting BL31')
        self.wait_for_console_pattern('Model: LS1043A RDB Board')
        self.wait_for_console_pattern('Flash: 128 MiB')
        self.wait_for_console_pattern('Linux version')
        self.wait_for_console_pattern('smp: Brought up 1 node, 4 CPUs')
        self.wait_for_console_pattern('VFS: Mounted root (squashfs')
        self.wait_for_console_pattern('Please press Enter to activate')
        interrupt_interactive_console_until_pattern(self, 'root@OpenWrt')
        exec_command_and_wait_for_pattern(self, 'cat /etc/openwrt_release',
                                          "DISTRIB_RELEASE='24.10.4'")


if __name__ == '__main__':
    LinuxKernelTest.main()
