#!/usr/bin/env bash
# Host unit tests of the daemon (standalone int main()+assert programs).
#
# Every test is compiled with assertions ENABLED (-UNDEBUG): toolchains define
# NDEBUG under -O1/-O2, which would silently turn assert() into a no-op.
#
# Compiler: $CXX if set, else g++, else `python -m ziglang c++` (portable clang;
# `pip install ziglang`), which also works on Windows hosts. On Windows the
# POSIX shims of host_posix_shims.hpp are force-included for tests that link
# config.cpp (mkdir/fsync/localtime_r).
#
# Usage: daemon/tests/run_tests.sh           # from any directory
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SRC="$ROOT/daemon/src"
OUT="${TMPDIR:-${TEMP:-/tmp}}/openstation_host_tests"
mkdir -p "$OUT"

if [ -n "${CXX:-}" ]; then
  :
elif command -v g++ >/dev/null 2>&1; then
  CXX="g++"
else
  CXX="python -m ziglang c++"
fi

EXTRA=()
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*|Windows*) EXTRA=(-include "$ROOT/daemon/tests/host_posix_shims.hpp") ;;
esac

BASEFLAGS=(-std=c++17 -O1 -UNDEBUG -Wall -Wextra -Wno-unused-parameter -I "$SRC" -I "$ROOT/daemon/third_party/mbedtls/include")
CXXFLAGS=("${BASEFLAGS[@]}" ${EXTRA[@]+"${EXTRA[@]}"})

# name|sources (relative to $ROOT)
TESTS=(
  "volume_command_test|daemon/tests/volume_command_test.cpp"
  "grounded_search_test|daemon/tests/grounded_search_test.cpp daemon/src/net/grounded_search.cpp"
  "conversation_context_test|daemon/tests/conversation_context_test.cpp"
  "wake_interrupt_policy_test|daemon/tests/wake_interrupt_policy_test.cpp"
  "wake_recovery_test|daemon/tests/wake_recovery_test.cpp"
  "music_speech_gate_test|daemon/tests/music_speech_gate_test.cpp"
  "music_router_test|daemon/tests/music_router_test.cpp"
  "short_music_command_test|daemon/tests/short_music_command_test.cpp daemon/src/assistant/gemini_live_parser.cpp daemon/src/assistant/assistant_catalog.cpp"
  "music_reply_policy_test|daemon/tests/music_reply_policy_test.cpp"
  "live_turn_policy_test|daemon/tests/live_turn_policy_test.cpp"
  "listening_deadline_test|daemon/tests/listening_deadline_test.cpp"
  "quick_media_commands_test|daemon/tests/quick_media_commands_test.cpp"
  "assistant_intents_test|daemon/tests/assistant_intents_test.cpp"
  "wake_word_policy_test|daemon/tests/wake_word_policy_test.cpp"
  "voice_gain_policy_test|daemon/tests/voice_gain_policy_test.cpp"
  "timer_manager_test|daemon/tests/timer_manager_test.cpp daemon/src/assistant/timer_manager.cpp"
  "assistant_personality_config_test|daemon/tests/assistant_personality_config_test.cpp daemon/src/config.cpp"
  "ws_extra_headers_test|daemon/tests/ws_extra_headers_test.cpp"
  "resampler_16_24_test|daemon/tests/resampler_16_24_test.cpp"
  "assistant_voices_test|daemon/tests/assistant_voices_test.cpp"
  "live_event_gemini_parser_test|daemon/tests/live_event_gemini_parser_test.cpp daemon/src/assistant/gemini_live_parser.cpp daemon/src/assistant/assistant_catalog.cpp"
  "openai_realtime_test|daemon/tests/openai_realtime_test.cpp daemon/src/assistant/openai_realtime.cpp"
)

fail=0
pass=0
cd "$ROOT" || exit 1
for entry in "${TESTS[@]}"; do
  name="${entry%%|*}"
  sources="${entry#*|}"
  exe="$OUT/$name"
  read -r -a src_arr <<< "$sources"
  if ! $CXX "${CXXFLAGS[@]}" "${src_arr[@]}" -o "$exe" 2>"$OUT/$name.build.log"; then
    echo "BUILD FAIL  $name (see $OUT/$name.build.log)"
    fail=$((fail + 1))
    continue
  fi
  if "$exe" >"$OUT/$name.run.log" 2>&1; then
    echo "PASS        $name"
    pass=$((pass + 1))
  else
    echo "FAIL        $name (see $OUT/$name.run.log)"
    fail=$((fail + 1))
  fi
done

# Golden frame: the Gemini setup built by assistant_catalog must stay byte-identical
# to the legacy inline builder (daemon/tests/golden/gemini_setup_default.json).
exe="$OUT/golden_setup"
# The harness carries its own POSIX shims (the legacy snapshot needs them too).
if ! $CXX "${BASEFLAGS[@]}" daemon/tests/tools/dump_legacy_setup.cpp daemon/src/assistant/assistant_catalog.cpp -o "$exe" 2>"$OUT/golden_setup.build.log"; then
  echo "BUILD FAIL  golden_setup (see $OUT/golden_setup.build.log)"
  fail=$((fail + 1))
else
  "$exe" >"$OUT/golden_setup.run.log" 2>&1 && { echo "PASS        golden_setup"; pass=$((pass + 1)); } || { echo "FAIL        golden_setup (see $OUT/golden_setup.run.log)"; fail=$((fail + 1)); }
fi

if command -v node >/dev/null 2>&1; then
  if node daemon/tests/web_search_sources_test.cjs; then pass=$((pass + 1)); else fail=$((fail + 1)); fi
fi

echo "----"
echo "passed: $pass, failed: $fail"
[ "$fail" -eq 0 ]
