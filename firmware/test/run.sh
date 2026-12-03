#!/bin/sh
# Host tests for the firmware's pure logic (no ESP-IDF needed).
set -e
cd "$(dirname "$0")"
out="${TMPDIR:-/tmp}/fzc_test_odo_policy"
cc -Wall -Werror -I../main -o "$out" test_odo_policy.c ../main/odo_policy.c
"$out"
