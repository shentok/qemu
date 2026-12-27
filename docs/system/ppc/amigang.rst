=======================================================================
AmigaNG boards (``amigaone``, ``pegasos1``, ``pegasos2``, ``sam460ex``)
=======================================================================

These PowerPC machines emulate boards that are primarily used for
running Amiga like OSes (AmigaOS 4, MorphOS and AROS) but these can
also run Linux which is what this section documents.

Eyetech AmigaOne/Mai Logic Teron (``amigaone``)
===============================================

The ``amigaone`` machine emulates an AmigaOne XE mainboard by Eyetech
which is a rebranded Mai Logic Teron board with modified U-Boot
firmware to support AmigaOS 4.

Emulated devices
----------------

 * PowerPC 7457 CPU (can also use ``-cpu g3, 750cxe, 750fx`` or ``750gx``)
 * Articia S north bridge
 * VIA VT82C686B south bridge
 * PCI VGA compatible card (guests may need other card instead)
 * PS/2 keyboard and mouse
 * 4 KiB NVRAM (use ``-drive if=mtd,format=raw,file=nvram.bin`` to keep contents persistent)

Firmware
--------

A firmware binary is necessary for the boot process. It is a modified
U-Boot under GPL but its source is lost so it cannot be included in
QEMU. A binary is available at
https://www.hyperion-entertainment.com/index.php/downloads?view=files&parent=28.
The ROM image is in the last 512kB which can be extracted with the
following command:

.. code-block:: bash

  $ tail -c 524288 updater.image > u-boot-amigaone.bin

The BIOS emulator in the firmware is unable to run QEMU‘s standard
vgabios so ``VGABIOS-lgpl-latest.bin`` is needed instead which can be
downloaded from http://www.nongnu.org/vgabios.

Running Linux
-------------

There are some Linux images under the following link that work on the
``amigaone`` machine:
https://sourceforge.net/projects/amigaone-linux/files/debian-installer/.
To boot the system run:

.. code-block:: bash

  $ qemu-system-ppc -machine amigaone -bios u-boot-amigaone.bin \
                    -cdrom "A1 Linux Net Installer.iso" \
                    -device ati-vga,model=rv100,romfile=VGABIOS-lgpl-latest.bin

If a firmware menu appears, select ``Boot sequence`` → ``Amiga Multiboot Options``
and set ``Boot device 1`` to ``Onboard VIA IDE CDROM``. Then hit escape until
the main screen appears again, hit escape once more and from the exit menu that
appears select either ``Save settings and exit`` or ``Use settings for this
session only``. It may take a long time loading the kernel into memory but
eventually it boots and the installer becomes visible. The ``ati-vga`` RV100
emulation is not complete yet so only frame buffer works, DRM and 3D is not
available.

Genesi/bPlan Pegasos (``pegasos1``, ``pegasos2``)
=================================================

The ``pegasos1`` machine emulates the original Pegasos (later marked I) sold by
Genesi and designed by bPlan. It uses the same Articia S north bridge as the
``amigaone`` machine, otherwise it is mostly the same as the later Pegasos II.

The ``pegasos2`` machine emulates the Pegasos II which is a redesigned version
of Pegasos I to fix problems with its north bridge. Its schematics are available
at https://www.powerdeveloper.org/platforms/pegasos/schematics.

Emulated devices
----------------

 * PowerPC 7457 CPU (can also use ``-cpu g3`` or ``750cxe``)
 * Articia S north bridge (for ``pegasos1``)
 * Marvell MV64361 Discovery II north bridge (for ``pegasos2``)
 * VIA VT8231 south bridge
 * PCI VGA compatible card (guests may need other card instead)
 * PS/2 keyboard and mouse

For ``pegasos2``, the PCI cards given on the command line (including the VGA
card) are attached to the three PCI slots of the board, which are at device
numbers 5 to 7. An explicit ``addr=`` for any other device number is rejected.

Firmware
--------

