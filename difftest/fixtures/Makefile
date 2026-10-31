# Harness self-test on the arm64 host (native here; on an x86 host use
#   make CC=aarch64-linux-gnu-gcc EXEC="qemu-aarch64 -L /usr/aarch64-linux-gnu").
CC   ?= cc
PY   ?= python3
EXEC ?=
PREFIX = alu.add.rr64,alu.sub.rr64,alu.xor.rr64,alu.and.rr64,alu.or.rr64,alu.add.same64,alu.sub.same64,alu.xor.same64

.PHONY: run
build/dt_selftest: backend_selftest.c ../runner/dt_driver.c ../runner/dt_corpus.c ../runner/dt_corpus.h ../abi/difftest_abi.h
	@mkdir -p build
	$(CC) -O2 -std=gnu11 -Wall -Wextra -o $@ backend_selftest.c ../runner/dt_driver.c ../runner/dt_corpus.c

run: build/dt_selftest
	$(EXEC) build/dt_selftest ../corpus/corpus.dtbin build/selftest.dtres --prefix $(PREFIX)
	$(PY) ../tools/dt_compare.py build/selftest.dtres --prefix $(PREFIX)
	@echo "--- negative check: injected OF bug must be detected ---"
	DT_SELFTEST_BUG=1 $(EXEC) build/dt_selftest ../corpus/corpus.dtbin build/selftest_bug.dtres --prefix $(PREFIX)
	@if $(PY) ../tools/dt_compare.py build/selftest_bug.dtres --prefix $(PREFIX) --show 2; then \
	    echo "SELFTEST FAILED: comparator missed the injected bug"; exit 1; \
	else echo "negative check OK: comparator reported the injected bug"; fi

# Litmus self-test: TSO-correct arm64 mapping must pass, the barrier-less
# ("naive") mapping must be caught (needs a weakly ordered arm64 core).
.PHONY: litmus
build/dt_litmus_arm64: litmus_arm64_backend.c ../litmus/dt_litmus.c ../runner/dt_corpus.c
	@mkdir -p build
	$(CC) -O2 -std=gnu11 -pthread -Wall -o $@ litmus_arm64_backend.c ../litmus/dt_litmus.c ../runner/dt_corpus.c

litmus: build/dt_litmus_arm64
	$(MAKE) -C ../litmus gen
	for t in MP SB+mfences; do \
	  env -u DT_NAIVE $(EXEC) build/dt_litmus_arm64 ../litmus/build/litmus.dtbin ../litmus/build/litmus_spec.txt 300000 build/tso_$$t.json $$t && \
	  $(PY) ../litmus/check_litmus.py build/tso_$$t.json || exit 1; \
	  DT_NAIVE=1 $(EXEC) build/dt_litmus_arm64 ../litmus/build/litmus.dtbin ../litmus/build/litmus_spec.txt 300000 build/naive_$$t.json $$t; \
	  if $(PY) ../litmus/check_litmus.py build/naive_$$t.json; then echo "note: naive $$t not caught this run (timing)"; \
	  else echo "negative check OK: missing barrier detected in $$t"; fi; \
	done
