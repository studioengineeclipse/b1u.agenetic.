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
                      src/motion/*.c src/audio/*.c src/quantum/*.c src/serve/*.c src/game/*.c src/engine/*.c src/paint/*.c src/synth/*.c src/svg/*.c src/nn/*.c \
                      src/ffi/*.c)
OBJ_LIB := $(SRC_LIB:%.c=build/%.o)
DEPS    := $(OBJ_LIB:.o=.d)

all: bin/b1u bin/b1u-test bin/b1u-game-demo

build/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

# the weights that go into the library
build/src/nn/enlarge_pack.o build/pic/src/nn/enlarge_pack.o: src/nn/realesr-animevideov3.b1w
build/src/nn/flow_pack.o build/pic/src/nn/flow_pack.o: src/nn/rife-4.25.b1w

build/libb1u.a: $(OBJ_LIB)
	@mkdir -p build
	ar rcs $@ $^

bin/b1u: build/src/cli/main.o build/libb1u.a
	@mkdir -p bin
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

bin/b1u-test: build/tests/test_main.o build/tests/test_carry.o build/libb1u.a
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

# foreign bindings over the flat C ABI (include/b1u/ffi.h) of build/libb1u.so, and the Kotlin
# layer over the Java binding. Each is tested against the CLI: same stills, scenes, corpus
# synthesis and whole videos, a corpus shared across threads, the CLI's own option errors.
DOTNET  ?= dotnet
SWIFTC  ?= swiftc
KOTLINC ?= kotlinc
LIBSO   := $(abspath build/libb1u.so)

csharp-test: build/libb1u.so bin/b1u
	DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 $(DOTNET) build bindings/csharp/test --artifacts-path build/csharp -v q -nologo
	B1U_LIB=$(LIBSO) $(DOTNET) build/csharp/bin/B1UTest/debug/B1UTest.dll bin/b1u $(B1U_TMP)

dart-test: build/libb1u.so bin/b1u
	B1U_LIB=$(LIBSO) dart run bindings/dart/test/b1u_test.dart bin/b1u $(B1U_TMP)

build/swift/libB1U.so: bindings/swift/Sources/B1U/B1U.swift include/b1u/ffi.h build/libb1u.so
	@mkdir -p build/swift
	$(SWIFTC) -swift-version 6 -O -parse-as-library -module-name B1U -emit-library -emit-module \
	    -emit-module-path build/swift/B1U.swiftmodule -I bindings/swift/Sources/CB1U -L build -lb1u $< -o $@

build/swift/b1u-swift-test: bindings/swift/Tests/B1UTest/main.swift build/swift/libB1U.so
	$(SWIFTC) -swift-version 6 -O -I build/swift -I bindings/swift/Sources/CB1U -I bindings/swift/Tests/CZlib \
	    -L build/swift -lB1U -L build -lb1u -Xlinker -rpath -Xlinker $(abspath build/swift) \
	    -Xlinker -rpath -Xlinker $(abspath build) $< -o $@

swift-test: build/swift/b1u-swift-test bin/b1u
	./build/swift/b1u-swift-test bin/b1u $(B1U_TMP)

build/kotlin/b1u-kotlin-test.jar: bindings/kotlin/src/B1U.kt bindings/kotlin/test/B1UTest.kt build/java/B1UTest.class
	@mkdir -p build/kotlin
	$(KOTLINC) -jvm-target 17 -Werror -cp build/java bindings/kotlin/src/B1U.kt bindings/kotlin/test/B1UTest.kt \
	    -include-runtime -d $@

kotlin-test: build/kotlin/b1u-kotlin-test.jar build/libb1u_jni.so bin/b1u
	java -cp build/java:$< -Db1u.jni=build/libb1u_jni.so B1UTestKt bin/b1u $(B1U_TMP)

bindings-test:
	@if command -v $(DOTNET) >/dev/null 2>&1; then $(MAKE) --no-print-directory csharp-test; else echo "(no .NET SDK: C# binding test skipped)"; fi
	@if command -v dart >/dev/null 2>&1; then $(MAKE) --no-print-directory dart-test; else echo "(no Dart SDK: Dart binding test skipped)"; fi
	@if command -v $(SWIFTC) >/dev/null 2>&1; then $(MAKE) --no-print-directory swift-test; else echo "(no Swift toolchain: Swift binding test skipped)"; fi
	@if command -v $(KOTLINC) >/dev/null 2>&1 && command -v javac >/dev/null 2>&1; then $(MAKE) --no-print-directory kotlin-test; else echo "(no Kotlin compiler or JDK: Kotlin test skipped)"; fi

test: bin/b1u-test bin/b1u
	./bin/b1u-test
	./tests/integration.sh
	@if command -v python3 >/dev/null 2>&1; then python3 tools/usvg/test_vectorize.py; else echo "(no python3: vectorize sidecar test skipped)"; fi
	@if command -v $(CXX) >/dev/null 2>&1; then $(MAKE) --no-print-directory cpp-test; else echo "(no C++ compiler: C++ SDK test skipped)"; fi
	@if command -v javac >/dev/null 2>&1 && command -v java >/dev/null 2>&1; then $(MAKE) --no-print-directory java-test; else echo "(no JDK: Java binding test skipped)"; fi
	@$(MAKE) --no-print-directory bindings-test

# evaluation gate: renders measured against tools/eval/baseline.json (needs python3, numpy,
# Pillow). Cases on private corpora run when B1U_EVAL_CORPORA points at them, else SKIPPED.
eval: bin/b1u
	python3 tools/eval/b1u_eval.py check

clean:
	rm -rf build bin

.PHONY: all test clean eval cpp-test shared java-test csharp-test dart-test swift-test kotlin-test bindings-test
-include $(DEPS) $(OBJ_PIC:.o=.d) build/src/cli/main.d build/tests/test_main.d build/tests/test_carry.d build/examples/game/game_demo.d
