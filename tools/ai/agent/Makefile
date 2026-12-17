# SPDX-License-Identifier: GPL-3.0-or-later
# Makefile - makefile input file for the ai agent.

PROGRAM = ai
TARGET = ai
DEST ?= /usr/local/bin
VERSION_HEADER = version.h

# The Tiny Lisp interpreter is a self-contained copy of the MicroEMACS
# interpreter, so this directory builds and packages on its own. The
# copies start identical but belong to their embeddings and may diverge
# when one needs a feature the other does not. -DAI selects the 4 KiB
# host-result buffer tinylisp.h sizes for AI-capable embeddings.

# Objects comprising the agent. One binary holds the backend, the
# ncurses TUI, and the editor, so every toolchain links ncursesw.

OBJ := \
	ai.o \
	main.o \
	tui.o \
	execpath.o \
	cJSON.o \
	utf.o \
	cli.o \
	editor.o \
	export.o \
	dispatch.o \
	request.o \
	tool.o \
	skill.o \
	memory.o \
	msg.o \
	tasks.o \
	toolcall.o \
	landlock.o \
	config.o \
	util.o \
	json.o \
	jobs.o \
	session.o \
	prompt.o \
	run.o \
	state.o \
	steering.o \
	transport.o \
	lisp.o \
	tinylisp.o

HEADERS = def.h cli.h execpath.h editor.h export.h dispatch.h tool.h toolcall.h skill.h memory.h msg.h \
	landlock.h config.h util.h json.h jobs.h prompt.h run.h session.h state.h \
	steering.h transport.h tasks.h lisp.h

# Compiler, linker, and their flags. DEBUG keeps the static link and
# the hardening flags but swaps -Os for -g -O0 and drops the link-time
# strip, so gdb sees symbols on the same shape of binary the publish
# build ships.

DEBUG ?= no
CFLAGS ?= -std=c11 -pipe -Wall -Wextra -Werror
CFLAGS += -D_FORTIFY_SOURCE=2
LDFLAGS ?= -static -s
LDFLAGS += -Wl,-z,relro,-z,now,-z,noexecstack
# Static glibc warns as soon as the program references getaddrinfo: its
# resolver dlopen()s NSS modules (libnss_*, libresolv, nscd) at runtime from
# the glibc version used at link time, which a static binary cannot honor.
# That caveat is inherent to static glibc rather than a defect here, and it
# is the only linker warning this project's static link raises, so silence
# ld warnings for static links only. The dynamic fallback and the musl
# publish build (Docker) have no such note and keep full ld diagnostics.
ifneq (,$(findstring -static,$(LDFLAGS)))
LDFLAGS += -Wl,-w
endif
LDLIBS += -lpthread
CFLAGS += $(shell pkg-config --cflags ncursesw)
LDLIBS += $(shell pkg-config --libs ncursesw)

ifeq ($(DEBUG), yes)
CFLAGS := -g -O0 $(CFLAGS)
LDFLAGS := $(filter-out -s,$(LDFLAGS))
else
CFLAGS := -Os $(CFLAGS)
endif

BUILD_FLAGS = $(CC) $(CFLAGS) $(LDFLAGS) $(LDLIBS)
BUILD_FLAGS_FILE = .build-flags

# The \# escape keeps make from treating the include as a comment.
# Headers alone do not guarantee the static archives exist, so the
# static probe links a full program.
NCURSES_PROBE = printf '%s\n' '\#include <ncurses.h>' 'int main(void) { return 0; }' | \
                  $(1) -x c -o /dev/null - >/dev/null 2>&1
STATIC_LINK_PROBE = printf '%s\n' '\#include <ncurses.h>' 'int main(void) { return 0; }' | \
                      $(1) -x c $(LDFLAGS) -o /dev/null - $(LDLIBS) >/dev/null 2>&1

# How to build a release. The publish build runs inside Docker with
# INSIDE_DOCKER set; on a host it links statically when cc can, and
# otherwise falls back to a dynamically linked binary.

