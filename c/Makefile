#
# Copyright (C) 2001 Vasili Gavrilov
#
# This program is free software; you can redistribute it and/or
# modify it under the terms of the GNU General Public License
# as published by the Free Software Foundation; either version 2
# of the License, or any later version.
#
# AIS re-engineering (2026): ANSI C / C99, plain-text sharded store (no binary backend).
#
# Honors the standard variables, so packagers and other compilers just work:
#   CC CFLAGS CPPFLAGS LDFLAGS LDLIBS  -- project flags come first on the line,
#   so yours win (distros inject hardening; macOS/BSD supply clang as cc).
#   Exceptions: `make release` and `make debug` replace CFLAGS; the test binary
#   takes CFLAGS only when set in the environment or on the command line (the
#   rule says why); ut-asan and ut-ubsan ignore CFLAGS and LDFLAGS.
# Profiles:  make | make release | make debug | make pedantic | make static
#   `static` builds a self-contained binary on Linux (glibc) and on the native
#   Windows cross-build (`make CC=x86_64-w64-mingw32-gcc LDFLAGS=-static`, which
#   also selects the Winsock libraries and the .exe names; see
#   native-windows.yml). macOS/BSD ship no static libc, so there the plain `make`
#   binary links only the always-present system libc -- equally portable. The
#   `make static` target below is the Linux convenience and is blocked on macOS.
#

SHELL = /bin/sh

BIN     = ais
TESTBIN = ais_ut

UNAME := $(shell uname)

# -- toolchain (overridable on the command line or by the packager) --------
CC       ?= cc
CFLAGS   ?= -O2
CPPFLAGS ?=
LDFLAGS  ?=
LDLIBS   ?=

# -- project-required flags (always applied, before yours) -----------------
# macOS/clang hide BSD+POSIX extras (flock, LOCK_*, INADDR_LOOPBACK, ...) under
# -std=c99 (__STRICT_ANSI__). _DARWIN_C_SOURCE re-exposes the full system API.
# glibc exposes them by default, so this is Darwin-only.
AIS_PORT =
ifeq ($(UNAME), Darwin)
	AIS_PORT = -D_DARWIN_C_SOURCE
endif

AIS_STD    = -std=c99
AIS_WARN   = -W -Wall
AIS_LIBS   =

# Native Windows, cross-compiled with MinGW-w64 (a CC naming mingw selects it):
# gnu99 so <windows.h> is not hidden by __STRICT_ANSI__, the Winsock and shell
# libraries the shims in win.h call, and .exe names. Add LDFLAGS=-static for a
# binary that stands alone (native-windows.yml and release.yml do).
ifneq (,$(findstring mingw,$(CC)))
AIS_STD    = -std=gnu99
AIS_LIBS   = -lws2_32 -lshell32
BIN        = ais.exe
TESTBIN    = ais_ut.exe
endif

AIS_CFLAGS = $(AIS_PORT) $(AIS_STD) $(AIS_WARN)

# Version: single source = the git tag. `git describe` gives the exact tag on a
# release build (e.g. v0.1.4 -> 0.1.4) and tag+commits+sha between tags; a bare
# source copy with no .git falls back to 0.0.0-dev. Override: make AIS_VERSION=x.
# Stamped into the binary via -D below (main.c reads AIS_VERSION).
AIS_VERSION := $(shell git describe --tags --always --dirty 2>/dev/null | sed 's/^v//')
ifeq ($(strip $(AIS_VERSION)),)
AIS_VERSION := 0.0.0-dev
endif
AIS_VERDEF = -DAIS_VERSION='"$(AIS_VERSION)"'

