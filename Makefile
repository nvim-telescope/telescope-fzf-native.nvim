CFLAGS += -Wall -fpic -std=gnu99 -fvisibility=hidden

# All library sources and headers, picked up by wildcard.
SRC := $(wildcard src/*.c)
HDR := $(wildcard src/*.h)

ifeq ($(OS),Windows_NT)
    CC = gcc
    TARGET := libfzf.dll
ifeq (,$(findstring $(MSYSTEM),MSYS UCRT64 CLANG64 CLANGARM64 CLANG32 MINGW64 MINGW32))
	# On Windows, but NOT msys/msys2
    MKD = cmd /C mkdir
    RM = cmd /C rmdir /Q /S
else
    MKD = mkdir -p
    RM = rm -rf
endif
else
    MKD = mkdir -p
    RM = rm -rf
    TARGET := libfzf.so
endif

all: build/$(TARGET)

build/$(TARGET): $(SRC) $(HDR)
	$(MKD) build
	$(CC) -O3 $(CFLAGS) -shared $(SRC) -o build/$(TARGET)

build/test: build/$(TARGET) test/test.c
	$(CC) -Og -ggdb3 $(CFLAGS) test/test.c -o build/test -I./src -L./build -lfzf -lexaminer

.PHONY:
debug: $(SRC) $(HDR)
	$(MKD) build
	$(CC) -Og $(CFLAGS) -Werror -shared $(SRC) -o build/$(TARGET)

# test/harness.c needs no test framework, unlike `make test`. It compiles the
# library sources in, so the sanitizers cover them. ASan and valgrind cannot run
# together, so each gets its own target.
.PHONY: harness harness-valgrind harness-dump
harness: $(SRC) $(HDR) test/harness.c
	$(MKD) build
	$(CC) -Og -ggdb3 $(CFLAGS) -fsanitize=address,undefined \
		-fno-omit-frame-pointer -I./src $(SRC) test/harness.c -o build/harness
	ASAN_OPTIONS=detect_leaks=1 ./build/harness

harness-valgrind: $(SRC) $(HDR) test/harness.c
	$(MKD) build
	$(CC) -Og -ggdb3 $(CFLAGS) -I./src $(SRC) test/harness.c -o build/harness-vg
	valgrind --error-exitcode=1 --leak-check=full --track-origins=yes \
		./build/harness-vg 2000

harness-dump: $(SRC) $(HDR) test/harness.c
	$(MKD) build
	$(CC) -O2 $(CFLAGS) -I./src $(SRC) test/harness.c -o build/harness-dump
	@./build/harness-dump --dump

# Test the scalar fallback used on CPUs without SSE2 or NEON. `harness-nosimd`
# runs the harness on it, and `harness-cmp` checks it matches the SIMD output.
.PHONY: harness-nosimd harness-cmp
harness-nosimd: $(SRC) $(HDR) test/harness.c
	$(MKD) build
	$(CC) -Og -ggdb3 $(CFLAGS) -DFZF_NO_SIMD -fsanitize=address,undefined \
		-fno-omit-frame-pointer -I./src $(SRC) test/harness.c -o build/harness-nosimd
	ASAN_OPTIONS=detect_leaks=1 ./build/harness-nosimd

harness-cmp: $(SRC) $(HDR) test/harness.c
	$(MKD) build
	$(CC) -O2 $(CFLAGS) -I./src $(SRC) test/harness.c -o build/harness-dump
	$(CC) -O2 $(CFLAGS) -DFZF_NO_SIMD -I./src $(SRC) test/harness.c -o build/harness-dump-nosimd
	@./build/harness-dump --dump > build/dump-simd.txt
	@./build/harness-dump-nosimd --dump > build/dump-nosimd.txt
	@diff build/dump-simd.txt build/dump-nosimd.txt \
		&& echo "simd and scalar builds agree"

# test/bench.c compiles the library sources in, so calls skip the PLT. `bench`
# times the current tree. `bench-compare` compares it against the REF revision.
.PHONY: bench bench-compare
REF ?= main
REPS ?= 10
bench: $(SRC) $(HDR) test/bench.c
	$(MKD) build
	$(CC) -O3 $(CFLAGS) -I./src $(SRC) test/bench.c -o build/bench
	@./build/bench --reps 4

bench-compare: test/bench.c test/bench.sh
	@sh test/bench.sh --ref $(REF) --reps $(REPS)

.PHONY: lint format clangdhappy clean test ntest
lint:
	luacheck lua

format:
	clang-format --style=file --dry-run -Werror $(SRC) $(HDR) test/test.c test/harness.c test/bench.c

test: build/test
	@LD_LIBRARY_PATH=${PWD}/build:${PWD}/examiner/build:${LD_LIBRARY_PATH} ./build/test

ntest:
	nvim --headless --noplugin -u test/minrc.vim -c "PlenaryBustedDirectory test/ { minimal_init = './test/minrc.vim' }"

clangdhappy:
	compiledb make

clean:
	$(RM) build
