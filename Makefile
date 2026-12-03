DUCKDB_DIR := vendor/duckdb
BUILD_DIR := build/release
EXT_CONFIG := $(CURDIR)/extension/clj_query/extension_config.cmake

.PHONY: configure build test shell clean

$(DUCKDB_DIR):
	git clone --depth 1 --branch v2.0.1 https://github.com/duckdb/duckdb.git $(DUCKDB_DIR)

configure: $(DUCKDB_DIR)
	cmake -S $(DUCKDB_DIR) -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=Release \
	  -DDUCKDB_EXTENSION_CONFIGS="$(EXT_CONFIG)" -DBUILD_UNITTESTS=0 \
	  -DDUCKDB_CAPABILITIES="loadable_extensions" -DOVERRIDE_GIT_DESCRIBE=v2.0.1

build:
	cmake --build $(BUILD_DIR) -j 12 --target shell clj_query_loadable_extension

test: build
	clojure -M:test

shell: build
	build/release/duckdb -cmd "SET current_dialect = 'clojure'"

clean:
	rm -rf build
