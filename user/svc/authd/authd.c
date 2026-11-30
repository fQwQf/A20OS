/*
 * Thin entry point for the privilege-separated authentication daemon.
 * The implementation lives in user/lib/a20auth/authd_server.c so the
 * protocol and policy are shared with the host-side tests.
 */
#include "a20auth/authd_server.h"

int main(void)
{
    return a20_authd_server_main();
}
