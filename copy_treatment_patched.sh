#!/bin/bash
set -e
TARGET_LIB=$(basename "$LIBNAME")
cp -f "build/cooja/adaptive-scheduler-treatment-patched.cooja" "build/cooja/$TARGET_LIB"
echo "LOADED_TREATMENT_PATCHED_FIRMWARE: build/cooja/$TARGET_LIB"
sha256sum "build/cooja/$TARGET_LIB"
