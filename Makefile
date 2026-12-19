CC      ?= gcc
PREFIX  ?= /usr/local
USE_SYSTEM_TREESITTER ?= 0
CFLAGS  := -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread -MMD -MP -Isrc
TS_CFLAGS := -std=c11 -O2 -D_POSIX_C_SOURCE=200112L -D_DEFAULT_SOURCE -w -Ithird_party/tree-sitter/include -Ithird_party/tree-sitter/src -Ithird_party/tree-sitter-c/src
LDFLAGS := -lm -pthread

ifeq ($(USE_SYSTEM_TREESITTER),1)
TS_OBJS :=
LDFLAGS += -ltree-sitter -ltree-sitter-c -ltree-sitter-cpp -ltree-sitter-python -ltree-sitter-typescript -ltree-sitter-tsx -ltree-sitter-rust -ltree-sitter-go
else
CFLAGS += -Ithird_party/tree-sitter/include
TS_SRCS := \
	third_party/tree-sitter/src/lib.c \
	third_party/tree-sitter-c/src/parser.c \
	third_party/tree-sitter-cpp/src/parser.c \
	third_party/tree-sitter-cpp/src/scanner.c \
	third_party/tree-sitter-python/src/parser.c \
	third_party/tree-sitter-python/src/scanner.c \
	third_party/tree-sitter-typescript/typescript/src/parser.c \
	third_party/tree-sitter-typescript/typescript/src/scanner.c \
	third_party/tree-sitter-typescript/tsx/src/parser.c \
	third_party/tree-sitter-typescript/tsx/src/scanner.c \
	third_party/tree-sitter-rust/src/parser.c \
	third_party/tree-sitter-rust/src/scanner.c \
	third_party/tree-sitter-go/src/parser.c
TS_OBJS := $(TS_SRCS:.c=.o)
endif

CORE_SRCS := src/extract.c src/builder.c src/query.c src/json.c
CORE_OBJS := $(CORE_SRCS:.c=.o)
DEPS      := $(CORE_OBJS:.o=.d) src/main.d tests/test_main.d

.PHONY: all clean test install uninstall dist

all: treeholic

third_party/%.o: third_party/%.c
	$(CC) $(TS_CFLAGS) -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

treeholic: $(CORE_OBJS) $(TS_OBJS) src/main.o
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

test_runner: $(CORE_OBJS) $(TS_OBJS) tests/test_main.o
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

test: test_runner
	./test_runner

install: treeholic
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 treeholic $(DESTDIR)$(PREFIX)/bin/treeholic

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/treeholic

dist: treeholic
	tar -czf treeholic-$$(uname -s)-$$(uname -m).tar.gz treeholic README.md LICENSE

clean:
	rm -f src/*.o src/*.d tests/*.o tests/*.d $(TS_OBJS) treeholic test_runner

-include $(DEPS)
