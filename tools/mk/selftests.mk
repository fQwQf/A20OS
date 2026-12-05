# Bounded, host-only tests. No QEMU, Rust, downloads or cross compiler.
HOST_CC ?= cc
HOST_CFLAGS ?= -std=gnu99 -O2 -Wall -Wextra
SELFTEST_NAMES := drm_geom_test ntfs_format_test x86_syscall_args_test test_clx_frame test_clx_uart driver_descriptor_test iova_allocator_test kexec_fdt_test pci_segment_test pci_mmio_segment_test udriver_policy_test iommu_segment_test drvmod_unload_policy_test udisk_dma_policy_test sdk_v2_dma_test
SELFTEST_BINS := $(addprefix $(TMPDIR)/selftests/,$(SELFTEST_NAMES))

include tools/mk/manifests.mk

.PHONY: test host-tests check check-honesty-policy check-security-host test-doc-tools
test host-tests: $(SELFTEST_BINS)
	@set -e; for binary in $(SELFTEST_BINS); do "$$binary"; done
	@$(PYTHON) -m unittest selftests.test_elf_load_span \
		selftests.test_surface_profile_boundary
	@$(PYTHON) selftests/drivers/test_surface_clocks.py --cc "$(HOST_CC)" --out $(TMPDIR)/selftests/drivers/surface_clocks
	@$(PYTHON) selftests/drivers/test_wcn7850_service.py --cc "$(HOST_CC)" --out $(TMPDIR)/selftests/drivers/wcn7850_service
	@echo 'selftests: PASS'

# Header dependencies matter: a changed production codec must rebuild its test.
$(TMPDIR)/selftests/%: selftests/%.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -MMD -MP -Ikernel/include -Ikernel $< -o $@

# The IOVA allocator is a kernel translation unit; link it into its host test.
$(TMPDIR)/selftests/iova_allocator_test: selftests/iova_allocator_test.c \
		kernel/drivers/iommu/iova.c kernel/include/drivers/iommu/iova.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -MMD -MP -Ikernel/include -Ikernel $^ -o $@

# Host architecture flags for kernel-header extraction tests so selftests run
# on both x86_64 and aarch64 hosts without pulling foreign inline assembly.
HOST_UNAME_M := $(shell uname -m)
ifeq ($(HOST_UNAME_M),aarch64)
SELFTEST_ARCH_FLAGS := -DCONFIG_AARCH64 -DCONFIG_LOCK_HOST_TEST=1 -Ikernel/arch/aarch64/include
else ifeq ($(HOST_UNAME_M),arm64)
SELFTEST_ARCH_FLAGS := -DCONFIG_AARCH64 -DCONFIG_LOCK_HOST_TEST=1 -Ikernel/arch/aarch64/include
else ifeq ($(HOST_UNAME_M),riscv64)
SELFTEST_ARCH_FLAGS := -DCONFIG_RISCV64 -DCONFIG_LOCK_HOST_TEST=1 -Ikernel/arch/riscv64/include
else
SELFTEST_ARCH_FLAGS := -DCONFIG_X86_64 -DCONFIG_LOCK_HOST_TEST=1 -Ikernel/arch/x86_64/include
endif

$(TMPDIR)/selftests/kexec_fdt_test: selftests/kexec_fdt_test.c \
		kernel/core/kexec_fdt.c kernel/core/fdt_view.c \
		kernel/firmware/devicetree/node.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -MMD -MP -Ikernel/include -Ikernel $^ -o $@

# Native device_open segment validation and capability lookup propagation.
# device_cap.c is linked with function sections so only the exercised
# capability path and its stubs are retained.
$(TMPDIR)/selftests/pci_segment_test: selftests/pci_segment_test.c \
		kernel/drivers/udriver/device_cap.c \
		kernel/abi/native/device_open_validate.h \
		kernel/include/abi/native/types.h \
		kernel/include/drivers/udriver/device_cap.h \
		kernel/include/drivers/bus/pci_bus.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -Wno-builtin-declaration-mismatch \
		-DBRINGUP -DCONFIG_NR_CPUS=2 $(SELFTEST_ARCH_FLAGS) \
		-ffunction-sections -fdata-sections \
		-Ikernel/include -Ikernel \
		selftests/pci_segment_test.c kernel/drivers/udriver/device_cap.c \
		-Wl,--gc-sections -o $@

# The production PCI MMIO allocator is included as a translation unit so its
# static segment-namespaced interval list is exercised directly.
$(TMPDIR)/selftests/pci_mmio_segment_test: selftests/pci_mmio_segment_test.c \
		kernel/drivers/bus/pci_bus.c \
		kernel/include/drivers/bus/pci_bus.h \
		kernel/include/drivers/bus/pci_hal.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -Wno-builtin-declaration-mismatch \
		-DBRINGUP -DCONFIG_NR_CPUS=2 $(SELFTEST_ARCH_FLAGS) \
		-ffunction-sections -fdata-sections \
		-Ikernel/include -Ikernel \
		selftests/pci_mmio_segment_test.c \
		-Wl,--gc-sections -o $@

# The policy table is included as a translation unit so its append-only list
# and bootarg parsing are exercised without the rest of udriver.c.
$(TMPDIR)/selftests/udriver_policy_test: selftests/udriver_policy_test.c \
		kernel/drivers/udriver/udriver_policy.c \
		kernel/include/drivers/udriver/udriver_policy.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -Wno-builtin-declaration-mismatch \
		-DBRINGUP -DCONFIG_NR_CPUS=2 $(SELFTEST_ARCH_FLAGS) \
		-Ikernel/include -Ikernel \
		selftests/udriver_policy_test.c -o $@

$(TMPDIR)/selftests/iommu_segment_test: selftests/iommu_segment_test.c \
		kernel/include/drivers/iommu.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -Wno-builtin-declaration-mismatch \
		-DBRINGUP -DCONFIG_NR_CPUS=2 $(SELFTEST_ARCH_FLAGS) \
		-Ikernel/include -Ikernel \
		selftests/iommu_segment_test.c -o $@

$(TMPDIR)/selftests/sdk_v2_dma_test: selftests/sdk_v2_dma_test.c \
		kernel/drvmod/sdk_v2.c \
		kernel/include/driver-sdk/a20_drv_sdk_v2.h \
		kernel/include/drivers/iommu.h \
		kernel/include/mm/frame.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -Wno-builtin-declaration-mismatch \
		-DBRINGUP -DCONFIG_NR_CPUS=2 $(SELFTEST_ARCH_FLAGS) \
		-ffunction-sections -fdata-sections \
		-Ikernel/include -Ikernel \
		selftests/sdk_v2_dma_test.c kernel/drvmod/sdk_v2.c \
		-Wl,--gc-sections -o $@

-include $(SELFTEST_BINS:=.d)

# Negative security invariants.  The self-test deliberately reintroduces one
# regression per rule in a temp copy and requires the gate to reject it, so a
# green run cannot be produced by an accidentally empty checker.
check-honesty-policy:
	@$(PYTHON) tools/security/check_honesty_policy.py --root .
	@$(PYTHON) tools/security/check_honesty_policy.py --root . --self-test

# All host-runnable policy unit tests (C and Rust) behind one entry.
check-security-host:
	@sh tools/security/run_host_security_tests.sh

check: check-manifests test check-honesty-policy check-security-host

test-doc-tools:
	$(PYTHON) -m unittest selftests.test_doc_translator selftests.test_check_doc_citations selftests.test_mkdocs_repo_links selftests.test_docs_layout
