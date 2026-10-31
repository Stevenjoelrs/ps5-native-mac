# difftest — differential-testing harness for the x86-64 -> arm64 recompiler.
#
#   make corpus     regenerate corpus/ (needs x86_64-linux-gnu binutils)
#   make runner     build the x86-64 reference runner (static, x86-64)
#   make golden     run the corpus on x86 and write golden/*.jsonl
#   make litmus     build + run the TSO litmus tests on x86 and check them
#   make fixture    build the arm64 ABI self-test (hand-written arm64 backend)
#   make check      golden self-consistency + reference-model review + fixture
#   make toolchain  install cross binutils/gcc + qemu-user (sandbox packages are not persistent)
#
# On an x86-64 Linux host set X86_EXEC= (empty) to run natively; on this
# aarch64 sandbox the reference runner executes under qemu-x86_64 -cpu max.

CROSS    ?= x86_64-linux-gnu-
X86_CC   ?= $(CROSS)gcc
X86_EXEC ?= qemu-x86_64 -cpu max
CC       ?= cc
PY       ?= python3

RUNNER_SRC = runner/dt_driver.c runner/dt_corpus.c runner/backend_x86_64.c runner/backend_x86_64.S
LINK_DTCODE = -Wl,--section-start=.dtcode=0x600000000

.PHONY: all corpus runner golden litmus fixture check clean toolchain

toolchain:
	sh tools/setup_toolchain.sh

all: golden litmus check

corpus/corpus.dtbin corpus/snippets.o: gen/*.py tools/dtlib.py
	$(PY) gen/gen_corpus.py

corpus: corpus/corpus.dtbin

build/dt_runner_x86: $(RUNNER_SRC) runner/dt_corpus.h abi/difftest_abi.h corpus/snippets.o
	@mkdir -p build
	$(X86_CC) -O2 -g -static -std=gnu11 -Wall -Wextra -o $@ $(RUNNER_SRC) corpus/snippets.o $(LINK_DTCODE)

runner: build/dt_runner_x86

build/golden.dtres: build/dt_runner_x86 corpus/corpus.dtbin
	$(X86_EXEC) build/dt_runner_x86 corpus/corpus.dtbin $@

golden: build/golden.dtres
	$(PY) tools/dt_golden.py build/golden.dtres corpus golden golden/corrections.json

litmus:
	$(MAKE) -C litmus X86_CC="$(X86_CC)" X86_EXEC="$(X86_EXEC)" PY="$(PY)" run

fixture:
	$(MAKE) -C fixtures CC="$(CC)" PY="$(PY)" run

check:
	$(PY) tools/dt_validate_golden.py corpus golden
	$(PY) tools/refmodel.py corpus golden
	$(MAKE) fixture

clean:
	rm -rf build
