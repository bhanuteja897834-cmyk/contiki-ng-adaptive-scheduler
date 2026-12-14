#!/bin/bash
set -e
DIR="$( cd "$( dirname "${BASH_SOURCE[0]}" )" >/dev/null 2>&1 && pwd )"
TARGET_LIB=$(basename "$LIBNAME")
mkdir -p "$DIR/build/cooja"
if [ -f "$DIR/adaptive-scheduler-baseline.cooja" ]; then
    cp -f "$DIR/adaptive-scheduler-baseline.cooja" "$DIR/build/cooja/$TARGET_LIB"
elif [ -f "$DIR/build/cooja/adaptive-scheduler-baseline.cooja" ]; then
    cp -f "$DIR/build/cooja/adaptive-scheduler-baseline.cooja" "$DIR/build/cooja/$TARGET_LIB"
fi
echo "LOADED_BASELINE_FIRMWARE: $DIR/build/cooja/$TARGET_LIB"
sha256sum "$DIR/build/cooja/$TARGET_LIB"
