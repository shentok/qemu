/*
 * AMD extended fixed-range MTRRs and cache-as-RAM
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef I386_AMD_MTRR_H
#define I386_AMD_MTRR_H

#include "cpu.h"

/*
 * Apply the AMD extended MTRRs of @cpu to the address spaces with the given
 * roots, which are used outside of and in SMM.
 */
void x86_amd_mtrr_init(X86CPU *cpu, MemoryRegion *normal_root,
                       MemoryRegion *smm_root);
void x86_amd_mtrr_update(CPUX86State *env);

/* Access a fixed-range MTRR, MTRRdefType, SYSCFG or SMM_MASK */
void x86_amd_mtrr_wrmsr(CPUX86State *env, uint32_t msr, uint64_t val);
uint64_t x86_amd_mtrr_rdmsr(CPUX86State *env, uint32_t msr);

#endif
