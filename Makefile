.PHONY: build test clean distclean

NODE ?= node

build:
	bash scripts/build.sh

test: build
	$(NODE) host/test_multi_aot.mjs build
	$(NODE) host/test_full_matrix.mjs build
	$(NODE) host/test_es_imports.mjs build

clean:
	rm -rf build

distclean:
	rm -rf build vendor
