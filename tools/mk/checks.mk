HOST_CC ?= cc
HOST_CFLAGS ?= -std=gnu99 -O2 -Wall -Wextra

include tools/mk/manifests.mk

.PHONY: check check-honesty-policy check-security-host test-doc-tools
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
	$(PYTHON) -m unittest discover -s tools/docs/tests
