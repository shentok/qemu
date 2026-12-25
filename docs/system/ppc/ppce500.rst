ppce500 generic platform (``ppce500``)
======================================

QEMU for PPC supports a special ``ppce500`` machine designed for emulation and
virtualization purposes.

Supported devices
-----------------

The ``ppce500`` machine supports the following devices:

* PowerPC e500 series core (e500v2/e500mc/e5500/e6500)
* Configuration, Control, and Status Register (CCSR)
* Multicore Programmable Interrupt Controller (MPIC) with MSI support
* 1 16550A UART device
* 1 Freescale MPC8xxx I2C controller
* 1 Pericom pt7c4338 RTC via I2C
* 1 Freescale MPC8xxx GPIO controller
* Power-off functionality via one GPIO pin
* 1 Freescale MPC8xxx PCI host controller
* VirtIO devices via PCI bus
* 1 Freescale Enhanced Secure Digital Host controller (eSDHC)
* 1 Freescale Enhanced Serial Peripheral Interface controller (eSPI)
* 1 Freescale Enhanced Triple Speed Ethernet controller (eTSEC)

Hardware configuration information
----------------------------------

The ``ppce500`` machine automatically generates a device tree blob ("dtb")
which it passes to the guest, if there is no ``-dtb`` option. This provides
information about the addresses, interrupt lines and other configuration of
the various devices in the system.

If users want to provide their own DTB, they can use the ``-dtb`` option.
The machine then creates its devices from the device tree instead of the
built-in ones, so the tree may describe a real board, such as those in
:doc:`amigang`.  QEMU patches the memory size from ``-m`` into the tree,
and for a kernel it boots directly also the initrd location and the
kernel command line.  Unless ``-smp`` is given, the machine creates as
many CPUs as the /cpus node lists.

Both ``qemu-system-ppc`` and ``qemu-system-ppc64`` provide emulation for the
following 32-bit PowerPC CPUs:

* e500v2
* e500mc

Additionally ``qemu-system-ppc64`` provides support for the following 64-bit
PowerPC CPUs:

* e5500
* e6500

The CPU type can be specified via the ``-cpu`` command line. If not specified,
it creates a machine with e500v2 core. The following example shows an e6500
based machine creation:

.. code-block:: bash

  $ qemu-system-ppc64 -nographic -M ppce500 -cpu e6500

Boot options
------------

The ``ppce500`` machine can start using the standard -kernel functionality
for loading a payload like an OS kernel (e.g.: Linux), or U-Boot firmware.

When -bios is omitted, the default pc-bios/u-boot.e500 firmware image is used
as the BIOS. QEMU follows below truth table to select which payload to execute:

===== ========== =======
-bios    -kernel payload
===== ========== =======
    N          N  u-boot
    N          Y  kernel
    Y don't care  u-boot
===== ========== =======

When both -bios and -kernel are present, QEMU loads U-Boot and U-Boot in turns
automatically loads the kernel image specified by the -kernel parameter via
U-Boot's built-in "bootm" command, hence a legacy uImage format is required in
such scenario.

Running Linux kernel
--------------------

Linux mainline v5.11 release is tested at the time of writing. To build a
Linux mainline kernel that can be booted by the ``ppce500`` machine in
64-bit mode, simply configure the kernel using the defconfig configuration:

.. code-block:: bash

  $ export ARCH=powerpc
  $ export CROSS_COMPILE=powerpc-linux-
  $ make corenet64_smp_defconfig
  $ make menuconfig

then manually select the following configuration:

  Platform support > Freescale Book-E Machine Type > QEMU generic e500 platform

To boot the newly built Linux kernel in QEMU with the ``ppce500`` machine:

.. code-block:: bash

  $ qemu-system-ppc64 -M ppce500 -cpu e5500 -smp 4 -m 2G \
      -display none -serial stdio \
      -kernel vmlinux \
      -initrd /path/to/rootfs.cpio \
      -append "root=/dev/ram"

To build a Linux mainline kernel that can be booted by the ``ppce500`` machine
in 32-bit mode, use the same 64-bit configuration steps except the defconfig
file should use corenet32_smp_defconfig.

To boot the 32-bit Linux kernel:

.. code-block:: bash

  $ qemu-system-ppc64 -M ppce500 -cpu e500mc -smp 4 -m 2G \
      -display none -serial stdio \
      -kernel vmlinux \
      -initrd /path/to/rootfs.cpio \
      -append "root=/dev/ram"

