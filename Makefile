# dkl builds on Apple Silicon macOS: SwiftPM builds it, this signs it with the hypervisor entitlement
# and stages it in bin/. See BUILDING.md.
BUILD_CONFIGURATION ?= debug
WARNINGS_AS_ERRORS ?= true
SWIFT ?= /usr/bin/swift
SWIFT_CONFIGURATION = $(if $(filter-out false,$(WARNINGS_AS_ERRORS)),-Xswiftc -warnings-as-errors -Xcc -Werror) --disable-automatic-resolution
SWIFT_BUILD = $(SWIFT) build -c $(BUILD_CONFIGURATION) $(SWIFT_CONFIGURATION)
BUILD_BIN_DIR = $(shell $(SWIFT_BUILD) --show-bin-path)
CODESIGN_OPTS ?= --force --sign - --timestamp=none
DEST_DIR ?= /usr/local/
INSTALL_BIN = $(patsubst %/,%,$(DEST_DIR))/bin
SWIFT_SRC = $(shell find Sources Tests Package.swift -type f -name '*.swift')

.PHONY: all
all: dkl

.PHONY: build
build:
	@$(SWIFT_BUILD) --product dkl

.PHONY: dkl
dkl: build
	@mkdir -p bin
	@cp "$(BUILD_BIN_DIR)/dkl" bin/dkl
	@codesign $(CODESIGN_OPTS) --entitlements signing/dkl.entitlements bin/dkl
	@echo "bin/dkl ($(BUILD_CONFIGURATION))"

.PHONY: release
release: BUILD_CONFIGURATION = release
release: all

# unit tests: the commands' Swift, no VM
.PHONY: test
test:
	@$(SWIFT) test $(SWIFT_CONFIGURATION) --skip IntegrationTests

# unit tests with coverage: a summary per file (.build keeps the profile for line-by-line views)
.PHONY: coverage
coverage:
	@$(SWIFT) test $(SWIFT_CONFIGURATION) --enable-code-coverage --skip IntegrationTests
	@scripts/coverage.sh

# dkl on Linux programs; needs zig, and network access once for an Alpine rootfs (in .test-data)
.PHONY: integration
integration: dkl
	@DKL="$${DKL:-$(CURDIR)/bin/dkl}" $(SWIFT) test $(SWIFT_CONFIGURATION) --filter IntegrationTests

.PHONY: verify
verify: all test integration

# the widely used images, each pulled, checked and removed: on a release build
.PHONY: compat
compat: release
	@DKL="$(CURDIR)/bin/dkl" scripts/compat.sh $(IMAGES)

# where time goes: the general and the file-call benchmarks, on a release build
.PHONY: bench
bench: release
	@DKL="$(CURDIR)/bin/dkl" scripts/bench/run.sh

.PHONY: install
install: release
	@install -d "$(INSTALL_BIN)"
	@install -m 755 bin/dkl "$(INSTALL_BIN)/dkl"
	@echo "installed $(INSTALL_BIN)/dkl"

.PHONY: fmt
fmt:
	@$(SWIFT) format --recursive --configuration .swift-format -i $(SWIFT_SRC)

.PHONY: check
check:
	@$(SWIFT) format lint --recursive --strict --configuration .swift-format-nolint $(SWIFT_SRC)

.PHONY: clean
clean:
	@rm -rf bin .build .test-data
