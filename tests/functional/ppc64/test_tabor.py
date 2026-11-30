#!/usr/bin/env python3
#
# Functional test for the board that the ppce500 machine emulates
#
# The test needs the proprietary firmware and the Debian disk image of
# the board.  QEMU_TEST_TABOR_DATA points at a directory containing
# firmware-a1222-qemu.img.  The disk image is downloaded on first use,
# which needs QEMU_TEST_ALLOW_LARGE_STORAGE=1; only the compressed
# archive is kept in the download cache, the image is unpacked into the
# scratch directory of each test and removed with it.  About 10 GB of
# free space are needed while the tests run.  The kernel for the direct
# boot comes from the FAT partition of the disk image, the device tree
# from the build directory.
#
# Booting Linux through U-Boot is not covered.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import os
import subprocess
import urllib.request
from pathlib import Path

from qemu_test import Asset, QemuSystemTest, \
    exec_command_and_wait_for_pattern, \
    interrupt_interactive_console_until_pattern, skipBigDataTest, \
    skipIfMissingCommands, skipIfMissingEnv, wait_for_console_pattern

DISK_URL = 'http://www.fun-kart-racer.de/2bb57b2bbf87b668a94c/' \
           'Tabor_debian_8_powerpcspe_5.7z'
DISK_HASH = '83c68897b9ac0b5ce57a5965189c7b5d3ae79f7e160b3958ca242a0c32886a2e'
KERNEL = 'uImage-3.18.24-JM'

# The server carrying the disk image asks for a password with HTTP basic
# authentication.
_auth = urllib.request.HTTPBasicAuthHandler()
_auth.add_password('Gesicherter Bereich',
                   'http://www.fun-kart-racer.de/', 'tabor', 'amigaone')
urllib.request.install_opener(urllib.request.build_opener(_auth))


