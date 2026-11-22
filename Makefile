# Local workflow.
#
#   make build    configure + compile
#   make test     build + ctest
#   make run      CreateQueues against a running population venue
#                 config is options/engine.toml; another file: CONFIG=...
#   make clean

BUILD_DIR ?= build

.PHONY: all build test run clean

all: build

build:
	cmake -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
	cmake --build $(BUILD_DIR)
	@# clangd looks for compile_commands.json in the source root, not in build/
	@if [ -f $(BUILD_DIR)/compile_commands.json ] && [ ! -e compile_commands.json ]; then \
		ln -sf $(BUILD_DIR)/compile_commands.json compile_commands.json; \
	fi

test: build
	ctest --test-dir $(BUILD_DIR) --output-on-failure

run: build
	$(BUILD_DIR)/handshake

clean:
	rm -rf $(BUILD_DIR)
