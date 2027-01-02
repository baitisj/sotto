# Nascosto in C (README.md): a library for the tests, and a WebAssembly module for docs/nascosto-demo.html.
#   make           build/libnascosto.so (cc and libm alone)
#   make wasm      build/nascosto.wasm (clang, wasm-ld and a wasm32-wasi sysroot, as c/wasm)
#   make install   copies it, and the word tables, to docs/
KISS = ../../c/kissfft
DOCS = ../../docs
CC ?= cc
DEFS = -std=gnu99 -Wall -Dkiss_fft_scalar=double -I. -I$(KISS)
CFLAGS ?= -O3 -ffast-math
SRCS = \
  nasc_fft.c \
  nasc_fec.c \
  nasc_tx.c \
  nasc_rx.c \
  nasc_link.c \
  nasc_chan.c \
  nasc_words.c \
  nasc_voice.c \
  $(KISS)/kiss_fft.c

all: build/libnascosto.so

build:
	mkdir -p build

build/libnascosto.so: $(SRCS) nasc.h | build
	$(CC) $(CFLAGS) $(DEFS) -fPIC -shared -o $@ $(SRCS) -lm

CC_WASM ?= clang
WASI_SYSROOT ?=
TARGET = --target=wasm32-wasi $(if $(WASI_SYSROOT),--sysroot=$(WASI_SYSROOT))

wasm: build/nascosto.wasm
build/nascosto.wasm: nasc_wasm.c $(SRCS) nasc.h | build
	$(CC_WASM) $(TARGET) -msimd128 $(CFLAGS) $(DEFS) -mexec-model=reactor -Wl,--gc-sections -Wl,--strip-all \
	  -Wl,-z,stack-size=1048576 -Wl,--initial-memory=33554432 -Wl,--max-memory=1073741824 -o $@ nasc_wasm.c $(SRCS) -lm

install: build/nascosto.wasm
	cp build/nascosto.wasm $(DOCS)/nascosto.wasm
	cp ../c1_phoneme/data/word_tables.npz $(DOCS)/nascosto-words.npz
	cp ../c1_phoneme/data/tables.npz $(DOCS)/nascosto-phones.npz

clean:
	rm -rf build

.PHONY: all wasm install clean
