ifeq ($(DEBUG), 2)
	CXXFLAGS = -std=c++17 -DDEBUG -g -Wall
	FXFLAGS = -d
	BSFLAGS = -t
else ifeq ($(DEBUG), 1)
	CXXFLAGS = -std=c++17 -DDEBUG -g -Wall
	FXFLAGS =
	BSFLAGS =
else
	CXXFLAGS = -std=c++17 -O2 -Wall
	FXFLAGS =
	BSFLAGS =
endif

BUILD_DIR = build
INCLUDES = -I$(BUILD_DIR) -Isrc -Isrc/frontend -Isrc/ir -Isrc/opt -Isrc/backend -Isrc/backend/x86_64

FRONTEND_SRCS = \
	src/frontend/ast.cpp \
	src/frontend/type.cpp \
	src/frontend/c2.cpp

IR_SRCS = \
	src/ir/ir.cpp

GEN_LEXER = $(BUILD_DIR)/lexer.yy.cpp
GEN_PARSER = $(BUILD_DIR)/parser.tab.cpp
GEN_PARSER_H = $(BUILD_DIR)/parser.tab.hpp

.PHONY: all stage1 bootstrap bootstrap-c test test-external test-realworld test-lua fuzz bench playground graph clean
all: scanner parser translator cc98

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(GEN_PARSER) $(GEN_PARSER_H): src/frontend/parser.ypp | $(BUILD_DIR)
	bison -v $(BSFLAGS) -o $(GEN_PARSER) $<

$(GEN_LEXER): src/frontend/lexer.l $(GEN_PARSER_H) | $(BUILD_DIR)
	flex -C -o $(GEN_LEXER) $(FXFLAGS) $<

scanner: $(FRONTEND_SRCS) $(IR_SRCS) $(GEN_LEXER) tools/scanner.cpp $(GEN_PARSER_H)
	g++ -o $@ $(FRONTEND_SRCS) $(IR_SRCS) $(GEN_LEXER) tools/scanner.cpp -lfl $(CXXFLAGS) $(INCLUDES)

parser: $(FRONTEND_SRCS) $(IR_SRCS) $(GEN_LEXER) $(GEN_PARSER) tools/parser.cpp
	g++ -o $@ $(FRONTEND_SRCS) $(IR_SRCS) $(GEN_LEXER) $(GEN_PARSER) tools/parser.cpp -lfl -ly -lm $(CXXFLAGS) $(INCLUDES)

$(BUILD_DIR)/stage1/cc98: $(FRONTEND_SRCS) $(IR_SRCS) $(GEN_LEXER) $(GEN_PARSER) tools/translator.cpp $(wildcard src/frontend/*.hpp src/ir/*.hpp src/opt/*.hpp src/backend/*.hpp src/backend/x86_64/*.hpp src/backend/rv64/*.hpp)
	mkdir -p $(BUILD_DIR)/stage1
	g++ -o $@ $(FRONTEND_SRCS) $(IR_SRCS) $(GEN_LEXER) $(GEN_PARSER) tools/translator.cpp -lfl -ly -lm $(CXXFLAGS) $(INCLUDES)

stage1: $(BUILD_DIR)/stage1/cc98

bootstrap: $(BUILD_DIR)/stage1/cc98 $(wildcard csrc/*.c csrc/*.h)
	bash bootstrap.sh --seed=stage1

bootstrap-c: $(wildcard csrc/*.c csrc/*.h)
	bash bootstrap.sh --seed=gcc

translator: $(FRONTEND_SRCS) $(IR_SRCS) $(GEN_LEXER) $(GEN_PARSER) tools/translator.cpp $(wildcard src/frontend/*.hpp src/ir/*.hpp src/opt/*.hpp src/backend/*.hpp src/backend/x86_64/*.hpp src/backend/rv64/*.hpp)
	g++ -o $@ $(FRONTEND_SRCS) $(IR_SRCS) $(GEN_LEXER) $(GEN_PARSER) tools/translator.cpp -lfl -ly -lm $(CXXFLAGS) $(INCLUDES)

cc98: translator
	cp -f translator cc98

test: translator
	python3 test/run_suite.py
	python3 test/run_abi.py
	bash test/run_tests.sh

test-external: translator
	bash test/fetch_external.sh
	python3 test/run_external.py --manifest test/external_passing.txt

test-realworld: translator
	python3 test/run_realworld.py

test-lua: translator
	bash test/run_lua.sh

fuzz: translator
	python3 test/fuzz.py --count $(or $(N),40)

bench: translator
	bash bench/run_bench.sh

playground: translator
	python3 playground/server.py

graph: src/frontend/parser.ypp | $(BUILD_DIR)
	bison -v $(BSFLAGS) --graph=$(BUILD_DIR)/parser.dot -o $(GEN_PARSER) $<
	dot -Tpng $(BUILD_DIR)/parser.dot -o $(BUILD_DIR)/parser.png

clean:
	rm -rf $(BUILD_DIR) *.o *.yy.c *.yy.cpp *.tab.c *.tab.h *.tab.cpp *.tab.hpp parser.output scanner parser translator cc98
