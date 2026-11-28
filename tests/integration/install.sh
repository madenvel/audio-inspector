#!/usr/bin/env bash
set -eu
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
cmake --install "$1" --prefix "$dir/install"
cat > "$dir/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(consumer LANGUAGES CXX)
find_package(AudioInspector CONFIG REQUIRED)
add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE AudioInspector::audioinspector)
CMAKE
cat > "$dir/main.cpp" <<'CPP'
#include <audioinspector/model.hpp>
int main() { return !audioinspector::paths({}).empty(); }
CPP
cmake -S "$dir" -B "$dir/build" -DCMAKE_PREFIX_PATH="$dir/install"
cmake --build "$dir/build"
"$dir/build/consumer"
