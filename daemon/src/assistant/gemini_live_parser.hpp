#pragma once

#include "assistant/live_event.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace openstation {

// Pure parsing of ONE Gemini Live server text frame into provider-neutral
// events. The field walk order is the legacy handle_server_json order, so a
// frame carrying several fields yields its events in the order the old code
// handled them. No logging, no state: the session worker decides what to do
// with each event. Non-JSON or non-object frames yield an empty vector.
//
// Per frame: "error" object -> Error (text = message, error_kind classified,
// fatal left false); "setupComplete" present -> Ready; "goAway" present ->
// GoingAway; "toolCall" object -> one ToolCalls; "serverContent" -> Interrupted,
// UserTextDelta, ModelTurnBegin + ModelAudio/ModelTextDelta per part,
// ModelTextDelta for outputTranscription, TurnDone for turnComplete or
// generationComplete. "interactionStatus" is ignored (thinking is locked off).
std::vector<live::LiveEvent> parse_gemini_server_json(const std::string& raw);

// Classifies a clean WebSocket close like the legacy retry logic did:
// 1007/1006/0 or a geo reason -> GeoBlocked (try the alternate route),
// 1011 or a billing reason -> Quota (retry without googleSearch), else None.
live::ErrorKind classify_gemini_close(uint16_t code, const std::string& reason);

} // namespace openstation
