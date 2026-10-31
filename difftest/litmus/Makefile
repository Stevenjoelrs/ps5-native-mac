CROSS    ?= x86_64-linux-gnu-
X86_CC   ?= $(CROSS)gcc
X86_EXEC ?= qemu-x86_64 -cpu max
PY       ?= python3
ITERS    ?= 20000

SRC = dt_litmus.c ../runner/dt_corpus.c ../runner/backend_x86_64.c ../runner/backend_x86_64.S

.PHONY: gen run
build/litmus.dtbin build/litmus.o: gen_litmus.py tso_model.py ../gen/*.py ../tools/dtlib.py
	$(PY) gen_litmus.py

gen: build/litmus.dtbin

build/dt_litmus_x86: $(SRC) build/litmus.o
	$(X86_CC) -O2 -static -std=gnu11 -pthread -Wall -o $@ $(SRC) build/litmus.o -Wl,--section-start=.dtcode=0x600000000

run: build/dt_litmus_x86
	$(X86_EXEC) build/dt_litmus_x86 build/litmus.dtbin build/litmus_spec.txt $(ITERS) build/litmus_x86.json
	$(PY) check_litmus.py build/litmus_x86.json
