/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRIVER_RUNTIME_TEST_H
#define A20_DRIVER_RUNTIME_TEST_H
#if !defined(CONFIG_MCU) && (defined(CONFIG_DRIVER_RUNTIME_TEST) || !defined(A20_KERNEL_BUILD))
/* Inert unless driver.runtime_test=1 is an exact boot argument. Called from
 * init_kthread after scheduler startup; success powers off the test machine. */
void driver_runtime_selftest_boot(void);
/* Protocol/provider integration after runtime packages and NIC attach. */
void driver_runtime_selftest_runtime(void);
/* Explicit native IOMMU test, called only by the runtime boot gate. */
void driver_iommu_native_selftest(void);
#ifdef CONFIG_X86_64
/* Explicit Intel VT-d provider test, called by the bring-up smoke path when
 * driver.vtd_test=1 is present. */
void driver_vtd_selftest(void);
void driver_amdvi_selftest(void);
#endif
#ifdef CONFIG_AARCH64
/* Explicit SMMUv3 provider test, called by the bring-up smoke path when
 * driver.smmu_test=1 is present. */
void driver_smmu_selftest(void);
#endif
#ifndef CONFIG_NOMMU
struct class_device;
/* Internal DRM fixture; explicit boot gate, embedded GPU code only. */
int drm_native_binding_selftest(struct class_device *publication);
#endif
#else
static inline void driver_runtime_selftest_boot(void) {}
static inline void driver_runtime_selftest_runtime(void) {}
static inline void driver_iommu_native_selftest(void) {}
#ifdef CONFIG_X86_64
static inline void driver_vtd_selftest(void) {}
static inline void driver_amdvi_selftest(void) {}
#endif
#ifdef CONFIG_AARCH64
static inline void driver_smmu_selftest(void) {}
#endif
#ifndef CONFIG_NOMMU
struct class_device;
static inline int drm_native_binding_selftest(struct class_device *publication) {
    (void)publication;
    return 0;
}
#endif
#endif
#endif
