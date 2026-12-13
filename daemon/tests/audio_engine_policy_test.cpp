#include "hw/audio_engine.hpp"
#include <cassert>
using namespace openstation;

int main() {
    PlaybackStreamClock gap;
    gap.on_real_audio(100, false);
    assert(gap.on_empty(300) == PlaybackGapAction::DrainTail);
    assert(!gap.consume_tail_done_edge());
    assert(gap.on_empty(301) == PlaybackGapAction::WarmIdle);
    assert(gap.consume_tail_done_edge());
    assert(!gap.consume_tail_done_edge());
    assert(gap.on_empty(700) == PlaybackGapAction::WarmIdle);
    assert(gap.on_empty(701) == PlaybackGapAction::CloseStream);

    // Long scheduling/device waits count as actual time, never a nominal +20 ms.
    gap.on_real_audio(1000, true);
    assert(gap.on_empty(2201) == PlaybackGapAction::CloseStream);
    gap.on_real_audio(3000, true);
    assert(gap.on_empty(3601) == PlaybackGapAction::WarmIdle);
    assert(gap.consume_tail_done_edge());
    assert(gap.on_empty(4200) == PlaybackGapAction::WarmIdle);
    assert(gap.on_empty(4201) == PlaybackGapAction::CloseStream);
    // Conversely repeated callbacks at one instant cannot accelerate expiry.
    gap.on_real_audio(5000, true);
    for (int i = 0; i < 100; ++i)
        assert(gap.on_empty(5010) == PlaybackGapAction::DrainTail);
    gap.on_real_audio(6000, false);
    assert(!gap.tail_reported_done && gap.on_empty(5999) == PlaybackGapAction::DrainTail);
    assert(gap.on_empty(6601) == PlaybackGapAction::CloseStream);

    PlaybackResponseLedger ledger;
    assert(ledger.written(0) == 0 && ledger.written(1) == 0);
    ledger.note(0, 900); // warmup/chimes without a response id are never a response
    ledger.note(1, 0);
    assert(ledger.written(1) == 0);
    ledger.note(1, 320);
    ledger.note(2, 500);
    assert(ledger.written(1) == 320 && ledger.written(2) == 500);
    ledger.note(1, 160); // resumed partial chunk / backend reopen under the same id
    assert(ledger.written(1) == 480 && ledger.written(2) == 500);
    for (uint32_t id = 3; id <= 9; ++id) ledger.note(id, id * 10);
    assert(ledger.written(1) == 0 && ledger.written(2) == 500 && ledger.written(9) == 90);
    ledger.note(9, 7);
    assert(ledger.written(9) == 97 && ledger.written(2) == 500);
}