release:
	@if [ -n "$$INSIDE_DOCKER" ]; then \
		$(MAKE) clean; \
		$(MAKE) all; \
	elif $(call STATIC_LINK_PROBE,$(CC)); then \
		$(MAKE) clean; \
		$(MAKE) all; \
	elif $(call NCURSES_PROBE,$(CC)); then \
		echo "No toolchain links ncursesw statically; building dynamically linked ai" >&2; \
		$(MAKE) clean; \
		$(MAKE) all LDFLAGS='-s -Wl,-z,relro,-z,now,-z,noexecstack'; \
	else \
		echo "error: ai needs ncurses headers; install libncursesw-dev or run build.sh -p" >&2; \
		exit 1; \
	fi

all: $(TARGET)

# Record the flags so a toggle such as DEBUG=yes rebuilds every object
# instead of mixing old and new compilations.

$(BUILD_FLAGS_FILE): FORCE
	@printf '%s\n' '$(BUILD_FLAGS)' > $@.tmp
	@if cmp -s $@.tmp $@; then \
	  rm -f $@.tmp; \
	else \
	  mv -f $@.tmp $@; \
	fi

# How to compile a module.

.c.o:
	$(CC) -c $(CFLAGS) $<

# Unused parameters are intrinsic to tinylisp.c's GC_PARAM convention,
# so it compiles with the same -Wno-unused-parameter MicroEMACS uses.
# Both objects take -DAI so they agree on the 4 KiB host-result buffer
# tinylisp.h sizes for AI-capable embeddings.

tinylisp.o: tinylisp.c tinylisp.h
	$(CC) -c $(CFLAGS) -DAI -Wno-unused-parameter $<

lisp.o: lisp.c lisp.h tinylisp.h
	$(CC) -c $(CFLAGS) -DAI $<

# How to link the agent.

$(TARGET): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

# Any header or version change rebuilds every object, matching the
# single-shot compile this file replaced; version.sh rewrites the
# header only when the stamp changes, so this stays incremental.

$(OBJ): $(BUILD_FLAGS_FILE) $(VERSION_HEADER) $(HEADERS)

$(VERSION_HEADER): FORCE
	@./version.sh $@

install:
	mkdir -p $(DEST)
	install -m 0755 $(TARGET) $(DEST)/$(PROGRAM)

clean:
	rm -f *.o $(TARGET) test-execpath $(VERSION_HEADER) \
	      $(BUILD_FLAGS_FILE) $(BUILD_FLAGS_FILE).tmp

# Pin lint: TODO `file.c:123` anchors must resolve in-range, and marked
# test message pins must still match the C string constants. It reads
# sources only, so it needs neither $(TARGET) nor a build -- a
# docs-only tree still lints -- and it sits first in "test" so a stale
# pin stops the build and the suites within seconds.
test-lint:
	python3 test/python/lint_pins.py

# Explicit enumeration, never discovery: each feature file runs as its
# own unittest program, and test_ai.py stays out of "test" (it is the
# supervisor-owned e2e target below).
test: test-lint $(TARGET) test-execpath
	python3 test/python/test_agent.py
	python3 test/python/test_session.py
	python3 test/python/test_tools.py
	python3 test/python/test_jobs.py
	python3 test/python/test_steering.py
	python3 test/python/test_tui.py
	python3 test/python/test_memory.py
	python3 test/python/test_lisp.py

# The resolver's boundary matrix needs a buffer sized to the exact edge
# of a link target, which /proc/self/exe cannot be aimed at from
# outside the process, so it runs as its own C binary instead of riding
# the Python suite. Plain cc, no container, no network: it belongs in
# "test" beside them.
test-execpath: execpath.o test/test_execpath.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o test-execpath test/test_execpath.c execpath.o
	./test-execpath

# Kept out of "test": these cases replay full sessions and compile the
# patched files with cc, which not every CI runner can do.
test-ai: $(TARGET)
	python3 test/python/test_ai.py

FORCE:

.PHONY: all clean release test test-lint test-execpath test-ai install FORCE
