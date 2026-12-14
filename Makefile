CC = clang
STRIP ?= strip -x
VERSION ?= 0.1.0
CPPFLAGS = -I. -Isrc -DEZCLIP_VERSION='"$(VERSION)"'
WARN = -std=c17 -D_DARWIN_C_SOURCE -Wall -Wextra -Wconversion -Wshadow -Wformat=2 -Werror
CFLAGS = -Oz -flto -mcpu=native

UTF8 = vendor/utf8_range
SOURCES = src/main.c src/store.c
PASTEBOARD_SRC = src/pasteboard.c
HEADERS = src/store.h src/pasteboard.h

# Only set/cp/capture touch Pasteboard APIs. On macOS 27+, lazy framework
# loading with -fno-constant-cfstrings keeps read-only commands on libSystem
# alone; earlier macOS toolchains link the frameworks eagerly.
ifeq ($(shell test "$$(sw_vers -productVersion | cut -d. -f1)" -ge 27 && echo yes),yes)
PASTEBOARD ?= -fno-constant-cfstrings -Wl,-lazy_framework,ApplicationServices,-lazy_framework,CoreFoundation
else
PASTEBOARD ?= -framework ApplicationServices -framework CoreFoundation
endif

OUT = ezclip

.PHONY: all clean install format format-check lint test sanitize bench dist

all: $(OUT)

