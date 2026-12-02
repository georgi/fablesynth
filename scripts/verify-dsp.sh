#!/usr/bin/env bash
# End-to-end Zone 1 DSP & Plugin verification script.
# Runs:
#   1. Standard Release CMake build of headless DSP tests + ctest
#   2. Dedicated ASan + UBSan build (juce/build-asan)
#   3. Dedicated Clang RealtimeSanitizer build (juce/build-rtsan) if supported
#   4. auval (if AU bundles are installed) & pluginval (if available in PATH)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
JUCE_DIR="$ROOT_DIR/juce"

if command -v sysctl >/dev/null 2>&1; then
    NPROC="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
elif command -v nproc >/dev/null 2>&1; then
    NPROC="$(nproc)"
else
    NPROC=4
fi

DSP_TARGETS=(
    dsp_audit_test
    engine_test
    drum_engine_test
    drum_rhythm_test
    bass_engine_test
    bl1_quality_test
    declick_test
    sq4_engine_test
    step_edit_ops_test
    audio_meter_test
    automix_test
)

STEP1_STATUS="PENDING"
STEP2_STATUS="PENDING"
STEP3_STATUS="PENDING"
STEP4_AUVAL_STATUS="PENDING"
STEP4_PLUGINVAL_STATUS="PENDING"

# ----------------------------------------------------------------------------
# 1. Standard Release CMake build + ctest
# ----------------------------------------------------------------------------
echo "=== [1/4] Standard Release Zone 1 DSP build & ctest ==="
BUILD_STD="$JUCE_DIR/build-dsp"
cmake -S "$JUCE_DIR" -B "$BUILD_STD" \
    -DFABLE_BUILD_PLUGIN=OFF \
    -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD_STD" --target "${DSP_TARGETS[@]}" -j"$NPROC"
ctest --test-dir "$BUILD_STD" --output-on-failure
"$BUILD_STD/dsp_audit_test" --bench
STEP1_STATUS="PASSED"

# ----------------------------------------------------------------------------
# 2. Dedicated ASan + UBSan build (juce/build-asan)
# ----------------------------------------------------------------------------
echo ""
echo "=== [2/4] ASan + UBSan DSP build & tests (juce/build-asan) ==="
BUILD_ASAN="$JUCE_DIR/build-asan"
cmake -S "$JUCE_DIR" -B "$BUILD_ASAN" \
    -DFABLE_BUILD_PLUGIN=OFF \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DFABLE_ENABLE_ASAN_UBSAN=ON
cmake --build "$BUILD_ASAN" --target "${DSP_TARGETS[@]}" -j"$NPROC"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
if [[ "$(uname -s)" == "Darwin" ]]; then
    export ASAN_OPTIONS="detect_leaks=0:halt_on_error=1"
else
    export ASAN_OPTIONS="halt_on_error=1"
fi
ctest --test-dir "$BUILD_ASAN" --output-on-failure
STEP2_STATUS="PASSED"

# ----------------------------------------------------------------------------
# 3. Dedicated Clang RTSan build (juce/build-rtsan)
# ----------------------------------------------------------------------------
echo ""
echo "=== [3/4] Clang RealtimeSanitizer (RTSan) DSP build (juce/build-rtsan) ==="
RTSAN_CXX=""
RTSAN_CC=""
for cand in "/opt/homebrew/opt/llvm/bin/clang++" "/usr/local/opt/llvm/bin/clang++" "${CXX:-}" "clang++"; do
    [[ -z "$cand" ]] && continue
    if command -v "$cand" >/dev/null 2>&1 || [[ -x "$cand" ]]; then
        if printf 'void f() [[clang::nonblocking]] {}\nint main(){ f(); return 0; }\n' \
            | "$cand" -std=c++17 -fsanitize=realtime -x c++ - -o /tmp/fable_rtsan_probe.$$ 2>/dev/null; then
            rm -f /tmp/fable_rtsan_probe.$$
            RTSAN_CXX="$cand"
            RTSAN_CC="${cand%++}"
            break
        fi
        rm -f /tmp/fable_rtsan_probe.$$
    fi
