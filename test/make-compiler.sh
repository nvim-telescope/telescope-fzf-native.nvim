#!/bin/sh
set -eu

cd "$(dirname "$0")/.."
unset CC

check_command() {
    expected=$1
    shift
    recipe=$("$@" -Bn OS=Windows_NT MSYSTEM= build/libfzf.dll)
    if ! printf '%s\n' "$recipe" | grep -F "$expected -O3 " > /dev/null; then
        printf 'Expected compiler %s in:\n%s\n' "$expected" "$recipe" >&2
        return 1
    fi
}

check_command gcc make
check_command gcc make -rR
check_command 'zig cc' env 'CC=zig cc' make
check_command clang env 'CC=zig cc' make CC=clang
