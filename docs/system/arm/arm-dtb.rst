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

Options
-------

The number of cores comes from the device tree, unless ``-smp`` gives it.
The RAM fills the memory windows of the device tree in turn; ``-m``
defaults to 2 GiB.
