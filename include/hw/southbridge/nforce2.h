/*
 * NVIDIA nForce2 MCP2 southbridge
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_SOUTHBRIDGE_NFORCE2_H
#define HW_SOUTHBRIDGE_NFORCE2_H

#define TYPE_NFORCE2_LPC "nforce2-lpc"
#define TYPE_NFORCE2_OHCI "nforce2-ohci"

/* The "apic-irqs" GPIOs of the LPC bridge drive these I/O APIC inputs */
#define NFORCE2_APIC_IRQ_BASE 16
#define NFORCE2_NUM_APIC_IRQS 8

#endif