Running U-Boot
--------------

U-Boot mainline v2021.07 release is tested at the time of writing. To build a
U-Boot mainline bootloader that can be booted by the ``ppce500`` machine, use
the qemu-ppce500_defconfig with similar commands as described above for Linux:

.. code-block:: bash

  $ export CROSS_COMPILE=powerpc-linux-
  $ make qemu-ppce500_defconfig

You will get u-boot file in the build tree.

When U-Boot boots, you will notice the following if using with ``-cpu e6500``:

.. code-block:: none

  CPU:   Unknown, Version: 0.0, (0x00000000)
  Core:  e6500, Version: 2.0, (0x80400020)

This is because we only specified a core name to QEMU and it does not have a
meaningful SVR value which represents an actual SoC that integrates such core.
You can specify a real world SoC device that QEMU has built-in support but all
these SoCs are e500v2 based MPC85xx series, hence you cannot test anything
built for P4080 (e500mc), P5020 (e5500) and T2080 (e6500).

Running U-Boot of NXP's reference boards
----------------------------------------

Given the device tree of a real board, the machine emulates that board,
so mainline U-Boot for NXP's reference design boards (RDB) runs on it
unmodified.  The following boards are known to work, with the device
trees from Linux (``arch/powerpc/boot/dts/fsl``):

============== ===================== ========== ========== ============ ======
Board          Device tree           NOR flash  SPI flash  SD sector    ``-m``
============== ===================== ========== ========== ============ ======
P1020RDB-PC    ``p1020rdb-pc_32b``   16 MiB     16 MiB     0            1G
P1020RDB-PC    ``p1020rdb-pc_36b``   16 MiB     16 MiB     0            1G
(36-bit)
P1020RDB-PD    ``p1020rdb-pd``       64 MiB     16 MiB     0            2G
T1042D4RDB     ``t1042d4rdb``        128 MiB    64 MiB     8            4G
T2080RDB       ``t2080rdb``          128 MiB    64 MiB     8            4G
============== ===================== ========== ========== ============ ======

The ``qemu-e500`` branch of https://github.com/shentok/u-boot builds
U-Boot for these boards on GitHub, one image for each boot source, and
publishes the images together with the device trees as releases, e.g.
``qemu-e500-v1``.  The images for NOR flash (``<board>-u-boot.bin``), SD
cards (``<board>_SDCARD-u-boot-with-spl.bin``, and
``<board>_SDCARD-u-boot-with-spl-pbl.bin`` for the T1042D4RDB and
T2080RDB) and SPI flash (``<board>_SPIFLASH-u-boot-with-spl.bin``, and
``<board>_SPIFLASH-u-boot-with-spl-pbl.bin`` for the T1042D4RDB and
T2080RDB) boot on the machine;
the images for NAND flash do not, since the machine does not boot from
it.  To build an image yourself, configure U-Boot with the board's
defconfig, e.g. ``P1020RDB-PC_SDCARD_defconfig``, and set
``SYS_MALLOC_F_LEN`` to ``0x800``, which the I2C bus needs on which
U-Boot looks for the memory's SPD.  For the SD card and SPI flash images
of the P1020, also enable ``FSL_PREPBL_ESDHC_BOOT_SECTOR``, which
prepends the boot block that the SoC's boot ROM reads.

U-Boot sizes the memory from an SPD that QEMU synthesizes from ``-m``,
except on the P1020RDB-PD, whose 2 GiB are soldered down.  Give the
machine at least the amount listed above.  The T1042D4RDB needs ``-cpu
e5500`` and the T2080RDB ``-cpu e6500``; the machine takes the number of
cores from the device tree, and runs both threads of each e6500 core.

To boot from NOR flash, place the image at the end of an erased image of
the board's flash, and attach it to the flash that the machine creates
from the ``nor@0,0`` node of the device tree:

.. code-block:: bash

  $ size=$((16 * 1024 * 1024))
  $ tr '\000' '\377' < /dev/zero | head -c $size > nor.img
  $ dd if=P1020RDB-PC-u-boot.bin of=nor.img bs=1 conv=notrunc \
       seek=$((size - $(stat -c %s P1020RDB-PC-u-boot.bin)))
  $ qemu-system-ppc64 -M ppce500 -m 1G -dtb p1020rdb-pc_32b.dtb \
      -blockdev driver=file,filename=nor.img,node-name=nor \
      -object id=nor.0.0,drive=nor \
      -nographic

