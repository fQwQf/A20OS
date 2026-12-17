/*
 * A20OS synthetic driver lifecycle test.
 *
 * Implements the Wave 2 P1 exercise: register a driver, register matching and
 * non-matching devices, force a probe failure, then success, remove, re-probe,
 * and unregister. The test is compile-time disabled by default under
 * CONFIG_DRIVER_LIFECYCLE_TEST.
 */
#include "drivers/tests/driver_lifecycle_test.h"
#include "drivers/tests/driver_registry_test.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_class.h"
#include "core/klog.h"
#include "core/stdio.h"
#include "core/string.h"

#ifdef CONFIG_DRIVER_LIFECYCLE_TEST

#define LIFECYCLE_DRV_NAME "lifecycle-test"

typedef struct {
    int should_match;
    int should_driver_match;
    int fail_probe;
    int managed_probe_error;
    int prepare_count;
    int probe_count;
    int remove_count;
    int remove_error;
    int resources_released;
    int quiesce_count;
    int quiesce_error;
    class_device_t *inflight;
} lifecycle_plat_t;

static int lifecycle_match(device_t *dev, const driver_t *drv)
{
    if (!dev || !drv)
        return 0;
    if (strcmp(drv->name, LIFECYCLE_DRV_NAME) != 0)
        return 0;
    lifecycle_plat_t *plat = (lifecycle_plat_t *)dev->plat_data;
    return plat && plat->should_match;
}

static void lifecycle_release_resource(void *context) {
    lifecycle_plat_t *plat = context;
    plat->resources_released++;
}

static int lifecycle_prepare(void *context) {
    lifecycle_plat_t *plat = context;
    if (plat->quiesce_count || plat->remove_count) return -EIO;
    plat->prepare_count++;
    return 0;
}

static int lifecycle_probe(device_t *dev)
{
    lifecycle_plat_t *plat = (lifecycle_plat_t *)dev->plat_data;
    if (!plat)
        return -1;

    plat->probe_count++;
    if (plat->managed_probe_error) {
        int ret = device_probe_use_remove(dev);
        if (!ret) ret = device_add_remove_prepare(dev, lifecycle_prepare, plat);
        if (ret) return ret;
    }
    if (plat->fail_probe) {
        plat->fail_probe = 0;
        klog_event(KLOG_INFO, NULL, "[DRIVER-LIFECYCLE] probe failure forced for '%s'\n",
                   dev->name ? dev->name : "?");
        return -EIO;
    }

    dev->drv_priv = plat;
    int ret = device_add_resource_action(dev, lifecycle_release_resource, plat);
    if (ret) { dev->drv_priv = NULL; return ret; }
    if (plat->managed_probe_error) return plat->managed_probe_error;
    klog_event(KLOG_INFO, NULL, "[DRIVER-LIFECYCLE] probe succeeded for '%s'\n",
               dev->name ? dev->name : "?");
    return 0;
}

static int lifecycle_driver_match(device_t *dev)
{
    lifecycle_plat_t *plat = dev ? (lifecycle_plat_t *)dev->plat_data : NULL;
    return plat && plat->should_driver_match;
}

static void lifecycle_quiesce(device_t *dev)
{
    lifecycle_plat_t *plat = dev->drv_priv;
    if (!plat)
        return;
    plat->quiesce_count++;
    if (dev->class_dev) {
        int rc = class_device_call_begin(dev->class_dev);
        if (rc != -ENODEV) {
            plat->quiesce_error = 1;
            if (!rc)
                class_device_call_end(dev->class_dev);
        }
    }
    if (plat->inflight) {
        class_device_call_end(plat->inflight);
        plat->inflight = NULL;
    }
}

static int lifecycle_remove(device_t *dev)
{
    lifecycle_plat_t *plat = (lifecycle_plat_t *)dev->drv_priv;
    if (plat) {
        if (plat->quiesce_count != plat->remove_count + 1 || plat->inflight)
            plat->quiesce_error = 1;
        if (plat->remove_error) return plat->remove_error;
        plat->remove_count++;
    }
    dev->drv_priv = NULL;
    klog_event(KLOG_INFO, NULL, "[DRIVER-LIFECYCLE] remove called for '%s'\n",
               dev->name ? dev->name : "?");
    return 0;
}

static int lifecycle_char_read(device_t *dev, void *buf, size_t count)
{
    (void)dev;
    (void)buf;
    return (int)count;
}

static const char_dev_ops_t lifecycle_char_ops = {
    .read = lifecycle_char_read,
};

static bus_type_t g_lifecycle_bus = {
    .name  = "lifecycle",
    .match = lifecycle_match,
    .probe = NULL,
    .remove = NULL,
};

static const device_id_t g_lifecycle_ids[] = {
    { .vendor = 0xA20A, .device = 0x0001 },
    { 0 },
};

