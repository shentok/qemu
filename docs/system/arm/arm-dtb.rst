Arm device tree machine (``arm-dtb``)
=====================================

The ``arm-dtb`` machine emulates the board that a device tree describes,
as far as QEMU models its devices.  It creates the cores, the RAM and the
devices from the device tree given with ``-dtb``, for which a tree written
for the real board serves, e.g. one from Linux.  Devices that QEMU does not
model are left out; ``-d unimp`` lists them.

The machine then boots the kernel given with ``-kernel`` with the same
device tree, which QEMU fixes up as the firmware of the board would: it
describes the RAM and the command line, and lets the kernel start the
secondary cores through the PSCI that QEMU provides.  The kernel starts at
EL2.

Alternatively, the machine boots the firmware of the board: TF-A BL31,
given with ``-bios``, which runs the image given with ``-kernel`` as BL33,
e.g. U-Boot.  QEMU then stands in for BL2: it loads both images and passes
BL31 the parameters BL2 would, and BL31 starts at EL3 on the boot core.

Without ``-kernel`` and ``-bios``, the SoC boots itself from its flash as
the real one does.  QEMU then plays the pre-boot loader of the SoC.

Supported devices
-----------------

* Cortex-A cores, as ``/cpus`` describes them
* RAM, in the windows the memory nodes describe
* GIC-400 interrupt controller (``arm,gic-400``) and the generic timers
* 16550 compatible UARTs
* ``simple-bus`` nodes, whose unmodelled registers read as zero

For the NXP Layerscape SoCs:

* Device configuration (``fsl,ls1043a-dcfg``)
* Supplemental configuration (``fsl,ls1043a-scfg``)
* Clocking (``fsl,ls1043a-clockgen``)
* On-chip RAM, which device trees leave out
* eSDHC SD controller (``fsl,esdhc``)
* GPIO controllers (``fsl,qoriq-gpio``)
* I2C controllers (``fsl,vf610-i2c``), with the EEPROMs and the RTC on
  them that QEMU models
* DSPI SPI controller (``fsl,ls1021a-v1.0-dspi``) and the SPI flashes on
  it that QEMU models, e.g. ``n25q128a13``
* Integrated flash controller (``fsl,ifc``) with the NOR flash
  (``cfi-flash``) on chip select 0
* DDR controller (``fsl,qoriq-memory-controller``)

Options
-------

The number of cores comes from the device tree, unless ``-smp`` gives it.
The RAM fills the memory windows of the device tree in turn; ``-m``
defaults to 2 GiB.

Booting Linux on the LS1043ARDB
-------------------------------

Linux builds the device tree of the board with its kernel:

.. code-block:: bash

  $ make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig
  $ make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- Image \
         freescale/fsl-ls1043a-rdb.dtb

.. code-block:: bash

  $ qemu-system-aarch64 -M arm-dtb -nographic \
      -dtb fsl-ls1043a-rdb.dtb -kernel Image -initrd rootfs.cpio.gz \
      -append "console=ttyS0,115200"

A flash image goes into the SPI flash, which the ``flash@0`` node of the
DSPI describes, with ``-blockdev driver=file,filename=spi.img,node-name=spi
-object id=flash.0,drive=spi``.

An SD card goes into the eSDHC with
``-drive id=sd,if=none,file=sd.img,format=raw -device sd-card,drive=sd``.

Booting TF-A and U-Boot on the LS1043ARDB
-----------------------------------------

TF-A builds BL31 for the board, which QEMU loads as an ELF image:

.. code-block:: bash

  $ make CROSS_COMPILE=aarch64-linux-gnu- PLAT=ls1043ardb BOOT_MODE=nor bl31

U-Boot runs on it as BL33.  ``u-boot.bin`` carries U-Boot's device tree,
which the ELF image lacks:

.. code-block:: bash

  $ make CROSS_COMPILE=aarch64-linux-gnu- ls1043ardb_tfa_defconfig
  $ make CROSS_COMPILE=aarch64-linux-gnu-

.. code-block:: bash

  $ qemu-system-aarch64 -M arm-dtb -nographic -dtb fsl-ls1043a-rdb.dtb \
      -bios bl31.elf -kernel u-boot.bin

U-Boot finds the SPI flash with ``sf probe 1:0``.  The kernel, its
initramfs and its device tree can be loaded with
``-device loader,file=Image,addr=0x84000000,force-raw=on`` and so on, and
booted from U-Boot, which passes the device tree on as it is:

.. code-block:: none

  => setenv bootargs console=ttyS0,115200
  => booti 0x84000000 0x90000000:${initrd_size} 0x8f000000

Booting the LS1043ARDB from its NOR flash
-----------------------------------------

The board boots from its NOR flash: the pre-boot loader (PBL) of the SoC
reads the reset configuration word (RCW) and pre-boot initialization
commands from its start.  TF-A builds a PBL image whose commands copy BL2
to the on-chip RAM and point the boot core there, and a FIP image with
BL31 and U-Boot, which BL2 loads from the flash after it initialized the
memory.  TF-A takes the RCW as a PBL image, which the RCW and the
pre-boot initialization commands of U-Boot's
``board/nxp/ls1043ardb/ls1043ardb_rcw_sd.cfg`` and
``ls1043ardb_pbi.cfg`` make up when converted to binary and ended with
the stop command ``08610040`` and a CRC word:

.. code-block:: bash

  $ make CROSS_COMPILE=aarch64-linux-gnu- PLAT=ls1043ardb BOOT_MODE=nor \
         RCW=rcw.bin BL33=u-boot.bin pbl fip

The PBL image goes to the start of the 128 MiB flash, the FIP image
1 MiB into it:

.. code-block:: bash

  $ dd if=/dev/zero bs=1M count=128 | tr '\000' '\377' > nor.img
  $ dd if=bl2_nor.pbl of=nor.img conv=notrunc
  $ dd if=fip.bin of=nor.img bs=1M seek=1 conv=notrunc

.. code-block:: bash

  $ qemu-system-aarch64 -M arm-dtb -nographic -dtb fsl-ls1043a-rdb.dtb \
      -blockdev driver=file,filename=nor.img,node-name=nor \
      -object id=flash.0.0,drive=nor

The NOR flash is the device that the machine creates from the
``flash@0,0`` node of the device tree, which QEMU names ``flash.0.0``.
QEMU plays the PBL at reset: it latches the RCW, executes the commands,
and starts the boot core where they point it to.  BL2 initializes the
DDR controller for the memory soldered onto the board, and U-Boot keeps
its environment in the flash.

OpenWrt publishes such an image of the NOR flash with its kernel and root
file system, ``openwrt-<version>-layerscape-armv8_64b-fsl_ls1043a-rdb-
squashfs-firmware.bin``, which carries its device tree 15 MiB into the
image.  The flash is the ``nor@0,0`` node of that device tree:

.. code-block:: bash

  $ dd if=/dev/zero bs=1M count=128 | tr '\000' '\377' > nor.img
  $ dd if=openwrt-24.10.4-layerscape-armv8_64b-fsl_ls1043a-rdb-squashfs-firmware.bin \
       of=nor.img conv=notrunc
  $ dd if=nor.img of=openwrt.dtb bs=1M skip=15 count=1
  $ qemu-system-aarch64 -M arm-dtb -nographic -dtb openwrt.dtb \
      -blockdev driver=file,filename=nor.img,node-name=nor \
      -object id=nor.0.0,drive=nor

``tests/functional/aarch64/test_arm_dtb.py`` boots it.
