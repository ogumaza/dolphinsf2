// SPDX-License-Identifier: MIT

// The effect on aux A, the bus that CC91 sends to, in the MusyX games and the pieces of Red, and the reverb time that
// it gives a MIDI file. Both put one of the reverbs of MusyX or of the SDK's AXFX library there. The two reverbs take
// the same settings (ntdlib/musyx/reverb.h).

#pragma once

#include <optional>
#include <span>
#include <vector>

#include "ntdlib/musyx/reverb.h"
#include "ntdlib/sequence_export/steps/reverb_times.h"

#include "jaudio.h"

namespace dolphinsf2
{

// The effect on aux A while the game plays a sound: a reverb with `reverb`. Without its settings, nothing has read the
// effect, unless `empty`. With `empty`, the game puts no effect on aux A, and the console drops what reaches it.
struct AuxA
{
    std::optional<ntdlib::musyx::ReverbSettings> reverb;
    bool empty = false;
};

// Gives `perf` the reverb time of the effect on aux A. The time of a reverb is its time setting
// (ntdlib::musyx::ReverbTime). An effect that nothing has read gives no time, and the approximations name it. Without
// an effect on aux A, each CC91 becomes 0, and the file gets no time.
inline void SetAuxATime(Performance& perf, const AuxA& aux_a)
{
    namespace steps = ntdlib::sequence_export::steps;

    if (aux_a.empty)
    {
        for (std::vector<seqlib::midi::TrackEvent>& events : perf.tracks)
        {
            for (seqlib::midi::TrackEvent& e : events)
            {
                if (e.kind == seqlib::midi::EventKind::kReverb)
                {
                    e.value = 0;
                }
            }
        }

        return;
    }

    steps::ReverbEffect effect{.name = aux_a.reverb ? "the reverb on aux A" : "the effect on aux A",
                               .sends = steps::SendsOf(perf)};
    if (aux_a.reverb)
    {
        effect.times = {{.tick = 0, .seconds = ntdlib::musyx::ReverbTime(*aux_a.reverb)}};
    }
    steps::SetReverbTimes(perf, std::span(&effect, 1));
}

} // namespace dolphinsf2