The Pegasos boards have an Open Firmware compliant ROM based on
SmartFirmware with some changes that are not open-sourced therefore
the ROM binary cannot be included in QEMU. A Pegasos II updater was available
from bPlan, it can be found in the `Internet Archive
<http://web.archive.org/web/20071021223056/http://www.bplan-gmbh.de/up050404/up050404>`_.
The ROM image can be extracted from it with the following command:

.. code-block:: bash

  $ tail -c +85581 up050404 | head -c 524288 > pegasos2.rom

Running Linux
-------------

The PowerPC version of Debian 8.11 supported Pegasos II. The BIOS
emulator in the firmware binary is unable to run QEMU‘s standard
vgabios so it needs to be disabled. To boot the system run:

.. code-block:: bash

  $ qemu-system-ppc -machine pegasos2 -bios pegasos2.rom \
                    -cdrom debian-8.11.0-powerpc-netinst.iso \
                    -device VGA,romfile="" -serial stdio

At the firmware ``ok`` prompt enter ``boot cd install/pegasos``.

Alternatively, it is possible to boot the kernel directly without
firmware ROM using the QEMU built-in minimal Virtual Open Firmware
(VOF) emulation which is also supported on ``pegasos1`` and ``pegasos2``. For this,
extract the kernel ``install/powerpc/vmlinuz-chrp.initrd`` from the CD
image, then run:

.. code-block:: bash

  $ qemu-system-ppc -machine pegasos2 -serial stdio \
                    -kernel vmlinuz-chrp.initrd -append "---" \
                    -cdrom debian-8.11.0-powerpc-netinst.iso

aCube Sam460ex (``sam460ex``)
=============================

The ``sam460ex`` machine emulates the Sam460ex board by aCube which is
based on the AMCC PowerPC 460EX SoC (that despite its name has a
PPC440 CPU core).

Firmware
--------

The board has a firmware based on an older U-Boot version with
modifications to support booting AmigaOS 4. The firmware ROM is
included with QEMU.

Emulated devices
----------------

 * PowerPC 460EX SoC
 * M41T80 serial RTC chip
 * Silicon Motion SM501 display parts (identical to SM502 on real board)
 * Silicon Image SiI3112 2 port SATA controller
 * USB keyboard and mouse

Running Linux
-------------

The only Linux distro that supported Sam460ex out of box was CruxPPC
2.x. It can be booted by running:

.. code-block:: bash

  $ qemu-system-ppc -machine sam460ex -serial stdio \
                    -drive if=none,id=cd,format=raw,file=crux-ppc-2.7a.iso \
                    -device ide-cd,drive=cd,bus=ide.1

There are some other kernels and instructions for booting other
distros on aCube's product page at
https://www.acube-systems.biz/index.php?page=hardware&pid=5
but those are untested.

A-Eon A1222 (Varisys TABOR)
===========================

The ``ppce500`` machine emulates the A1222 when it is given the board's
device tree, ``tabor2.dtb``.  The examples below boot the Debian 8 image
for the A1222 (``Tabor_debian_8_powerpcspe_5.img``) from the emulated SATA
disk, with a Radeon, a USB keyboard and tablet and both network
interfaces.  The disk has to be attached to the second SATA port: the first
port is empty on the real board.  ``snapshot=on`` keeps the image unchanged.

Booting with the firmware
-------------------------

The SD card image from the firmware release archive has to be prepared
before QEMU can use it.  QEMU only accepts SD card images whose size is
a power of two, and the firmware's built in environment starts the
AmigaBoot menu, which cannot run on the emulated hardware.  Prepare a copy
once:

.. code-block:: bash

  $ cp firmware-a1222.img firmware-a1222-qemu.img
  $ chmod u+w firmware-a1222-qemu.img
  $ qemu-img resize -f raw firmware-a1222-qemu.img 64M
  $ python3 - <<'EOF'
  p = 'firmware-a1222-qemu.img'
  d = bytearray(open(p, 'rb').read())
  i = d.find(b'preboot=ami\x00')
  assert i >= 0, 'preboot entry not found'
  d[i:i + 12] = b'preboot=;; \x00'
  open(p, 'wb').write(d)
  EOF

