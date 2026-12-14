# noterm — four-package terminal toolkit in Nolang.
# C shims live in noterm-core/src; each front end builds its own binary.

# --- Config ---
CC ?= clang
AR ?= ar
NO ?= no
SDKROOT ?= $(shell xcrun --sdk macosx --show-sdk-path 2>/dev/null)
SDKFLAGS := $(if $(SDKROOT),-isysroot $(SDKROOT),)

# `no` 的 plain 发行版在编译时调用 opt/llc。PATH 里没有时退回 Homebrew 的 llvm。
LLVM_BIN ?= $(shell if command -v opt >/dev/null 2>&1; then echo ''; \
	elif [ -x /opt/homebrew/opt/llvm/bin/opt ]; then echo /opt/homebrew/opt/llvm/bin; \
	elif [ -x /usr/local/opt/llvm/bin/opt ]; then echo /usr/local/opt/llvm/bin; fi)
BUILD_PATH := $(if $(LLVM_BIN),$(LLVM_BIN):)$(PATH)

ROOT := $(CURDIR)
CORE := $(ROOT)/noterm-core
CORE_SRC := $(CORE)/src
PKG_TUI := $(ROOT)/noterm-tui
PKG_DESK := $(ROOT)/noterm-desk
PKG_AGENT := $(ROOT)/noterm-agent
LIBDIR := $(ROOT)/lib

BIN_TUI := $(PKG_TUI)/dist/noterm-tui
BIN_DESK := $(PKG_DESK)/dist/noterm-desk
BIN_AGENT := $(PKG_AGENT)/dist/noterm-agent

# `make sync-agents` 拉取上游 .agents 的来源
NO_LANG_REPO ?= https://github.com/lizongying/nolang.git
NO_LANG_BRANCH ?= main
SKILLS_DIR ?= .agents/skills
RULES_DIR ?= .agents/rules

.PHONY: all help build build-core build-tui build-desk build-agent build-gui \
	run run-gui stub-gui gui-lib install test vt-test pty-test agent-test \
	vet fmt fmt-w sync-agents sync-links

all: build

help:
	@printf '%s\n' \
	  'make build       build C shims and all three front ends' \
	  'make build-core  build C static libraries from noterm-core/src' \
	  'make build-tui   build noterm-tui/dist/noterm-tui' \
	  'make build-desk  build noterm-desk/dist/noterm-desk (stub GUI)' \
	  'make build-agent build noterm-agent/dist/noterm-agent' \
	  'make build-gui   rebuild noterm-desk with the SDL3 window front end' \
	  'make run         build and run noterm-tui (needs an interactive terminal)' \
	  'make run-gui     build and run noterm-desk with SDL3' \
	  'make test        build, vt unit tests, --version smoke, agent protocol, vet + fmt' \
	  'make vt-test     run the VT engine unit tests' \
	  'make pty-test    drive noterm-tui on a real PTY (python3, no display)' \
	  'make agent-test  drive noterm-agent over stdio noml (python3)' \
	  'make vet         run `no vet` for all Nolang packages' \
	  'make fmt         check formatting for all Nolang packages' \
	  'make fmt-w       apply formatting for all Nolang packages' \
	  'make install     install noterm-tui, noterm-desk and noterm-agent' \
	  'make sync-agents refresh .agents/skills & .agents/rules from $(NO_LANG_REPO)' \
	  'make sync-links  refresh tool-directory symlinks via scripts/sync-agents.sh'

$(LIBDIR):
	mkdir -p $(LIBDIR)

# --- C core (noterm-core) ------------------------------------------------
$(LIBDIR)/libnoterm_pty.a: $(CORE_SRC)/pty.c | $(LIBDIR)
	$(CC) $(SDKFLAGS) -O2 -Wall -Wextra -c $< -o $(LIBDIR)/pty.o
	$(AR) rcs $@ $(LIBDIR)/pty.o

$(LIBDIR)/libnoterm_vt.a: $(CORE_SRC)/vt.c $(CORE_SRC)/vt.h | $(LIBDIR)
	$(CC) $(SDKFLAGS) -O2 -Wall -Wextra -std=c11 -c $(CORE_SRC)/vt.c -o $(LIBDIR)/vt.o
	$(AR) rcs $@ $(LIBDIR)/vt.o

