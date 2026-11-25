#ifndef A20_SURFACE_WCN_POWER_REGS_H
#define A20_SURFACE_WCN_POWER_REGS_H

#define RSC_BASE 0x17520000UL
#define DB_BASE SURFACE_AOP_CMD_DB_BASE
#define DB_SIZE SURFACE_AOP_CMD_DB_SIZE
#define DB_HEADER 144U
#define TCS_BASE 0xd00U
#define TCS_STRIDE 672U
#define ACTIVE_COUNT 3U
#define RPMH_TIMEOUT_MS 10000U
#define TCS_IRQ_ENABLE 0U
#define TCS_IRQ_STATUS 4U
#define TCS_IRQ_CLEAR  8U
#define AMC_ENABLE (1U << 16)
#define AMC_TRIGGER (1U << 24)
/* The VRM response includes bits outside the regulator field. These are
 * the voltage, enable and mode masks used by qcom-rpmh-regulator.c. */
#define VRM_VOLTAGE_MASK 0x1fffU
#define VRM_ENABLE_MASK  0x1U
#define VRM_MODE_MASK    0x7U
struct tcs_layout {unsigned wait, control, enable, message, address, data, status, response;};
static const struct tcs_layout layouts[] = {
    {0x10,0x14,0x1c,0x30,0x34,0x38,0x3c,0x40},
    {0x20,0x24,0x2c,0x34,0x38,0x3c,0x40,0x44},
};

#endif
