The QEMU PC System emulator simulates the following peripherals:

-  i440FX host PCI bridge and PIIX3 PCI to ISA bridge

-  Cirrus CLGD 5446 PCI VGA card or dummy VGA card with Bochs VESA
   extensions (hardware level, including all non standard modes).

-  PS/2 mouse and keyboard

-  2 PCI IDE interfaces with hard disk and CD-ROM support

-  Floppy disk

-  PCI and ISA network adapters

-  Serial ports

-  IPMI BMC, either and internal or external one

-  Creative SoundBlaster 16 sound card

-  ENSONIQ AudioPCI ES1370 sound card

-  Intel 82801AA AC97 Audio compatible sound card

-  Intel HD Audio Controller and HDA codec

-  Adlib (OPL2) - Yamaha YM3812 compatible chip

-  Gravis Ultrasound GF1 sound card

-  CS4231A compatible sound card

-  PC speaker

-  PCI UHCI, OHCI, EHCI or XHCI USB controller and a virtual USB-1.1
   hub.

SMP is supported with a large number of virtual CPUs (upper limit is
configuration dependent).

QEMU uses the PC BIOS from the Seabios project and the Plex86/Bochs LGPL
VGA BIOS.

QEMU uses YM3812 emulation by Tatsuyuki Satoh.

