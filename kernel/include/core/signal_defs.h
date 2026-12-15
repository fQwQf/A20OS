#ifndef _CORE_SIGNAL_DEFS_H
#define _CORE_SIGNAL_DEFS_H

/*
 * Kernel-internal signal_defs.h constant namespace.
 * Values intentionally match the Linux ABI wire format; the ABI layer
 * re-exports them (abi/linux/...).  Internal code must include this
 * header, never anything under abi/.
 */
#define SIGHUP        1
#define SIGINT        2
#define SIGQUIT       3
#define SIGILL        4
#define SIGTRAP       5
#define SIGABRT       6
#define SIGBUS        7
#define SIGFPE        8
#define SIGKILL       9
#define SIGUSR1      10
#define SIGSEGV      11
#define SIGUSR2      12
#define SIGPIPE      13
#define SIGSYS       31
#define SIGALRM      14
#define SIGTERM      15
#define SIGCHLD      17
#define SIGCONT      18
#define SIGSTOP      19
#define SIGTSTP      20
#define SIGTTIN      21
#define SIGTTOU      22
#define SIGURG       23
#define SIGXFSZ      25
#define SIGVTALRM    26
#define SIGPROF      27
#define SIGWINCH     28
#define SIGIO        29

/* si_code values (Linux ABI) */
#define ILL_ILLOPC    1

#define TRAP_BRKPT    1
#define TRAP_TRACE    2

#define FPE_INTDIV    1
#define FPE_INTOVF    2
#define FPE_FLTDIV    3
#define FPE_FLTOVF    4
#define FPE_FLTUND    5
#define FPE_FLTRES    6
#define FPE_FLTINV    7
#define FPE_FLTSUB    8

#define SEGV_MAPERR   1
#define SEGV_ACCERR   2

#define BUS_ADRALN    1
#define BUS_ADRERR    2

#endif
