#!/usr/bin/env python3
#
# Boot U-Boot of NXP's P1020RDB-PC, P1020RDB-PD and T1042D4RDB reference
# boards on the ppce500 machine, from NOR flash, from an SD card and from
# SPI flash
#
# The U-Boot images and the boards' device trees, built from Linux, come
# from the qemu-e500 branch of https://github.com/shentok/u-boot, which
# builds them on GitHub and publishes them as a release.  Given a board's
# device tree, the machine emulates the board and boots the image from
# its reset vector (NOR flash) or through the boot logic of the SoC (SD
# card and SPI flash).
#
# SPDX-License-Identifier: GPL-2.0-or-later

from qemu_test import Asset, QemuSystemTest, \
    exec_command_and_wait_for_pattern, \
    interrupt_interactive_console_until_pattern

RELEASE = 'https://github.com/shentok/u-boot/releases/download/qemu-e500-v1/'


def _asset(name, hashsum):
    return Asset(RELEASE + name, hashsum)


class RdbMachine(QemuSystemTest):

    timeout = 120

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

    ASSET_P1020RDB_PC_NOR = _asset(
        'P1020RDB-PC-u-boot.bin',
        'f8ec5bab584cd15cde7d35d8ff25a6e5c90ef7edf86c41e4c18f606a70ec4e89')
    ASSET_P1020RDB_PC_SD = _asset(
        'P1020RDB-PC_SDCARD-u-boot-with-spl.bin',
        'dc6b4a7e5765815991049c2c89b167d9a040d79bee6514daf2cecb60f4e453da')
    ASSET_P1020RDB_PC_SPI = _asset(
        'P1020RDB-PC_SPIFLASH-u-boot-with-spl.bin',
        '76fcbc66232eb81a3d170b33edb511edc22566491a08b1046ee86af08d037f7f')
    ASSET_P1020RDB_PC_36BIT_NOR = _asset(
        'P1020RDB-PC_36BIT-u-boot.bin',
        'f54aca800104a00aff3f1cd5362de1f918991d0b7f990a0320edb7e43bfe6688')
    ASSET_P1020RDB_PC_36BIT_SD = _asset(
        'P1020RDB-PC_36BIT_SDCARD-u-boot-with-spl.bin',
        '57e86739e4fe94aa716feded2eee6d2835ce625ec0b59eb72f0bfbdc6991cd90')
    ASSET_P1020RDB_PC_36BIT_SPI = _asset(
        'P1020RDB-PC_36BIT_SPIFLASH-u-boot-with-spl.bin',
        '7c4d0cc771020974ec5942376e2061448e423338205de3dec1b887cd9a66c5c5')
    ASSET_P1020RDB_PD_NOR = _asset(
        'P1020RDB-PD-u-boot.bin',
        '6d6728d928f1395b7cf536c24423b26d8dfbe55d5ef9186e78617feaf9334d2f')
    ASSET_P1020RDB_PD_SD = _asset(
        'P1020RDB-PD_SDCARD-u-boot-with-spl.bin',
        '84c4c1b272e226b16efa6fd729a1d152a911404e32cf0d3933f3198c1e8f54f7')
    ASSET_P1020RDB_PD_SPI = _asset(
        'P1020RDB-PD_SPIFLASH-u-boot-with-spl.bin',
        '3a47370cd86623aeb91fb48c81de6a9d71910ceaac8104abe4f0a0bbdf4c1ec2')
    ASSET_T1042D4RDB_NOR = _asset(
        'T1042D4RDB-u-boot.bin',
        'b6bb45c03397de07e8dc18c41b946ccefcae9c0db46753d929cdfc43f2133c3a')
    ASSET_T1042D4RDB_SD = _asset(
        'T1042D4RDB_SDCARD-u-boot-with-spl-pbl.bin',
        'b7318cd9e706a098bd8c0cf65c2604b41a512bc6f0f0338eeb9e1f10e14916f1')
    ASSET_T1042D4RDB_SPI = _asset(
        'T1042D4RDB_SPIFLASH-u-boot-with-spl-pbl.bin',
        '98dbbb211cb45d86f3562685df9c25ae287100916e403607affe7a3ef00b9da0')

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


if __name__ == '__main__':
    QemuSystemTest.main()
