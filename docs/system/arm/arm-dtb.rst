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
* eSDHC SD controller (``fsl,esdhc``)
* GPIO controllers (``fsl,qoriq-gpio``)
* I2C controllers (``fsl,vf610-i2c``), with the EEPROMs and the RTC on
  them that QEMU models
* DSPI SPI controller (``fsl,ls1021a-v1.0-dspi``) and the SPI flashes on
  it that QEMU models, e.g. ``n25q128a13``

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
