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

Running U-Boot
--------------

The SD card image from the firmware release archive has to be prepared
before QEMU can use it.  QEMU only accepts SD card images whose size is
a power of two, and the firmware's built in environment starts the
AmigaBoot menu, which needs a display.  Prepare a copy once:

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
AmigaBoot.  Without it the AmigaBoot screen appears first; press a key
there to return to the prompt.

.. code-block:: bash

  $ qemu-system-ppc64 -machine ppce500 -dtb tabor2.dtb -m 1G \
                      -object id=global-utilities@e0000,pordevsr=0x580000 \
                      -drive id=mydrive,if=none,file=firmware-a1222-qemu.img,format=raw \
                      -device sd-card,drive=mydrive \
                      -drive id=tabor,if=none,file=Tabor_debian_8_powerpcspe_5.img,format=raw,snapshot=on \
                      -device ide-hd,drive=tabor,bus=ide.1 \
                      -serial stdio

The firmware image must be the first drive that is not attached to a
controller (``if=none``): QEMU reads the e500 boot block from the first
such drive to start the firmware, and the same drive is then used as the
SD card.

The SD card device is required as well.  The firmware's second program
loader reads ``u-boot.bin`` from the card, so without ``-device
sd-card`` the boot stops at ``Second program loader running in sram...``,
and a blank card of the right size fails at the same point.  The card
has to be backed by the prepared firmware image.

The firmware needs the parameters of the DIMM, which it reads from an SPD
EEPROM on the second I2C controller.  QEMU knows how large the emulated
DIMM is and synthesizes that EEPROM from the size given with ``-m``, so
with the command above the firmware boots all the way to the ``A1222>``
prompt.  Since the SPD is synthesized, the firmware prints a few DDR
timing warnings (``The choosen cas latency ... is too large`` and the
like); they do not affect the emulated memory and can be ignored.

The GUTS model provides the SoC's PORDEVSR register, which reports the
SerDes protocol the board is strapped to, and with it which controller
drives which SerDes lane.  The A1222 straps protocol 9 (serdes1 lane 0
is PCIe1), which leaves the on-chip SATA controllers disabled.  The
device tree of the real board does not describe the strapping, so the
emulated GUTS reports zero unless its ``pordevsr`` property is set on
the instance that the machine created.  The command above sets it to
``0x00580000`` (protocol 0x16), which keeps PCIe1 to PCIe3 and also
enables SATA1 and SATA2, so that the emulated disk is reachable.

The ``-object`` option without a type sets properties of an object that
already exists instead of creating one, and the GUTS device is addressed
by the name of the device tree node it was created from.
``global-utilities.e0000`` and ``soc.fffe00000.global-utilities.e0000``
name the same device.  The same mechanism reaches every other device
that the machine creates from a device tree.

Booting Linux with the firmware
-------------------------------

The firmware can boot Linux from the SATA disk.  The Debian 8 image for
the A1222 (``Tabor_debian_8_powerpcspe_5.img``) has a FAT boot partition
containing the kernel ``uImage-3.18.24-JM`` and the device tree, and an
ext4 root partition.  Attach it to the second emulated SATA port (the
first port is empty), as in the command above.  At the ``A1222>``
prompt load the kernel and device tree from the FAT partition and boot
with the root filesystem on the second partition:

.. code-block:: bash

  A1222> setenv bootargs root=/dev/sda2 rootdelay=10 console=ttyS0,115200
  A1222> setenv ethaddr 52:54:00:0b:00:00
  A1222> setenv eth1addr 52:54:00:0b:10:00
  A1222> sata init
  A1222> sata device 1
  A1222> fatload sata 1:1 1000000 uImage-3.18.24-JM
  A1222> fatload sata 1:1 2000000 tabor2.dtb
  A1222> bootm 1000000 - 2000000

The two ``setenv`` commands give the eTSEC interfaces their MAC
addresses.  The device tree on the disk describes both of them with an
all-zero ``local-mac-address``, and the Linux driver adopts whatever the
tree contains, so without the addresses the interfaces come up with
``00:00:00:00:00:00`` and networking does not work.  QEMU only patches
the tree it uses for a directly booted kernel, not the one ``bootm``
reads from the disk; U-Boot writes the two environment variables into
the tree it passes to Linux.  Add ``-netdev user,id=net0`` and
``-netdev user,id=net1`` to the QEMU command line to create one network
per interface, and ``-object id=ethernet.b0000,netdev=net0`` as well as
``-object id=ethernet.b1000,netdev=net1`` to attach them to the two
eTSEC devices; the boot scripts then configure the interfaces over
DHCP.

``sata init`` finds the disk on the second port and ``sata device 1``
names it:

