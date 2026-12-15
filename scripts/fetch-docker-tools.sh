#!/bin/sh
# Docker's own clients, to try `dockless serve` with: the Docker CLI, Buildx and Compose (macOS arm64,
# static builds from Docker's downloads), checked against pinned SHA-256s, into DIR (default
# .test-data/tools): DIR/docker, and plugins under DIR/config/cli-plugins for DOCKER_CONFIG=DIR/config.
set -eu
DIR=${1:-.test-data/tools}
CLI=29.10.1
CLI_SHA=c4fc3a3afe720b76a23d499a8f43d5b9774a09f7b85f1af75d9005b32a7b2cf4
COMPOSE=5.8.1
COMPOSE_SHA=775ddf9cfad37b21a29dd83707481d3806c2a83ed2139bc5f19543857d341d81

mkdir -p "$DIR/config/cli-plugins"
check() { [ "$(shasum -a 256 "$1" | cut -d' ' -f1)" = "$2" ] || { echo "$1: checksum mismatch" >&2; rm -f "$1"; exit 1; }; }
if [ ! -x "$DIR/docker" ]; then
  curl -fsSL --connect-timeout 30 --max-time 600 -o "$DIR/docker.tgz" "https://download.docker.com/mac/static/stable/aarch64/docker-$CLI.tgz"
  check "$DIR/docker.tgz" "$CLI_SHA"
  tar -xzf "$DIR/docker.tgz" -C "$DIR" --strip-components 1 docker/docker
  rm "$DIR/docker.tgz"
fi
if [ ! -x "$DIR/config/cli-plugins/docker-compose" ]; then
  curl -fsSL --connect-timeout 30 --max-time 600 -o "$DIR/config/cli-plugins/docker-compose" "https://github.com/docker/compose/releases/download/v$COMPOSE/docker-compose-darwin-aarch64"
  check "$DIR/config/cli-plugins/docker-compose" "$COMPOSE_SHA"
  chmod +x "$DIR/config/cli-plugins/docker-compose"
fi
BUILDX=0.39.0
BUILDX_SHA=0190e4b9c85510974290f9a597e86c4d8200be782aeaa3df7d756ab4423d6b2d
if [ ! -x "$DIR/config/cli-plugins/docker-buildx" ]; then
  curl -fsSL --connect-timeout 30 --max-time 600 -o "$DIR/config/cli-plugins/docker-buildx" "https://github.com/docker/buildx/releases/download/v$BUILDX/buildx-v$BUILDX.darwin-arm64"
  check "$DIR/config/cli-plugins/docker-buildx" "$BUILDX_SHA"
  chmod +x "$DIR/config/cli-plugins/docker-buildx"
fi
