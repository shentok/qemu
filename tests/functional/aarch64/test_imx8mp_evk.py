#!/usr/bin/env python3
#
# Functional test that boots a Linux kernel and checks the console
#
# SPDX-License-Identifier: GPL-2.0-or-later

from qemu_test import LinuxKernelTest, Asset, \
    interrupt_interactive_console_until_pattern, \
    exec_command_and_wait_for_pattern


class Imx8mpEvkMachine(LinuxKernelTest):

    ASSET_IMAGE = Asset(
        ('https://cloud.debian.org/images/cloud/bookworm/20231210-1590/'
         'debian-12-generic-arm64-20231210-1590.tar.xz'),
        '7ebf1577b32d5af6204df74b54ca2e4675de9b5a9fa14f3ff70b88eeb7b3b359')

    RELEASE = ('https://github.com/shentok/u-boot/releases/download/'
               'qemu-imx-rom-v1/')

    ASSET_ROM = Asset(
        RELEASE + 'imx8mp-boot.rom',
        'f745ce373bf2489261adcf482861e76c9962d90fa3c513dad374bc4d4e346b7c')

    ASSET_FLASH = Asset(
        RELEASE + 'imx8mp_evk-flash.bin',
        '6a8f5d880d008345d3c5979cbb542c2f0ca69e3fc0a6595e32c68cd9749a7374')

    ASSET_FLASH_HAB = Asset(
        RELEASE + 'imx8mp_evk-hab-flash.bin',
        'de08a1d92986792529f2587951660be59c8323544262a416dea3a60bc5539a51')

    ASSET_SRK_HASH = Asset(
        RELEASE + 'hab-SRK_1_2_3_4_fuse.bin',
        '80862a15dd40ce361f43425c9112da6f84d02c9bb6f65f08778071da061f9204')

    # Closes the device in the SEC_CONFIG fuses at this byte of the fuse file
    SEC_CONFIG_FUSE = 31

    KERNEL_OFFSET = 0x51000000
    KERNEL_SIZE = 32622528
    INITRD_OFFSET = 0x76000000
    INITRD_SIZE = 30987766
    DTB_OFFSET = 0x64F51000
    DTB_SIZE = 45 * 1024

    def extract(self, in_path, out_path, offset, size):
        try:
            with open(in_path, "rb") as source:
                source.seek(offset)
                data = source.read(size)
            with open(out_path, "wb") as target:
                target.write(data)
        except (IOError, ValueError) as e:
            self.log.error(f"Failed to extract {out_path}: {e}")
            raise

    def extract_linux(self):
        self.image_path = self.scratch_file("disk.raw")
        self.kernel_path = self.scratch_file("linux")
        self.initrd_path = self.scratch_file("initrd.zstd")
        self.dtb_path = self.scratch_file("imx8mp-evk.dtb")

        self.archive_extract(self.ASSET_IMAGE)
        self.extract(self.image_path, self.kernel_path,
                     self.KERNEL_OFFSET, self.KERNEL_SIZE)
        self.extract(self.image_path, self.initrd_path,
                     self.INITRD_OFFSET, self.INITRD_SIZE)
        self.extract(self.image_path, self.dtb_path,
                     self.DTB_OFFSET, self.DTB_SIZE)

    def test_aarch64_imx8mp_evk_usdhc(self):
        self.require_accelerator("tcg")
        self.set_machine('imx8mp-evk')
        self.extract_linux()
        self.vm.set_console(console_index=1)
        self.vm.add_args('-kernel', self.kernel_path,
                         '-initrd', self.initrd_path,
                         '-dtb', self.dtb_path,
                         '-append', 'root=/dev/mmcblk2p1',
                         '-drive', f'file={self.image_path},if=sd,bus=2,'
                                    'format=raw,id=mmcblk2,snapshot=on')

        self.vm.launch()
        self.wait_for_console_pattern('Welcome to ')

    def rom_boot(self, image, closed=False):
        self.require_accelerator("tcg")
        self.set_machine('imx8mp-evk')

        sd_path = self.scratch_file('sd.img')
        with open(sd_path, 'wb') as sd:
            sd.truncate(64 * 1024 * 1024)
            sd.seek(32 * 1024)
            sd.write(image)

        self.vm.set_console(console_index=1)
        self.vm.add_args('-bios', self.ASSET_ROM.fetch(),
                         '-drive', f'file={sd_path},if=sd,bus=1,format=raw')

        if closed:
            # Fuses with the hash of the release's Super Root Keys, whose
            # images are trusted when High Assurance Boot is enforced
            fuses_path = self.scratch_file('fuses.bin')
            with open(self.ASSET_SRK_HASH.fetch(), 'rb') as srk_hash, \
                 open(fuses_path, 'wb') as fuses:
                fuses.truncate(1536)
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
        with open(self.ASSET_FLASH.fetch(), 'rb') as image:
            self.rom_boot(image.read())
        self.wait_for_console_pattern('i.MX8MPlus EVK board')
        self.wait_for_console_pattern('Hit any key to stop autoboot')

    def test_rom_hab_boot(self):
        with open(self.ASSET_FLASH_HAB.fetch(), 'rb') as image:
            self.rom_boot(image.read(), closed=True)
        self.wait_for_console_pattern('i.MX8MPlus EVK board')
        interrupt_interactive_console_until_pattern(self, '=>')
        exec_command_and_wait_for_pattern(self, 'hab_status',
                                          'Secure boot enabled')
        self.wait_for_console_pattern('No HAB Events Found!')

    def test_rom_hab_tampered(self):
        with open(self.ASSET_FLASH_HAB.fetch(), 'rb') as image:
            tampered = bytearray(image.read())
        tampered[0x8000] ^= 0xff
        self.rom_boot(tampered, closed=True)
        self.wait_for_console_pattern(
            'ROM: authentication of the loader failed')


if __name__ == '__main__':
    LinuxKernelTest.main()
