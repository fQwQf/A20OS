# Bounded, host-only tests. No QEMU, Rust, downloads or cross compiler.
HOST_CC ?= cc
HOST_CFLAGS ?= -std=gnu99 -O2 -Wall -Wextra
SELFTEST_NAMES := drm_geom_test ntfs_format_test x86_syscall_args_test test_clx_frame test_clx_uart
SELFTEST_BINS := $(addprefix $(TMPDIR)/selftests/,$(SELFTEST_NAMES))

include tools/mk/manifests.mk

.PHONY: test host-tests check check-honesty-policy check-security-host test-doc-tools
test host-tests: $(SELFTEST_BINS)
	@set -e; for binary in $(SELFTEST_BINS); do "$$binary"; done
	@$(PYTHON) -m unittest selftests.test_elf_load_span
	@echo 'selftests: PASS'

# Header dependencies matter: a changed production codec must rebuild its test.
$(TMPDIR)/selftests/%: selftests/%.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -MMD -MP -Ikernel/include -Ikernel $< -o $@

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
