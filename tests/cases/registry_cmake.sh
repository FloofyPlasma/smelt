#!/bin/sh
. "$(dirname "$0")/../lib.sh"
make_tmp

mkdir -p "$TMP/up/include" "$TMP/up/src" "$TMP/up/app"
cat >"$TMP/up/CMakeLists.txt" <<'EOF2'
cmake_minimum_required(VERSION 3.16)
project(greet C)
option(BUILD_SHARED_LIBS "build shared" OFF)
add_library(greet src/greet.c)
target_include_directories(greet PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
install(TARGETS greet LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)
install(FILES include/greet.h DESTINATION include)
EOF2
echo '#pragma once
int greet_value(void);' >"$TMP/up/include/greet.h"
echo '#include "greet.h"
int greet_value(void) { return 42; }' >"$TMP/up/src/greet.c"
cd "$TMP/up" && git init -q && git add -A && git commit -qm upstream
UP=$(git rev-parse HEAD)

mkdir -p "$TMP/reg/packages/greet/1.0.0"
cat >"$TMP/reg/packages/greet/1.0.0/source.smelt" <<EOF2
source "greet" {
  git = "file://$TMP/up";
  commit = "$UP";
}
EOF2
cat >"$TMP/reg/packages/greet/1.0.0/overlay.smelt" <<'EOF2'
project "greet" {
  version = "1.0.0";
  build = "cmake";
  cmake_options = ["-DBUILD_SHARED_LIBS=ON"];
}
EOF2
cd "$TMP/reg" && git init -q && git add -A && git commit -qm registry
export SMELT_REGISTRY="file://$TMP/reg"

mkdir -p "$TMP/p/src/app"
cat >"$TMP/p/project.smelt" <<'EOF2'
project "p" {
    version = "0.1.0";
}

dependency "greet" {
    registry = "greet";
    version = "1.0.0";
    target = "greet";
}

target "app" {
    type = exe;
    depends = ["greet"];
}
EOF2
cat >"$TMP/p/src/app/main.c" <<'EOF2'
#include <greet.h>
int main(void) { return greet_value() == 42 ? 0 : 1; }
EOF2

cd "$TMP/p"
run_smelt fetch
assert_eq "$RC" 0 "fetch registry cmake package"
run_smelt build
assert_eq "$RC" 0 "build registry cmake package"
assert_contains "$(cat "$TMP/out")" "greet: cmake " "provider line"

CACHE="build/cmake/greet-$(echo "$UP" | cut -c1-12)/tree/CMakeCache.txt"
assert_file "$CACHE" "cmake cache"
grep -q '^CMAKE_C_COMPILER:[A-Z]*=.*clang$' "$CACHE" || fail "C dependency not built with clang"
grep -q '^CMAKE_CXX_COMPILER:[A-Z]*=clang++$' "$CACHE" || fail "C++ dependency not built with clang++"

unset LD_LIBRARY_PATH
run_smelt run
assert_eq "$RC" 0 "run without LD_LIBRARY_PATH"

grep -q 'BUILD_SHARED_LIBS:BOOL=ON' "$CACHE" || fail "overlay cmake_options not applied"

cat >"$TMP/p/project.smelt" <<'EOF2'
project "p" {
    version = "0.1.0";
}

dependency "greet" {
    registry = "greet";
    version = "1.0.0";
    target = "greet";
    cmake_options = ["-DBUILD_SHARED_LIBS=OFF"];
}

target "app" {
    type = exe;
    depends = ["greet"];
}
EOF2
run_smelt build
assert_eq "$RC" 0 "build with per-dependency cmake_options"
grep -q 'BUILD_SHARED_LIBS:BOOL=OFF' "$CACHE" || fail "dependency cmake_options did not override the overlay"

mkdir -p "$TMP/reg/packages/plain/1.0.0"
cat >"$TMP/reg/packages/plain/1.0.0/source.smelt" <<EOF2
source "plain" {
  git = "file://$TMP/up";
  commit = "$UP";
}
EOF2
cat >"$TMP/reg/packages/plain/1.0.0/overlay.smelt" <<'EOF2'
project "plain" {
  version = "1.0.0";
}
EOF2
(cd "$TMP/reg" && git add -A && git -c user.name=t -c user.email=t@t commit -qm plain)
mkdir -p "$TMP/q"
cat >"$TMP/q/project.smelt" <<'EOF2'
project "q" {
    version = "0.1.0";
}

dependency "plain" {
    registry = "plain";
    version = "1.0.0";
    cmake_options = ["-DX=ON"];
}
EOF2
cd "$TMP/q"
run_smelt fetch
assert_eq "$RC" 0 "fetch plain registry package"
run_smelt build
[ "$RC" -ne 0 ] || fail "cmake_options accepted for non-cmake registry package"
assert_contains "$(cat "$TMP/out")" "is not a CMake build" "non-cmake message"
cd "$TMP/p"
cat >"$TMP/p/project.smelt" <<'EOF2'
project "p" {
    version = "0.1.0";
}

dependency "greet" {
    registry = "greet";
    version = "1.0.0";
    target = "greet";
    cmake_options = ["-DBUILD_SHARED_LIBS=OFF"];
}

target "app" {
    type = exe;
    depends = ["greet"];
}
EOF2

cat >"$TMP/reg/packages/greet/1.0.0/overlay.smelt" <<'EOF2'
project "greet" {
  version = "1.0.0";
  build = "cmake";
  cmake_options = ["BUILD_SHARED_LIBS=ON"];
}
EOF2
(cd "$TMP/reg" && git -c user.name=t -c user.email=t@t commit -qam bad)
run_smelt update greet
[ "$RC" -ne 0 ] || fail "non -D cmake option accepted"
assert_contains "$(cat "$TMP/out")" "must start with -D" "option message"

cat >"$TMP/p/project.smelt" <<'EOF2'
project "p" {
    version = "0.1.0";
    build = "cmake";
}
EOF2
run_smelt build
[ "$RC" -ne 0 ] || fail "build = cmake accepted in root project"
assert_contains "$(cat "$TMP/out")" "only supported for registry packages" "root message"

echo "ok"
