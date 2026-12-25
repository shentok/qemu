#!/usr/bin/env python3
#
# Boot Linux and U-Boot on the ppce500 machine
#
# A Linux kernel boots on the machine's built-in devices, directly and
# through QEMU's U-Boot.  U-Boot of NXP's P1020RDB-PC, P1020RDB-PD,
# T1042D4RDB and T2080RDB reference boards boots from NOR flash, from an SD
# card and from SPI flash, and boots Linux on the T1042D4RDB and T2080RDB.
#
# The U-Boot images and the boards' device trees, built from Linux, come
# from the qemu-e500 branch of https://github.com/shentok/u-boot, which
# builds them on GitHub and publishes them as a release.  Given a board's
# device tree, the machine emulates the board and boots the image from
# its reset vector (NOR flash) or through the boot logic of the SoC (SD
# card and SPI flash).
#
# SPDX-License-Identifier: GPL-2.0-or-later

import struct

from qemu_test import Asset, LinuxKernelTest, \
    exec_command_and_wait_for_pattern, \
    interrupt_interactive_console_until_pattern

RELEASE = 'https://github.com/shentok/u-boot/releases/download/qemu-e500-v1/'


def _asset(name, hashsum):
    return Asset(RELEASE + name, hashsum)


class E500Test(LinuxKernelTest):

    timeout = 120

    ASSET_BR2_E5500_UIMAGE = Asset(
        'https://github.com/legoater/qemu-ppc-boot/raw/refs/heads/main/buildroot/qemu_ppc64_e5500-2023.11-8-gdcd9f0f6eb-20240104/uImage',
        '2478187c455d6cca3984e9dfde9c635d824ea16236b85fd6b4809f744706deda')

    ASSET_BR2_E5500_ROOTFS = Asset(
        'https://github.com/legoater/qemu-ppc-boot/raw/refs/heads/main//buildroot/qemu_ppc64_e5500-2023.11-8-gdcd9f0f6eb-20240104/rootfs.ext2',
        '9035ef97237c84c7522baaff17d25cdfca4bb7a053d5e296e902919473423d76')

    def test_ppc64_e500_buildroot(self):
        self.set_machine('ppce500')
        self.require_netdev('user')
        self.cpu = 'e5500'

        uimage_path = self.ASSET_BR2_E5500_UIMAGE.fetch()
        rootfs_path = self.ASSET_BR2_E5500_ROOTFS.fetch()

        self.vm.set_console()
        self.vm.add_args('-kernel', uimage_path,
                         '-append', 'root=/dev/vda',
                         '-drive', f'file={rootfs_path},if=virtio,format=raw',
                         '-snapshot', '-no-shutdown')
        self.vm.launch()

        self.wait_for_console_pattern('Linux version')
        self.wait_for_console_pattern('/init as init process')
        self.wait_for_console_pattern('lease of 10.0.2.15')
        self.wait_for_console_pattern('buildroot login:')
        exec_command_and_wait_for_pattern(self, 'root', '#')
        exec_command_and_wait_for_pattern(self, 'poweroff', 'Power down')

    def test_ppc64_e500_uboot_buildroot(self):
        self.set_machine('ppce500')
        self.cpu = 'e5500'

        uimage_path = self.ASSET_BR2_E5500_UIMAGE.fetch()
        rootfs_path = self.ASSET_BR2_E5500_ROOTFS.fetch()

        # QEMU's U-Boot boots the kernel that -kernel loads behind it
        self.vm.set_console()
        self.vm.add_args('-bios', 'u-boot.e500', '-kernel', uimage_path,
                         '-append', 'console=ttyS0 root=/dev/vda',
                         '-drive', f'file={rootfs_path},if=virtio,format=raw',
                         '-nic', 'none', '-snapshot')
        self.vm.launch()

        self.wait_for_console_pattern('Booting kernel from Legacy Image')
        self.wait_for_console_pattern('Linux version')
        self.wait_for_console_pattern('buildroot login:')
        exec_command_and_wait_for_pattern(self, 'root', '#')

    ASSET_P1020RDB_PC_DTB = _asset(
        'p1020rdb-pc_32b.dtb',
        '9b04b2e458429ea8a68750870f18ed91f059e5e560b41ba7e99fd874ec5ca3dc')
    ASSET_P1020RDB_PC_36BIT_DTB = _asset(
        'p1020rdb-pc_36b.dtb',
        'd6660c1383b5dec0a63867c8481c31f5b98f59510cb86da542d042d66d04b533')
    ASSET_P1020RDB_PD_DTB = _asset(
        'p1020rdb-pd.dtb',
        '8ed11b047ee67b71a16e79c6fc877c03a08e4015fbd39d744a6fa0577876f2bd')
    ASSET_T1042D4RDB_DTB = _asset(
        't1042d4rdb.dtb',
        '81acf487ef31373562a0e7f8c9cba3437c1d8a41a63e689ae89a74132c31b2b2')
    ASSET_T2080RDB_DTB = _asset(
        't2080rdb.dtb',
        '9c90b44a376642f36bba320190ca01faf430a15a532fb72a91de3e3e101c7fa6')

    ASSET_P1020RDB_PC_NOR = _asset(
        'P1020RDB-PC-u-boot.bin',
        'd0212f2eadc3002697ad928931a76e49d6b887e3320e0192f03f0876568b2dd0')
    ASSET_P1020RDB_PC_SD = _asset(
        'P1020RDB-PC_SDCARD-u-boot-with-spl.bin',
        '804f4b69eb81242df7dd929410c85ef6f15fc235c55a5199b972e7e48dea9452')
    ASSET_P1020RDB_PC_SPI = _asset(
        'P1020RDB-PC_SPIFLASH-u-boot-with-spl.bin',
        'ba6ea882735027c45eb2b512b3b6c14d2212945d194131e90fbdd8540f92a4e3')
    ASSET_P1020RDB_PC_36BIT_NOR = _asset(
        'P1020RDB-PC_36BIT-u-boot.bin',
        '67c979dceb439ee9bfa8d465a37bcbe9dfaa55e0a53372c43d2545d6975269bc')
    ASSET_P1020RDB_PC_36BIT_SD = _asset(
        'P1020RDB-PC_36BIT_SDCARD-u-boot-with-spl.bin',
        'bf93e3dab39b8b696e8525b58430090377106df68697d3ad74708b1fa673a4aa')
    ASSET_P1020RDB_PC_36BIT_SPI = _asset(
        'P1020RDB-PC_36BIT_SPIFLASH-u-boot-with-spl.bin',
        'c2a0e472b0b498b4e0d031246dfe2ef87a430adc115b16d80dbb6116e6c6d6c6')
    ASSET_P1020RDB_PD_NOR = _asset(
        'P1020RDB-PD-u-boot.bin',
        'c64259ef02ec63315519ffa0fbc2ad4145a8d99272d98caebb66d36df554b95e')
    ASSET_P1020RDB_PD_SD = _asset(
        'P1020RDB-PD_SDCARD-u-boot-with-spl.bin',
        '7621f30c402f282c8095d9472da546720be87d458f55c2b39137fbc55f715e95')
    ASSET_P1020RDB_PD_SPI = _asset(
        'P1020RDB-PD_SPIFLASH-u-boot-with-spl.bin',
        'a8ae65bd20ebca0036b5deeb2be1183a3f9e518767d87381f0f8a7e90498c328')
    ASSET_T1042D4RDB_NOR = _asset(
        'T1042D4RDB-u-boot.bin',
        'd8173109dcad0e35a914c5134a3b70a4b9695bcc4fc52f16d04e0d0c0a52ed1d')
    ASSET_T1042D4RDB_SD = _asset(
        'T1042D4RDB_SDCARD-u-boot-with-spl-pbl.bin',
        'c9dda3d0222bdc8b5245aaef5174ff2771fea79dd9415c38a4704dc8661aa5b6')
    ASSET_T1042D4RDB_SPI = _asset(
        'T1042D4RDB_SPIFLASH-u-boot-with-spl-pbl.bin',
        '1b0164c746d4db1d59ab31538873bd1b21d2155971df0178be1bf79feddfad44')
    ASSET_T2080RDB_NOR = _asset(
        'T2080RDB-u-boot.bin',
        'b0710bb5033f0bcd5e329c910d1641cd3b34d43e0c0e80b81fc0d582289a5cd7')
    ASSET_T2080RDB_SD = _asset(
        'T2080RDB_SDCARD-u-boot-with-spl-pbl.bin',
        'dc0942cb7263d717c5f42061aad706fbb8e3fb172c55b5b7866b7d6e2cf2140b')
    ASSET_T2080RDB_SPI = _asset(
        'T2080RDB_SPIFLASH-u-boot-with-spl-pbl.bin',
        '39522e0ae2bf22bb09a8c3ac535b3e6f68fce109ad85f3a6e470f4bb68928034')

    def _nor_image(self, firmware, size_mib):
        """Place the image at the top of an erased NOR flash image."""
        path = self.scratch_file('nor.img')
        size = size_mib * 1024 * 1024
        with open(firmware, 'rb') as f:
            data = f.read()
        with open(path, 'wb') as f:
            f.write(b'\xff' * (size - len(data)))
            f.write(data)
        return path

    def _sd_image(self, firmware, sector):
        """Write the image to the given sector of a 64 MiB SD card image."""
        path = self.scratch_file('sd.img')
        with open(firmware, 'rb') as f:
            data = f.read()
        with open(path, 'wb') as f:
            f.truncate(64 * 1024 * 1024)
            f.seek(sector * 512)
            f.write(data)
        return path

    def _spi_image(self, firmware, size_mib):
        """Place the image at the start of an erased SPI flash image."""
        path = self.scratch_file('spi.img')
        size = size_mib * 1024 * 1024
        with open(firmware, 'rb') as f:
            data = f.read()
        with open(path, 'wb') as f:
            f.write(data)
            f.write(b'\xff' * (size - len(data)))
        return path

    def _launch(self, dtb, model, args):
        self.set_machine('ppce500')
        self.require_accelerator('tcg')
        self.vm.set_console()
        self.vm.add_args('-dtb', dtb.fetch(), *args)
        self.vm.launch()
        out = interrupt_interactive_console_until_pattern(self, '=> ')
        self.assertIn(b'Model: fsl,' + model.encode(), out)

    def _boot_nor(self, dtb, model, firmware, size_mib, args):
        nor = self._nor_image(firmware.fetch(), size_mib)
        self._launch(dtb, model,
                     args + ['-blockdev', 'driver=file,filename=%s,'
                                          'node-name=nor' % nor,
                             '-object', 'id=nor.0.0,drive=nor'])
        exec_command_and_wait_for_pattern(self, 'flinfo',
                                          'Size: %d MB' % size_mib)

    def _boot_sd(self, dtb, model, firmware, sector, args):
        sd = self._sd_image(firmware.fetch(), sector)
        self._launch(dtb, model,
                     args + ['-drive', 'if=none,id=sd,format=raw,file=%s'
                                       % sd,
                             '-device', 'sd-card,drive=sd'])
        exec_command_and_wait_for_pattern(self, 'mmc info', 'Capacity: 64')

    def _boot_spi(self, dtb, model, firmware, size_mib, args):
        spi = self._spi_image(firmware.fetch(), size_mib)
        self._launch(dtb, model,
                     args + ['-blockdev', 'driver=file,filename=%s,'
                                          'node-name=spi' % spi,
                             '-object', 'id=flash.0,drive=spi'])
        exec_command_and_wait_for_pattern(self, 'sf probe',
                                          'total %d MiB' % size_mib)

    # The P1020 boots the image from the boot sector at the start of the
    # card or the SPI flash, the T1042 through its pre-boot loader from
    # sector 8 of the card or the start of the SPI flash.

    def test_p1020rdb_pc_nor(self):
        self._boot_nor(self.ASSET_P1020RDB_PC_DTB, 'P1020RDB-PC',
                       self.ASSET_P1020RDB_PC_NOR, 16, ['-m', '1G'])

    def test_p1020rdb_pc_sd(self):
        self._boot_sd(self.ASSET_P1020RDB_PC_DTB, 'P1020RDB-PC',
                      self.ASSET_P1020RDB_PC_SD, 0, ['-m', '1G'])

    def test_p1020rdb_pc_spi(self):
        self._boot_spi(self.ASSET_P1020RDB_PC_DTB, 'P1020RDB-PC',
                       self.ASSET_P1020RDB_PC_SPI, 16, ['-m', '1G'])

    def test_p1020rdb_pc_36bit_nor(self):
        self._boot_nor(self.ASSET_P1020RDB_PC_36BIT_DTB, 'P1020RDB-PC',
                       self.ASSET_P1020RDB_PC_36BIT_NOR, 16, ['-m', '1G'])

    def test_p1020rdb_pc_36bit_sd(self):
        self._boot_sd(self.ASSET_P1020RDB_PC_36BIT_DTB, 'P1020RDB-PC',
                      self.ASSET_P1020RDB_PC_36BIT_SD, 0, ['-m', '1G'])

    def test_p1020rdb_pc_36bit_spi(self):
        self._boot_spi(self.ASSET_P1020RDB_PC_36BIT_DTB, 'P1020RDB-PC',
                       self.ASSET_P1020RDB_PC_36BIT_SPI, 16, ['-m', '1G'])

    # The P1020RDB-PD has its 2 GiB of memory soldered down, which U-Boot
    # sets up without reading an SPD.

    def test_p1020rdb_pd_nor(self):
        self._boot_nor(self.ASSET_P1020RDB_PD_DTB, 'P1020RDB-PD',
                       self.ASSET_P1020RDB_PD_NOR, 64, ['-m', '2G'])

    def test_p1020rdb_pd_sd(self):
        self._boot_sd(self.ASSET_P1020RDB_PD_DTB, 'P1020RDB-PD',
                      self.ASSET_P1020RDB_PD_SD, 0, ['-m', '2G'])

    def test_p1020rdb_pd_spi(self):
        self._boot_spi(self.ASSET_P1020RDB_PD_DTB, 'P1020RDB-PD',
                       self.ASSET_P1020RDB_PD_SPI, 16, ['-m', '2G'])

    # U-Boot's DDR4 timing table for the T1042D4RDB needs ranks of 4 GiB.

    def test_t1042d4rdb_nor(self):
        self._boot_nor(self.ASSET_T1042D4RDB_DTB, 'T1042D4RDB',
                       self.ASSET_T1042D4RDB_NOR, 128,
                       ['-cpu', 'e5500', '-m', '4G'])

    def test_t1042d4rdb_sd(self):
        self._boot_sd(self.ASSET_T1042D4RDB_DTB, 'T1042D4RDB',
                      self.ASSET_T1042D4RDB_SD, 8,
                      ['-cpu', 'e5500', '-m', '4G'])

    def test_t1042d4rdb_spi(self):
        self._boot_spi(self.ASSET_T1042D4RDB_DTB, 'T1042D4RDB',
                       self.ASSET_T1042D4RDB_SPI, 64,
                       ['-cpu', 'e5500', '-m', '4G'])

    # The T2080 boots like the T1042.  Its e6500 cores run two threads each.

    def test_t2080rdb_nor(self):
        self._boot_nor(self.ASSET_T2080RDB_DTB, 'T2080RDB',
                       self.ASSET_T2080RDB_NOR, 128,
                       ['-cpu', 'e6500', '-m', '4G'])

    def test_t2080rdb_sd(self):
        self._boot_sd(self.ASSET_T2080RDB_DTB, 'T2080RDB',
                      self.ASSET_T2080RDB_SD, 8,
                      ['-cpu', 'e6500', '-m', '4G'])

    def test_t2080rdb_spi(self):
        self._boot_spi(self.ASSET_T2080RDB_DTB, 'T2080RDB',
                       self.ASSET_T2080RDB_SPI, 64,
                       ['-cpu', 'e6500', '-m', '4G'])

    # U-Boot boots the Buildroot kernel for the e5500, which also runs on
    # the e6500, with the board's device tree.  Both come from the boot
    # medium, 4 MiB and 8 MiB into it, and the root file system from the
    # first partition of an SD card, 32 MiB into it.

    DTB_OFFSET = 4 * 1024 * 1024
    KERNEL_OFFSET = 8 * 1024 * 1024
    ROOTFS_OFFSET = 32 * 1024 * 1024
    DTB_ADDR = 0x0f000000
    KERNEL_ADDR = 0x10000000

    def _linux_card(self, dtb, firmware=None, sector=0):
        """Make an SD card image with the root file system in its first
        partition, the device tree and the kernel in front of it, and the
        firmware, if any, at the given sector."""
        path = self.scratch_file('sd.img')
        with open(self.ASSET_BR2_E5500_ROOTFS.fetch(), 'rb') as f:
            rootfs = f.read()
        mbr = bytearray(512)
        mbr[446:462] = struct.pack('<B3sB3sII', 0, b'\0\0\0', 0x83,
                                   b'\0\0\0', self.ROOTFS_OFFSET // 512,
                                   len(rootfs) // 512)
        mbr[510:512] = b'\x55\xaa'
        with open(path, 'wb') as f:
            f.truncate(128 * 1024 * 1024)
            f.write(mbr)
            if firmware:
                with open(firmware, 'rb') as fw:
                    f.seek(sector * 512)
                    f.write(fw.read())
            f.seek(self.DTB_OFFSET)
            f.write(dtb)
            f.seek(self.KERNEL_OFFSET)
            f.write(self._kernel())
            f.seek(self.ROOTFS_OFFSET)
            f.write(rootfs)
        return path

    def _kernel(self):
        with open(self.ASSET_BR2_E5500_UIMAGE.fetch(), 'rb') as f:
            return f.read()

    def _with_payload(self, path, dtb):
        """Put the device tree and the kernel into a flash image."""
        with open(path, 'r+b') as f:
            f.seek(self.DTB_OFFSET)
            f.write(dtb)
            f.seek(self.KERNEL_OFFSET)
            f.write(self._kernel())

    def _boot_linux(self, dtb_asset, model, cpu, ncpus, medium, firmware,
                    size):
        dtb_path = dtb_asset.fetch()
        with open(dtb_path, 'rb') as f:
            dtb = f.read()
        dtb_size = len(dtb)
        kernel_size = len(self._kernel())
        args = ['-cpu', cpu, '-m', '4G']

        if medium == 'sd':
            card = self._linux_card(dtb, firmware.fetch(), size)
        else:
            card = self._linux_card(dtb)
        args += ['-drive', 'if=none,id=sd,format=raw,file=%s' % card,
                 '-device', 'sd-card,drive=sd']

        if medium == 'nor':
            nor = self._nor_image(firmware.fetch(), size)
            self._with_payload(nor, dtb)
            args += ['-blockdev', 'driver=file,filename=%s,node-name=nor'
                                  % nor,
                     '-object', 'id=nor.0.0,drive=nor']
            # The 128 MiB NOR flash ends at 4 GiB
            base = 0xf0000000 - size * 1024 * 1024
            load = ['cp.b %#x %#x %#x' % (base + self.DTB_OFFSET,
                                          self.DTB_ADDR, dtb_size),
                    'cp.b %#x %#x %#x' % (base + self.KERNEL_OFFSET,
                                          self.KERNEL_ADDR, kernel_size)]
        elif medium == 'spi':
            spi = self._spi_image(firmware.fetch(), size)
            self._with_payload(spi, dtb)
            args += ['-blockdev', 'driver=file,filename=%s,node-name=spi'
                                  % spi,
                     '-object', 'id=flash.0,drive=spi']
            load = ['sf probe',
                    'sf read %#x %#x %#x' % (self.DTB_ADDR, self.DTB_OFFSET,
                                             dtb_size),
                    'sf read %#x %#x %#x' % (self.KERNEL_ADDR,
                                             self.KERNEL_OFFSET, kernel_size)]
        else:
            def blocks(n):
                return (n + 511) // 512
            load = ['mmc read %#x %#x %#x' % (self.DTB_ADDR,
                                              self.DTB_OFFSET // 512,
                                              blocks(dtb_size)),
                    'mmc read %#x %#x %#x' % (self.KERNEL_ADDR,
                                              self.KERNEL_OFFSET // 512,
                                              blocks(kernel_size))]

        self._launch(dtb_asset, model, args)
        exec_command_and_wait_for_pattern(
            self, 'setenv bootargs console=ttyS0,115200 '
                  'root=/dev/mmcblk0p1 rootwait', '=> ')
        for cmd in load:
            exec_command_and_wait_for_pattern(self, cmd, '=> ')
        exec_command_and_wait_for_pattern(
            self, 'bootm %#x - %#x' % (self.KERNEL_ADDR, self.DTB_ADDR),
            'Linux version', "can't get kernel image")
        self.wait_for_console_pattern('smp: Brought up 1 node, %d CPUs'
                                      % ncpus)
        self.wait_for_console_pattern('buildroot login:')
        exec_command_and_wait_for_pattern(self, 'root', '#')
        exec_command_and_wait_for_pattern(self, 'nproc', '%d' % ncpus)

    def test_t1042d4rdb_linux_sd(self):
        self._boot_linux(self.ASSET_T1042D4RDB_DTB, 'T1042D4RDB', 'e5500', 4,
                         'sd', self.ASSET_T1042D4RDB_SD, 8)

    def test_t1042d4rdb_linux_nor(self):
        self._boot_linux(self.ASSET_T1042D4RDB_DTB, 'T1042D4RDB', 'e5500', 4,
                         'nor', self.ASSET_T1042D4RDB_NOR, 128)

    def test_t1042d4rdb_linux_spi(self):
        self._boot_linux(self.ASSET_T1042D4RDB_DTB, 'T1042D4RDB', 'e5500', 4,
                         'spi', self.ASSET_T1042D4RDB_SPI, 64)

    # Linux runs both threads of the four e6500 cores, translating through
    # page tables that the cores walk in hardware.

    def test_t2080rdb_linux_sd(self):
        self._boot_linux(self.ASSET_T2080RDB_DTB, 'T2080RDB', 'e6500', 8,
                         'sd', self.ASSET_T2080RDB_SD, 8)

    def test_t2080rdb_linux_nor(self):
        self._boot_linux(self.ASSET_T2080RDB_DTB, 'T2080RDB', 'e6500', 8,
                         'nor', self.ASSET_T2080RDB_NOR, 128)

    def test_t2080rdb_linux_spi(self):
        self._boot_linux(self.ASSET_T2080RDB_DTB, 'T2080RDB', 'e6500', 8,
                         'spi', self.ASSET_T2080RDB_SPI, 64)

if __name__ == '__main__':
    LinuxKernelTest.main()
