#ifndef A20_AARCH64_TIMER_REGS_H
#define A20_AARCH64_TIMER_REGS_H
#include "platform.h"

#ifdef AARCH64_TIMER_USE_VIRTUAL
#define A64_TIMER_COUNTER "cntvct_el0"
#define A64_TIMER_CVAL "cntv_cval_el0"
#define A64_TIMER_TVAL "cntv_tval_el0"
#define A64_TIMER_CTL "cntv_ctl_el0"
#else
#define A64_TIMER_COUNTER "cntpct_el0"
#define A64_TIMER_CVAL "cntp_cval_el0"
#define A64_TIMER_TVAL "cntp_tval_el0"
#define A64_TIMER_CTL "cntp_ctl_el0"
#endif

#endif