QEMU uses GUS emulation (GUSEMU32 http://www.deinmeister.de/gusemu/) by
Tibor \"TS\" Schütz.

Note that, by default, GUS shares IRQ(7) with parallel ports and so QEMU
must be told to not have parallel ports to have working GUS.

.. parsed-literal::

   |qemu_system_x86| dos.img -device gus -parallel none

Alternatively:

.. parsed-literal::

   |qemu_system_x86| dos.img -device gus,irq=5

Or some other unclaimed IRQ.

CS4231A is the chip used in Windows Sound System and GUSMAX products

The PC speaker audio device can be configured using the pcspk-audiodev
machine property, i.e.

.. parsed-literal::

   |qemu_system_x86| some.img \
   -audiodev <backend>,id=<name> \
   -machine pcspk-audiodev=<name>

Machine-specific options
~~~~~~~~~~~~~~~~~~~~~~~~

It supports the following machine-specific options:

- ``x-south-bridge=PIIX3|piix4-isa|vt82c686b|vt8231|mcp2`` (Experimental
  option to select a particular south bridge. Default: ``PIIX3``)
- ``x-north-bridge=i440fx|vt82c694t|nforce2`` (Experimental option to select a
  particular north bridge. Default: ``i440fx``)
- ``x-super-io=none|w83627hf|it8708f`` (Experimental option to add a particular
  Super I/O chip. Default: ``none``)
- ``x-pci-irq-wiring=[<bridge>/]<slot>=<lines>[:...]`` (Experimental option to
  describe how a board wires its PCI slots to the interrupt lines of the south
  bridge, see below)

PCI interrupt wiring
~~~~~~~~~~~~~~~~~~~~

A vendor BIOS expects the PCI slots to be wired like on its board, and
interrupts get lost if they are not. ``scripts/pci-irq-wiring.py`` boots a BIOS,
reads the wiring from the interrupt routing table which the BIOS creates, and
prints the option to be appended to ``-M pc,...``. It takes the QEMU command
line to be used for the board:

.. parsed-literal::

   scripts/pci-irq-wiring.py -- |qemu_system_x86| \
   -M pc,x-south-bridge=vt82c686b,x-north-bridge=vt82c694t,x-south-bridge-slot=7 \
   -cpu pentium3 -drive if=pflash,format=raw,file=<bios>.bin

Slot numbers are hexadecimal. The letters are the lines which the pins INTA# to
INTD# are connected to. For example, ``0b=BCDA`` connects INTA# of slot 0x0b to
line B. ``-`` selects the default of the machine. Slots behind a bridge are
prefixed with the slot of the bridge, such as ``08/06=CDAB``.

Devices can only be added to slots which are listed, and go to the first free
one if no address is given.

VIA Apollo Pro 133T Chipset
~~~~~~~~~~~~~~~~~~~~~~~~~~~

The VIA Apollo Pro 133T chipset is a combination of a VIA VT82C694T north bridge
and a VIA VT82C686B south bridge. It can be emulated as follows:

.. parsed-literal::

   |qemu_system_x86| \
   -M pc,x-south-bridge=vt82c686b,x-north-bridge=vt82c694t

A graphics card can be attached to the AGP bus by adding ``bus=agp`` to its
``-device`` option.

BIOS Support
''''''''''''

Bootable BIOSes can be found under:

- https://theretroweb.com/motherboards/s/chaintech-ct-6via6t
- https://theretroweb.com/motherboards/s/chaintech-ct-6via5t
- https://theretroweb.com/motherboards/s/dfi-ca64-tc
- https://theretroweb.com/motherboards/s/lucky-star-6va694t
- https://theretroweb.com/motherboards/s/qdi-p6v694t-a10t-advance-10t
- https://theretroweb.com/motherboards/s/pcpartner-ap133ms3-b921c-35-c921
- https://theretroweb.com/motherboards/s/asus-tuv4x [1]_

Visit one of the above links, go to the "Downloads" tab and download a bios
image. To extract it, run ``binwalk -eM`` on the file with ``unrar`` installed
under Linux. Look for a .bin file and pass it as the ``-bios`` option to QEMU:

.. parsed-literal::

   qemu-system-i386 \
   -M pc,x-south-bridge=vt82c686b,x-north-bridge=vt82c694t,x-south-bridge-slot=7,usb=on \
   -cpu pentium3 \
   -drive if=pflash,format=raw,snapshot=on,file=<bios>.bin

.. note::

   The ASUS CUV4X-LS BIOS reports ``CMOS checksum error - Defaults loaded``
   and waits for F1 on the first start with a blank CMOS. Pressing F1 loads
   and stores the default settings, after which resets within the same QEMU
   session boot without the prompt. QEMU does not persist the RTC NVRAM
   across process restarts, so a newly started QEMU process starts from a
   blank CMOS again.

.. [1] Requires ``-device w83781d -device ics94xxx,address=105`` to be added
       to the command line. Also requires the ``x-south-bridge-slot`` option to
       be set to ``4`` rather than ``7``. The BIOS reports ``Can't Write ESCD``
       unless the flash chip is described by
       ``-global driver=cfi.pflash01,property=id0,value=0xda``,
       ``-global driver=cfi.pflash01,property=id1,value=0x45`` and
       ``-global driver=cfi.pflash01,property=page-length,value=128``.

NVIDIA nForce2 Chipset
~~~~~~~~~~~~~~~~~~~~~~

The NVIDIA nForce2 chipset is a combination of an nForce2 north bridge and an
MCP2 south bridge. It requires an AMD CPU and can be emulated as follows:

.. parsed-literal::

   |qemu_system_x86| \
   -M pc,x-south-bridge=mcp2,x-south-bridge-slot=1,x-north-bridge=nforce2 \
   -cpu athlon

With KVM, only one CPU is supported and the vendor has to be given on hosts with
an Intel CPU: ``-accel kvm -cpu athlon,vendor=AuthenticAMD``. The BIOS is slower
than with TCG in this case since it mostly accesses devices.

Graphics cards should be attached to the AGP bus, for example with
``-vga none -device VGA,bus=agp``. The VESA modes of most cards don't work on the
PCI bus, which makes graphical boot menus slow.

BIOS Support
''''''''''''

The boards differ in their Super I/O chip, flash chip and PCI interrupt wiring.
Each of the following command lines was tested with the given BIOS version. Visit
the link, go to the "Downloads" tab, download the BIOS image and extract it if
it is an archive.

The ``cfi.pflash01`` properties describe the flash chip. ``jedec-only=on`` is
needed since the BIOSes write to the flash area while copying themselves to RAM.
Otherwise these writes can be taken for flash commands and damage the image.
Remove ``snapshot=on`` to keep changes to the flash, such as saved settings, and
use a copy of the image in this case.

All these BIOSes wait for F1 on the first start since the CMOS is blank.

**ABIT NF7**

https://theretroweb.com/motherboards/s/abit-ab-nf7-v1.x (BIOS version 28)

.. parsed-literal::

   |qemu_system_x86| \
   -M pc,x-south-bridge=mcp2,x-south-bridge-slot=1,x-north-bridge=nforce2,x-super-io=w83627hf,x-pci-irq-wiring=08/06=CDAB:08/07=DABC:08/08=ABCD:08/09=BCDA:08/0a=CDAB:08/0b=CCCC:1e=EEEE \
   -cpu athlon -m 512M \
   -drive if=pflash,format=raw,snapshot=on,file=nf7_28.bin \
   -global driver=cfi.pflash01,property=id0,value=0xda \
   -global driver=cfi.pflash01,property=id1,value=0x3d \
   -global driver=cfi.pflash01,property=jedec-only,value=on \
   -device atxp1,address=0x4e

The BIOS reports ``CPU is unworkable or has been changed`` and waits for F1 on
every start.

**ASUS A7N8X**

https://theretroweb.com/motherboards/s/asus-a7n8x-1.x (BIOS version 1009)

.. parsed-literal::

   |qemu_system_x86| \
   -M pc,x-south-bridge=mcp2,x-south-bridge-slot=1,x-north-bridge=nforce2,x-super-io=it8708f,x-pci-irq-wiring=08/06=ABCD:08/07=DABC:08/08=CDAB:08/09=BCDA:08/0a=ABCD:08/0b=CCCC:1e=DABC \
   -cpu athlon -m 512M \
   -drive if=pflash,format=raw,snapshot=on,file=AN8B1009.BIN \
   -global driver=cfi.pflash01,property=id0,value=0xda \
   -global driver=cfi.pflash01,property=id1,value=0x45 \
   -global driver=cfi.pflash01,property=page-length,value=128 \
   -global driver=cfi.pflash01,property=jedec-only,value=on \
   -device w83781d,bus=i2c-aux,address=0x2d

Without the ``w83781d`` hardware monitor, the BIOS setup hangs and the BIOS
claims after a reboot that the system was not correctly shut down.

**Biostar M7NCD Ultra**

https://theretroweb.com/motherboards/s/biostar-m7ncd-ultra (BIOS version NCD1221)

.. parsed-literal::

   |qemu_system_x86| \
   -M pc,x-south-bridge=mcp2,x-south-bridge-slot=1,x-north-bridge=nforce2,x-super-io=w83627hf,x-pci-irq-wiring=08/06=ABCD:08/07=BCDA:08/08=CDAB:08/09=DABC:08/0a=ABCD:08/0b=BCDA:08/0c=CDAB:1e=DBBB \
   -cpu athlon -m 512M \
   -drive if=pflash,format=raw,snapshot=on,file=Ncd1221.bfu \
   -global driver=cfi.pflash01,property=id0,value=0xda \
   -global driver=cfi.pflash01,property=id1,value=0x45 \
   -global driver=cfi.pflash01,property=page-length,value=128 \
   -global driver=cfi.pflash01,property=jedec-only,value=on

The BIOS restarts forever if the flash chip has no ID or if an ``atxp1`` device
is present.

**EPoX EP-8RDA**

https://theretroweb.com/motherboards/s/epox-pronix-ep-8rda (BIOS version 4729)

.. parsed-literal::

   |qemu_system_x86| \
   -M pc,x-south-bridge=mcp2,x-south-bridge-slot=1,x-north-bridge=nforce2,x-super-io=w83627hf,x-pci-irq-wiring=08/06=CDAB:08/07=DABC:08/08=ABCD:08/09=BCDA:08/0a=CDAB:08/0b=DABC:1e=DBBB \
   -cpu athlon -m 512M \
   -drive if=pflash,format=raw,snapshot=on,file=8rd14729.bin \
   -global driver=cfi.pflash01,property=id0,value=0xda \
   -global driver=cfi.pflash01,property=id1,value=0x45 \
   -global driver=cfi.pflash01,property=page-length,value=128 \
   -global driver=cfi.pflash01,property=jedec-only,value=on \
   -drive if=ide,format=raw,file=<disk>.img

The BIOS does not get past the F1 prompt if there is no IDE disk. It restarts
forever if the flash chip has no ID. Rebooting does not work: the BIOS restarts
forever, so QEMU has to be started again.

**MSI K7N2**

https://theretroweb.com/motherboards/s/msi-k7n2 (BIOS version 4.1)

.. parsed-literal::

   |qemu_system_x86| \
   -M pc,x-south-bridge=mcp2,x-south-bridge-slot=1,x-north-bridge=nforce2,x-super-io=w83627hf,x-pci-irq-wiring=08/06=DABC:08/07=ABCD:08/08=BCDA:08/09=DABC:08/0a=ABCD:1e=EEEE \
   -cpu athlon -m 512M \
   -drive if=pflash,format=raw,snapshot=on,file=W6570NMS.410 \
   -global driver=cfi.pflash01,property=id0,value=0xda \
   -global driver=cfi.pflash01,property=id1,value=0x45 \
   -global driver=cfi.pflash01,property=page-length,value=128 \
   -global driver=cfi.pflash01,property=jedec-only,value=on \
   -global w83627hf.config-port=0x4e

The Super I/O chip of this board is configured through port 0x4e.
