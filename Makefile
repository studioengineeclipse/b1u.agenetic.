# B1U — build with `make`. Requires only a C11 compiler, libc, libm and pthreads.
CC      ?= cc
# Native vector width (AVX2/AVX-512 where present) is the default; `make PORTABLE=1` builds
# for the baseline ISA. Both give bit-identical pixels: floating-point contraction is off,
# so no compiler may fuse a*b+c into an FMA and change a rounding.
ifeq ($(PORTABLE),1)
ARCH    ?=
else
ARCH    ?= -march=native
endif
OPT     ?= -O3
CFLAGS  ?= $(OPT) $(ARCH) -std=c11 -ffp-contract=off -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers -Wno-misleading-indentation -Wno-format-truncation -fno-strict-aliasing
CFLAGS  += -Iinclude -D_DEFAULT_SOURCE
LDLIBS  += -lm -lpthread

SRC_LIB := $(wildcard src/core/*.c src/fabric/*.c src/codec/*.c src/sem/*.c src/render/*.c \
                      src/motion/*.c src/audio/*.c src/quantum/*.c src/serve/*.c src/game/*.c src/engine/*.c src/paint/*.c src/synth/*.c \
                      src/ffi/*.c)
OBJ_LIB := $(SRC_LIB:%.c=build/%.o)
DEPS    := $(OBJ_LIB:.o=.d)

all: bin/b1u bin/b1u-test bin/b1u-game-demo

build/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

build/libb1u.a: $(OBJ_LIB)
	@mkdir -p build
	ar rcs $@ $^

bin/b1u: build/src/cli/main.o build/libb1u.a
	@mkdir -p bin
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

bin/b1u-test: build/tests/test_main.o build/libb1u.a
	@mkdir -p bin
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

bin/b1u-game-demo: build/examples/game/game_demo.o build/libb1u.a
	@mkdir -p bin
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

# C++ SDK (include/b1u/b1u.hpp) and its tests; `make test` runs them when a C++ compiler exists
CXXFLAGS ?= $(OPT) $(ARCH) -std=c++17 -ffp-contract=off -Wall -Wextra -Wno-unused-parameter
bin/b1u-cpp-test: tests/cpp/test_sdk.cpp include/b1u/b1u.hpp build/libb1u.a
	@mkdir -p bin
	$(CXX) $(CXXFLAGS) -Iinclude $< build/libb1u.a -o $@ $(LDLIBS)

cpp-test: bin/b1u-cpp-test
	./bin/b1u-cpp-test

# position-independent build of the library: build/libb1u.so for FFI users (`make shared`),
# and the JNI library of the Java binding (bindings/java), which links the same objects
OBJ_PIC := $(SRC_LIB:%.c=build/pic/%.o)
build/pic/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fPIC -MMD -MP -c $< -o $@

build/libb1u.so: $(OBJ_PIC)
	$(CC) $(CFLAGS) -shared $^ -o $@ $(LDLIBS)

shared: build/libb1u.so

JAVA_HOME ?= $(patsubst %/bin/javac,%,$(realpath $(shell command -v javac 2>/dev/null)))
JAVA_SRC  := $(wildcard bindings/java/src/b1u/*.java) bindings/java/test/B1UTest.java
B1U_TMP   ?= $(or $(TMPDIR),/tmp)
build/libb1u_jni.so: bindings/java/native/b1u_jni.c $(OBJ_PIC)
	$(CC) $(CFLAGS) -fPIC -shared -I$(JAVA_HOME)/include -I$(JAVA_HOME)/include/linux $^ -o $@ $(LDLIBS)

build/java/B1UTest.class: $(JAVA_SRC)
	@mkdir -p build/java
	javac --release 16 -Xlint:all -Werror -d build/java $(JAVA_SRC)

# the Java binding against the CLI: same pixels, 8 threads over one shared corpus
java-test: build/libb1u_jni.so build/java/B1UTest.class bin/b1u
	java -cp build/java -Db1u.jni=build/libb1u_jni.so B1UTest bin/b1u $(B1U_TMP)

test: bin/b1u-test bin/b1u
	./bin/b1u-test
	./tests/integration.sh
	@if command -v $(CXX) >/dev/null 2>&1; then $(MAKE) --no-print-directory cpp-test; else echo "(no C++ compiler: C++ SDK test skipped)"; fi
	@if command -v javac >/dev/null 2>&1 && command -v java >/dev/null 2>&1; then $(MAKE) --no-print-directory java-test; else echo "(no JDK: Java binding test skipped)"; fi

# evaluation gate: renders measured against tools/eval/baseline.json (needs python3, numpy,
# Pillow). Cases on private corpora run when B1U_EVAL_CORPORA points at them, else SKIPPED.
eval: bin/b1u
	python3 tools/eval/b1u_eval.py check

clean:
	rm -rf build bin

.PHONY: all test clean eval cpp-test shared java-test
-include $(DEPS) $(OBJ_PIC:.o=.d) build/src/cli/main.d build/tests/test_main.d build/examples/game/game_demo.d
