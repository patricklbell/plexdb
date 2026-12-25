#!/usr/bin/env bash
# build_grpc.sh: build a static gRPC (with Protobuf, Abseil and BoringSSL) for the plugin to link in,
# so that the plugin runs on systems with another gRPC version or none.
#
# usage: build_grpc.sh <install prefix>
#   then configure the plugin with -DCMAKE_PREFIX_PATH=<install prefix>
#   CC and CXX select the compiler
set -euo pipefail

GRPC_TAG="v1.71.0"

mkdir -p "$1"
PREFIX="$(cd "$1" && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

git clone -q --depth 1 --branch "$GRPC_TAG" https://github.com/grpc/grpc.git "$WORK/grpc"
git -C "$WORK/grpc" submodule update -q --init --depth 1 --jobs 4 \
    third_party/abseil-cpp third_party/boringssl-with-bazel third_party/cares/cares \
    third_party/protobuf third_party/re2 third_party/zlib

cmake -S "$WORK/grpc" -B "$WORK/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_CXX_STANDARD=20 \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DBUILD_SHARED_LIBS=OFF \
    -DABSL_PROPAGATE_CXX_STD=ON \
    -DgRPC_BUILD_TESTS=OFF \
    -DgRPC_BUILD_GRPC_CSHARP_PLUGIN=OFF \
    -DgRPC_BUILD_GRPC_NODE_PLUGIN=OFF \
    -DgRPC_BUILD_GRPC_OBJECTIVE_C_PLUGIN=OFF \
    -DgRPC_BUILD_GRPC_PHP_PLUGIN=OFF \
    -DgRPC_BUILD_GRPC_PYTHON_PLUGIN=OFF \
    -DgRPC_BUILD_GRPC_RUBY_PLUGIN=OFF
cmake --build "$WORK/build" --target install > "$WORK/log" || { tail -50 "$WORK/log"; exit 1; }
