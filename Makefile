# noterm — tabbed terminal in Nolang.
# Local build of the C PTY shim + `no build`; plus agent-config utilities.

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
PKG := $(ROOT)/noterm
LIBDIR := $(ROOT)/lib

# `make sync-agents` 拉取上游 .agents 的来源
NO_LANG_REPO ?= https://github.com/lizongying/nolang.git
NO_LANG_BRANCH ?= main
SKILLS_DIR ?= .agents/skills
RULES_DIR ?= .agents/rules

.PHONY: all build run install test vt-test pty-test vet fmt fmt-w sync-agents sync-links help

all: build

help:
	@printf '%s\n' \
	  'make build        build the C shims (PTY + VT) and noterm' \
	  'make run          build and run (needs an interactive terminal)' \
	  'make test         build, vt unit tests, --version smoke, vet + fmt' \
	  'make vt-test      run the VT engine unit tests' \
	  'make pty-test     drive noterm on a real PTY (python3, needs no display)' \
	  'make vet          run `no vet`' \
	  'make fmt          check formatting (`no fmt -d`)' \
	  'make fmt-w        apply formatting (`no fmt -w`)' \
	  'make install      install to /usr/local/bin/noterm' \
	  'make sync-agents  refresh .agents/skills & .agents/rules from $(NO_LANG_REPO)' \
	  'make sync-links   refresh tool-directory symlinks via scripts/sync-agents.sh'

$(LIBDIR):
	mkdir -p $(LIBDIR)

$(LIBDIR)/libnoterm_pty.a: $(PKG)/src/pty.c | $(LIBDIR)
	$(CC) $(SDKFLAGS) -O2 -Wall -Wextra -c $< -o $(LIBDIR)/pty.o
	$(AR) rcs $@ $(LIBDIR)/pty.o

$(LIBDIR)/libnoterm_vt.a: $(PKG)/src/vt.c $(PKG)/src/vt.h | $(LIBDIR)
	$(CC) $(SDKFLAGS) -O2 -Wall -Wextra -std=c11 -c $(PKG)/src/vt.c -o $(LIBDIR)/vt.o
	$(AR) rcs $@ $(LIBDIR)/vt.o

build: $(LIBDIR)/libnoterm_pty.a $(LIBDIR)/libnoterm_vt.a
	cd $(PKG) && mkdir -p dist && \
		PATH="$(BUILD_PATH)" LIBRARY_PATH=$(LIBDIR):$$LIBRARY_PATH $(NO) build -o dist/noterm main.no

run: build
	cd $(PKG) && ./dist/noterm

install: build
	install -m 755 $(PKG)/dist/noterm /usr/local/bin/noterm

# VT engine unit tests: no TTY needed, so CI can run them.
vt-test: $(LIBDIR)/libnoterm_vt.a
	mkdir -p $(ROOT)/tmp/build
	$(CC) $(SDKFLAGS) -O1 -Wall -Wextra -std=c11 -I $(PKG)/src \
		tests/vt_test.c $(LIBDIR)/libnoterm_vt.a -o $(ROOT)/tmp/build/vt_test
	$(ROOT)/tmp/build/vt_test

# End-to-end checks that drive the real binary on a pseudo-terminal. No display
# needed; skipped when python3 is unavailable.
PY ?= python3
pty-test: build
	@command -v $(PY) >/dev/null 2>&1 || { echo 'pty-test: python3 not found'; exit 1; }
	$(PY) -I tests/pty_smoke.py $(PKG)/dist/noterm
	$(PY) -I tests/pty_integration.py $(PKG)/dist/noterm

# CI 友好的非交互自检：`--version` 在 TTY 检查之前就退出。
test: build vt-test
	cd $(PKG) && ./dist/noterm --version
	$(MAKE) vet
	$(MAKE) fmt

vet:
	cd $(PKG) && PATH="$(BUILD_PATH)" LIBRARY_PATH=$(LIBDIR):$$LIBRARY_PATH $(NO) vet main.no

fmt:
	cd $(PKG) && $(NO) fmt -d main.no

fmt-w:
	cd $(PKG) && $(NO) fmt -w main.no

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