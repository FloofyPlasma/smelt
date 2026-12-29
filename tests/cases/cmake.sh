#!/bin/sh
. "$(dirname "$0")/../lib.sh"
make_tmp

mkdir -p "$TMP/greet/include" "$TMP/greet/src"
cat >"$TMP/greet/CMakeLists.txt" <<'EOF2'
cmake_minimum_required(VERSION 3.16)
project(greet C)
add_library(greet STATIC src/greet.c)
target_include_directories(greet PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
install(TARGETS greet ARCHIVE DESTINATION lib)
install(FILES include/greet.h DESTINATION include)
EOF2
cat >"$TMP/greet/include/greet.h" <<'EOF2'
#pragma once
int greet_value(void);
EOF2
cat >"$TMP/greet/src/greet.c" <<'EOF2'
#include "greet.h"
int greet_value(void) { return 42; }
EOF2

mkdir -p "$TMP/p/src/app"
cat >"$TMP/p/project.smelt" <<'EOF2'
project "p" {
    version = "0.1.0";
}

dependency "greet" {
    cmake = "../greet";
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
run_smelt build
assert_eq "$RC" 0 "build with cmake dependency"
assert_contains "$(cat "$TMP/out")" "greet: cmake " "provider line"
assert_contains "$(cat "$TMP/out")" "cmake done" "cmake finished"
assert_file build/cmake/greet/prefix/lib/libgreet.a "installed archive"
run_smelt run
assert_eq "$RC" 0 "app calls into the cmake library"
run_smelt build
assert_eq "$RC" 0 "second build reuses cmake output"

run_smelt compdb
assert_eq "$RC" 0 "compdb"
grep -q -- '-isystem' compile_commands.json || fail "cmake include not passed as -isystem"
grep -q 'prefix/include' compile_commands.json || fail "prefix include path missing"

cat >"$TMP/p/project.smelt" <<'EOF2'
project "p" {
    version = "0.1.0";
}

dependency "greet" {
    cmake = "../greet";
    target = "no-such-lib";
}

target "app" {
    type = exe;
    depends = ["greet"];
}
EOF2
run_smelt build
[ "$RC" -ne 0 ] || fail "wrong target name accepted"
assert_contains "$(cat "$TMP/out")" "installed no libno-such-lib" "missing library message"

cat >"$TMP/p/project.smelt" <<'EOF2'
project "p" {
    version = "0.1.0";
}

dependency "greet" {
    cmake = "../greet";
    version = "1.0.0";
}

target "app" {
    type = exe;
    depends = ["greet"];
}
EOF2
run_smelt check
[ "$RC" -ne 0 ] || fail "cmake with version accepted"
assert_contains "$(cat "$TMP/out")" "'cmake' cannot be combined" "conflict message"

echo "ok"
