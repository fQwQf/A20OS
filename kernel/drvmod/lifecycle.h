/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRVMOD_LIFECYCLE_H
#define A20_DRVMOD_LIFECYCLE_H

#include "core/types.h"

struct drv_module;
struct drvmod_registration {
    struct drvmod_registration *next;
    struct drv_module *owner;
    int (*withdraw)(struct drvmod_registration *);
};

/* The loader and SDK bridge hold the driver lifecycle mutex for these calls.
 * Spec storage for a managed module must belong to its loaded image. */
int drvmod_track_registration(const void *spec, size_t bytes,
                               struct drvmod_registration *);
void drvmod_untrack_registration(struct drvmod_registration *);
bool drvmod_registration_admits_probe(const struct drvmod_registration *);

#endif
