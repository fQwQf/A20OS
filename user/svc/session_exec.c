/*
 * a20-session-exec — the already-dropped Native child of the session broker.
 *
 * The broker creates this task with sys_a20_task_spawn v6, so its uid/gid are
 * already the target account's and its capability sets are empty.  This shim
 * only adopts the stdio handles the broker passed, chdir()s to the account
 * home, builds a minimal session environment, and execve()s the target shell
 * (switching to the Linux ABI).  No credential transition happens here.
 *
 * argv (from the broker):
 *   [0] program path
 *   [1] shell path
 *   [2] home
 *   [3] user name
 *   [4] "1" for a login shell, "0" otherwise
 *   [5] optional command for -c ("" means interactive)
 */
#include "liba20rt/a20_sdk.h"
#include "liba20rt/crt0_a20.h"

static char g_env_home[360];
static char g_env_shell[320];
static char g_env_user[160];
static char g_env_mail[192];

static void append_str(char *dst, uint32_t cap, const char *a, const char *b)
{
    uint32_t i = 0;
    while (a && a[i] && i + 1 < cap) {
        dst[i] = a[i];
        i++;
    }
    uint32_t j = 0;
    while (b && b[j] && i + 1 < cap) {
        dst[i++] = b[j++];
    }
    dst[i] = '\0';
}

static const char *basename_of(const char *path)
{
    const char *base = path;
    for (const char *p = path; p && *p; p++)
        if (*p == '/')
            base = p + 1;
    return base;
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    if (argc < 5) {
        const char *msg = "a20-session-exec: malformed session argv\n";
        a20_start_info_t *si = a20_get_start_info();
        if (si && si->stderr_handle != A20_HANDLE_NULL) {
            uint64_t wrote = 0;
            (void)a20_hdl_write_buf(si->stderr_handle, msg,
                                    a20_strlen(msg), &wrote);
        }
        a20_task_exit(126);
    }

    const char *shell = argv[1];
    const char *home = argv[2];
    const char *user = argv[3];
    int login = argv[4][0] == '1';
    const char *command = (argc > 5) ? argv[5] : "";

    a20_start_info_t *si = a20_get_start_info();
    a20_handle_t adopt[6] = {
        si ? si->stdin_handle : A20_HANDLE_NULL,
        si ? si->stdout_handle : A20_HANDLE_NULL,
        si ? si->stderr_handle : A20_HANDLE_NULL,
        si ? si->root_dir : A20_HANDLE_NULL,
        si ? si->cwd_dir : A20_HANDLE_NULL,
        si ? si->self_task : A20_HANDLE_NULL,
    };
    if (si)
        (void)a20_task_adopt(adopt);

    if (home && home[0] == '/') {
        a20_path_open_args_t oa;
        a20_memset(&oa, 0, sizeof(oa));
        oa.dir = A20_HANDLE_NULL;
        oa.flags = 0;
        oa.rights = A20_RIGHT_READ | A20_RIGHT_STAT;
        oa.path = (uint64_t)(uintptr_t)home;
        oa.path_len = (uint32_t)a20_strlen(home);
        if (a20_path_open(&oa) == A20_OK) {
            (void)a20_hdl_control(oa.out_handle, A20_HANDLE_CTRL_CHDIR, 0, 0);
            (void)a20_hdl_close(oa.out_handle);
        }
    }

    append_str(g_env_home, sizeof(g_env_home), "HOME=", home);
    append_str(g_env_shell, sizeof(g_env_shell), "SHELL=", shell);
    append_str(g_env_user, sizeof(g_env_user), "USER=", user);
    append_str(g_env_mail, sizeof(g_env_mail), "MAIL=/var/mail/", user);

    static char pwd_env[360];
    append_str(pwd_env, sizeof(pwd_env), "PWD=", home);
    char *env[] = {
        g_env_home, g_env_shell, g_env_user,
        g_env_user, /* LOGNAME is the same string after "USER=" */
        (char *)"PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin",
        pwd_env, g_env_mail, (char *)"TERM=vt100", (char *)"LANG=C",
        (char *)0,
    };
    /* LOGNAME needs its own prefix, not "USER=". */
    static char logname_env[160];
    append_str(logname_env, sizeof(logname_env), "LOGNAME=", user);
    env[3] = logname_env;

    char dash0[128];
    dash0[0] = '-';
    append_str(dash0 + 1, sizeof(dash0) - 1, basename_of(shell), 0);

    char *av_command[] = { (char *)shell, (char *)"-c", (char *)command, 0 };
    char *av_login[] = { dash0, 0 };
    char *av_plain[] = { (char *)shell, 0 };
    char **av = (command && command[0]) ? av_command : (login ? av_login : av_plain);

    (void)a20_task_execve(shell, av, env, 0);

    const char *msg = "a20-session-exec: cannot exec target shell\n";
    if (si && si->stderr_handle != A20_HANDLE_NULL) {
        uint64_t wrote = 0;
        (void)a20_hdl_write_buf(si->stderr_handle, msg, a20_strlen(msg),
                                &wrote);
    }
    a20_task_exit(126);
}