The last step replaces ``preboot=ami`` in the default environment, so
the firmware drops straight to the ``A1222>`` prompt instead of starting
AmigaBoot, which stops with ``No VGA - Required for AmigaBoot``.

.. code-block:: bash

  $ qemu-system-ppc64 -machine ppce500 -dtb tabor2.dtb -m 1G \
                      -object id=global-utilities@e0000,pordevsr=0x580000 \
                      -drive id=mydrive,if=none,file=firmware-a1222-qemu.img,format=raw \
                      -device sd-card,drive=mydrive \
                      -drive id=tabor,if=none,file=Tabor_debian_8_powerpcspe_5.img,format=raw,snapshot=on \
                      -device ide-hd,drive=tabor,bus=ide.1 \
                      -netdev user,id=net0 -netdev user,id=net1 \
                      -object id=ethernet.b0000,netdev=net0 \
                      -object id=ethernet.b1000,netdev=net1 \
                      -device ati-vga,model=rv100,bus=pcie.fffe0a000.1,addr=0 \
                      -device usb-kbd,bus=usb.22000.0 \
                      -device usb-tablet,bus=usb.22000.0 \
                      -serial stdio

The ``-object`` options attach the two networks to the eTSEC devices
``ethernet@b0000`` and ``ethernet@b1000`` of the device tree by name, so
their order does not matter and a card that is left out has no network.
The Radeon goes onto the bus behind the root complex of the PCIe controller
at ``0xfffe0a000``, the only one the device tree enables; the link has room
for one device, in slot 0.  The keyboard and tablet go onto the USB bus of
the controller at ``0x22000``, which has a single port, so QEMU puts a hub in
front of the second device.  ``usb-tablet`` gives absolute pointer
positioning, which matches the QEMU window better than ``usb-mouse``.

The ``ati-vga`` model needs a VGA BIOS.  Any VGA BIOS for the Bochs
display adapter works, for example the one from the 86Box package; pass it
with ``romfile=VGABIOS-lgpl-latest.bin`` to ``-device ati-vga``.

The firmware image must be the first drive that is not attached to a
controller (``if=none``): QEMU reads the e500 boot block from it to start
the firmware, and the same drive serves as the SD card.  The firmware's
second program loader reads ``u-boot.bin`` from the card, so ``-device
sd-card`` is required as well; without it the boot stops at ``Second
program loader running in sram...``.

The firmware reads the parameters of the DIMM from an SPD EEPROM, which
QEMU synthesizes from the size given with ``-m``.  The firmware prints a
few DDR timing warnings (``The choosen cas latency ... is too large``
and the like) that can be ignored.

The A1222 straps SerDes protocol 9, which leaves the SATA controllers
disabled.  ``-object id=global-utilities@e0000,pordevsr=0x580000`` sets the
``pordevsr`` property of the global utilities device (protocol 0x16), which
keeps PCIe1 to PCIe3 and also enables SATA1 and SATA2, so that the disk is
reachable.

At the ``A1222>`` prompt load the kernel and device tree from the FAT
partition of the disk and boot with the root filesystem on the second
partition:

.. code-block:: bash

  A1222> setenv bootargs root=/dev/sda2 rootdelay=10 console=ttyS0,115200
  A1222> setenv ethaddr 52:54:00:0b:00:00
  A1222> setenv eth1addr 52:54:00:0b:10:00
  A1222> sata init
  A1222> sata device 1
  A1222> fatload sata 1:1 1000000 uImage-3.18.24-JM
  A1222> fatload sata 1:1 2000000 tabor2.dtb
  A1222> bootm 1000000 - 2000000

The disk's device tree gives both eTSEC interfaces an all-zero
``local-mac-address``, which the Linux driver adopts, so without the two
``setenv`` commands the interfaces have no usable MAC address and
networking does not work.  U-Boot writes the addresses into the tree it
passes to Linux.  The automatic SATA scan at boot reports ``Found 0
device(s)``; the explicit ``sata`` commands find the disk.

Booting Linux directly
----------------------

Linux can also be started without the firmware.  The FAT boot partition of
the image starts at sector 2048 and is 81920 sectors long; extract the
kernel from it:

