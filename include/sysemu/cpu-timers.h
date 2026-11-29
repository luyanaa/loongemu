/*
 * sysemu/cpu-timers.h -- the virtual-clock surface QEMU's exec-all.h pulls.
 * The bare build drives its own timer; only the types the compat headers
 * reference are needed here.
 */
#ifndef SYSEMU_CPU_TIMERS_H
#define SYSEMU_CPU_TIMERS_H

#include "qemu/osdep.h"

typedef struct QEMUTimer QEMUTimer;
typedef struct QEMUTimerListGroup QEMUTimerListGroup;

#endif /* SYSEMU_CPU_TIMERS_H */
