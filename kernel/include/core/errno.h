#ifndef _CORE_ERRNO_H
#define _CORE_ERRNO_H

/*
 * Kernel-internal errno.h constant namespace.
 * Values intentionally match the Linux ABI wire format; the ABI layer
 * re-exports them (abi/linux/...).  Internal code must include this
 * header, never anything under abi/.
 */
#define EPERM        1
#define ENOENT       2
#define E2BIG        7
#define ESRCH        3
#define EINTR        4
#define EIO          5
#define EBADF        9
#define EBADFD       77  /* File descriptor in bad state (PCM state machine). */
#define ECHILD       10
#define EAGAIN       11
#define ESHUTDOWN    108
#define EALREADY     114
#define ENOMEM       12
#define EACCES       13
#define EFAULT       14
#define EBUSY        16
#define EEXIST       17
#define EXDEV        18
#define ENODEV       19
#define ENOTDIR      20
#define EISDIR       21
#define EINVAL       22
#define ENFILE       23
#define EMFILE       24
#define ENOSPC       28
#define EMLINK       31
#define ESPIPE       29
#define EROFS        30
#define EPIPE        32
#define ENOSYS       38
#define ENOEXEC      8
#define ENOTEMPTY    39
#define ELOOP        40
#define ENAMETOOLONG 36
#define ERANGE       34
#define EDEADLK      35
#define ETXTBSY      26
#define ENOTTY       25
#define EOPNOTSUPP   95
#define EAFNOSUPPORT 97
#define ENOTSOCK     88
#define EMSGSIZE     90
#define EPROTOTYPE   91
#define EPROTO       71
#define EPROTONOSUPPORT 93
#define EADDRINUSE   98
#define EADDRNOTAVAIL 99
#define ENETDOWN 100
#define ENETUNREACH  101
#define EINPROGRESS  115
#define EISCONN      106
#define ENOTCONN     107
#define EDESTADDRREQ 89
#define ENOPROTOOPT  92
#define ECONNABORTED 103
#define ECONNRESET   104
#define ENOBUFS      105
#define EHOSTUNREACH 113
#define ECONNREFUSED 111
#define ETIMEDOUT    110
#define ENODATA      61
#define ENOLCK       37
#define ENXIO        6
#define EFBIG        27
#define ENOMSG       42
#define EIDRM        43
#define EDQUOT       122
#define ENOKEY       126
#define EKEYEXPIRED  127
#define EKEYREVOKED  128
#define EKEYREJECTED 129
#define EOWNERDEAD   130
#define ETIME        62
#define EOVERFLOW    75
#define ESTALE       116
#define EUSERSRCH     85
#define ECANCELED    125
#define ERESTARTNOINTR 513

#define EPROBE_DEFER 517   /* internal driver dependency is not ready */

#define ERESTARTSYS  512   /* restart syscall after signal delivery */


#endif
