/*
 * Lines locked in the L1 data cache of e500 cores
 *
 * Copyright (C) 2026 Bernhard Beschow <shentey@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * Before the DRAM works, firmware such as U-Boot uses lines of the core's
 * L1 data cache as RAM: it allocates them with dcbz at an address that
 * nothing else decodes and locks them with dcbtls.  QEMU does not model
 * caches, so such lines would have no backing.  Instead, back the pages
 * of locked lines with RAM, mapped over whatever else decodes the address,
 * until the lines are unlocked with dcblc or by a lock flash clear through
 * L1CSR0.
 *
 * Locking lines of RAM has no visible effect, so it is not modelled.  The
 * backing is visible to all cores rather than private to the locking one;
 * firmware locks the lines on the boot core before it releases the others.
 */

#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "cpu.h"
#include "internal.h"
#include "exec/helper-proto.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "trace.h"

#define L1_LOCK_PAGE_SIZE   (4 * KiB)
#define L1_LOCK_MAX_LINES   (L1_LOCK_PAGE_SIZE / 32)
/* Locked lines take precedence over everything the bus decodes */
#define L1_LOCK_PRIORITY    1000

typedef struct PPCE500L1LockPage {
    MemoryRegion alias;
    hwaddr base;
    DECLARE_BITMAP(lines, L1_LOCK_MAX_LINES);
} PPCE500L1LockPage;

typedef struct PPCE500L1Lock {
    MemoryRegion ram;
    unsigned num_pages;
    PPCE500L1LockPage pages[];
} PPCE500L1Lock;

/* The backing store, as large as the cache */
static PPCE500L1Lock *l1_lock_get(PowerPCCPU *cpu)
{
    if (!cpu->l1_lock) {
        /* L1CFG0[CSIZE] is the size of the cache in KiB */
        uint64_t size = (cpu->env.spr[SPR_Exxx_L1CFG0] & 0x7ff) * KiB;
        unsigned num_pages = size / L1_LOCK_PAGE_SIZE;
        PPCE500L1Lock *l = g_malloc0(sizeof(*l) +
                                     num_pages * sizeof(l->pages[0]));
        g_autofree char *name = g_strdup_printf("e500-l1-lock.%d",
                                                CPU(cpu)->cpu_index);

        memory_region_init_ram(&l->ram, OBJECT(cpu), name, size,
                               &error_fatal);
        l->num_pages = num_pages;
        cpu->l1_lock = l;
    }

    return cpu->l1_lock;
}

static PPCE500L1LockPage *l1_lock_find(PPCE500L1Lock *l, hwaddr base)
{
    for (unsigned i = 0; i < l->num_pages; i++) {
        if (memory_region_is_mapped(&l->pages[i].alias) &&
            l->pages[i].base == base) {
            return &l->pages[i];
        }
    }

    return NULL;
}

static bool l1_lock_is_ram(hwaddr addr)
{
    MemoryRegionSection s = memory_region_find(get_system_memory(), addr, 1);
    bool ram = s.mr && memory_region_is_ram(s.mr) && !s.mr->readonly;

    if (s.mr) {
        memory_region_unref(s.mr);
    }

    return ram;
}

static PPCE500L1LockPage *l1_lock_map(PowerPCCPU *cpu, PPCE500L1Lock *l,
                                      hwaddr base)
{
    for (unsigned i = 0; i < l->num_pages; i++) {
        PPCE500L1LockPage *p = &l->pages[i];
        uint8_t *ram = memory_region_get_ram_ptr(&l->ram);

        if (memory_region_is_mapped(&p->alias)) {
            continue;
        }

        trace_ppc_e500_l1_lock_map(CPU(cpu)->cpu_index, base);
        memset(ram + i * L1_LOCK_PAGE_SIZE, 0, L1_LOCK_PAGE_SIZE);
        bitmap_zero(p->lines, L1_LOCK_MAX_LINES);
        p->base = base;
        memory_region_init_alias(&p->alias, OBJECT(cpu), "e500-l1-locked",
                                 &l->ram, i * L1_LOCK_PAGE_SIZE,
                                 L1_LOCK_PAGE_SIZE);
        memory_region_add_subregion_overlap(get_system_memory(), base,
                                            &p->alias, L1_LOCK_PRIORITY);
        return p;
    }

    return NULL;
}