The machine boots from what the core fetches at its reset vector, which
is the top of the flash once the flash has a backend.  ``-object``
without a type sets properties of a device that the machine created from
the device tree, here the backend of the flash.

To boot from an SD card, write the image to the given sector of a card
image whose size is a power of two.  The P1020 boots it from the boot
block at the start of the card, the T1042 and T2080 through the pre-boot
loader (PBL) of the SoC, which starts at sector 8:

.. code-block:: bash

  $ truncate -s 64M sd.img
  $ dd if=T1042D4RDB_SDCARD-u-boot-with-spl-pbl.bin of=sd.img bs=512 \
       seek=8 conv=notrunc
  $ qemu-system-ppc64 -M ppce500 -cpu e5500 -m 4G -dtb t1042d4rdb.dtb \
      -drive if=none,id=sd,format=raw,file=sd.img \
      -device sd-card,drive=sd \
      -nographic

To boot from SPI flash, place the image at the start of an erased image
of the board's SPI flash, and attach it to the flash that the machine
creates from the ``flash@0`` node of the eSPI controller.  The P1020
boots it from the boot block, the T1042 and T2080 through their PBL, all
at the start of the flash.  The real boards select the boot source with
switches; the machine boots from the SD card if it holds a boot image,
otherwise from the SPI flash:

.. code-block:: bash

  $ size=$((16 * 1024 * 1024))
  $ tr '\000' '\377' < /dev/zero | head -c $size > spi.img
  $ dd if=P1020RDB-PC_SPIFLASH-u-boot-with-spl.bin of=spi.img \
       conv=notrunc
  $ qemu-system-ppc64 -M ppce500 -m 1G -dtb p1020rdb-pc_32b.dtb \
      -blockdev driver=file,filename=spi.img,node-name=spi \
      -object id=flash.0,drive=spi \
      -nographic

U-Boot then stops at the ``=>`` prompt after its autoboot fails, as
there is no operating system to boot.  It reports the P1020 as an
unknown CPU, since the machine does not report the SoC's version
register value.  Messages about the I2C bus of the SPD and failed SPD
reads are expected, as are the QMan and BMan errors on the T1042 and
T2080, whose data path is not emulated.

U-Boot boots Linux with the board's device tree, e.g. a kernel and the
device tree that ``mmc read``, ``sf read`` or ``cp.b`` from the NOR flash
put into memory, with the root file system on the SD card:

.. code-block:: none

  => setenv bootargs console=ttyS0,115200 root=/dev/mmcblk0p1 rootwait
  => mmc read 0x0f000000 0x2000 0x40
  => mmc read 0x10000000 0x4000 0x4500
  => bootm 0x10000000 - 0x0f000000

``tests/functional/ppc64/test_e500.py`` boots all of these images, and
Linux through U-Boot of the T1042D4RDB and T2080RDB from each boot
source.

Networking
----------

By default a VirtIO standard PCI networking device is connected as an ethernet
interface at PCI address 0.1.0, but we can switch that to an e1000 NIC by:

.. code-block:: bash

  $ qemu-system-ppc64 -M ppce500 -smp 4 -m 2G \
                      -display none -serial stdio \
                      -bios u-boot \
                      -nic tap,ifname=tap0,script=,downscript=,model=e1000

The QEMU ``ppce500`` machine can also dynamically instantiate an eTSEC device
if “-device eTSEC” is given to QEMU:

.. code-block:: bash

  -netdev tap,ifname=tap0,script=,downscript=,id=net0 -device eTSEC,netdev=net0

Root file system on flash drive
-------------------------------

Rather than using a root file system on ram disk, it is possible to have it on
CFI flash. Given an ext2 image whose size must be a power of two, it can be used
as follows:

.. code-block:: bash

  $ qemu-system-ppc64 -M ppce500 -cpu e500mc -smp 4 -m 2G \
      -display none -serial stdio \
      -kernel vmlinux \
      -drive if=pflash,file=/path/to/rootfs.ext2,format=raw \
      -append "rootwait root=/dev/mtdblock0"

Alternatively, the root file system can also reside on an emulated SD card
whose size must again be a power of two:

.. code-block:: bash

  $ qemu-system-ppc64 -M ppce500 -cpu e500mc -smp 4 -m 2G \
      -display none -serial stdio \
      -kernel vmlinux \
      -device sd-card,drive=mydrive \
      -drive id=mydrive,if=none,file=/path/to/rootfs.ext2,format=raw \
      -append "rootwait root=/dev/mmcblk0"
