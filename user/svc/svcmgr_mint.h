#ifndef A20_SVCMGR_MINT_H
#define A20_SVCMGR_MINT_H

#include "liba20rt/a20_sdk.h"

/*
 * Mint a client view of @source: duplicate it with only the intersection of
 * @requested_rights and the source handle's rights, then attach a temporal
 * capability budget.  @op_budget == 0 means no operation limit and
 * @ttl_ms == 0 means no deadline.  The caller owns *out_minted and may transfer
 * it to a child through spawn's handle manifest.
 */
a20_status_t svcmgr_mint_handle(a20_handle_t source, uint32_t requested_rights,
                                uint32_t op_budget, uint32_t ttl_ms,
                                a20_handle_t *out_minted,
                                a20_rights_t *out_rights);

#endif /* A20_SVCMGR_MINT_H */
