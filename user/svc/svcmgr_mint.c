#include "svcmgr_mint.h"

a20_status_t svcmgr_mint_handle(a20_handle_t source, uint32_t requested_rights,
                                uint32_t op_budget, uint32_t ttl_ms,
                                a20_handle_t *out_minted,
                                a20_rights_t *out_rights)
{
    if (source == A20_HANDLE_NULL || !out_minted || !out_rights ||
        requested_rights == 0)
        return -A20_ERR_INVALID_ARGUMENT;
    if (requested_rights & ~(uint32_t)A20_RIGHTS_ALL)
        return -A20_ERR_INVALID_ARGUMENT;

    a20_handle_info_t info;
    a20_memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    info.version = 1;
    a20_status_t st = a20_hdl_query(source, &info);
    if (st < 0)
        return st;

    a20_rights_t mask = info.rights & (a20_rights_t)requested_rights;
    if (mask == 0)
        return -A20_ERR_ACCESS;

    /* Temporal control itself needs CONTROL on the handle being configured.
     * Apply the budget on a full-rights working duplicate; the caller sends
     * it with an explicit receiver-rights mask, so the child still gets only
     * the narrowed view without exposing CONTROL. */
    a20_handle_dup_args_t dup;
    a20_memset(&dup, 0, sizeof(dup));
    dup.size = sizeof(dup);
    dup.version = 1;
    dup.source = source;
    dup.flags = 0;
    dup.rights_mask = info.rights;
    dup.out_handle = A20_HANDLE_NULL;
    st = a20_hdl_dup(&dup);
    if (st < 0)
        return st;
    a20_handle_t work = dup.out_handle;

    if (op_budget || ttl_ms) {
        uint64_t expiry_ns = 0;
        uint32_t flags = 0;
        if (ttl_ms) {
            a20_time_ns_t now = 0;
            st = a20_clock_get(A20_CLOCK_MONOTONIC, &now);
            if (st < 0) {
                a20_hdl_close(work);
                return st;
            }
            expiry_ns = now + (uint64_t)ttl_ms * 1000000ULL;
            flags |= A20_TEMPORAL_EXPIRY_ABSOLUTE;
        }
        if (op_budget)
            flags |= A20_TEMPORAL_OP_COUNT;
        st = a20_hdl_set_temporal(work, expiry_ns, op_budget, flags);
        if (st < 0) {
            a20_hdl_close(work);
            return st;
        }
    }

    *out_rights = mask;
    *out_minted = work;
    return A20_OK;
}