static driver_t g_lifecycle_driver = {
    .name       = LIFECYCLE_DRV_NAME,
    .id_table   = g_lifecycle_ids,
    .bus        = &g_lifecycle_bus,
    .match      = lifecycle_driver_match,
    .probe      = lifecycle_probe,
    .remove     = lifecycle_remove,
    .class_ops  = &lifecycle_char_ops,
    .class_type = DEV_CLASS_CHAR,
    .quiesce    = lifecycle_quiesce,
};

static int lifecycle_fail_msg(const char *msg)
{
    klog_event(KLOG_ERR, NULL, "[ERR] [DRIVER-LIFECYCLE] %s\n", msg);
    return 0;
}

static int lifecycle_test_registration_and_failures(
    device_t *dev_nomatch, device_t *dev_driver_nomatch,
    lifecycle_plat_t *plat_driver_nomatch, device_t *dev_fail,
    lifecycle_plat_t *plat_fail, device_t *dev_partial,
    lifecycle_plat_t *plat_partial)
{
    if (bus_register(&g_lifecycle_bus) != 0)
        return lifecycle_fail_msg("bus_register failed");
    if (bus_register(&g_lifecycle_bus) != -EEXIST)
        return lifecycle_fail_msg("duplicate bus registration was accepted");
    if (driver_register(&g_lifecycle_driver) != 0)
        return lifecycle_fail_msg("driver_register failed");
    if (driver_register(&g_lifecycle_driver) != -EEXIST)
        return lifecycle_fail_msg("duplicate driver registration was accepted");
    if (device_register(dev_nomatch) != 0)
        return lifecycle_fail_msg("device_register(nomatch) failed");
    if (device_register(dev_nomatch) != -EEXIST)
        return lifecycle_fail_msg("duplicate device registration was accepted");
    if (dev_nomatch->drv != NULL || dev_nomatch->state != DEV_STATE_UNINIT)
        return lifecycle_fail_msg("non-matching device became bound unexpectedly");
    if (device_register(dev_driver_nomatch) != 0 ||
        dev_driver_nomatch->drv != NULL ||
        dev_driver_nomatch->state != DEV_STATE_UNINIT ||
        dev_driver_nomatch->matched_id != NULL ||
        plat_driver_nomatch->probe_count != 0)
        return lifecycle_fail_msg("driver match rejection was ignored");
    if (device_register(dev_fail) != 0)
        return lifecycle_fail_msg("device_register(fail) failed");
    if (dev_fail->drv != NULL || dev_fail->state != DEV_STATE_UNINIT)
        return lifecycle_fail_msg("failing probe left a half-bound device");
    if (plat_fail->probe_count != 1)
        return lifecycle_fail_msg("forced probe was not attempted");
    device_unregister(dev_fail);

    if (device_register(dev_partial) || dev_partial->drv || dev_partial->drv_priv ||
        dev_partial->class_dev || dev_partial->probe_error != -EIO ||
        dev_partial->state != DEV_STATE_UNINIT || plat_partial->probe_count != 1 ||
        plat_partial->quiesce_count != 1 || plat_partial->remove_count != 1 ||
        plat_partial->resources_released != 1 || plat_partial->prepare_count != 1 ||
        plat_partial->quiesce_error || device_unregister(dev_partial))
        return lifecycle_fail_msg("managed failed probe did not safely roll back");
    klog_event(KLOG_INFO, NULL, "DRIVER_PROBE_CLEANUP: PASS managed=1 rollback=1\n");
    klog_event(KLOG_INFO, NULL, "DRIVER_REMOVE_PREPARE: PASS partial=1 before_remove=1\n");
    return 1;
}

static int lifecycle_test_bind_and_unbind(device_t *dev_ok,
                                          lifecycle_plat_t *plat_ok)
{
    if (device_register(dev_ok) != 0)
        return lifecycle_fail_msg("device_register(ok) failed");
    if (dev_ok->drv != &g_lifecycle_driver || dev_ok->state != DEV_STATE_PROBED)
        return lifecycle_fail_msg("successful probe did not bind device");
    if (plat_ok->probe_count != 1)
        return lifecycle_fail_msg("successful probe was not attempted");
    if (!dev_ok->class_dev || !dev_ok->class_dev->online)
        return lifecycle_fail_msg("successful probe was not published");
    class_device_t *stale = dev_ok->class_dev;
    class_device_get(stale);
    if (class_device_call_begin(stale) != 0) {
        class_device_put(stale);
        return 0;
    }
    plat_ok->inflight = stale;

    int ok = 1;
    if (driver_unregister(&g_lifecycle_driver) != 0)
        ok = lifecycle_fail_msg("driver_unregister failed");
    else if (dev_ok->drv != NULL || dev_ok->state != DEV_STATE_REMOVED)
        ok = lifecycle_fail_msg("driver_unregister did not unbind device");
    else if (plat_ok->remove_count != 1)
        ok = lifecycle_fail_msg("remove callback not invoked during unregister");
    else if (dev_ok->class_dev != NULL || class_device_call_begin(stale) != -ENODEV)
        ok = lifecycle_fail_msg("unbind left class publication online");
    class_device_put(stale);
    return ok;
}

