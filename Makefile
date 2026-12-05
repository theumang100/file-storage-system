# File storage system. Variants land in build/<variant>/.
# GNU make's built-in CC is cc. This project is built with GCC so -pg and the
# distro ASan/TSan runtimes match the compiler. `make CC=clang` still overrides.
CC := gcc

COMMON := -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 \
	-Wall -Wextra -Wpedantic -Werror -Wshadow -Wstrict-prototypes \
	-Wmissing-prototypes -pthread -Iinclude -Isrc

CFLAGS_debug := $(COMMON) -O0 -g
CFLAGS_release := $(COMMON) -O2 -DNDEBUG
CFLAGS_profile := $(COMMON) -O2 -g -pg -no-pie -fno-omit-frame-pointer
CFLAGS_asan := $(COMMON) -O1 -g -fsanitize=address -fno-omit-frame-pointer
CFLAGS_tsan := $(COMMON) -O1 -g -fsanitize=thread -fno-omit-frame-pointer

LDFLAGS_debug := -pthread
LDFLAGS_release := -pthread
LDFLAGS_profile := -pthread -pg -no-pie
LDFLAGS_asan := -pthread -fsanitize=address
LDFLAGS_tsan := -pthread -fsanitize=thread

.PHONY: all debug release profile test test-asan test-tsan clean

all: debug

debug: build/debug/fss build/debug/fss-bench build/debug/test_unit build/debug/test_stress build/debug/example

release: build/release/fss build/release/fss-bench build/release/example

profile: build/profile/fss build/profile/fss-bench

test: build/debug/test_unit build/debug/test_stress
	./build/debug/test_unit
	./build/debug/test_stress

test-asan: build/asan/test_unit build/asan/test_stress
	./build/asan/test_unit
	./build/asan/test_stress

test-tsan: build/tsan/test_unit build/tsan/test_stress
	./build/tsan/test_unit
	./build/tsan/test_stress

clean:
	rm -rf build

define RULES
$(1)/crc32.o: src/crc32.c include/fss.h src/internal.h
	@mkdir -p $(1)
	$$(CC) $(2) -c src/crc32.c -o $$@

$(1)/dev.o: src/dev.c include/fss.h src/internal.h
	@mkdir -p $(1)
	$$(CC) $(2) -c src/dev.c -o $$@

$(1)/cache.o: src/cache.c include/fss.h src/internal.h
	@mkdir -p $(1)
	$$(CC) $(2) -c src/cache.c -o $$@

$(1)/fs.o: src/fs.c include/fss.h src/internal.h
	@mkdir -p $(1)
	$$(CC) $(2) -c src/fs.c -o $$@

$(1)/cli.o: src/cli.c include/fss.h
	@mkdir -p $(1)
	$$(CC) $(2) -c src/cli.c -o $$@

$(1)/bench.o: src/bench.c include/fss.h
	@mkdir -p $(1)
	$$(CC) $(2) -c src/bench.c -o $$@

$(1)/test_unit.o: tests/test_unit.c include/fss.h
	@mkdir -p $(1)
	$$(CC) $(2) -c tests/test_unit.c -o $$@

$(1)/test_stress.o: tests/test_stress.c include/fss.h
	@mkdir -p $(1)
	$$(CC) $(2) -c tests/test_stress.c -o $$@

$(1)/example.o: examples/basic.c include/fss.h
	@mkdir -p $(1)
	$$(CC) $(2) -c examples/basic.c -o $$@

$(1)/libfss.a: $(1)/crc32.o $(1)/dev.o $(1)/cache.o $(1)/fs.o
	ar rcs $$@ $$^

$(1)/fss: $(1)/cli.o $(1)/libfss.a
	$$(CC) $(2) -o $$@ $(1)/cli.o $(1)/libfss.a $(3)

$(1)/fss-bench: $(1)/bench.o $(1)/libfss.a
	$$(CC) $(2) -o $$@ $(1)/bench.o $(1)/libfss.a $(3)

$(1)/test_unit: $(1)/test_unit.o $(1)/libfss.a
	$$(CC) $(2) -o $$@ $(1)/test_unit.o $(1)/libfss.a $(3)

$(1)/test_stress: $(1)/test_stress.o $(1)/libfss.a
	$$(CC) $(2) -o $$@ $(1)/test_stress.o $(1)/libfss.a $(3)

$(1)/example: $(1)/example.o $(1)/libfss.a
	$$(CC) $(2) -o $$@ $(1)/example.o $(1)/libfss.a $(3)
endef

$(eval $(call RULES,build/debug,$(CFLAGS_debug),$(LDFLAGS_debug)))
$(eval $(call RULES,build/release,$(CFLAGS_release),$(LDFLAGS_release)))
$(eval $(call RULES,build/profile,$(CFLAGS_profile),$(LDFLAGS_profile)))
$(eval $(call RULES,build/asan,$(CFLAGS_asan),$(LDFLAGS_asan)))
$(eval $(call RULES,build/tsan,$(CFLAGS_tsan),$(LDFLAGS_tsan)))
