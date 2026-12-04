/*
 * Shared command-line helpers for the A20 account tools.
 */
#ifndef A20_AUTH_CLI_H
#define A20_AUTH_CLI_H

#include "a20auth/auth.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Reads one line from fd.  When fd is a terminal and echo is false, terminal
 * echo is disabled for the duration of the read (including on SIGINT/SIGTERM,
 * which restore the terminal before exiting).  Returns the line length, or a
 * negative errno. */
int a20_read_line_fd(int fd, const char *prompt, int echo,
                     char *buf, size_t cap);

/* Prompts twice and requires both entries to match. */
int a20_read_password_twice(int fd, const char *prompt, char *buf, size_t cap,
                            char *err, size_t err_cap);

/* Opens the controlling terminal without assuming fd 0 is usable.  Returns a
 * dup'ed descriptor, or a negative errno. */
int a20_open_console(void);
/* A20OS's early console is a character device without a full termios line
 * discipline.  Treat it as an interactive console even though isatty() is
 * false; pipes and regular files are still rejected. */
int a20_fd_is_console(int fd);
/* Authenticate a connected local authentication or session service. */
int a20_peer_is_root(int fd);

/* Establishes a login/su session: environment, cwd, umask, supplementary
 * groups and uid/gid.  Returns only on error; on success it execve()s the
 * account's shell. */
int a20_start_session(const char *root, const a20_account_t *acct,
                      const a20_session_policy_t *policy,
                      int login_shell, int chdir_home,
                      const char *command, const char *term,
                      char *err, size_t err_cap);

/* Unified protected audit sink.  a20-authd/login append authentication
 * records here; auditd appends kernel-ring records to the same 0600
 * O_APPEND file, giving one timestamped stream for both sources. */
#define A20_AUTH_AUDIT_LOG "/var/log/a20-audit.log"

/* Appends one audit record to syslog and, when possible, the unified
 * A20_AUTH_AUDIT_LOG.  Never include a password or hash in `detail`. */
void a20_auth_audit(const char *user, const char *event, const char *detail);

/* Small helpers shared by the argument parsers. */
int a20_parse_uid(const char *s, uid_t *out);
int a20_parse_gid(const char *s, gid_t *out);

#ifdef __cplusplus
}
#endif

#endif
