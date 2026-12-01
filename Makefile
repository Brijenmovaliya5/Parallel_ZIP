# Makefile for pzip - parallel RLE compressor
#
#   make            build ./pzip, ./wzip (reference), ./unzip (decompressor)
#   make test       unit tests + end-to-end tests (generates tests/data first)
#   make valgrind   run pzip under valgrind memcheck (leaks / bad accesses)
#   make tsan       build with ThreadSanitizer and run tests (data races)
#   make asan       build with AddressSanitizer + UBSan and run tests
#   make bench      time wzip vs pzip with 1, 2, 4, 8, ... threads
#   make clean      remove build outputs (distclean also removes test data)

CC       = gcc
CFLAGS   = -std=gnu11 -Wall -Wextra -O2 -g -pthread -Iinclude
# -MMD -MP: auto-generate header dependencies (build/*.d)
DEPFLAGS = -MMD -MP
LDFLAGS  = -pthread

SRCS = src/main.c src/queue.c src/threadpool.c src/rle.c src/archive.c
OBJS = $(SRCS:src/%.c=build/%.o)
HDRS = $(wildcard include/*.h)
BINS = pzip wzip unzip

# Sanitizer builds use their own flags and binary names so they never mix
# with the optimised objects.
SAN_CFLAGS = -std=gnu11 -Wall -Wextra -O1 -g -fno-omit-frame-pointer -pthread -Iinclude
TSAN_FLAGS = $(SAN_CFLAGS) -fsanitize=thread
ASAN_FLAGS = $(SAN_CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all

VALGRIND ?= valgrind
VG = $(VALGRIND) -q --leak-check=full --show-leak-kinds=all \
     --errors-for-leak-kinds=all --error-exitcode=99
D  = tests/data

.PHONY: all clean distclean test unit data data-small valgrind tsan asan bench

all: $(BINS)

# ---- main program ---------------------------------------------------------
pzip: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

build/%.o: src/%.c | build
	$(CC) $(CFLAGS) $(DEPFLAGS) -c -o $@ $<

build:
	mkdir -p build

# ---- reference tools (share no code with pzip; unzip only includes the
#      archive format constants from include/archive.h) ----------------------
wzip: tools/wzip.c
	$(CC) $(CFLAGS) -o $@ $<

unzip: tools/unzip.c include/archive.h
	$(CC) $(CFLAGS) -o $@ $<

# ---- unit tests -------------------------------------------------------------
build/test_queue: tests/test_queue.c build/queue.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

build/test_rle: tests/test_rle.c build/rle.o
	$(CC) $(CFLAGS) -o $@ $^

unit: build/test_rle build/test_queue
	./build/test_rle
	./build/test_queue

# ---- end-to-end tests -------------------------------------------------------
data:
	tests/gen_data.sh

data-small:
	tests/gen_data.sh --quick

test: all unit
	tests/run_tests.sh

# ---- valgrind memcheck ------------------------------------------------------
# Each line must exit 0 (or 1 for the deliberate error cases); valgrind exits
# with 99 if it finds any error or any leaked byte.
valgrind: all data-small
	@echo "== valgrind: several files, default chunks"
	$(VG) ./pzip $(D)/small.txt $(D)/random.bin $(D)/empty.txt $(D)/runs.bin > /dev/null
	@echo "== valgrind: tiny chunks (PZIP_CHUNK=7), boundary merging across files"
	PZIP_CHUNK=7 PZIP_THREADS=4 $(VG) ./pzip $(D)/split_a.txt $(D)/split_b.txt \
	    $(D)/empty.txt $(D)/split_c.txt $(D)/split_d.txt $(D)/source.txt > /dev/null
	@echo "== valgrind: one thread, odd chunk size"
	PZIP_CHUNK=1000 $(VG) ./pzip -t 1 $(D)/short_runs.bin > /dev/null
	@echo "== valgrind: archive mode (-r) on a folder, tiny chunks"
	PZIP_CHUNK=7 PZIP_THREADS=4 $(VG) ./pzip -r $(D) > /dev/null
	@echo "== valgrind: only empty files"
	$(VG) ./pzip $(D)/empty.txt $(D)/empty2.txt > /dev/null
	@echo "== valgrind: missing file (expect exit status 1, no leaks)"
	$(VG) ./pzip $(D)/small.txt /nonexistent/file > /dev/null; test $$? -eq 1
	@echo "== valgrind: no arguments (expect exit status 1, no leaks)"
	$(VG) ./pzip > /dev/null; test $$? -eq 1
	@echo "valgrind: no errors, no leaks"

# ---- ThreadSanitizer --------------------------------------------------------
pzip-tsan: $(SRCS) $(HDRS)
	$(CC) $(TSAN_FLAGS) -o $@ $(SRCS)

build/test_queue-tsan: tests/test_queue.c src/queue.c $(HDRS) | build
	$(CC) $(TSAN_FLAGS) -o $@ tests/test_queue.c src/queue.c

tsan: pzip-tsan wzip unzip build/test_queue-tsan
	TSAN_OPTIONS="halt_on_error=1 exitcode=66" ./build/test_queue-tsan
	TSAN_OPTIONS="halt_on_error=1 exitcode=66" PZIP=./pzip-tsan tests/run_tests.sh --quick

# ---- AddressSanitizer + UndefinedBehaviorSanitizer ---------------------------
pzip-asan: $(SRCS) $(HDRS)
	$(CC) $(ASAN_FLAGS) -o $@ $(SRCS)

asan: pzip-asan wzip unzip
	ASAN_OPTIONS="detect_leaks=1" PZIP=./pzip-asan tests/run_tests.sh --quick

# ---- benchmark ----------------------------------------------------------------
bench: all data
	tests/bench.sh

clean:
	rm -rf build $(BINS) pzip-tsan pzip-asan

distclean: clean
	rm -rf $(D)

-include $(OBJS:.o=.d)
