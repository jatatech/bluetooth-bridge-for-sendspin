#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
mkdir -p .pio
for test in settings release; do
    c++ -std=c++20 -Isrc -Imanaged_components/bblanchon__arduinojson/src "tests/$test.cpp" -o ".pio/$test-test"
    ".pio/$test-test"
done
for target in 0 1; do
    c++ -std=c++20 -O2 -Wall -Wextra -Isrc -Itests/host -DBRIDGE_TOUCH=$target tests/playback.cpp -o .pio/playback-test
    .pio/playback-test
done
c++ -std=c++20 -O2 -Wall -Wextra -Isrc -DBRIDGE_TOUCH=1 tests/cover_colour.cpp -o .pio/cover-colour-test
.pio/cover-colour-test
