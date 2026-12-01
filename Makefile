# B1U — build with `make`. Requires only a C11 compiler, libc, libm and pthreads.
CC      ?= cc
OPT     ?= -O3
CFLAGS  ?= $(OPT) -std=c11 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers -Wno-misleading-indentation -Wno-format-truncation -fno-strict-aliasing
CFLAGS  += -Iinclude -D_DEFAULT_SOURCE
LDLIBS  += -lm -lpthread

SRC_LIB := $(wildcard src/core/*.c src/fabric/*.c src/codec/*.c src/sem/*.c src/render/*.c \
                      src/motion/*.c src/audio/*.c src/quantum/*.c src/serve/*.c src/game/*.c src/engine/*.c src/paint/*.c)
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

test: bin/b1u-test bin/b1u
	./bin/b1u-test
	./tests/integration.sh

clean:
	rm -rf build bin

.PHONY: all test clean
-include $(DEPS) build/src/cli/main.d build/tests/test_main.d build/examples/game/game_demo.d