# gui.c loads SDL3/SDL3_ttf with dlopen at run time, so it never adds a link
# dependency; the default build links gui_stub.c instead. `libnoterm_gui.a` is
# the archive `no build` links, and `.gui-mode` records which variant it holds.
SDL_CFLAGS ?= $(shell pkg-config --cflags sdl3 sdl3-ttf 2>/dev/null || \
	if [ -d /opt/homebrew/include/SDL3 ]; then echo -I/opt/homebrew/include; \
	elif [ -d /usr/local/include/SDL3 ]; then echo -I/usr/local/include; \
	elif [ -d /usr/include/SDL3 ]; then echo -I/usr/include; fi)

GUI_LIB := $(LIBDIR)/libnoterm_gui.a
GUI_MODE := $(LIBDIR)/.gui-mode

stub-gui: $(CORE_SRC)/gui_stub.c $(CORE_SRC)/gui.h | $(LIBDIR)
	@if [ "$$(cat $(GUI_MODE) 2>/dev/null)" != "stub" ] || \
	    [ ! -f $(GUI_LIB) ] || [ $(CORE_SRC)/gui_stub.c -nt $(GUI_LIB) ]; then \
		echo '==> GUI front end: stub (use `make build-gui` for a window)'; \
		$(CC) $(SDKFLAGS) -O2 -Wall -Wextra -std=c11 -c $(CORE_SRC)/gui_stub.c -o $(LIBDIR)/gui_stub.o && \
		rm -f $(GUI_LIB) && $(AR) rcs $(GUI_LIB) $(LIBDIR)/gui_stub.o && \
		echo stub > $(GUI_MODE); \
	fi

gui-lib: $(CORE_SRC)/gui.c $(CORE_SRC)/gui.h $(CORE_SRC)/vt.h | $(LIBDIR)
	@if [ -z "$(SDL_CFLAGS)" ]; then \
		echo 'gui-lib: SDL3 headers not found (brew install sdl3 sdl3_ttf)'; exit 1; \
	fi; \
	if [ "$$(cat $(GUI_MODE) 2>/dev/null)" != "gui" ] || \
	   [ ! -f $(GUI_LIB) ] || [ $(CORE_SRC)/gui.c -nt $(GUI_LIB) ]; then \
		echo '==> GUI front end: SDL3 (loaded at run time)'; \
		$(CC) $(SDKFLAGS) -O2 -Wall -Wextra -std=c11 $(SDL_CFLAGS) -c $(CORE_SRC)/gui.c -o $(LIBDIR)/gui.o && \
		rm -f $(GUI_LIB) && $(AR) rcs $(GUI_LIB) $(LIBDIR)/gui.o && \
		echo gui > $(GUI_MODE); \
	fi

LIBS := $(LIBDIR)/libnoterm_pty.a $(LIBDIR)/libnoterm_vt.a
build-core: stub-gui $(LIBS)

# `no build` skips linking when only the C archives changed, so drop the binary
# first: switching between the stub and the SDL front end must relink.
define no_build
	cd $(1) && mkdir -p dist && rm -f dist/$(2) && \
		PATH="$(BUILD_PATH)" LIBRARY_PATH=$(LIBDIR):$$LIBRARY_PATH $(NO) build -o dist/$(2) main.no
endef

build-tui: build-core
	$(call no_build,$(PKG_TUI),noterm-tui)

build-desk: build-core
	$(call no_build,$(PKG_DESK),noterm-desk)

build-agent: $(LIBDIR)/libnoterm_pty.a $(LIBDIR)/libnoterm_vt.a
	$(call no_build,$(PKG_AGENT),noterm-agent)

build: build-tui build-desk build-agent

build-gui: gui-lib $(LIBS)
	$(call no_build,$(PKG_DESK),noterm-desk)

run-gui: build-gui
	$(BIN_DESK)

run: build-tui
	$(BIN_TUI)

install: build
	install -m 755 $(BIN_TUI) /usr/local/bin/noterm-tui
	install -m 755 $(BIN_DESK) /usr/local/bin/noterm-desk
	install -m 755 $(BIN_AGENT) /usr/local/bin/noterm-agent

