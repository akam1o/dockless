#!/bin/sh
set -eu
swift build --package-path .build/checkouts/swift-protobuf --scratch-path .build/protoc-tools --product protoc-gen-swift
bin=$(swift build --package-path .build/checkouts/swift-protobuf --scratch-path .build/protoc-tools --show-bin-path)
PATH="$bin:$PATH" protoc -I contrib --swift_out=Sources/DklCore/BuildKit contrib/buildkit.proto
