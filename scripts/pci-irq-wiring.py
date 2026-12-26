#!/usr/bin/env python3
#
# Determine how a PC board wires its PCI slots to the south bridge
#
# Boots a vendor BIOS in QEMU, reads the PCI interrupt routing table ($PIR)
# which it creates and prints it as an option for the pc machine.
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Print the PCI interrupt wiring of a board as an option for QEMU's pc machine.

Example:
  scripts/pci-irq-wiring.py -- build/qemu-system-i386 \\
      -M pc,x-south-bridge=vt82c686b,x-north-bridge=vt82c694t \\
      -cpu pentium3 -drive if=pflash,format=raw,file=bios.bin

The images are not modified since QEMU is started with -snapshot.
"""

import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

TABLE_BASE = 0xf0000
TABLE_AREA = 0x10000
HEADER_SIZE = 32
ENTRY_SIZE = 16

# (vendor, device) of the south bridge: link value of each line,
# bridge leading to the slots, slots on bus 0 which are wired by the board
VIA_LINES = {1: 'A', 2: 'B', 3: 'C', 5: 'D'}
NFORCE2_LINES = {1: 'A', 2: 'B', 3: 'C', 4: 'D', 5: 'E'}
SOUTH_BRIDGES = {
    (0x1106, 0x0686): (VIA_LINES, None, None),
    (0x1106, 0x8231): (VIA_LINES, None, None),
    (0x10de, 0x0060): (NFORCE2_LINES, 0x08, [0x1e]),
}


def note(msg):
    print(f'{os.path.basename(sys.argv[0])}: {msg}', file=sys.stderr)


class QMP:
    """Minimal synchronous QMP client."""
    def __init__(self, sock):
        self.sock = sock
        self.file = sock.makefile('r', encoding='utf-8')
        self.file.readline()    # greeting
        self.cmd('qmp_capabilities')

    def cmd(self, command, **arguments):
        request = json.dumps({'execute': command, 'arguments': arguments})
        try:
            self.sock.sendall(request.encode() + b'\n')
        except BrokenPipeError:
            sys.exit('QEMU terminated unexpectedly')
        while True:
            line = self.file.readline()
            if not line:
                sys.exit('QEMU terminated unexpectedly')
            reply = json.loads(line)
            if 'error' in reply:
                sys.exit(f"{command}: {reply['error']['desc']}")
            if 'return' in reply:
                return reply['return']


def find_table(mem):
    """Return the routing table and whether its checksum is correct."""
    found = None
    pos = mem.find(b'$PIR')
    while pos >= 0:
        size = int.from_bytes(mem[pos + 6:pos + 8], 'little')
        table = mem[pos:pos + size]
        if (size > HEADER_SIZE and size % ENTRY_SIZE == 0 and
                len(table) == size):
            if sum(table) % 256 == 0:
                return table, True
            found = found or table
        pos = mem.find(b'$PIR', pos + 1)
    return found, False


def wait_for_table(qmp, filename, timeout):
    """Poll guest memory until there is a table which stopped changing."""
    start = time.monotonic()
    table, valid, stable = None, False, 0
    while time.monotonic() - start < timeout and stable < 5:
        time.sleep(1)
        # The CPU may see shadow RAM where the bus sees the ROM (AMD MTRRs)
        qmp.cmd('memsave', val=TABLE_BASE, size=TABLE_AREA,
                filename=filename)
        with open(filename, 'rb') as file:
            new, valid = find_table(file.read())
        stable = stable + 1 if valid and new == table else 0
        table = new
        if time.monotonic() - start > 12:
            # Many BIOSes wait for F1 since the CMOS memory is blank
            qmp.cmd('send-key', keys=[{'type': 'qcode', 'data': 'f1'}])
    return table, valid


def pci_devices(buses):
    for bus in buses:
        for dev in bus['devices']:
            yield dev
            if 'pci_bridge' in dev:
                yield from pci_devices([
                    {'devices': dev['pci_bridge'].get('devices', [])}])


def decode(table, devices):
    """Return the wiring of the slots described by the table."""
    south_bridge = None
    bridges = {}
    for dev in devices:
        key = (dev['id']['vendor'], dev['id']['device'])
        if key in SOUTH_BRIDGES:
            south_bridge = dev
            lines, slot_bridge, root_slots = SOUTH_BRIDGES[key]
        if 'pci_bridge' in dev and dev['bus'] == 0:
            secondary = dev['pci_bridge']['bus']['secondary']
            bridges[secondary] = dev['slot']
    if not south_bridge:
        sys.exit('No supported south bridge found')

    wiring = []
    for pos in range(HEADER_SIZE, len(table), ENTRY_SIZE):
        bus, devfn = table[pos], table[pos + 1]
        slot = devfn >> 3
        links = [table[pos + 2 + 3 * pin] for pin in range(4)]
        name = f'{bus:02x}:{slot:02x}'
        if not any(links):
            continue
        if bus == 0:
            if slot == south_bridge['slot']:
                continue
            if root_slots is not None and slot not in root_slots:
                continue
            path = f'{slot:02x}'
        elif slot_bridge is not None and bridges.get(bus) == slot_bridge:
            path = f'{slot_bridge:02x}/{slot:02x}'
        else:
            note(f'ignoring {name}, it is not behind a known bridge')
            continue
        unknown = [link for link in links if link and link not in lines]
        if unknown:
            note(f'{name} has unknown link values '
                 + ', '.join(f'{link:#x}' for link in unknown))
        wiring.append(path + '='
                      + ''.join(lines.get(link, '-') for link in links))
    return wiring


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--timeout', type=int, default=60,
                        help='seconds to wait for the table (default: 60)')
    parser.add_argument('command', nargs='+',
                        help='QEMU command line including the binary, to be '
                             'preceded by --')
    args = parser.parse_args()
    if not shutil.which(args.command[0]):
        parser.error(f"'{args.command[0]}' is not an executable, the command "
                     'line has to start with the QEMU binary')

    ours, theirs = socket.socketpair()
    with tempfile.TemporaryDirectory() as tmp, theirs:
        with subprocess.Popen(
                args.command + ['-snapshot', '-display', 'none',
                                '-chardev',
                                f'socket,id=wiring,fd={theirs.fileno()}',
                                '-object',
                                'monitor-qmp,id=wiringmon,chardev=wiring'],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                pass_fds=[theirs.fileno()]) as proc:
            try:
                theirs.close()
                qmp = QMP(ours)
                table, valid = wait_for_table(
                    qmp, os.path.join(tmp, 'mem'), args.timeout)
                if not table:
                    sys.exit('No PCI interrupt routing table found')
                if not valid:
                    note('the checksum of the table is wrong, probably '
                         'since the BIOS did not finish it')
                wiring = decode(table, pci_devices(qmp.cmd('query-pci')))
            finally:
                proc.kill()

    if not wiring:
        sys.exit('The table has no usable entries')
    print('x-pci-irq-wiring=' + ':'.join(wiring))


if __name__ == '__main__':
    main()