.. code-block:: bash

  $ dd if=Tabor_debian_8_powerpcspe_5.img of=boot.img bs=512 skip=2048 count=81920
  $ mcopy -i boot.img ::uImage-3.18.24-JM .

.. code-block:: bash

  $ qemu-system-ppc64 -machine ppce500 -dtb tabor2.dtb -m 1G \
                      -kernel uImage-3.18.24-JM \
                      -append "root=/dev/sda2 console=ttyS0,115200" \
                      -drive id=tabor,if=none,file=Tabor_debian_8_powerpcspe_5.img,format=raw,snapshot=on \
                      -device ide-hd,drive=tabor,bus=ide.1 \
                      -netdev user,id=net0 -netdev user,id=net1 \
                      -object id=ethernet.b0000,netdev=net0 \
                      -object id=ethernet.b1000,netdev=net1 \
                      -device ati-vga,model=rv100,bus=pcie.fffe0a000.1,addr=0 \
                      -device usb-kbd,bus=usb.22000.0 \
                      -device usb-tablet,bus=usb.22000.0 \
                      -serial stdio

For a directly booted kernel QEMU patches the MAC addresses into the device
tree itself.  The image
configures ``eth1`` and a non-existent ``eth2`` in
``/etc/network/interfaces``, while the emulated board has ``eth0`` and
``eth1``; ``ifup eth1`` gets a lease from the built-in DHCP server on
``10.0.2.15``.

Both ways of booting take a few minutes to reach the login prompt, most of
it in the network init script.  Do not add ``console=tty0`` to the kernel
command line: the DIU framebuffer console never initialises with the stock
device tree, and the extra console only makes the serial log harder to read.

DIU framebuffer console
-----------------------

The Integrated Display Unit (DIU) is emulated, so the Linux
``fsl-diu-fb`` driver can provide the framebuffer console in the QEMU
display window.  The stock kernel of the Debian image has no DIU
support; build an e500v2 kernel, for example with
``mpc85xx_smp_defconfig``, and make sure the following options are
enabled:

 * ``CONFIG_FB``
 * ``CONFIG_FB_FSL_DIU``
 * ``CONFIG_FRAMEBUFFER_CONSOLE``

Then build a uImage:

.. code-block:: bash

  $ export ARCH=powerpc
  $ export CROSS_COMPILE=powerpc-linux-
  $ make mpc85xx_smp_defconfig
  $ make uImage

The DIU driver only initialises if the root ``compatible`` property
matches ``fsl,p1022ds``.  The stock ``tabor2.dtb`` identifies only as
``varisys,TABOR``, so patch a copy of it with ``fdtput`` from the device
tree compiler package; adjust the path to the installed DTB if QEMU is
installed elsewhere:

.. code-block:: bash

  $ cp /usr/share/qemu/dtb/tabor2.dtb tabor2-linux.dtb
  $ fdtput -t s tabor2-linux.dtb / compatible "fsl,p1022ds" "varisys,TABOR"

To use the patched device tree with the firmware, replace the device tree on
the disk's FAT partition with it.  To boot an initramfs directly:

.. code-block:: bash

  $ qemu-system-ppc64 -M ppce500 -dtb tabor2-linux.dtb -m 1G \
                      -kernel arch/powerpc/boot/uImage -initrd /path/to/rootfs.cpio \
                      -append "console=ttyS0,115200 console=tty0" \
                      -serial stdio -vnc :1

Linux switches the console to the DIU framebuffer and shows the boot
log and login prompt in the QEMU window (or over VNC at display
``:1``).  Only the primary plane is emulated; the additional overlay
planes registered by the driver are not rendered.

A-EON Mirari (QorIQ T1042)
==========================

The Mirari is a QorIQ T1042 board that MorphOS supports.  The
``ppce500`` machine emulates the T104x SoC when it is given the
T1040D4RDB device tree from Linux (``t1040d4rdb.dtb``, built from
``arch/powerpc/boot/dts/fsl/t1040d4rdb.dts``) and the e5500 CPU.  The
board FPGA of the Mirari sits where the T1040D4RDB has its CPLD, so the
same device tree describes a Mirari as well.

