.PHONY: all clean test bench fixtures

all: build/Makefile
	cmake --build build -j$$(nproc)

build/Makefile: CMakeLists.txt
	cmake -B build -DCMAKE_BUILD_TYPE=Release

fixtures:
	python3 tests/gen_test_pdfs.py

test: all fixtures
	./build/test_core

bench: all fixtures
	./build/folvo bench tests/fixtures/large_1000p.pdf

clean:
	rm -rf build tests/fixtures