static void l1_lock_unmap(PowerPCCPU *cpu, PPCE500L1LockPage *p)
{
    trace_ppc_e500_l1_lock_unmap(CPU(cpu)->cpu_index, p->base);
    memory_region_del_subregion(get_system_memory(), &p->alias);
    object_unparent(OBJECT(&p->alias));
}

static bool l1_lock_xlate(CPUPPCState *env, target_ulong ea, int mmu_idx,
                          hwaddr *addr)
{
    int psize, prot;

    if (!ppc_xlate(env_archcpu(env), ea, MMU_DATA_LOAD, addr, &psize, &prot,
                   mmu_idx, false)) {
        return false;
    }

    *addr &= ~(hwaddr)(env->dcache_line_size - 1);
    return true;
}

void HELPER(dcbtls)(CPUPPCState *env, target_ulong ea, int mmu_idx)
{
    PowerPCCPU *cpu = env_archcpu(env);
    PPCE500L1Lock *l;
    PPCE500L1LockPage *p;
    hwaddr addr, base;

    if (!l1_lock_xlate(env, ea, mmu_idx, &addr)) {
        return;
    }

    trace_ppc_e500_l1_lock(CPU(cpu)->cpu_index, addr);
    base = addr & ~(hwaddr)(L1_LOCK_PAGE_SIZE - 1);

    BQL_LOCK_GUARD();
    l = l1_lock_get(cpu);
    p = l1_lock_find(l, base);
    if (!p) {
        if (l1_lock_is_ram(addr)) {
            return;
        }
        p = l1_lock_map(cpu, l, base);
        if (!p) {
            env->spr[SPR_Exxx_L1CSR0] |= L1CSR0_CUL;
            return;
        }
    }

    set_bit((addr - base) / env->dcache_line_size, p->lines);
}

void HELPER(dcblc)(CPUPPCState *env, target_ulong ea, int mmu_idx)
{
    PowerPCCPU *cpu = env_archcpu(env);
    PPCE500L1LockPage *p;
    hwaddr addr, base;

    if (!cpu->l1_lock || !l1_lock_xlate(env, ea, mmu_idx, &addr)) {
        return;
    }

    trace_ppc_e500_l1_unlock(CPU(cpu)->cpu_index, addr);
    base = addr & ~(hwaddr)(L1_LOCK_PAGE_SIZE - 1);

    BQL_LOCK_GUARD();
    p = l1_lock_find(cpu->l1_lock, base);
    if (!p) {
        return;
    }

    clear_bit((addr - base) / env->dcache_line_size, p->lines);
    if (bitmap_empty(p->lines, L1_LOCK_MAX_LINES)) {
        l1_lock_unmap(cpu, p);
    }
}

void ppc_e500_l1_lock_clear(PowerPCCPU *cpu)
{
    PPCE500L1Lock *l = cpu->l1_lock;

    if (!l) {
        return;
    }

    BQL_LOCK_GUARD();
    for (unsigned i = 0; i < l->num_pages; i++) {
        if (memory_region_is_mapped(&l->pages[i].alias)) {
            l1_lock_unmap(cpu, &l->pages[i]);
        }
    }
}

void HELPER(store_e500_l1csr0)(CPUPPCState *env, target_ulong val)
{
    if (val & L1CSR0_DCLFR) {
        ppc_e500_l1_lock_clear(env_archcpu(env));
    }

    /* Invalidation and lock clearing complete at once */
    env->spr[SPR_Exxx_L1CSR0] = val & (L1CSR0_DCE | L1CSR0_CPE);
}
