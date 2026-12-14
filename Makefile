.PHONY: build test bench bench-signals clean distclean

NODE ?= node
DEBUG ?= 0

build:
	DEBUG=$(DEBUG) bash scripts/build.sh

test: build
	$(NODE) host/test_multi_aot.mjs build
	$(NODE) host/test_full_matrix.mjs build
	$(NODE) host/test_es_imports.mjs build
	$(NODE) host/test_signals.mjs build

bench: build
	$(NODE) host/bench.mjs build 40 100000

bench-signals: build
	$(NODE) host/bench_signals.mjs build

clean:
	rm -rf build

distclean:
	rm -rf build vendor