# VT engine unit tests: no TTY needed, so CI can run them.
vt-test: $(LIBDIR)/libnoterm_vt.a
	mkdir -p $(ROOT)/tmp/build
	$(CC) $(SDKFLAGS) -O1 -Wall -Wextra -std=c11 -I $(CORE_SRC) \
		tests/vt_test.c $(LIBDIR)/libnoterm_vt.a -o $(ROOT)/tmp/build/vt_test
	$(ROOT)/tmp/build/vt_test

# End-to-end checks that drive the real binary on a pseudo-terminal. No display
# needed; skipped when python3 is unavailable.
PY ?= python3
pty-test: build-tui
	@command -v $(PY) >/dev/null 2>&1 || { echo 'pty-test: python3 not found'; exit 1; }
	$(PY) -I tests/pty_smoke.py $(BIN_TUI)
	$(PY) -I tests/pty_integration.py $(BIN_TUI)

agent-test: build-agent
	@command -v $(PY) >/dev/null 2>&1 || { echo 'agent-test: python3 not found'; exit 1; }
	$(PY) -I tests/agent_protocol.py $(BIN_AGENT)

# CI 友好的非交互自检：`--version` 在 TTY 检查之前就退出。
test: build vt-test agent-test
	$(BIN_TUI) --version
	$(BIN_DESK) --version
	$(BIN_AGENT) --version
	$(MAKE) vet
	$(MAKE) fmt

vet:
	cd $(PKG_TUI) && PATH="$(BUILD_PATH)" LIBRARY_PATH=$(LIBDIR):$$LIBRARY_PATH $(NO) vet main.no
	cd $(PKG_DESK) && PATH="$(BUILD_PATH)" LIBRARY_PATH=$(LIBDIR):$$LIBRARY_PATH $(NO) vet main.no
	cd $(PKG_AGENT) && PATH="$(BUILD_PATH)" LIBRARY_PATH=$(LIBDIR):$$LIBRARY_PATH $(NO) vet main.no

fmt:
	cd $(CORE) && $(NO) fmt -d lib.no src/*.no
	cd $(PKG_TUI) && $(NO) fmt -d main.no
	cd $(PKG_DESK) && $(NO) fmt -d main.no
	cd $(PKG_AGENT) && $(NO) fmt -d main.no

fmt-w:
	cd $(CORE) && $(NO) fmt -w lib.no src/*.no
	cd $(PKG_TUI) && $(NO) fmt -w main.no
	cd $(PKG_DESK) && $(NO) fmt -w main.no
	cd $(PKG_AGENT) && $(NO) fmt -w main.no

# Fetch .agents/skills + .agents/rules from the nolang repo. Exports the fetched
# commit with `git archive` (no git checkout), so this working tree is never
# touched. Files that exist only locally are preserved; plans/specs are left
# alone. Override with `make sync-agents NO_LANG_BRANCH=<ref>` if needed.
sync-agents:
	@tmp=$$(mktemp -d); \
	  trap 'rm -rf "$$tmp"' EXIT HUP INT TERM; \
	  printf '==> Fetching .agents/{skills,rules} from %s (%s)...\n' \
	    "$(NO_LANG_REPO)" "$(NO_LANG_BRANCH)"; \
	  git init -q "$$tmp/repo" && \
	  git -C "$$tmp/repo" remote add origin "$(NO_LANG_REPO)" && \
	  git -C "$$tmp/repo" fetch -q --depth=1 origin "$(NO_LANG_BRANCH)" && \
	  git -C "$$tmp/repo" archive FETCH_HEAD .agents/skills .agents/rules > "$$tmp/agents.tar" && \
	  tar -xf "$$tmp/agents.tar" -C "$$tmp" && \
	  mkdir -p "$(SKILLS_DIR)" "$(RULES_DIR)" && \
	  cp -R "$$tmp/.agents/skills/." "$(SKILLS_DIR)/" && \
	  cp -R "$$tmp/.agents/rules/." "$(RULES_DIR)/" && \
	  printf '==> Done. Skills -> %s/, rules -> %s/\n' "$(SKILLS_DIR)" "$(RULES_DIR)"

# Refresh the per-tool symlinks after .agents/ content changes.
sync-links:
	@sh scripts/sync-agents.sh