Emulated devices
----------------

* Four e5500 cores (``-cpu e5500``; the machine takes the number of
  cores from the device tree)
* Device configuration, clocking, local access windows and DDR controller
* Integrated flash controller with the NOR flash on chip select 0
* Mirari board FPGA on chip select 3
* Two DUARTs, I2C with the DDR4 SPD EEPROM and a DS1337 RTC
* Four PCIe controllers, each with its root complex on bus 0
* Two SATA controllers, USB, eSDHC

Building the firmware
---------------------

The Mirari boots mainline-style U-Boot.  Build U-Boot for the
T1042D4RDB from NOR flash, which is the closest mainline target, with a
32-bit PowerPC cross compiler:

.. code-block:: bash

  $ make T1042D4RDB_defconfig
  $ scripts/config --set-val SYS_MALLOC_F_LEN 0x800 \
                   -d TOOLS_LIBCRYPTO -d TOOLS_KWBIMAGE -d TOOLS_MKEFICAPSULE
  $ make olddefconfig
  $ make CROSS_COMPILE=powerpc-linux-gnu-

The larger early malloc pool is needed for the I2C bus on which U-Boot
finds the DIMM's SPD.  The host tools that sign images need OpenSSL's
ENGINE API, which recent OpenSSL builds lack, and the image does not
need them, so they are disabled to avoid linker errors.  The core starts
executing at the very end of the boot flash, so place ``u-boot.bin`` at
the end of a 128 MiB NOR image:

.. code-block:: bash

  $ dd if=/dev/zero bs=1M count=128 | tr '\000' '\377' > nor.img
  $ dd if=u-boot.bin of=nor.img bs=1 seek=$((128 * 1024 * 1024 - $(stat -c %s u-boot.bin))) conv=notrunc

Running U-Boot
--------------

.. code-block:: bash

  $ qemu-system-ppc64 -M ppce500 -cpu e5500 -m 4G \
                      -dtb t1040d4rdb.dtb \
                      -blockdev driver=file,filename=nor.img,node-name=nor \
                      -object id=nor.0.0,drive=nor \
                      -serial stdio

The NOR flash is the device that the machine creates from the ``nor@0,0``
node of the device tree, which QEMU names ``nor.0.0``.  ``-object``
gives it the image as its backend, as it sets properties of the other
devices from the device tree.  The machine boots from what the core
fetches at its reset vector: the top of the NOR flash on chip select 0,
so it starts U-Boot from the flash once the flash has a backend, and
otherwise loads firmware or a kernel itself.  ``-drive if=pflash`` is not
supported for machines described by a device tree.

U-Boot sizes the memory from the SPD that QEMU synthesizes from ``-m``.
Its DDR4 timing table only covers ranks of 4 GiB, so the machine needs at
least ``-m 4G``.  U-Boot then reports the T1040 with its RCW, finds the
four PCIe controllers as root complexes, releases the secondary cores and
stops at the ``=>`` prompt.

Booting from an SD card
-----------------------

U-Boot can boot from an SD card as well, through the pre-boot loader
(PBL) of the SoC.  Build it from ``T1042D4RDB_SDCARD_defconfig`` with
the same options as above, and write ``u-boot-with-spl-pbl.bin`` to
sector 8 of a card image whose size is a power of two:

.. code-block:: bash

  $ truncate -s 64M sd.img
  $ dd if=u-boot-with-spl-pbl.bin of=sd.img bs=512 seek=8 conv=notrunc

.. code-block:: bash

  $ qemu-system-ppc64 -M ppce500 -cpu e5500 -m 4G \
                      -dtb t1040d4rdb.dtb \
                      -drive id=sd,if=none,file=sd.img,format=raw \
                      -device sd-card,drive=sd \
                      -serial stdio

As for the A1222, the card has to be the first drive that is not
attached to a controller.  QEMU then plays the PBL: it takes the RCW from
the card, which replaces the default one (the card's selects SerDes
protocol 0x86), and executes the card's pre-boot initialization
commands.  These set up the CoreNet platform cache as 256 KiB of SRAM
and copy U-Boot's SPL there, which the core then starts.  The SPL
initializes the memory, loads U-Boot from the card and starts it, and
U-Boot keeps its environment on the card.  Booting MorphOS works from
this U-Boot as well.

