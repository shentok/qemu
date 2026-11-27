#!/usr/bin/env python3
#
# Functional tests for the NXP MCIMX6UL-EVK machine
#
# Copyright (c) 2026 Process Mission
#
# Author:
#   Bin Meng <bin.meng@processmission.com>
#
# SPDX-License-Identifier: GPL-2.0-or-later

from qemu_test import Asset, LinuxKernelTest, skipIfMissingCommands, \
    interrupt_interactive_console_until_pattern, \
    exec_command_and_wait_for_pattern


class MCIMX6ULEVKMachine(LinuxKernelTest):

    ASSET_BUILDROOT = Asset(
        ('https://github.com/processmission/qemu-machine-images/releases/download/'
         'v1.0.0/arm-mcimx6ul-evk-v1.0.0.tar.zst'),
        'a08f2b5dae139cf73cfa601c9df9316356a07a5dc59c74d99f30ebee61c405fb')

    RELEASE = ('https://github.com/shentok/u-boot/releases/download/'
               'qemu-imx-rom-v1/')

    ASSET_ROM = Asset(
        RELEASE + 'imx6ul-boot.rom',
        '0f7576299ea6e9f7dcc3b646fd05e2232854712f0854a18c4a9ec866a65b02e6')

    ASSET_SPL_HAB = Asset(
        RELEASE + 'mx6ul_14x14_evk-hab-SPL',
        '4709e947a083d38414ef4baa250e79c4aed554e63f9834e7ae01544a769b4a35')

    ASSET_UBOOT_HAB = Asset(
        RELEASE + 'mx6ul_14x14_evk-hab-u-boot-ivt.img',
        '75a8c6b1a6dc91aedcde2c196f79a5daf947cfbbff175d1388b9d9cfdd6ab07e')

    ASSET_SRK_HASH = Asset(
        RELEASE + 'hab-SRK_1_2_3_4_fuse.bin',
        '4a2576a6bcfd4929e54dbbcbb491e62e2aa53c68b5c8aaf12b08c19cf4bd38c1')

    def _prepare_images(self):
        self.set_machine('mcimx6ul-evk')

        archive_path = self.uncompress(
            self.ASSET_BUILDROOT,
            target='arm-mcimx6ul-evk-v1.0.0.tar',
            format='zstd')
        self.archive_extract(archive_path, format='tar')

        sdcard_path = self.scratch_file('images', 'sdcard.img')
        self.vm.set_console()
        self.vm.add_args(
            '-m', '512M',
            '-snapshot',
            '-drive', f'file={sdcard_path},format=raw,if=sd,index=1',
            '-no-reboot')

    @skipIfMissingCommands('zstd')
    def test_uboot_boot(self):
        self._prepare_images()

        uboot_path = self.scratch_file('images', 'u-boot.bin')
        self.vm.add_args(
            '-device', f'loader,file={uboot_path},addr=0x87800000,cpu-num=0')
        self.vm.launch()

        self.wait_for_console_pattern('U-Boot 2024.07')
        self.wait_for_console_pattern('Starting kernel ...')
        self.wait_for_console_pattern('buildroot login:')

    @skipIfMissingCommands('zstd')
    def test_uboot_rom_boot(self):
        self._prepare_images()

        # The boot ROM loads SPL from the SD card like on real hardware
        self.vm.add_args('-bios', self.ASSET_ROM.fetch())
        self.vm.launch()

        self.wait_for_console_pattern('U-Boot SPL 2024.07')
        self.wait_for_console_pattern('U-Boot 2024.07')
        self.wait_for_console_pattern('Starting kernel ...')
        self.wait_for_console_pattern('buildroot login:')

    def rom_hab_boot(self, spl, uboot):
        self.require_accelerator("tcg")
        self.set_machine('mcimx6ul-evk')

        # The boot ROM loads SPL from the SD card, which then loads U-Boot
        # proper from sector 138 and authenticates it using the ROM
        sd_path = self.scratch_file('sd.img')
        with open(sd_path, 'wb') as sd:
            sd.truncate(64 * 1024 * 1024)
            sd.seek(1024)
            sd.write(spl)
            sd.seek(138 * 512)
            sd.write(uboot)

        # Fuses with the hash of the release's Super Root Keys, whose images
        # are trusted, and closed by SEC_CONFIG, i.e. High Assurance Boot is
        # enforced
        fuses_path = self.scratch_file('fuses.bin')
        with open(self.ASSET_SRK_HASH.fetch(), 'rb') as srk_hash, \
             open(fuses_path, 'wb') as fuses:
            fuses.truncate(512)
            fuses.seek(96)
            fuses.write(srk_hash.read())
            fuses.seek(24)
            fuses.write(b'\x02')

        self.vm.set_console()
        self.vm.add_args(
            '-m', '512M',
            '-bios', self.ASSET_ROM.fetch(),
            '-drive', f'file={sd_path},if=sd,index=1,format=raw',
            '-drive', f'file={fuses_path},if=none,id=fuses,format=raw',
            '-global', 'imx-ocotp.drive=fuses')
        self.vm.launch()
        self.wait_for_console_pattern('U-Boot SPL')

    def read_hab_images(self):
        with open(self.ASSET_SPL_HAB.fetch(), 'rb') as spl, \
             open(self.ASSET_UBOOT_HAB.fetch(), 'rb') as uboot:
            return bytearray(spl.read()), bytearray(uboot.read())

    def test_uboot_rom_hab_boot(self):
        self.rom_hab_boot(*self.read_hab_images())
        self.wait_for_console_pattern('Authenticate image from DDR location')
        interrupt_interactive_console_until_pattern(self, '=>')
        exec_command_and_wait_for_pattern(self, 'hab_status',
                                          'Secure boot enabled')
        self.wait_for_console_pattern('No HAB Events Found!')

    def test_uboot_rom_hab_tampered_spl(self):
        spl, uboot = self.read_hab_images()
        spl[0x8000] ^= 0xff
        self.rom_hab_boot(spl, uboot)
        self.wait_for_console_pattern(
            'ROM: authentication of the loader failed')

    def test_uboot_rom_hab_tampered_uboot(self):
        spl, uboot = self.read_hab_images()
        uboot[0x20000] ^= 0xff
        self.rom_hab_boot(spl, uboot)
        self.wait_for_console_pattern('spl: ERROR:  image authentication fail')

    @skipIfMissingCommands('zstd')
    def test_linux_boot(self):
        self._prepare_images()

        self.vm.add_args(
            '-kernel', self.scratch_file('images', 'zImage'),
            '-dtb', self.scratch_file('images',
                                      'imx6ul-14x14-evk.dtb'),
            '-append',
            'console=ttymxc0,115200 root=/dev/mmcblk1p2 rootwait rw')
        self.vm.launch()

        self.wait_for_console_pattern('Linux version')
        self.wait_for_console_pattern('buildroot login:')


if __name__ == '__main__':
    LinuxKernelTest.main()
