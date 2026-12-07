# Convenience wrapper; CMake is the primary build. Plain `make` builds
# ./build/extract with the system C compiler and no dependencies.
CC      ?= cc
CFLAGS  ?= -O2
WARN    := -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes
CPPFLAGS += -Iinclude
SRC     := $(wildcard src/util/*.c src/core/*.c src/parsers/*.c src/serializers/*.c src/tokenizer/*.c)
OBJ     := $(SRC:%.c=build/obj/%.o)

all: build/extract

build/obj/%.o: %.c $(wildcard include/extract/*.h src/parsers/*.h src/serializers/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) -c $< -o $@

build/libextractcore.a: $(OBJ)
	ar rcs $@ $^

build/extract: src/cli/main.c build/libextractcore.a
	$(CC) $(CPPFLAGS) $(WARN) -D_POSIX_C_SOURCE=200809L $(CFLAGS) $< build/libextractcore.a -o $@ $(LDFLAGS) -lm

build/unit_tests: test/unit/test_main.c build/libextractcore.a
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) $< build/libextractcore.a -o $@ $(LDFLAGS) -lm

check: build/extract build/unit_tests
	./build/unit_tests
	sh test/golden.sh ./build/extract
	sh test/cli.sh ./build/extract

clean:
	rm -rf build

.PHONY: all check clean