Booting MorphOS
---------------

The MorphOS ISO holds a boot image for the Mirari, ``bootmirari.img``,
an ELF file which U-Boot starts with ``bootelf``.  Extract it from the
ISO, for example with ``bsdtar``:

.. code-block:: bash

  $ bsdtar xf morphos-3.21.iso bootmirari.img

Load it with the generic loader, attach the ISO as CD drive to the first
SATA controller, a Radeon to the first PCIe slot, and a keyboard and a
tablet to the first USB controller of the SoC:

.. code-block:: bash

  $ qemu-system-ppc64 -M ppce500 -cpu e5500 -m 4G \
                      -dtb t1040d4rdb.dtb \
                      -blockdev driver=file,filename=nor.img,node-name=nor \
                      -object id=nor.0.0,drive=nor \
                      -device loader,file=bootmirari.img,addr=0x10000000,force-raw=on \
                      -drive id=cd,if=none,file=morphos-3.21.iso,format=raw,media=cdrom,readonly=on \
                      -device ide-cd,drive=cd,bus=ide.0,zero-bcl-is-max=on \
                      -device ati-vga,model=rv100,guest_hwcursor=true,bus=pcie.ffe240000.1,addr=0 \
                      -device usb-kbd,bus=usb.210000.0 \
                      -device usb-tablet,bus=usb.210000.0 \
                      -serial stdio

At the U-Boot prompt start the boot image.  ``bootelf`` only loads an ELF
file unless ``autostart`` is set:

.. code-block:: bash

  => setenv autostart yes
  => bootelf -p 0x10000000

``force-raw=on`` keeps the loader from loading the ELF file itself, so
that U-Boot finds it unchanged at ``0x10000000``.

The MorphOS SATA driver for the Mirari sends ATAPI commands with a byte
count limit of zero, which the specification does not allow and which
QEMU's CD drive rejects by default.  ``zero-bcl-is-max=on`` makes the
drive take zero as the largest limit instead, as drives on real boards
apparently do; without it, MorphOS does not find the CD.

The PCIe root complexes are PCI to PCI bridges, so cards go onto their
secondary buses, which are named after the controller:
``pcie.ffe240000.1`` to ``pcie.ffe270000.1`` behind the controllers at
``0xffe240000`` to ``0xffe270000``.  The first two controllers are the
two PCIe slots of the Mirari, and MorphOS only uses them when the board
FPGA reports the slots as populated, which it does by default.  The
FPGA's ``version`` and ``status`` properties can be changed through the
device ``cpld.3.0``, e.g. ``-object id=cpld.3.0,version=0x0102``.

MorphOS logs its boot on the serial console.  It finds the SoC and the
board FPGA, starts its kernel, detects the CD drive and mounts the CD
as boot volume:

.. code-block:: none

  ABox 1.30 (2.7.2018) (C) 1999-2022 by Ralph Schmidt, Emmanuel Lesueur, ...
  P50x0 SATA Driver@0: PIO Mode 4
  P50x0 SATA Driver@0: UDMA Mode 5
  ide.device@0: QEMU     QEMU DVD-ROM     <CDROM>
  ide.device@0:  CDRom <CD001>,<MORPHOS > found, bootable
  ide.device@0:  Mount <CD0>

The Radeon driver then shows the MorphOS boot screen, which names the
board and its memory, and switches to the desktop, where the "MorphOS
Boot" window asks for the language and keymap.  MorphOS draws parts of
its desktop with the 3D engine of the Radeon, of which ``ati-vga``
renders what the desktop uses.  MorphOS takes its input from the
keyboard and the tablet on the USB controller at ``0xffe210000``, whose
bus QEMU names after its device tree node (``usb.210000.0``); the
controller has a single port, so QEMU puts a hub in front of the second
device.  The thermal manager reports every few seconds that it cannot read the ADT7461
temperature sensor, which is not emulated.
