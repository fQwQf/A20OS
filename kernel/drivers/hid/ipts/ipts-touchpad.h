#pragma once
#include "drivers/core/driver_class.h"
#include "drivers/hid/hid-spi.h"

struct ipts_platform_ops {
    int (*open)(struct device *, struct hid_spi_io *);
    int (*close)(void *);
    void (*power_on)(void *);
    void (*reset)(void *, bool);
    bool (*attention)(void *);
    unsigned reset_ms, power_ms;
};

int ipts_touchpad_probe(struct device *, const struct ipts_platform_ops *);
int ipts_touchpad_remove(struct device *);
extern const input_dev_ops_t ipts_input_ops;
