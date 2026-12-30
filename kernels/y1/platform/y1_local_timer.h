/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _Y1_LOCAL_TIMER_H
#define _Y1_LOCAL_TIMER_H

#include <linux/types.h>
#include <linux/compiler.h>

void y1_local_timer_prepare(void __iomem *gpt, unsigned long rate);
bool y1_local_timer_ready(void);
int  y1_local_timer_cpu_init(void);

#endif /* _Y1_LOCAL_TIMER_H */
