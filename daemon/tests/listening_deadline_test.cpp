#include "assistant/listening_deadline.hpp"
#include <cassert>
using namespace std::chrono_literals;
int main() {
    using openstation::listening_deadline_expired;
    using openstation::openai_listening_deadline_expired;
    // Requested 3-second follow-up; an empty/echo turn must keep the original
    // elapsed anchor even when idle is refreshed by microphone noise.
    assert(!openai_listening_deadline_expired(2999ms,2999ms,3,true,false));
    assert(openai_listening_deadline_expired(0ms,3000ms,3,true,false));
    assert(openai_listening_deadline_expired(0ms,4500ms,3,true,false));
    assert(!openai_listening_deadline_expired(0ms,3500ms,3,true,true));
    assert(listening_deadline_expired(3s,3s,3,true));
    assert(!openai_listening_deadline_expired(4999ms, 4999ms, 5, true, false));
    assert(openai_listening_deadline_expired(5s, 5s, 5, true, false));
    // Noise spikes may refresh idle, but cannot refresh the absolute window.
    assert(openai_listening_deadline_expired(0s, 5s, 5, true, false));
    // A command started near the boundary is allowed to finish.
    assert(!openai_listening_deadline_expired(0s, 6s, 5, true, true));
    assert(openai_listening_deadline_expired(5s, 9s, 5, true, true));
    // Even continuous falsely classified noise cannot hold the session for minutes.
    assert(openai_listening_deadline_expired(0s, 30s, 5, true, true));
    assert(!openai_listening_deadline_expired(7s, 7s, 5, false, false));
    assert(!listening_deadline_expired(7s, 7s, 8, true));
    assert(listening_deadline_expired(8s, 8s, 8, true));
    assert(!listening_deadline_expired(0s, 9s, 8, true));
    assert(listening_deadline_expired(0s, 10s, 8, true));
    assert(!listening_deadline_expired(0s, 0s, 8, true));
    assert(!listening_deadline_expired(7s, 7s, 2, false));
    assert(listening_deadline_expired(8s, 8s, 2, false));
    assert(!listening_deadline_expired(3s, 3s, 4, true));
    assert(listening_deadline_expired(4s, 4s, 4, true));
    assert(!listening_deadline_expired(0s, 5s, 4, true));
    assert(listening_deadline_expired(0s, 6s, 4, true));
    assert(!listening_deadline_expired(0s, 31s, 30, true));
    assert(listening_deadline_expired(0s, 32s, 30, true));
    assert(!listening_deadline_expired(0s, 10s, 4, true, true));
    assert(listening_deadline_expired(0s, 18s, 4, true, true));
    assert(!listening_deadline_expired(0s, 18s, 4, false, true));
    assert(listening_deadline_expired(0s, 24s, 4, false, true));
}
