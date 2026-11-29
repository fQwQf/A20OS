#ifndef A20_DRVMOD_EXPORT_H
#define A20_DRVMOD_EXPORT_H

struct drv_export {
    const char *name;
    void *addr;
};
extern const struct drv_export drv_export_table[];
extern const unsigned drv_export_count;
extern const struct drv_export arch_drv_export_table[];
extern const unsigned arch_drv_export_count;

/* Platform services register their export tables here instead of replacing
 * the architecture-wide table.  Registration is boot-only. */
int drv_export_register(const struct drv_export *table, unsigned count);
void drv_export_unregister(const struct drv_export *table);
const void *drv_export_resolve(const char *name);

#endif
