CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Werror
PSH_CONFIG ?= psh-config
BUILD_DIR ?= ../.work/pshd-build

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Linux)
  PSHD_LIBS := -lutil -ldl
else
  PSHD_LIBS :=
endif

PSHD_SRCS := src/pshd.c src/pshd_io.c src/pshd_sock.c src/pshd_http.c src/pshd_watch.c
PSHD_HDRS := include/pshd_proto.h src/pshd_internal.h src/utf8_ansi.h

.PHONY: all pshd module fuzz test clean

all: pshd module

$(BUILD_DIR):
	mkdir -p "$(BUILD_DIR)/psh"

pshd: $(BUILD_DIR) $(PSHD_SRCS) $(PSHD_HDRS)
	$(CC) $(CFLAGS) -Iinclude -Isrc $(PSHD_SRCS) -o "$(BUILD_DIR)/pshd" $(PSHD_LIBS)

module: $(BUILD_DIR) ../Src/Modules/psh_pshd.c ../Src/psh_pshd_defaults.h include/pshd_proto.h
	@H="$$($(PSH_CONFIG) --headers-root)"; \
	BID="$$($(PSH_CONFIG) --build-id)"; \
	ABS_BIN="$$(cd "$(BUILD_DIR)" && pwd)/pshd"; \
	$(CC) $(CFLAGS) -shared -fPIC -DMODULE -DHAVE_CONFIG_H \
		-DPSHD_DEFAULT_BIN="\"$$ABS_BIN\"" -DPSHD_DEFAULT_BUILD_ID="\"$$BID\"" \
		-I"$$H" -I"$$H/Src" -I../Src -Iinclude \
		../Src/Modules/psh_pshd.c -o "$(BUILD_DIR)/psh/pshd.so"

fuzz: $(BUILD_DIR) tests/fuzz_proto.c include/pshd_proto.h src/utf8_ansi.h
	@if echo 'int main(void){return 0;}' | $(CC) -x c - -fsanitize=address,undefined -o /dev/null 2>/dev/null; then \
		$(CC) -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
			-Iinclude -Isrc tests/fuzz_proto.c -o "$(BUILD_DIR)/fuzz_proto"; \
		"$(BUILD_DIR)/fuzz_proto" 300000; \
	else \
		$(CC) -O2 -g -Wall -Wextra -Werror \
			-Iinclude -Isrc tests/fuzz_proto.c -o "$(BUILD_DIR)/fuzz_proto"; \
		"$(BUILD_DIR)/fuzz_proto" 300000; \
		if command -v valgrind >/dev/null 2>&1; then \
			valgrind --quiet --error-exitcode=1 "$(BUILD_DIR)/fuzz_proto" 50000; \
		fi; \
	fi

test: all fuzz
	python3 tests/test_pshd.py "$(BUILD_DIR)/pshd" "$(BUILD_DIR)"

clean:
	rm -rf "$(BUILD_DIR)"
