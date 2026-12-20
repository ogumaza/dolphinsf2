// SPDX-License-Identifier: MIT

// Unit tests of the reverb time that the effect on aux A gives a MIDI file (SetAuxATime), with performances built in
// memory.

#include "aux_a.h"

#include <cstdint>
#include <string>
#include <vector>

#include "xsflib/testing/check.h"

#include "jaudio.h"
#include "test_helpers.h"
#include "unit_tests.h"

namespace dolphinsf2::testing
{
namespace
{

using xsflib::testing::Check;

// A performance of one track: CC91 at `send` on tick 96, then a note from tick 96 to tick 192.
Performance SendingNote(uint8_t send)
{
    Performance perf;
    perf.tracks[0] = {
        {.tick = 96, .kind = EventKind::kReverb, .value = send},
        {.tick = 96, .kind = EventKind::kNoteOn, .key = 60, .value = 100, .note = 1},
        {.tick = 192, .kind = EventKind::kNoteOff, .key = 60, .note = 1},
    };
    return perf;
}

// A reverb whose settings are known gives the file its time setting, from tick 0, though the first send comes later.
void TestAuxAReverb()
{
    Performance perf = SendingNote(100);
    SetAuxATime(perf, {.reverb = ntdlib::musyx::ReverbSettings{.coloration = 0.5f, .mix = 0.8f, .time = 1.5f}});

    Check(perf.reverb_times.size() == 1, "a reverb on aux A gives one reverb time");
    Check(!perf.reverb_times.empty() && perf.reverb_times[0].tick == 0, "the reverb time starts at tick 0");
    Check(!perf.reverb_times.empty() && perf.reverb_times[0].seconds == 1.5, "the reverb time is the time setting");
    Check(ValuesOf(perf, 0, EventKind::kReverb) == std::vector<int>{100}, "the send stays as the game sets it");
    Check(perf.approximations.empty(), "a reverb with known settings is no approximation");
}

// Without an effect on aux A, as in Mario Golf, every send becomes 0 and the file gets no reverb time.
void TestAuxAEmpty()
{
    Performance perf = SendingNote(100);
    SetAuxATime(perf, {.empty = true});

    Check(ValuesOf(perf, 0, EventKind::kReverb) == std::vector<int>{0}, "a send to an empty aux A becomes 0");
    Check(perf.reverb_times.empty(), "an empty aux A gives no reverb time");
    Check(perf.approximations.empty(), "an empty aux A is no approximation");
}

// An effect that nothing has read gives no reverb time, and the approximations name it with the notes that send to it.
void TestAuxAUnread()
{
    Performance perf = SendingNote(100);
    SetAuxATime(perf, {});

    Check(perf.reverb_times.empty(), "an unread effect gives no reverb time");
    Check(ValuesOf(perf, 0, EventKind::kReverb) == std::vector<int>{100}, "the send to an unread effect stays");
    const std::string unknown = "reverb time of the effect on aux A (unknown: the synth's default)";
    Check(perf.approximations.size() == 1 && perf.approximations.contains(unknown) &&
              perf.approximations.at(unknown) == 1,
          "the approximations name the unread effect with its one sending note");

    Performance silent = SendingNote(0);
    SetAuxATime(silent, {});
    Check(silent.reverb_times.empty() && silent.approximations.empty(),
          "a piece that sends nothing gets no time and no approximation");
}

} // namespace

void RunAuxATests()
{
    TestAuxAReverb();
    TestAuxAEmpty();
    TestAuxAUnread();
}

} // namespace dolphinsf2::testing