.. code-block:: bash

  A1222> sata init
  SATA0 (No RDY)
         SATA1 (1.5 Gbps)
  A1222> sata device 1

  SATA device 1: Model: QEMU HARDDISK Firm: 2.5+ Ser#: QM00003
              Type: Hard Disk
              Capacity: 7580.0 MB = 7.4 GB (15523840 x 512)
  ... is now current device

The automatic scan at boot still reports ``Found 0 device(s)``, so the
disk has to be accessed with the explicit ``sata`` commands above.
``bootm`` hands Linux the device tree from the disk, so the SerDes
override only matters while the firmware sets up its own SATA
controllers; Linux drives the emulated disk through its own driver and
does not depend on it.

The machine takes the two cores of the P1022 from the device tree.  The
firmware releases the second one, and Linux booted with ``bootm`` brings
up both CPUs.

Linux takes over the same serial port and prints the login prompt:

.. code-block:: bash

  Debian GNU/Linux 8 TaborPowerPCSPE ttyS0
  TaborPowerPCSPE login:

Most of the boot time is spent in the network init script.  Without
network backends it retries DHCP on the interfaces it finds and waits
for the timeouts.  Do not add ``console=tty0`` to the
command line: the DIU framebuffer console never initialises with the
stock device tree, and the extra console only makes the serial log
harder to read.

The device tree on the disk is the stock A1222 tree; the
``-dtb tabor2.dtb`` passed to QEMU is the tree used by the firmware.
For the DIU framebuffer console, replace the device tree on the disk
with the Linux-patched copy described below; otherwise Linux boots with
the serial console only.

The graphical AmigaBoot menu is not available.  The firmware's x86 BIOS
emulator keeps its own software model of the VGA registers and video
memory and never accesses the emulated card, and its own INT 10h handler
only implements a board specific ``AH=0x12``/``BL=0x32`` call instead of
forwarding to the card's BIOS.  Its VESA call therefore always fails,
whatever VGA BIOS is supplied, and booting stops with ``No VGA -
Required for AmigaBoot``.  Use ``-display none`` or the serial console.

Running Linux
-------------

The ``ppce500`` machine can also boot Linux directly, without the
firmware.  The Debian 8 image ships the kernel ``uImage-3.18.24-JM`` in
its FAT boot partition, and QEMU installs the device tree as
``tabor2.dtb``, so only the kernel has to be copied out of the image:

.. code-block:: bash

  $ qemu-system-ppc64 -machine ppce500 -m 1G -dtb tabor2.dtb \
                      -kernel uImage-3.18.24-JM \
                      -append "root=/dev/sda2 console=ttyS0,115200" \
                      -netdev user,id=net0 \
                      -netdev user,id=net1 \
                      -object id=ethernet.b0000,netdev=net0 \
                      -object id=ethernet.b1000,netdev=net1 \
                      -drive id=tabor,if=none,file=Tabor_debian_8_powerpcspe_5.img,format=raw,snapshot=on \
                      -device ide-hd,drive=tabor,bus=ide.1 \
                      -serial stdio

The P1022 has two cores, which the machine takes from the device tree,
and the kernel brings up both.

The image configures ``eth1`` and a non-existent ``eth2`` in
``/etc/network/interfaces``, while the emulated board has ``eth0`` and
``eth1``.  The two ``-netdev`` options above create one network each,
and the two ``-object`` options attach them to the eTSEC devices by
name: the device tree nodes ``ethernet@b0000`` and ``ethernet@b1000``
become the device IDs ``ethernet.b0000`` and ``ethernet.b1000``.
Because the assignment is by name, it does not depend on the order of
the options, and a card that is left out simply has no network.  With
both cards attached, ``ifup eth1`` gets a lease from the built-in DHCP
server on ``10.0.2.15``.

The SATA disk has to be attached to the second emulated port; the first
port is empty on the real board and the firmware expects the disk on
``sata 1``.

The FAT partition starts at sector 2048 and is 81920 sectors long, so
the kernel can be extracted with:

.. code-block:: bash

  $ dd if=Tabor_debian_8_powerpcspe_5.img of=boot.img bs=512 skip=2048 count=81920
  $ mcopy -i boot.img ::uImage-3.18.24-JM .

On the real board the firmware relocates the CCSR from its reset address
``0xff700000`` to ``0xffe00000`` by writing ``CCSRBAR``, and the device
tree describes the relocated address.  A directly booted kernel never
writes ``CCSRBAR``, so when both ``-kernel`` and ``-dtb`` are given QEMU
keeps the CCSR at the address the device tree populated instead of
applying the reset address.  No extra options are needed for this.

