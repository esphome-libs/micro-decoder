#!/bin/bash

# Run cppcheck whole-program analysis on first-party sources
#
# Complements clang-tidy: cppcheck sees every first-party source in one pass,
# so its unusedFunction check can flag functions with no caller anywhere in
# the project -- something a per-translation-unit tool cannot do. The scan
# includes host_examples/, tests/, and examples/ so public API entry points
# have visible callers; anything unusedFunction still flags is dead beyond
# the API surface.

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(dirname "$SCRIPT_DIR")"

if ! command -v cppcheck &> /dev/null; then
    echo "Error: cppcheck not found (brew install cppcheck / apt-get install cppcheck)"
    exit 1
fi

cd "$ROOT_DIR"

# Suppressions:
#   useStlAlgorithm -- raw loops are often clearer; stylistic nag
#   missingInclude* -- system, libcurl, and ESP-IDF headers are not resolvable
#       here; cppcheck analyzes without them
#
# examples/ compiles against ESP-IDF headers cppcheck can't see; that only
# shallows the analysis of those files, it doesn't produce false positives.
#
# The file list comes from git (tracked plus untracked-but-not-ignored), not a
# directory walk: local build trees such as tests/build-local/_deps hold
# thousands of fetched codec sources, and a hand-kept -i list never keeps up
# with every build directory name.
#
# decode_benchmark/main/main.cpp is skipped: it includes ~130k lines of
# embedded audio arrays (test_audio_*.h), which took ~2 minutes to tokenize
# and still parse even with -i / --config-exclude. Every API it calls also
# has a caller in tests/ or host_examples/, so unusedFunction loses nothing.
git ls-files --cached --others --exclude-standard -- \
    'src/*.c' 'src/*.cpp' \
    'host_examples/*.c' 'host_examples/*.cpp' \
    'tests/*.c' 'tests/*.cpp' \
    'examples/*.c' 'examples/*.cpp' \
    ':!examples/decode_benchmark/main/main.cpp' |
cppcheck \
    --file-list=- \
    --enable=warning,style,unusedFunction \
    --std=c++17 \
    --inline-suppr \
    --quiet \
    --error-exitcode=1 \
    --suppress=missingIncludeSystem \
    --suppress=missingInclude \
    --suppress=useStlAlgorithm \
    -I include \
    -I src \
    -I host_examples/common

echo "cppcheck passed"