@skipIfMissingEnv('QEMU_TEST_TABOR_DATA')
class TaborMachine(QemuSystemTest):

    # The disk image has to be downloaded and unpacked on the first run.
    timeout = 3600

    ASSET_TABOR_DISK = Asset(DISK_URL, DISK_HASH)

    def _data(self, name):
        path = Path(os.environ['QEMU_TEST_TABOR_DATA']).resolve() / name
        if not path.exists():
            self.skipTest('missing %s' % path)
        return path

    def _disk_image(self):
        """Unpack the cached disk archive into the scratch directory."""
        archive = self.ASSET_TABOR_DISK.fetch()
        scratch = Path(self.scratch_file('disk'))
        os.makedirs(scratch, exist_ok=True)
        subprocess.run(['7z', 'x', '-y', '-bso0', '-bsp0',
                        '-o%s' % scratch, archive], check=True)
        images = [f for f in scratch.iterdir() if f.suffix == '.img']
        self.assertEqual(len(images), 1,
                         'expected one image in %s' % archive)
        return images[0]

    def _kernel(self, disk):
        """Extract the kernel from the FAT partition of the disk image."""
        scratch = Path(self.scratch_file())
        # The board boots from the first partition of the disk image.
        subprocess.run(['7z', 'x', '-y', '-bso0', '-bsp0',
                        '-o%s' % scratch, str(disk), '0.fat'], check=True)
        subprocess.run(['7z', 'x', '-y', '-bso0', '-bsp0',
                        '-o%s' % scratch, str(scratch / '0.fat'), KERNEL],
                       check=True)
        (scratch / '0.fat').unlink()
        return scratch / KERNEL

    def _dtb(self):
        # The device tree is generated from pc-bios/dtb/tabor2.dts, which
        # needs dtc installed where QEMU is built.
        path = Path(self.build_file('pc-bios', 'dtb', 'tabor2.dtb'))
        if not path.exists():
            self.skipTest('missing %s' % path)
        return path

    def _add_graphics_card(self):
        """Attach the graphics and USB hardware of the board."""
        self.vm.add_args('-device', 'ati-vga,model=rv100,'
                                    'bus=pcie.fffe0a000.1,addr=0',
                         '-device', 'usb-kbd,bus=usb.22000.0',
                         '-device', 'usb-mouse,bus=usb.22000.0')

    def _add_disk(self, disk):
        self.vm.add_args('-drive', 'if=none,id=tabor,format=raw,'
                                   'snapshot=on,file=%s' % disk,
                         '-device', 'ide-hd,drive=tabor,bus=ide.1')

    @skipBigDataTest()
    @skipIfMissingCommands('7z')
    def test_tabor_firmware(self):
        firmware = self._data('firmware-a1222-qemu.img')
        disk = self._disk_image()
        kernel = self._kernel(disk)

        self.require_accelerator('tcg')
        self.require_device('ati-vga')
        self.set_machine('ppce500')

        self.vm.set_console()
        self.vm.add_args('-dtb', str(self._dtb()),
                         '-m', '1G',
                         '-object', 'id=global-utilities@e0000,'
                                    'pordevsr=0x580000',
                         '-drive', 'if=none,id=sd,format=raw,file=%s'
                                   % firmware,
                         '-device', 'sd-card,drive=sd')
        self._add_disk(disk)
        self._add_graphics_card()
        self.vm.launch()

        out = interrupt_interactive_console_until_pattern(self, 'A1222> ')
        self.assertIn(b'1002:5159', out,
                      'U-Boot did not find the graphics card')

        # The root hub, the hub QEMU adds, the keyboard and the mouse
        exec_command_and_wait_for_pattern(self, 'usb start',
                                          '4 USB Device(s) found')

        exec_command_and_wait_for_pattern(self, 'sata init',
                                          'SATA1 (1.5 Gbps)')
        exec_command_and_wait_for_pattern(self, 'sata device 1',
                                          'QEMU HARDDISK')
        exec_command_and_wait_for_pattern(self, 'fatls sata 1:1',
                                          'uimage-3.18.24-jm')
        exec_command_and_wait_for_pattern(
            self, 'fatload sata 1:1 1000000 uImage-3.18.24-JM',
            '%d bytes read' % kernel.stat().st_size)

    @skipBigDataTest()
    @skipIfMissingCommands('7z')
    def test_tabor_kernel(self):
        disk = self._disk_image()
        kernel = self._kernel(disk)

        self.require_accelerator('tcg')
        self.require_device('ati-vga')
        self.set_machine('ppce500')

        self.vm.set_console()
        self.vm.add_args('-smp', '2',
                         '-dtb', str(self._dtb()),
                         '-m', '1G',
                         '-kernel', str(kernel),
                         '-append', 'root=/dev/sda2 console=ttyS0,115200',
                         '-netdev', 'user,id=net0',
                         '-netdev', 'user,id=net1',
                         '-object', 'id=ethernet.b0000,netdev=net0',
                         '-object', 'id=ethernet.b1000,netdev=net1')
        self._add_disk(disk)
        self._add_graphics_card()
        self.vm.launch()

        wait_for_console_pattern(self, 'login: ')
        exec_command_and_wait_for_pattern(self, 'root', 'Password: ')
        exec_command_and_wait_for_pattern(self, 'amigaone', '# ')

        out = exec_command_and_wait_for_pattern(
            self, 'cat /sys/devices/system/cpu/online', '# ')
        self.assertIn(b'0-1', out, 'the second CPU did not come online')

        out = exec_command_and_wait_for_pattern(self, 'cat /proc/fb', '# ')
        self.assertIn(b'radeondrmfb', out, 'the Radeon has no framebuffer')

        out = exec_command_and_wait_for_pattern(
            self, 'cat /sys/bus/pci/devices/0000:01:00.0/vendor', '# ')
        self.assertIn(b'0x1002', out,
                      'the Radeon is not at the address X uses')

        out = exec_command_and_wait_for_pattern(
            self, 'ifconfig eth0 10.0.2.15 up; sleep 5; '
                  'dmesg | grep -i "Link is Up"', '# ')
        self.assertIn(b'1Gbps/Full', out,
                      'the link did not come up at gigabit speed')

        out = exec_command_and_wait_for_pattern(
            self, 'ping -c 3 -W 5 10.0.2.2', '# ')
        self.assertIn(b'3 packets transmitted, 3 received', out,
                      'the network is not reachable')


if __name__ == '__main__':
    QemuSystemTest.main()
