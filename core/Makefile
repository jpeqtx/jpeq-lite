CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Iinclude
DCR_JSON ?= ../../logic-completeness-2026-12-13/dcr_dict.json
JPEQ_JSON ?= ../../logic-completeness-2026-12-13/jpeq_dict.json
REGRESSION_MD ?= ../../dcr-dict-build/regression-examples.md

all: build/test_render build/bench_eew

build:
	mkdir -p build

build/test_render: src/dictionary.cpp src/render.cpp tests/test_render.cpp tests/regression_cases.hpp | build
	$(CXX) $(CXXFLAGS) -Itests $^ -o $@

build/bench_eew: src/dictionary.cpp src/render.cpp tests/bench_eew.cpp | build
	$(CXX) $(CXXFLAGS) $^ -o $@

data: data/dcr_dict.bin data/jpeq_dict.bin
data/dcr_dict.bin data/jpeq_dict.bin data/manifest.json: tools/compile_dict.py $(DCR_JSON) $(JPEQ_JSON)
	python3 tools/compile_dict.py --manifest data/manifest.json \
	  dcr:$(DCR_JSON):data/dcr_dict.bin jpeq:$(JPEQ_JSON):data/jpeq_dict.bin

tests/regression_cases.hpp: tools/gen_regression_cases.py $(REGRESSION_MD)
	python3 tools/gen_regression_cases.py $(REGRESSION_MD) $@

test: build/test_render data
	./build/test_render data/dcr_dict.bin data/jpeq_dict.bin
	python3 -m unittest discover -s tests -p 'test_*.py' -v

bench: build/bench_eew data
	./build/bench_eew data/dcr_dict.bin

clean:
	rm -rf build
