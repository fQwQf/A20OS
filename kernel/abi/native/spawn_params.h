#ifndef A20_NATIVE_SPAWN_PARAMS_H
#define A20_NATIVE_SPAWN_PARAMS_H
/* Identical v1-v7 header admission for full VM and flat execution domains. */
static inline int a20_spawn_copy_params(const a20_task_spawn_args_t *user,
                                        a20_task_spawn_args_t *out) {
    if (!user)
        return -A20_ERR_FAULT;
    uint32_t header[2];
    if (copy_from_user(header, user, sizeof(header)) < 0)
        return -A20_ERR_FAULT;
    if (header[1] < 1 || header[1] > 9)
        return -A20_ERR_INVALID_ARGUMENT;
    uint32_t minimum =
        header[1] == 1 ? A20_TASK_SPAWN_ARGS_V1_SIZE :
        header[1] == 2 ? A20_TASK_SPAWN_ARGS_V2_SIZE :
        header[1] == 3 ? A20_TASK_SPAWN_ARGS_V3_SIZE :
        header[1] == 4 ? A20_TASK_SPAWN_ARGS_V4_SIZE :
        header[1] == 5 ? A20_TASK_SPAWN_ARGS_V5_SIZE :
        header[1] == 6 ? A20_TASK_SPAWN_ARGS_V6_SIZE :
        header[1] == 7 ? A20_TASK_SPAWN_ARGS_V7_SIZE :
        header[1] == 8 ? A20_TASK_SPAWN_ARGS_V8_SIZE :
                         A20_TASK_SPAWN_ARGS_V9_SIZE;
    if (header[0] < minimum)
        return -A20_ERR_INVALID_ARGUMENT;
    memset(out, 0, sizeof(*out));
    out->stdin_handle = out->stdout_handle = out->stderr_handle =
        A20_HANDLE_NULL;
    uint32_t size = header[0] < sizeof(*out) ? header[0] : sizeof(*out);
    if (copy_from_user(out, user, size) < 0)
        return -A20_ERR_FAULT;
    out->version = header[1];
    if ((out->flags & ~(A20_SPAWN_PARENT_BOUND | A20_SPAWN_SET_CREDENTIALS)) ||
        (out->version == 2 && out->reserved))
        return -A20_ERR_INVALID_ARGUMENT;
    if (out->version < 3 &&
        (out->credential_flags || out->cap_effective ||
         out->cap_permitted || out->cap_bounding))
        return -A20_ERR_INVALID_ARGUMENT;
    if (out->version >= 3 &&
        (out->credential_flags & ~A20_SPAWN_SET_CREDENTIALS) != 0)
        return -A20_ERR_INVALID_ARGUMENT;
    if (out->version < 4) {
        /* A shorter v1-v3 struct must not smuggle trailing fields the caller
         * did not size-check. */
        if (out->rlimit_mask || out->rlimit_soft[0] || out->rlimit_hard[0])
            return -A20_ERR_INVALID_ARGUMENT;
    } else {
        if (out->reserved3 != 0 ||
            (out->rlimit_mask & ~((1u << A20_SPAWN_RLIMIT_COUNT) - 1u)) != 0)
            return -A20_ERR_INVALID_ARGUMENT;
        for (int i = 0; i < A20_SPAWN_RLIMIT_COUNT; i++) {
            if ((out->rlimit_mask & A20_SPAWN_RLIMIT_BIT(i)) &&
                out->rlimit_soft[i] > out->rlimit_hard[i])
                return -A20_ERR_INVALID_ARGUMENT;
        }
    }
    if (out->version < 5) {
        /* v4 callers sized only to rlimit_hard; a trailing ceiling must not
         * appear through a shorter struct. */
        if (out->clearance_ceiling || out->clearance_flags)
            return -A20_ERR_INVALID_ARGUMENT;
    } else {
        if (out->clearance_flags & ~A20_SPAWN_SET_CLEARANCE_CEILING)
            return -A20_ERR_INVALID_ARGUMENT;
        if ((out->clearance_flags & A20_SPAWN_SET_CLEARANCE_CEILING) &&
            (out->clearance_ceiling & ~A20_SPAWN_CLEARANCE_VALID) != 0)
            return -A20_ERR_INVALID_ARGUMENT;
        if (!(out->clearance_flags & A20_SPAWN_SET_CLEARANCE_CEILING) &&
            out->clearance_ceiling != 0)
            return -A20_ERR_INVALID_ARGUMENT;
    }
    if (out->version < 6) {
        if (out->landlock_rules || out->landlock_rule_count ||
            out->landlock_handled_access)
            return -A20_ERR_INVALID_ARGUMENT;
    } else {
        if (out->landlock_rule_count > A20_SPAWN_LANDLOCK_MAX_RULES ||
            (out->landlock_rule_count && !out->landlock_rules) ||
            (out->landlock_handled_access & ~0xFFFFu) != 0)
            return -A20_ERR_INVALID_ARGUMENT;
        if (!out->landlock_handled_access && out->landlock_rule_count)
            return -A20_ERR_INVALID_ARGUMENT;
    }
    if (out->version < 7) {
        if (out->integrity || out->integrity_flags)
            return -A20_ERR_INVALID_ARGUMENT;
    } else {
        if (out->integrity_flags & ~A20_SPAWN_SET_INTEGRITY)
            return -A20_ERR_INVALID_ARGUMENT;
        if ((out->integrity_flags & A20_SPAWN_SET_INTEGRITY) &&
            out->integrity > A20_SPAWN_INTEGRITY_MAX)
            return -A20_ERR_INVALID_ARGUMENT;
        if (!(out->integrity_flags & A20_SPAWN_SET_INTEGRITY) &&
            out->integrity != 0)
            return -A20_ERR_INVALID_ARGUMENT;
    }
    if (out->version < 8) {
        if (out->handle_quota || out->reserved4)
            return -A20_ERR_INVALID_ARGUMENT;
    } else if (out->reserved4) {
        return -A20_ERR_INVALID_ARGUMENT;
    }
    if (out->version < 9) {
        if (out->vmo_page_quota || out->cpu_quota_us ||
            out->cpu_period_us || out->reserved5)
            return -A20_ERR_INVALID_ARGUMENT;
    } else {
        if (out->reserved5 ||
            out->vmo_page_quota > 0x00100000u ||
            out->cpu_quota_us > 1000000000u ||
            (!out->cpu_quota_us && out->cpu_period_us) ||
            (out->cpu_period_us != 0 &&
             (out->cpu_period_us < 1000u || out->cpu_period_us > 1000000000u)))
            return -A20_ERR_INVALID_ARGUMENT;
    }
    return A20_OK;
}
#endif
