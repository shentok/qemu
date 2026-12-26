/*
 * AMD extended fixed-range MTRRs and cache-as-RAM
 *
 * On K7 and later, each fixed-range MTRR entry has RdDram and WrDram bits
 * which decide whether reads and writes of the range are served by DRAM or
 * passed on as memory mapped I/O. Firmware uses them to shadow itself. As
 * they are per CPU, they are applied to the address spaces of the CPU.
 *
 * A chipset opts in to these bits by linking its DRAM and MMIO memory regions
 * to the machine as "x86-dram" and "x86-mmio".
 *
 * Before DRAM works, firmware uses cache lines as RAM by typing a range
 * write-back without either bit. There is no cache model, so give the CPU
 * private RAM at such a range instead. This is only done while the bits are
 * enabled in SYSCFG, as some firmware types all fixed ranges write-back.
 *
 * SMM_MASK.AValid overrides all this for 0xa0000-0xbffff: The range is DRAM in
 * SMM and memory mapped I/O otherwise.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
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
#define AMD_MTRR_TYPE_MASK      0x07

/* MTRRdefType: MTRRs and fixed-range MTRRs enabled */
#define AMD_MTRR_DEFTYPE_FE     (1ULL << 10)
#define AMD_MTRR_DEFTYPE_E      (1ULL << 11)

/* one view per CPU address space */
enum {
    AMD_MTRR_VIEW_NORMAL,
    AMD_MTRR_VIEW_SMM,
    AMD_MTRR_VIEWS,
};

typedef struct AMDMTRRView {
    MemoryRegion container;
    PAMMemoryRegion chunk[AMD_MTRR_CHUNKS];
    MemoryRegion car[AMD_MTRR_CHUNKS];
} AMDMTRRView;

struct AMDMTRR {
    bool has_dram_bits;
    MemoryRegion car_ram;
    AddressSpace dram_as;
    AddressSpace mmio_as;
    AMDMTRRView view[AMD_MTRR_VIEWS];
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
    bool fixed = (env->mtrr_deftype & AMD_MTRR_DEFTYPE_E) &&
                 (env->mtrr_deftype & AMD_MTRR_DEFTYPE_FE);
    int i, v;

    if (!m) {
        return;
    }

    BQL_LOCK_GUARD();
    memory_region_transaction_begin();
    for (i = 0; i < AMD_MTRR_CHUNKS; i++) {
        uint8_t type = amd_mtrr_type(env, i);
        uint8_t mode = 0;
        bool smram = m->has_dram_bits && i < AMD_MTRR_16K_CHUNKS &&
                     (env->amd_smm_mask & AMD_SMM_MASK_AVALID);
        bool car = !smram && dram_bits && fixed &&
                   (type & AMD_MTRR_TYPE_MASK) == MSR_MTRR_MEM_TYPE_WB &&
                   !(type & (AMD_MTRR_RDDRAM | AMD_MTRR_WRDRAM));

        if (dram_bits) {
            mode = (type & AMD_MTRR_RDDRAM ? 1 : 0) |
                   (type & AMD_MTRR_WRDRAM ? 2 : 0);
        }

        for (v = 0; v < ARRAY_SIZE(m->view); v++) {
            PAMMemoryRegion *pam = &m->view[v].chunk[i];

            if (smram) {
                mode = v == AMD_MTRR_VIEW_SMM ? 3 : 0;
            }
            memory_region_set_enabled(&m->view[v].car[i], car);
            if (m->has_dram_bits) {
                /* firmware writes these MSRs often, avoid needless updates */
                if (pam->mode != mode) {
                    pam_update(pam, mode);
                }
                /* leave it to the chipset where neither bit is set */
                memory_region_set_enabled(&pam->alias[mode], mode != 0);
            }
        }
    }
    memory_region_transaction_commit();
}

void x86_amd_mtrr_init(X86CPU *cpu)
{
    MemoryRegion *dram, *mmio;
    MemoryRegion *roots[AMD_MTRR_VIEWS];
    g_autofree char *name = NULL;
    struct AMDMTRR *m;
    int i, v;

    if (!cpu->cpu_as_normal) {
        return;
    }

    m = g_new0(struct AMDMTRR, 1);
    name = g_strdup_printf("amd-mtrr-car-%d", CPU(cpu)->cpu_index);
    memory_region_init_ram(&m->car_ram, OBJECT(cpu), name, AMD_MTRR_SIZE,
                           &error_fatal);

    dram = (MemoryRegion *)object_resolve_path("/machine/x86-dram", NULL);
    mmio = (MemoryRegion *)object_resolve_path("/machine/x86-mmio", NULL);
    m->has_dram_bits = dram && mmio;
    if (m->has_dram_bits) {
        address_space_init(&m->dram_as, dram, "amd-mtrr-dram");
        address_space_init(&m->mmio_as, mmio, "amd-mtrr-mmio");
    }

    roots[AMD_MTRR_VIEW_NORMAL] = cpu->cpu_as_normal;
    roots[AMD_MTRR_VIEW_SMM] = cpu->cpu_as_root;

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
            if (m->has_dram_bits) {
                init_pam(&view->chunk[i], OBJECT(cpu), &m->dram_as,
                         &view->container, &m->mmio_as, start, size);
            }

            memory_region_init_alias(&view->car[i], OBJECT(cpu), "amd-car",
                                     &m->car_ram, start - AMD_MTRR_BASE, size);
            memory_region_set_enabled(&view->car[i], false);
            memory_region_add_subregion_overlap(&view->container, start,
                                                &view->car[i], 2);
        }
    }
    memory_region_transaction_commit();

    cpu->amd_mtrr = m;
    x86_amd_mtrr_update(&cpu->env);
}