# Sources = every *.c at the top level OR one directory down, EXCEPT directories
# carrying a .nobuild marker (e.g. attic/). Drop in a .c -- or a whole new source
# dir -- and it compiles, no editing this file. Pure make built-ins: no shell, no
# find, no nonstandard tools. (A subdir module that needs a vendored dependency,
# like crypto/ with Monocypher, self-guards in its own source so it compiles inert
# until vendored -- the Makefile stays oblivious to it.)
NOBUILD   := $(dir $(wildcard */.nobuild))
SUBDIRS   := $(filter-out $(NOBUILD),$(sort $(dir $(wildcard */*.c))))
SOURCES.c := $(wildcard *.c) $(foreach d,$(SUBDIRS),$(wildcard $(d)*.c))
OBJS       = $(SOURCES.c:.c=.o)

# Library form (for embedders / the Flutter FFI seam): the engine MINUS main().
# A library must not carry main(); the host app (or the FFI loader) provides it.
LIBOBJS = $(filter-out main.o,$(OBJS))
LIBSRC  = $(filter-out main.c,$(SOURCES.c))

# -- profiles tweak only the standard knobs --------------------------------
debug    : CFLAGS   = -g -O0
debug    : AIS_WARN += -Wundef
pedantic : AIS_STD   = -std=c99 -pedantic
pedantic : AIS_WARN += -Wundef -Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations
release  : CFLAGS    = -O2
static   : LDFLAGS  += -static

.SUFFIXES:
.SUFFIXES: .d .o .h .c
# one rule for any depth: the object lands next to its source (subdir-safe)
%.o: %.c
	$(CC) $(AIS_CFLAGS) $(AIS_VERDEF) $(CPPFLAGS) $(CFLAGS) -MMD -c $< -o $@

.PHONY: clean ut ut-asan ut-ubsan check static static-guard lib wasm

all release debug pedantic: $(BIN)

# The define reaches main.o only through a rebuild, so version.stamp holds the
# string, is rewritten only when it changes, and main.o depends on it. Without
# it a commit or a tag followed by a plain make kept the previous string.
version.stamp: FORCE
	@printf '%s\n' '$(AIS_VERSION)' | cmp -s - $@ 2>/dev/null || printf '%s\n' '$(AIS_VERSION)' > $@
main.o: version.stamp
.PHONY: FORCE
FORCE:

# static: a fully self-contained binary. This target is for Linux; the native
# Windows build links -static too (via MinGW, see native-windows.yml). Blocked on
# macOS, which has no static libSystem.
static: static-guard $(BIN)
static-guard:
ifeq ($(UNAME),Darwin)
	@echo "ais: 'make static' is unsupported on macOS (no static libSystem)." >&2
	@echo "     Use plain 'make' -- the dynamic binary links only libSystem," >&2
	@echo "     present on every macOS, so it carries no add-on libraries." >&2
	@false
endif

$(BIN): $(OBJS)
	$(CC) $(AIS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $(BIN) $(OBJS) $(LDLIBS) $(AIS_LIBS)

# Test binary: all sources with -DUNIT_TEST; rebuilt only when a source changes.
# `ut`/`check` are .PHONY, so they ALWAYS run (rebuilding first if needed).
# It takes CFLAGS only when a packager set them (environment or command line),
# because a hardening pair like -fPIE/-pie must match between compile and
# link; the default -O2 stays off it, at -O0 the inner loop compiles 4x faster.
UT_CFLAGS = $(if $(filter environment command,$(origin CFLAGS)),$(CFLAGS))
$(TESTBIN): $(SOURCES.c)
	$(CC) $(AIS_CFLAGS) -g -DUNIT_TEST $(CPPFLAGS) $(UT_CFLAGS) $(LDFLAGS) $(SOURCES.c) -o $(TESTBIN) $(LDLIBS) $(AIS_LIBS)

# TIMEOUT so an engine test that SPINS reports a failure instead of wedging the
# run: a lost loop guard is exactly the kind of regression these tests exist for,
# and it is the one shape that otherwise hangs forever rather than going red.
# (`timeout` is coreutils; where it is absent the tests just run unguarded.)
TIMEOUT := $(shell command -v timeout 2>/dev/null)
UT_TIMEOUT = $(if $(TIMEOUT),$(TIMEOUT) 300,)

# $(BIN) too: the CLI-contract tests in tests.c exec ./ais (exit codes, the
# serve port check, the -f refusal), which main()-less ais_ut cannot reach.
ut check: $(TESTBIN) $(BIN)
	$(UT_TIMEOUT) ./$(TESTBIN)

# ut-asan / ut-ubsan: the SAME unit tests, but built with the compiler's
# sanitizers so memory errors (buffer overflow, use-after-free) and undefined
# behavior (signed overflow, bad shifts, misaligned access) abort with a
# file:line report instead of passing silently under a plain -O2 run. Separate
# binaries so they never clobber ais_ut. -fno-sanitize-recover makes UBSan
# hard-fail (its default is to print and continue). The automatic Linux+macOS
# backstop lives in ../.github/workflows/sanitizers.yml.
ut-asan: $(BIN)
	$(CC) $(AIS_CFLAGS) -g -DUNIT_TEST -fsanitize=address -fno-omit-frame-pointer \
	  $(CPPFLAGS) $(SOURCES.c) -o $(TESTBIN)_asan $(LDLIBS)
	$(UT_TIMEOUT) ./$(TESTBIN)_asan
ut-ubsan: $(BIN)
	$(CC) $(AIS_CFLAGS) -g -DUNIT_TEST -fsanitize=undefined -fno-sanitize-recover=undefined \
	  $(CPPFLAGS) $(SOURCES.c) -o $(TESTBIN)_ubsan $(LDLIBS)
	$(UT_TIMEOUT) ./$(TESTBIN)_ubsan

# -- libais: the engine as a library, for embedders. libais.a = static,
# libais.so = shared, for dlopen-style FFI. Both exclude main() and keep mcp.c.
# The Flutter app does not link these: iOS builds from ../ais_engine.podspec,
# Android and Linux from app/flutter/src/CMakeLists.txt, and both leave out mcp.c.
lib: libais.a libais.so
libais.a: $(LIBOBJS)
	ar rcs $@ $(LIBOBJS)
libais.so: $(LIBSRC)
	$(CC) $(AIS_CFLAGS) $(CPPFLAGS) $(CFLAGS) -fPIC -shared -o $@ $(LIBSRC) $(LDLIBS)

# -- wasm: the engine + FFI seam compiled to WebAssembly for the standalone
# browser PWA (see ../doc/dev/DISTRIBUTION.md). Needs emcc (emsdk) on PATH.
# wasm-pwa.yml runs it on manual dispatch only and has never been run, so this
# rule is UNVERIFIED. embed.c now reaches sync.c, secret.c and the crypto, and
# doc.c calls aisc_random, so those are in the list; main/serve/help/tests stay
# out (no CLI, listening sockets, or tty in a browser). embed.c reaches due.c
# (ais_due) and import.c (import_links_fp); nm on the objects lists what the
# seam pulls in when a module is added.
WASM_SRC     = embed.c ais.c store.c post.c key.c merge.c compact.c stats.c find.c syn.c doc.c locate.c log.c \
               due.c import.c sync.c feed.c secret.c b64.c win.c crypto/ais_crypto.c crypto/monocypher.c
WASM_OUT     = ../app/engine/ais.js
WASM_EXPORTS = _ais_embed_open,_ais_embed_close,_ais_embed_store,_ais_embed_recall,_ais_embed_timeline,_ais_embed_tags,_ais_embed_tags_prefix,_ais_embed_del,_ais_embed_update,_ais_embed_free,_malloc,_free
wasm:
	@command -v emcc >/dev/null 2>&1 || { echo "wasm: emcc not found -- install emsdk (https://emscripten.org)"; exit 1; }
	mkdir -p ../app/engine
	emcc $(AIS_STD) -O2 $(WASM_SRC) -o $(WASM_OUT) \
	  -sMODULARIZE -sEXPORT_NAME=AisModule \
	  -sEXPORTED_FUNCTIONS=$(WASM_EXPORTS) \
	  -sEXPORTED_RUNTIME_METHODS=ccall,cwrap,UTF8ToString,stringToUTF8,FS,IDBFS \
	  -sFORCE_FILESYSTEM -sALLOW_MEMORY_GROWTH -lidbfs.js
	@echo "built $(WASM_OUT) (+ ais.wasm)"

clean:
	-rm -f $(BIN) $(TESTBIN) $(TESTBIN)_asan $(TESTBIN)_ubsan $(OBJS) $(OBJS:.o=.d) libais.a libais.so version.stamp

-include $(OBJS:.o=.d)
