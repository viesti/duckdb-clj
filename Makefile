DUCKDB_VERSION := v2.0.1
DUCKDB_DIR := vendor/duckdb
BUILD_DIR := build/release
EXT_CONFIG := $(CURDIR)/extension/clj_query/extension_config.cmake
EXT_FILE := $(BUILD_DIR)/extension/clj_query/clj_query.duckdb_extension
JOBS ?= $(shell nproc 2>/dev/null || sysctl -n hw.ncpu)
# A tagged commit builds as its tag (v0.2.0), a later commit as v0.2.0-3-g84f74f0, and a commit before the first tag
# as v0.1.0-g84f74f0
VERSION := $(shell git describe --tags --match 'v*' --dirty 2>/dev/null || \
  { sha=$$(git rev-parse --short=7 HEAD 2>/dev/null) && \
    echo "v0.1.0-g$$sha$$(git diff --quiet HEAD || echo -dirty)"; } || echo v0.1.0-unknown)
# CI passes the platform; locally it comes from the built shell
PLATFORM ?= $(shell $(BUILD_DIR)/duckdb -noheader -list -c "PRAGMA platform")

.PHONY: configure version build extension repo test shell clean

$(DUCKDB_DIR):
	git clone --depth 1 --branch $(DUCKDB_VERSION) https://github.com/duckdb/duckdb.git $(DUCKDB_DIR)

configure: $(DUCKDB_DIR)
	cmake -S $(DUCKDB_DIR) -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=Release \
	  -DDUCKDB_EXTENSION_CONFIGS="$(EXT_CONFIG)" -DBUILD_UNITTESTS=1 \
	  -DDUCKDB_CAPABILITIES="loadable_extensions" -DOVERRIDE_GIT_DESCRIBE=$(DUCKDB_VERSION) \
	  -DCLJ_QUERY_VERSION=$(VERSION)

# Reconfigures only when the version changed, so the next build stamps the current commit
version:
	@[ -f $(BUILD_DIR)/CMakeCache.txt ] || { echo "Run make configure first" >&2; exit 1; }
	@if [ "$$(sed -n 's/^CLJ_QUERY_VERSION:[A-Z]*=//p' $(BUILD_DIR)/CMakeCache.txt)" != "$(VERSION)" ]; then \
	  cmake -S $(DUCKDB_DIR) -B $(BUILD_DIR) -DCLJ_QUERY_VERSION=$(VERSION) > /dev/null; \
	fi

build: version
	cmake --build $(BUILD_DIR) -j $(JOBS) --target shell clj_query_loadable_extension

extension: version
	cmake --build $(BUILD_DIR) -j $(JOBS) --target clj_query_loadable_extension

# Lays out build/repo as a DuckDB extension repository: INSTALL clj_query FROM '<url of build/repo>'
repo:
	mkdir -p build/repo/$(DUCKDB_VERSION)/$(PLATFORM)
	gzip -9 -c $(EXT_FILE) > build/repo/$(DUCKDB_VERSION)/$(PLATFORM)/clj_query.duckdb_extension.gz

# Runs the SQL logic tests in test/sql with DuckDB's test runner, which has the extension linked in
test: version
	cmake --build $(BUILD_DIR) -j $(JOBS) --target unittest
	$(BUILD_DIR)/test/unittest --test-dir . "test/sql/*"

shell: build
	build/release/duckdb -cmd "SET current_dialect = 'clojure'"

clean:
	rm -rf build
