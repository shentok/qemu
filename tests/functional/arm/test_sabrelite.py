#!/usr/bin/env python3
#
# Functional test that boots a Linux kernel and checks the console
#
# SPDX-License-Identifier: GPL-2.0-or-later

from qemu_test import LinuxKernelTest, Asset, \
    interrupt_interactive_console_until_pattern, \
    exec_command_and_wait_for_pattern


class SabreliteMachine(LinuxKernelTest):

    ASSET_KERNEL = Asset(
        ('https://ftp.debian.org/debian/dists/bookworm/main/installer-armhf/'
         '20230607/images/netboot/vmlinuz'),
        '5851e9c61465a26db810796db671c4729e66e81c365b3ebb1a4b7f772737605b')

    ASSET_INITRD = Asset(
        ('https://ftp.debian.org/debian/dists/bookworm/main/installer-armhf/'
         '20230607/images/netboot/initrd.gz'),
        'fe33f836232a9107716d34dc56d36dea81bab039243a2a42ea6583a50c9b92ca')

    ASSET_DTB = Asset(
        ('https://ftp.debian.org/debian/dists/bookworm/main/installer-armhf/'
         '20230607/images/device-tree/imx6q-sabrelite.dtb'),
        '3ad637c8ea55ebd058a67f686e050b82ccb0d1327bc283623c133c48ad87db44')

    RELEASE = ('https://github.com/shentok/u-boot/releases/download/'
               'qemu-imx-rom-v1/')

    ASSET_ROM = Asset(
        RELEASE + 'imx6q-boot.rom',
        'bee3380948dd1af0305d0df710bdf62a28e3d8fea7abe10b873c0637cb03a3a9')

    ASSET_UBOOT = Asset(
        RELEASE + 'mx6qsabrelite-u-boot-dtb.imx',
        '6014e6f81525fea84fe803fe62b76ee2abaa7b7f717ba763485afd62f7dc3b88')

    ASSET_UBOOT_HAB = Asset(
        RELEASE + 'mx6qsabrelite-hab-u-boot-dtb.imx',
        'f504c42ca196a9c1d3e2195acce91eb419cc053c3e9f948d3c0260e9b78156df')

    ASSET_SRK_HASH = Asset(
        RELEASE + 'hab-SRK_1_2_3_4_fuse.bin',
        '4a2576a6bcfd4929e54dbbcbb491e62e2aa53c68b5c8aaf12b08c19cf4bd38c1')

    # Closes the device in the SEC_CONFIG fuses at this byte of the fuse file
    SEC_CONFIG_FUSE = 24

    def setUp(self):
        super().setUp()

        self.kernel_path = self.ASSET_KERNEL.fetch()
        self.initrd_path = self.ASSET_INITRD.fetch()
        self.dtb_path = self.ASSET_DTB.fetch()

    def test_console(self):
        self.require_accelerator("tcg")
        self.set_machine('sabrelite')
        self.vm.set_console(console_index=1)
        self.vm.add_args('-kernel', self.kernel_path,
                         '-initrd', self.initrd_path,
                         '-dtb', self.dtb_path)

        self.vm.launch()
        self.wait_for_console_pattern('Starting system log daemon:')

    def rom_boot(self, image, closed=False):
        self.require_accelerator("tcg")
        self.set_machine('sabrelite')

        # The boot ROM loads U-Boot from the SD card like on real hardware
        sd_path = self.scratch_file('sd.img')
        with open(sd_path, 'wb') as sd:
            sd.truncate(64 * 1024 * 1024)
            sd.seek(1024)
            sd.write(image)

        self.vm.set_console(console_index=1)
        self.vm.add_args('-bios', self.ASSET_ROM.fetch(),
                         '-drive', f'file={sd_path},if=sd,index=2,format=raw')

        if closed:
            # Fuses with the hash of the release's Super Root Keys, whose
            # images are trusted when High Assurance Boot is enforced
            fuses_path = self.scratch_file('fuses.bin')
            with open(self.ASSET_SRK_HASH.fetch(), 'rb') as srk_hash, \
                 open(fuses_path, 'wb') as fuses:
                fuses.truncate(512)
                fuses.seek(96)
                fuses.write(srk_hash.read())
                fuses.seek(self.SEC_CONFIG_FUSE)
                fuses.write(b'\x02')
            self.vm.add_args('-drive', f'file={fuses_path},if=none,'
                                       'id=fuses,format=raw',
                             '-global', 'imx-ocotp.drive=fuses')

        self.vm.launch()
        self.wait_for_console_pattern('U-Boot SPL')

    def test_rom_boot(self):
        with open(self.ASSET_UBOOT.fetch(), 'rb') as image:
            self.rom_boot(image.read())
        self.wait_for_console_pattern('SABRE Lite Board')
        self.wait_for_console_pattern('Hit any key to stop autoboot')

    def test_rom_hab_boot(self):
        with open(self.ASSET_UBOOT_HAB.fetch(), 'rb') as image:
            self.rom_boot(image.read(), closed=True)
        self.wait_for_console_pattern('SABRE Lite Board')
        interrupt_interactive_console_until_pattern(self, '=>')
        exec_command_and_wait_for_pattern(self, 'hab_status',
                                          'Secure boot enabled')
        self.wait_for_console_pattern('No HAB Events Found!')

    def test_rom_hab_tampered(self):
        with open(self.ASSET_UBOOT_HAB.fetch(), 'rb') as image:
            tampered = bytearray(image.read())
        tampered[0x8000] ^= 0xff
        self.rom_boot(tampered, closed=True)
        self.wait_for_console_pattern(
            'ROM: authentication of the loader failed')


if __name__ == '__main__':
    LinuxKernelTest.main()
