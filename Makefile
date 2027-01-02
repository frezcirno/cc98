CC ?= gcc

ifeq ($(DEBUG), 1)
	CFLAGS = -D_POSIX_C_SOURCE=200809L -std=c99 -O0 -g -Wall -Wextra -Wno-unused-parameter
else
	CFLAGS = -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter
endif

BUILD_DIR = build
SRCS = $(sort $(wildcard src/*.c))
OBJS = $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SRCS))

.PHONY: all bootstrap bootstrap-self rsi-eval rsi-autotune test test-external test-realworld test-lua fuzz bench playground clean
all: cc98 translator

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.c src/cc98.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

cc98: $(OBJS)
	$(CC) $(OBJS) -o $@

translator: cc98
	cp -f cc98 translator

bootstrap: $(SRCS) src/cc98.h
	CC="$(CC)" bash bootstrap.sh --seed=cc

bootstrap-self: | cc98
	bash bootstrap.sh --seed=self

rsi-eval:
	python3 rsi/eval.py

rsi-autotune:
	python3 rsi/autotune.py

test: translator cc98
	python3 test/run_suite.py
	python3 test/run_abi.py
	bash test/run_tests.sh

test-external: translator cc98
	bash test/fetch_external.sh
	python3 test/run_external.py --manifest test/external_passing.txt

test-realworld: translator cc98
	python3 test/run_realworld.py

test-lua: translator cc98
	bash test/run_lua.sh

fuzz: translator cc98
	python3 test/fuzz.py --count $(or $(N),40)

bench: translator cc98
	bash bench/run_bench.sh

playground: translator
	python3 playground/server.py

clean:
	rm -rf $(BUILD_DIR) *.o translator cc98
