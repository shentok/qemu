/*
 * AMD extended fixed-range MTRRs
 *
 * On K7 and later, each fixed-range MTRR entry has RdDram and WrDram bits
 * which decide whether reads and writes of the range are served by DRAM or
 * passed on as memory mapped I/O. Firmware uses them to shadow itself. As
 * they are per CPU, they are applied to the address spaces of the CPU.
 *
 * A chipset opts in by linking its DRAM and MMIO memory regions to the
 * machine as "x86-dram" and "x86-mmio".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/main-loop.h"
#include "cpu.h"
#include "hw/pci-host/pam.h"
#include "system/memory.h"
#include "tcg/tcg-cpu.h"

#define AMD_MTRR_BASE           0xa0000
#define AMD_MTRR_SIZE           (384 * KiB)

/* the 128 KiB covered by MTRRfix16K_A0000, then 4 KiB pages from 0xc0000 */
#define AMD_MTRR_16K_CHUNKS     8
#define AMD_MTRR_4K_CHUNKS      64
#define AMD_MTRR_CHUNKS         (AMD_MTRR_16K_CHUNKS + AMD_MTRR_4K_CHUNKS)

#define AMD_MTRR_WRDRAM         0x08
#define AMD_MTRR_RDDRAM         0x10

/* one view per CPU address space */
typedef struct AMDMTRRView {
    MemoryRegion container;
    PAMMemoryRegion chunk[AMD_MTRR_CHUNKS];
} AMDMTRRView;

struct AMDMTRR {
    AddressSpace dram_as;
    AddressSpace mmio_as;
    AMDMTRRView view[2];
};

static void amd_mtrr_chunk_range(int chunk, uint32_t *start, uint32_t *size)
{
    if (chunk < AMD_MTRR_16K_CHUNKS) {
        *size = 16 * KiB;
        *start = AMD_MTRR_BASE + chunk * *size;
    } else {
        *size = 4 * KiB;
        *start = 0xc0000 + (chunk - AMD_MTRR_16K_CHUNKS) * *size;
    }
}

static uint8_t amd_mtrr_type(CPUX86State *env, int chunk)
{
    int reg, byte;

    if (chunk < AMD_MTRR_16K_CHUNKS) {
        reg = 2;
        byte = chunk;
    } else {
        reg = 3 + (chunk - AMD_MTRR_16K_CHUNKS) / 8;
        byte = (chunk - AMD_MTRR_16K_CHUNKS) % 8;
    }

    return env->mtrr_fixed[reg] >> (8 * byte);
}

void x86_amd_mtrr_update(CPUX86State *env)
{
    struct AMDMTRR *m = env_archcpu(env)->amd_mtrr;
    bool dram_bits = env->amd_syscfg & AMD_SYSCFG_MTRR_FIX_DRAM_EN;
    int i, v;

    if (!m) {
        return;
    }

    BQL_LOCK_GUARD();
    memory_region_transaction_begin();
    for (i = 0; i < AMD_MTRR_CHUNKS; i++) {
        uint8_t type = amd_mtrr_type(env, i);
        uint8_t mode = 0;

        if (dram_bits) {
            mode = (type & AMD_MTRR_RDDRAM ? 1 : 0) |
                   (type & AMD_MTRR_WRDRAM ? 2 : 0);
        }

        for (v = 0; v < ARRAY_SIZE(m->view); v++) {
            PAMMemoryRegion *pam = &m->view[v].chunk[i];

            pam_update(pam, mode);
            /* leave it to the chipset where neither bit is set */
            memory_region_set_enabled(&pam->alias[mode], mode != 0);
        }
    }
    memory_region_transaction_commit();
}

void x86_amd_mtrr_init(X86CPU *cpu)
{
    MemoryRegion *dram, *mmio;
    MemoryRegion *roots[2];
    struct AMDMTRR *m;
    int i, v;

    dram = (MemoryRegion *)object_resolve_path("/machine/x86-dram", NULL);
    mmio = (MemoryRegion *)object_resolve_path("/machine/x86-mmio", NULL);
    if (!cpu->cpu_as_normal || !dram || !mmio) {
        return;
    }

    m = g_new0(struct AMDMTRR, 1);
    address_space_init(&m->dram_as, dram, "amd-mtrr-dram");
    address_space_init(&m->mmio_as, mmio, "amd-mtrr-mmio");

    roots[0] = cpu->cpu_as_normal;
    roots[1] = cpu->cpu_as_root;

    memory_region_transaction_begin();
    for (v = 0; v < ARRAY_SIZE(m->view); v++) {
        AMDMTRRView *view = &m->view[v];

        memory_region_init(&view->container, OBJECT(cpu), "amd-mtrr",
                           AMD_MTRR_BASE + AMD_MTRR_SIZE);
        /* above system memory, below SMRAM */
        memory_region_add_subregion_overlap(roots[v], 0, &view->container, 1);

        for (i = 0; i < AMD_MTRR_CHUNKS; i++) {
            uint32_t start, size;

            amd_mtrr_chunk_range(i, &start, &size);
            init_pam(&view->chunk[i], OBJECT(cpu), &m->dram_as,
                     &view->container, &m->mmio_as, start, size);
        }
    }
    memory_region_transaction_commit();

    cpu->amd_mtrr = m;
    x86_amd_mtrr_update(&cpu->env);
}