The device tree also lacks the CPU clock properties that the firmware
adds before starting the kernel.  QEMU replaces ``timebase-frequency``,
``clock-frequency`` and ``bus-frequency`` on the CPU nodes with the
clocks it actually emulates, so guest time advances at the correct rate
whatever values the device tree carries.  Booting to the login prompt
takes about two minutes; the network init script is the slowest part of
it.

Graphical login
---------------

The image starts ``lightdm`` on virtual terminal 7 and its
``/etc/X11/xorg.conf`` pins the graphics card to bus 1, slot 0
(``BusID "PCI:1:0:0"``), where the card of the real board sits, behind
the root complex of the PCIe controller:

.. code-block:: bash

  $ qemu-system-ppc64 -machine ppce500 -m 1G -dtb tabor2.dtb \
                      -kernel uImage-3.18.24-JM \
                      -append "root=/dev/sda2 console=ttyS0,115200" \
                      -drive id=tabor,if=none,file=Tabor_debian_8_powerpcspe_5.img,format=raw,snapshot=on \
                      -device ide-hd,drive=tabor,bus=ide.1 \
                      -device ati-vga,model=rv100,bus=pcie.fffe0a000.1,addr=0 \
                      -device usb-kbd,bus=usb.22000.0 \
                      -device usb-tablet,bus=usb.22000.0 \
                      -serial stdio

``bus=pcie.fffe0a000.1`` names the bus behind the root complex of the
PCIe controller at ``0xffe0a000``, the only one the device tree enables.
QEMU names the buses of devices it creates from a device tree after
their node.  The link has room for a single device, in slot 0.  The
``ati-vga`` model ``rv100`` is a Radeon RV100, which the image's
``radeon`` driver supports, so the kernel provides a framebuffer console
and the X server finds the card at ``PCI:1:0:0``.

The ``ati-vga`` model needs a VGA BIOS.  Any VGA BIOS for the Bochs
display adapter works; the file is part of the 86Box package, for
example:

.. code-block:: bash

  $ qemu-system-ppc64 ... \
      -device ati-vga,model=rv100,bus=pcie.fffe0a000.1,addr=0,romfile=VGABIOS-lgpl-latest.bin

The login manager offers no user list, so type the user name.  The
accounts in the image are ``amigaone`` and ``root``; both use the
password ``amigaone``.  There is no ``tabor`` account.

``startx`` from the serial console fails with ``X: user not authorized
to run the X server`` because ``/etc/X11/Xwrapper.config`` only allows
users on a local console.  Log in on the graphical login manager
instead, or set ``allowed_users=anybody`` in that file.

USB keyboard and mouse
----------------------

The P1022 has two USB controllers, ``usb@22000`` and ``usb@23000``.
Their transaction translator serves full speed devices such as the
keyboard and tablet models directly, so attach them to the USB bus of a
controller, which is named after its device tree node:

.. code-block:: bash

  $ qemu-system-ppc64 ... -device usb-kbd,bus=usb.22000.0 \
                          -device usb-tablet,bus=usb.22000.0

Each controller has a single port, so QEMU puts a hub in front of the
second device.  Use ``usb-tablet`` rather than ``usb-mouse`` to get
absolute pointer positioning, which matches the QEMU window better.  A
hub may be given explicitly as well:

.. code-block:: bash

  $ qemu-system-ppc64 ... -device usb-hub,bus=usb.22000.0,port=1 \
                          -device usb-kbd,bus=usb.22000.0,port=1.1 \
                          -device usb-tablet,bus=usb.22000.0,port=1.2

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

The DIU driver only initialises if the ``p1022_ds`` platform code has
installed its clock and monitor callbacks, which requires the root
``compatible`` property to match ``fsl,p1022ds``. The stock
``tabor2.dtb`` identifies only as ``varisys,TABOR``, so patch a copy of
it. The ``fdtput`` tool is part of the device tree compiler package;
adjust the path to the installed DTB if QEMU is installed elsewhere:

.. code-block:: bash

  $ cp /usr/share/qemu/dtb/tabor2.dtb tabor2-linux.dtb
  $ fdtput -t s tabor2-linux.dtb / compatible "fsl,p1022ds" "varisys,TABOR"

QEMU patches the memory size, kernel command line and initrd location
into a device tree supplied with ``-dtb``, so no further changes are
needed. Boot the kernel and an initramfs with:

.. code-block:: bash

  $ qemu-system-ppc64 -M ppce500 -dtb tabor2-linux.dtb -m 1G \
                      -kernel arch/powerpc/boot/uImage -initrd /path/to/rootfs.cpio \
                      -append "console=ttyS0,115200 console=tty0" \
                      -serial stdio -vnc :1

Linux switches the console to the DIU framebuffer and shows the boot
log and login prompt in the QEMU window (or over VNC at display
``:1``). Only the primary plane is emulated; the additional overlay
planes registered by the driver are not rendered.
