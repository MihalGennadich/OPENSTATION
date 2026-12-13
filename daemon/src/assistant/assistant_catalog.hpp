#pragma once

#include "config.hpp"
#include "utils/json_min.hpp"

#include <ctime>
#include <initializer_list>
#include <string>

namespace openstation {

// --- Shared string/JSON helpers (moved out of assistant_manager.cpp) ---
std::string trim_str(std::string s);
json::Value make_prop(const char* type, const char* desc);
json::Value make_enum_prop(const char* desc, std::initializer_list<const char*> vals);
json::Value make_func_decl(const char* name,
                           const char* desc,
                           json::Value props,
                           std::initializer_list<const char*> required,
                           bool non_blocking);
int parse_pcm_sample_rate(const std::string& mime);
bool contains_ci(const std::string& hay, const std::string& needle);

// --- Tool catalogue / system prompt / Gemini setup builder ---
//
// Split of the former AssistantManager::build_setup_json into host-testable
// pieces. For identical inputs the emitted JSON is byte-identical to the legacy
// builder (verified by daemon/tests/tools/dump_legacy_setup.cpp).

// Body of the system instruction: persona/gender rules, personalized custom
// prompt, date line, OpenStation capability notes, optional agent-mode note,
// runtime context, plugin instructions and memory notes. `now` replaces the
// legacy std::time(nullptr) so the text is reproducible in tests.
std::string build_system_prompt_text(const AssistantConfig& c,
                                     bool is_male_voice,
                                     const std::string& runtime_ctx,
                                     const std::string& plugin_instr,
                                     std::time_t now);

// Gemini functionDeclarations for every built-in tool (plus shell_exec/adb_exec
// under agent_mode) with the provider's voices in set_assistant_voice, followed
// by `plugin_tools` verbatim when it is an array.
json::Value build_tool_decls(const AssistantConfig& c, const char* provider, const json::Value& plugin_tools);

// Wraps the system text and declarations into the Gemini Live {"setup":{...}}
// client message. `announcement` drops the tools array (one-way speech),
// `manual_activity` disables server VAD (remote/ptt capture).
json::Value build_gemini_setup(const AssistantConfig& c,
                               bool announcement,
                               bool manual_activity,
                               const std::string& sys_text,
                               const json::Value& tool_decls);

// Grammatical gender of a voice id for the given provider ("gemini" keeps the
// legacy assistant_personalization.hpp logic, "openai" uses the voice table).
bool is_male_voice(const std::string& voice_name, const char* provider);

} // namespace openstation