$(OUT): $(SOURCES) $(PASTEBOARD_SRC) $(HEADERS) Makefile $(UTF8)/*.c $(UTF8)/*.h $(UTF8)/*.inc
	@set -eu; dir=$$(mktemp -d); trap 'rm -rf "$$dir" "$@.new"' EXIT; \
	$(CC) $(CFLAGS) -c $(UTF8)/utf8_range.c -o "$$dir/utf8.o"; \
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) $(LDFLAGS) -Wl,-dead_strip $(SOURCES) $(PASTEBOARD_SRC) "$$dir/utf8.o" $(PASTEBOARD) -o "$$dir/$(notdir $@)"; \
	if test -z "$(SANITIZE)"; then $(STRIP) "$$dir/$(notdir $@)"; fi; \
	cp "$$dir/$(notdir $@)" $@.new; \
	mv -f $@.new $@

clean:
	rm -rf $(OUT) $(OUT).new *.dSYM

install: $(OUT)
	@set -eu; prefix="$(if $(PREFIX),$(PREFIX),$$HOME/.local)"; \
	bin="$$prefix/bin"; dest="$$bin/ezclip"; \
	man1="$$prefix/share/man/man1"; mandest="$$man1/ezclip.1"; \
	case "$$prefix" in /*) ;; *) echo "Installation prefix must be absolute" >&2; exit 1;; esac; \
	mkdir -p "$$bin" "$$man1"; \
	if test -L "$$dest" || test -e "$$dest"; then \
	    if test "$$dest" -ef "$(OUT)"; then \
	        : ; \
	    elif test -f "$$dest" && ! test -L "$$dest" && test -x "$$dest" && cmp -s "$(OUT)" "$$dest"; then \
	        : ; \
	    elif test -L "$$dest" || ! test -f "$$dest" || test "$(REPLACE)" != 1; then \
	        echo "Refusing to replace $$dest. Use REPLACE=1 only to upgrade a regular file." >&2; exit 1; \
	    else \
	        tmp=$$(mktemp "$$bin/.ezclip.XXXXXX"); trap 'rm -f "$$tmp"' EXIT; \
	        install -m 755 "$(OUT)" "$$tmp"; mv -f "$$tmp" "$$dest"; \
	    fi; \
	else \
	    tmp=$$(mktemp "$$bin/.ezclip.XXXXXX"); trap 'rm -f "$$tmp"' EXIT; \
	    install -m 755 "$(OUT)" "$$tmp"; mv -f "$$tmp" "$$dest"; \
	fi; \
	if test -L "$$mandest" || { test -e "$$mandest" && ! test -f "$$mandest"; }; then \
	    echo "Refusing to replace non-regular manpage $$mandest." >&2; exit 1; \
	fi; \
	mtmp=$$(mktemp "$$man1/.ezclip.1.XXXXXX"); \
	install -m 644 man/ezclip.1 "$$mtmp" && mv -f "$$mtmp" "$$mandest" || { rm -f "$$mtmp"; exit 1; }

CLANG_FORMAT ?= $(or $(wildcard /opt/homebrew/opt/llvm@21/bin/clang-format),clang-format)
FORMAT_FILES = $(wildcard src/*.c src/*.h tests/*.c tests/*.h)

format: .clang-format
	$(CLANG_FORMAT) --style=file:$< -i $(FORMAT_FILES)

format-check: .clang-format
	$(CLANG_FORMAT) --style=file:$< --dry-run --Werror $(FORMAT_FILES)

LINT_WARN = $(WARN) -Wpedantic -Wstrict-prototypes -Wmissing-prototypes -Wvla \
            -Wundef -Wcast-qual -Wswitch-enum -Wimplicit-fallthrough -Wdouble-promotion
ANALYZE = --analyze -Xanalyzer -analyzer-output=text -Xanalyzer -analyzer-werror
LINT_TEST_FLAGS = -DEZCLIP_TEST_BOARD='"dev.ezclip.test.lint"'

lint:
	@set -e; for f in packaging/*.sh; do /bin/sh -n "$$f"; done
	@set -e; for f in tests/*.zsh; do /bin/zsh -fn "$$f"; done
	ruby -c packaging/ezclip.rb.in
	mandoc -Tlint -Wwarning man/ezclip.1
	$(CC) $(CPPFLAGS) $(LINT_WARN) -fsyntax-only src/*.c
	$(CC) $(CPPFLAGS) $(LINT_WARN) -fsyntax-only $(LINT_TEST_FLAGS) tests/*.c
	$(CC) $(CPPFLAGS) $(WARN) $(ANALYZE) src/*.c
	$(CC) $(CPPFLAGS) $(WARN) $(ANALYZE) $(LINT_TEST_FLAGS) tests/*.c

sanitize:
	ASAN_OPTIONS=exitcode=90 UBSAN_OPTIONS=exitcode=91 $(MAKE) test SANITIZE=1 CFLAGS='-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all'

test:
	@set -eu; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; \
	$(CC) $(CFLAGS) -c $(UTF8)/utf8_range.c -o "$$dir/utf8.o"; \
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) $(SOURCES) tests/mock_pasteboard.c "$$dir/utf8.o" -o "$$dir/ezclip"; \
	/bin/zsh -f tests/check.zsh "$$dir"; \
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) tests/test_regress.c -o "$$dir/test_regress"; \
	mkdir -p "$$dir/regress-home"; \
	env $(if $(SANITIZE),SANITIZE=$(SANITIZE)) "$$dir/test_regress" "$$dir/ezclip" "$$dir/regress-home"; \
	board='-DEZCLIP_TEST_BOARD="dev.ezclip.test.'$$$$'"'; \
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) $(LDFLAGS) -Wl,-dead_strip "$$board" $(SOURCES) $(PASTEBOARD_SRC) "$$dir/utf8.o" $(PASTEBOARD) -o "$$dir/native"; \
	if test -z "$(SANITIZE)"; then $(STRIP) "$$dir/native"; fi; \
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) "$$board" tests/test_native.c -framework ApplicationServices -framework CoreFoundation -o "$$dir/verify"; \
	(cd "$$dir"; HOME="$$dir" ./verify)
	@set -eu; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; \
	$(MAKE) install PREFIX= HOME="$$dir/test home" OUT="$$dir/cli"; \
	/bin/zsh -f tests/install.zsh "$$dir/test home" "$$dir/cli"

bench: $(OUT)
	@set -eu; dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; \
	board='-DEZCLIP_TEST_BOARD="dev.ezclip.bench.'$$$$'"'; \
	$(CC) $(CFLAGS) -c $(UTF8)/utf8_range.c -o "$$dir/utf8.o"; \
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) $(LDFLAGS) -Wl,-dead_strip "$$board" $(SOURCES) $(PASTEBOARD_SRC) "$$dir/utf8.o" $(PASTEBOARD) -o "$$dir/native"; \
	if test -z "$(SANITIZE)"; then $(STRIP) "$$dir/native"; fi; \
	CC="$(CC)" CFLAGS="$(CFLAGS)" /bin/zsh -f tests/bench.zsh "$$dir" "$(OUT)"

dist:
	@/bin/sh packaging/dist.sh