static int lifecycle_test_rebind_and_retry(device_t *dev_ok,
                                           lifecycle_plat_t *plat_ok,
                                           lifecycle_plat_t *plat_fail)
{
    if (driver_register(&g_lifecycle_driver) != 0)
        return lifecycle_fail_msg("driver re-register failed");
    if (dev_ok->drv != &g_lifecycle_driver || dev_ok->state != DEV_STATE_PROBED)
        return lifecycle_fail_msg("driver re-register did not bind device");
    if (plat_ok->probe_count != 2)
        return lifecycle_fail_msg("automatic re-probe was not attempted once");
    if (bus_probe_device(dev_ok) != -EBUSY)
        return lifecycle_fail_msg("explicitly re-probed an already bound device");

    plat_ok->remove_error = -ETIMEDOUT;
    if (driver_unregister(&g_lifecycle_driver) != -ETIMEDOUT ||
        !device_is_registered(dev_ok) || dev_ok->drv != &g_lifecycle_driver ||
        dev_ok->drv_priv != plat_ok || dev_ok->state != DEV_STATE_REMOVING ||
        dev_ok->class_dev || plat_ok->resources_released != 1 ||
        plat_ok->quiesce_count != 2 || plat_ok->remove_count != 1)
        return lifecycle_fail_msg("failed removal did not retain binding/resources");
    plat_ok->remove_error = 0;
    if (device_unregister(dev_ok) || plat_ok->resources_released != 2)
        return 0;
    klog_event(KLOG_INFO, NULL, "DRIVER_REMOVE: PASS retained=1 retry=1 devres=1\n");
    if (dev_ok->drv != NULL || dev_ok->state != DEV_STATE_REMOVED)
        return lifecycle_fail_msg("device_unregister did not unbind device");
    if (plat_ok->remove_count != 2)
        return lifecycle_fail_msg("remove callback not invoked during device_unregister");
    if (plat_ok->quiesce_count != 2 || plat_ok->quiesce_error || plat_fail->quiesce_error)
        return lifecycle_fail_msg("quiesce did not precede active-call drain");
    return 1;
}

int driver_lifecycle_test_run(void)
{
    lifecycle_plat_t plat_nomatch = { .should_match = 0 };
    lifecycle_plat_t plat_driver_nomatch = { .should_match = 1 };
    lifecycle_plat_t plat_fail = {
        .should_match = 1, .should_driver_match = 1, .fail_probe = 1,
    };
    lifecycle_plat_t plat_ok = {
        .should_match = 1, .should_driver_match = 1,
    };
    lifecycle_plat_t plat_partial = {
        .should_match = 1, .should_driver_match = 1, .managed_probe_error = -EIO,
    };
    device_t dev_partial = {
        .name = "lifecycle-partial", .bus = &g_lifecycle_bus, .plat_data = &plat_partial,
    };
    device_t dev_nomatch = {
        .name = "lifecycle-nomatch", .bus = &g_lifecycle_bus, .plat_data = &plat_nomatch,
    };
    device_t dev_fail = {
        .name = "lifecycle-fail", .bus = &g_lifecycle_bus, .plat_data = &plat_fail,
    };
    device_t dev_driver_nomatch = {
        .name = "lifecycle-driver-nomatch", .bus = &g_lifecycle_bus, .plat_data = &plat_driver_nomatch,
    };
    device_t dev_ok = {
        .name = "lifecycle-ok", .bus = &g_lifecycle_bus, .plat_data = &plat_ok,
    };

    klog_event(KLOG_INFO, NULL, "[DRIVER-LIFECYCLE] starting synthetic lifecycle exercise\n");
    int pass = lifecycle_test_registration_and_failures(
        &dev_nomatch, &dev_driver_nomatch, &plat_driver_nomatch,
        &dev_fail, &plat_fail, &dev_partial, &plat_partial);
    if (pass)
        pass = lifecycle_test_bind_and_unbind(&dev_ok, &plat_ok);
    if (pass)
        pass = lifecycle_test_rebind_and_retry(&dev_ok, &plat_ok, &plat_fail);

    plat_ok.remove_error = 0;
    plat_fail.remove_error = 0;
    /* These objects live on this stack frame.  Always remove them from the
     * global registries, including after an assertion failure, so later boot
     * code cannot observe dangling device or platform-data pointers. */
    device_unregister(&dev_partial);
    device_unregister(&dev_ok);
    device_unregister(&dev_fail);
    device_unregister(&dev_driver_nomatch);
    device_unregister(&dev_nomatch);
    driver_unregister(&g_lifecycle_driver);
    bus_unregister(&g_lifecycle_bus);

    if (pass && driver_registry_capacity_test_run() != 0)
        pass = 0;

    if (pass) {
        klog_event(KLOG_INFO, NULL, "DRIVER_LIFECYCLE: PASS\n");
        return 0;
    }
    klog_event(KLOG_ERR, NULL, "[ERR] DRIVER_LIFECYCLE: FAIL\n");
    return -1;
}

#endif /* CONFIG_DRIVER_LIFECYCLE_TEST */
