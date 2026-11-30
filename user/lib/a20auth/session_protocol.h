#ifndef A20_LIB_A20AUTH_SESSION_PROTOCOL_H
#define A20_LIB_A20AUTH_SESSION_PROTOCOL_H

#include <stdint.h>

/*
 * Wire protocol between the unprivileged a20-su client and the privileged
 * Native session broker.
 *
 * a20-su sends one a20_session_request plus its stdin/stdout/stderr via
 * SCM_RIGHTS.  The broker authenticates the target (authd VERIFY unless the
 * caller is root or the target itself), looks up the account, and uses Native
 * task_spawn v3 to create a session process already dropped to the target
 * uid/gid.  The broker replies only after the session exits, so the client
 * can propagate the shell status.
 */
#define A20_SESSION_MAGIC   0x41323053u /* "A20S" */
#define A20_SESSION_VERSION 1u
#define A20_SESSION_SOCKET  "/run/a20-session.sock"

/* task_spawn target slot for the accepted client connection. */
#define A20_SESSION_CONN_SLOT 100u

#define A20_SESSION_USER_LEN  64
#define A20_SESSION_PASS_LEN  256
#define A20_SESSION_CMD_LEN   512
#define A20_SESSION_SHELL_LEN 256

#define A20_SESSION_F_LOGIN 0x1u /* login shell (argv[0] "-sh") */

/* status: 0 = session completed, @exit_code is the shell status; negative
 * values are session errors and @message carries a printable reason. */
#define A20_SESSION_OK          0
#define A20_SESSION_E_PROTO    (-1)
#define A20_SESSION_E_AUTH     (-2)
#define A20_SESSION_E_ACCOUNT  (-3)
#define A20_SESSION_E_STDIO    (-4)
#define A20_SESSION_E_SPAWN    (-5)
#define A20_SESSION_E_PERM     (-6)
#define A20_SESSION_E_INTERNAL (-7)

typedef struct a20_session_request {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
    uint32_t reserved;
    char     user[A20_SESSION_USER_LEN];
    char     password[A20_SESSION_PASS_LEN];
    char     command[A20_SESSION_CMD_LEN];
    char     shell[A20_SESSION_SHELL_LEN];
} a20_session_request_t;

typedef struct a20_session_response {
    uint32_t magic;
    uint32_t version;
    int32_t  status;
    int32_t  exit_code;
    char     message[160];
} a20_session_response_t;

#endif /* A20_LIB_A20AUTH_SESSION_PROTOCOL_H */
