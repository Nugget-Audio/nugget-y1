/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _Y1_SPM_H
#define _Y1_SPM_H

#include <linux/types.h>

int  y1_spm_cpu_boot(unsigned int cpu, phys_addr_t entry_pa);
int  y1_spm_cpu_disable(unsigned int cpu);
int  y1_spm_cpu_kill(unsigned int cpu);
int  y1_spm_vdec_power_on(void);

#endif /* _Y1_SPM_H */
