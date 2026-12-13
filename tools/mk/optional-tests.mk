# The pinned suite is optional. Merely initializing it must not alter normal
# build/test dependencies or parse thousands of integration make rules.
A20_TESTS_DIR := tests
# The small host suite can run without parsing the integration rules.
ifneq ($(filter test host-tests check,$(MAKECMDGOALS)),)
ifeq ($(wildcard $(A20_TESTS_DIR)/tools/mk/unit.mk),)
$(error Host tests missing. Run: git submodule update --init tests)
endif
include $(A20_TESTS_DIR)/tools/mk/unit.mk
endif

A20_TEST_GOALS := $(filter smoke-% bench-% check-% test-% step% full-host-tests tests-% _step%,$(MAKECMDGOALS))
A20_CORE_CHECKS := check check-honesty-policy check-security-host check-manifests check-instances check-instance-matrix check-component-registry check-trim-registry check-flash-backend-registry check-docs test-doc-tools check-kernel-build% check-user-build% check-build-matrix% check-dev-build check-release-build check-%-bringup check-%-user check-%-build check-lao64-board-builds check-arm-board-builds check-rootfs-overlay-generator check-x86-drvmod-isa
A20_TEST_GOALS := $(filter-out $(A20_CORE_CHECKS),$(A20_TEST_GOALS))

ifneq ($(strip $(A20_TEST_GOALS)),)
ifneq ($(wildcard $(A20_TESTS_DIR)/suite.mk),)
include $(A20_TESTS_DIR)/suite.mk
else
# Fail explicitly for missing suite targets, without intercepting build checks.
.PHONY: tests-help tests-nightly tests-release check-driver-host check-surface-host full-host-tests check-a20-tests check-smoke-cases check-integration-host
tests-help tests-nightly tests-release check-driver-host check-surface-host full-host-tests check-a20-tests check-smoke-cases check-integration-host:
	@echo "Optional integration suite missing. Run: git submodule update --init tests" >&2
	@exit 2
smoke-% bench-% step%:
	@echo "Optional integration suite missing. Run: git submodule update --init tests" >&2
	@exit 2
endif
endif

# dev-build emits an ISO9660 fixture, but its rule lives in the optional
# suite's gate makefiles. A nested `make dev-build` launched by a harness has
# no test goal in MAKECMDGOALS, so define the rule here when the suite was not
# loaded; exactly one definition exists in either invocation.
ifeq ($(strip $(A20_TEST_GOALS)),)
$(ISOFS_IMG): tools/fs/mkisofs_test.c
	@mkdir -p $(BUILD_DIR) $(TMPDIR)
	$(HOST_CC) $(HOST_CFLAGS) $< -o $(TMPDIR)/a20-mkisofs
	$(TMPDIR)/a20-mkisofs $@
endif
