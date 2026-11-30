/*
 * Service registry protocol (docs/zh/hybrid-kernel/02-mainstream-plan.md M3).
 *
 * svcman claims the well-known registry server endpoint; clients use the
 * service_registry handle from their start_info to look up services by
 * name.  Registered endpoints travel as channel-transferred handles, so
 * binding is a capability grant with zero copying.
 */
#ifndef _A20_REGISTRY_H
#define _A20_REGISTRY_H

#include "a20_types.h"
#include "a20_syscall.h"
#include "a20_handle.h"
#include "a20_string.h"

#define A20_REG_OP_LOOKUP    1u
#define A20_REG_OP_REGISTER  2u
/* Authenticated lookup: the request transfers a private reply endpoint, and
 * the manager sends the answer on that endpoint.  The legacy shared-reply
 * lookup is no longer served because any task holding the shared registry
 * endpoint could consume another client's service handle. */
#define A20_REG_OP_LOOKUP_DIRECT 3u
/* Mint a narrowed, budgeted client view of a service endpoint.  The request
 * carries desired A20_RIGHT_* bits and a temporal budget; svcmgr intersects
 * them with the service's actual endpoint rights before transferring the
 * minted handle on the private reply endpoint. */
#define A20_REG_OP_MINT_DIRECT 4u

#define A20_REG_NAME_MAX     28u

typedef struct a20_reg_req {
    uint32_t op;
    char     name[A20_REG_NAME_MAX];
} a20_reg_req_t;

typedef struct a20_reg_mint_req {
    uint32_t op;
    uint32_t rights;       /* A20_RIGHT_* subset */
    uint32_t op_budget;    /* 0 = no operation limit */
    uint32_t ttl_ms;       /* 0 = no deadline */
    char     name[A20_REG_NAME_MAX];
} a20_reg_mint_req_t;

typedef struct a20_reg_reply {
    int64_t  status;    /* 0 = ok, <0 = not found / error */
} a20_reg_reply_t;

static inline a20_status_t a20_registry_claim(void)
{
    return a20_syscall6(A20_SYS_registry_claim, 0, 0, 0, 0, 0, 0);
}

/*
 * a20_registry_lookup — authenticated, reply-routed service lookup.
 *
 * A private channel is created for the reply; its server end is transferred
 * with the request, so only this client can receive the answer (including the
 * transferred service endpoint).  The manager authenticates the request using
 * the kernel-attested sender credentials and its per-service policy.
 */
static inline a20_status_t a20_registry_lookup(a20_handle_t registry,
                                               const char *name,
                                               a20_handle_t *out_endpoint)
{
    if (!name || !out_endpoint || registry == A20_HANDLE_NULL)
        return -A20_ERR_INVALID_ARGUMENT;
    a20_channel_pair_t pair;
    a20_status_t status = a20_channel_create(&pair);
    if (status < 0)
        return status;

    uint8_t req[36];
    uint32_t len = 4;
    req[0] = (uint8_t)A20_REG_OP_LOOKUP_DIRECT;
    req[1] = req[2] = req[3] = 0;
    while (name[len - 4] && len - 4 < A20_REG_NAME_MAX - 1) {
        req[len] = (uint8_t)name[len - 4];
        len++;
    }
    a20_handle_t reply_ep = pair.endpoints[0];
    a20_handle_t request_ep = pair.endpoints[1];
    status = a20_channel_send(registry, req, len, &request_ep, 1);
    a20_hdl_close(request_ep);
    if (status < 0) {
        a20_hdl_close(reply_ep);
        return status;
    }

    int64_t answer = -1;
    uint32_t answer_len = sizeof(answer);
    a20_handle_t service = A20_HANDLE_NULL;
    uint32_t service_count = 1;
    status = a20_channel_recv(reply_ep, &answer, &answer_len, &service,
                              &service_count);
    a20_hdl_close(reply_ep);
    if (status < 0)
        return status;
    if (answer_len != sizeof(answer) || answer != 0 || service_count != 1)
        return answer < 0 ? (a20_status_t)answer : -A20_ERR_NOT_FOUND;
    *out_endpoint = service;
    return A20_OK;
}

/*
 * a20_registry_mint — request a narrowed, budgeted service endpoint.
 *
 * The manager first applies the same authenticated per-service admission as
 * lookup, then duplicates its service endpoint with
 * (requested_rights & endpoint_rights) and attaches the op/TTL budget.
 * The minted handle is transferred on the private reply channel and can be
 * placed directly in a child through task_spawn's handle manifest.
 */
static inline a20_status_t a20_registry_mint(a20_handle_t registry,
                                             const char *name,
                                             uint32_t rights,
                                             uint32_t op_budget,
                                             uint32_t ttl_ms,
                                             a20_handle_t *out_endpoint)
{
    if (!name || !out_endpoint || registry == A20_HANDLE_NULL || !rights)
        return -A20_ERR_INVALID_ARGUMENT;

    a20_channel_pair_t pair;
    a20_status_t status = a20_channel_create(&pair);
    if (status < 0)
        return status;

    a20_reg_mint_req_t req;
    a20_memset(&req, 0, sizeof(req));
    req.op = A20_REG_OP_MINT_DIRECT;
    req.rights = rights;
    req.op_budget = op_budget;
    req.ttl_ms = ttl_ms;
    uint32_t n = 0;
    while (name[n] && n + 1 < A20_REG_NAME_MAX) {
        req.name[n] = name[n];
        n++;
    }
    if (name[n]) {
        a20_hdl_close(pair.endpoints[0]);
        a20_hdl_close(pair.endpoints[1]);
        return -A20_ERR_INVALID_ARGUMENT;
    }

    a20_handle_t request_ep = pair.endpoints[1];
    status = a20_channel_send(registry, &req, sizeof(req), &request_ep, 1);
    a20_hdl_close(request_ep);
    if (status < 0) {
        a20_hdl_close(pair.endpoints[0]);
        return status;
    }

    int64_t answer = -1;
    uint32_t answer_len = sizeof(answer);
    a20_handle_t service = A20_HANDLE_NULL;
    uint32_t service_count = 1;
    status = a20_channel_recv(pair.endpoints[0], &answer, &answer_len,
                              &service, &service_count);
    a20_hdl_close(pair.endpoints[0]);
    if (status < 0)
        return status;
    if (answer_len != sizeof(answer) || answer != 0 || service_count != 1)
        return answer < 0 ? (a20_status_t)answer : -A20_ERR_NOT_FOUND;
    *out_endpoint = service;
    return A20_OK;
}

#endif
