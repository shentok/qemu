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

- ``x-south-bridge=PIIX3|piix4-isa|vt82c686b|vt8231`` (Experimental
  option to select a particular south bridge. Default: ``PIIX3``)
- ``x-north-bridge=i440fx|vt82c694t`` (Experimental option to select a
  particular north bridge. Default: ``i440fx``)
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
       be set to ``4`` rather than ``7``.
