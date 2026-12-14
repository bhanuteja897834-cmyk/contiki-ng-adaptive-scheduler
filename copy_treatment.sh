#!/bin/bash
set -e
DIR="$( cd "$( dirname "${BASH_SOURCE[0]}" )" >/dev/null 2>&1 && pwd )"
TARGET_LIB=$(basename "$LIBNAME")
mkdir -p "$DIR/build/cooja"
if [ -f "$DIR/adaptive-scheduler-treatment.cooja" ]; then
    cp -f "$DIR/adaptive-scheduler-treatment.cooja" "$DIR/build/cooja/$TARGET_LIB"
elif [ -f "$DIR/build/cooja/adaptive-scheduler-treatment.cooja" ]; then
    cp -f "$DIR/build/cooja/adaptive-scheduler-treatment.cooja" "$DIR/build/cooja/$TARGET_LIB"
fi
echo "LOADED_TREATMENT_FIRMWARE: $DIR/build/cooja/$TARGET_LIB"
sha256sum "$DIR/build/cooja/$TARGET_LIB"