done

if [[ -n "$RTSAN_CXX" ]]; then
    echo "Using RTSan compiler: $RTSAN_CXX"
    BUILD_RTSAN="$JUCE_DIR/build-rtsan"
    cmake -S "$JUCE_DIR" -B "$BUILD_RTSAN" \
        -DCMAKE_C_COMPILER="$RTSAN_CC" \
        -DCMAKE_CXX_COMPILER="$RTSAN_CXX" \
        -DFABLE_BUILD_PLUGIN=OFF \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DFABLE_ENABLE_RTSAN=ON
    cmake --build "$BUILD_RTSAN" --target dsp_audit_test -j"$NPROC"
    "$BUILD_RTSAN/dsp_audit_test"
    STEP3_STATUS="PASSED ($RTSAN_CXX)"
else
    echo "SKIPPED (RTSan compiler unavailable)"
    STEP3_STATUS="SKIPPED (RTSan compiler unavailable)"
fi

# ----------------------------------------------------------------------------
# 4. Host Plugin Validation (auval & pluginval)
# ----------------------------------------------------------------------------
echo ""
echo "=== [4/4] Host Plugin Validation (auval & pluginval) ==="

# 4a. auval (macOS Audio Unit validation)
if command -v auval >/dev/null 2>&1; then
    AU_FOUND=0
    AU_LIST=(
        "Fwt1:FableSynth WT-1"
        "Fbl1:FableSynth BL-1"
        "Fdr1:FableSynth DR-1"
        "Fsq4:FableSynth SQ-4"
    )
    for entry in "${AU_LIST[@]}"; do
        code="${entry%%:*}"
        name="${entry#*:}"
        if [[ -d "$HOME/Library/Audio/Plug-Ins/Components/${name}.component" ]] \
            || [[ -d "/Library/Audio/Plug-Ins/Components/${name}.component" ]]; then
            AU_FOUND=1
            echo "Running auval -v aumu $code Fabl ($name)..."
            auval -v aumu "$code" Fabl
        fi
    done
    if [[ "$AU_FOUND" -eq 1 ]]; then
        STEP4_AUVAL_STATUS="PASSED"
    else
        echo "auval: SKIPPED (no FableSynth AU bundles installed)"
        STEP4_AUVAL_STATUS="SKIPPED (no AU bundles installed)"
    fi
else
    echo "auval: SKIPPED (auval unavailable)"
    STEP4_AUVAL_STATUS="SKIPPED (auval unavailable)"
fi

# 4b. pluginval (--strictness-level 10 --rtcheck enabled)
if command -v pluginval >/dev/null 2>&1; then
    BUNDLES=()
    for pattern in \
        "$JUCE_DIR/build/"*"_artefacts/Release/VST3/"*.vst3 \
        "$HOME/Library/Audio/Plug-Ins/VST3/FableSynth"*.vst3; do
        for path in $pattern; do
            if [[ -e "$path" ]]; then
                BUNDLES+=("$path")
            fi
        done
    done
    if [[ "${#BUNDLES[@]}" -gt 0 ]]; then
        for b in "${BUNDLES[@]}"; do
            echo "Running pluginval on $b..."
            pluginval --strictness-level 10 --rtcheck enabled --validate "$b"
        done
        STEP4_PLUGINVAL_STATUS="PASSED"
    else
        echo "pluginval: SKIPPED (no VST3 plugin bundles found)"
        STEP4_PLUGINVAL_STATUS="SKIPPED (no plugin bundles found)"
    fi
else
    echo "pluginval: SKIPPED (pluginval unavailable)"
    STEP4_PLUGINVAL_STATUS="SKIPPED (pluginval unavailable)"
fi

echo ""
echo "=== DSP Verification Summary ==="
echo "  1. Release DSP + ctest : $STEP1_STATUS"
echo "  2. ASan + UBSan        : $STEP2_STATUS"
echo "  3. Clang RTSan         : $STEP3_STATUS"
echo "  4a. auval              : $STEP4_AUVAL_STATUS"
echo "  4b. pluginval          : $STEP4_PLUGINVAL_STATUS"
