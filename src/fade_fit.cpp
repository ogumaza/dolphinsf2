// SPDX-License-Identifier: MIT

// The fit of an envelope to fades in lines in amplitude (see fade_fit.h).

#include "fade_fit.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <span>

#include "seqlib/envelope_fall.h"
#include "seqlib/sf2/units.h"

namespace dolphinsf2
{
namespace
{

namespace sf2 = seqlib::sf2;

// The shortest span in milliseconds that a decay's fit covers.
constexpr double kShortestSpanMs = 1.0;

// The lowest amplitude that the choice of a hold before SoundFont's slowest decay reads, against the peak.
constexpr double kLowestAmplitude = 1e-6;

// The longest time of an SFZ envelope in seconds, the end of the range that sfzformat.com gives ampeg_release.
constexpr double kLongestSfzSeconds = 100.0;

// The holds and the points of the curve that the choice of a hold before SoundFont's slowest decay tries.
constexpr int kSoundFontHolds = 64;
constexpr int kSoundFontPoints = 64;

// The milliseconds of `timecents`.
double TimecentsMs(int timecents)
{
    return 1000.0 * std::exp2(timecents / 1200.0);
}

// The timecents of a fall at `db_per_ms` that falls seqlib's sf2::kEnvelopeFallDb in its time. A rate of 0 never falls:
// it takes the longest time.
int FallTimecents(double db_per_ms)
{
    if (db_per_ms <= 0.0)
    {
        return sf2::kLongestTimecents;
    }

    return sf2::ToTimecents(sf2::kEnvelopeFallDb / db_per_ms, sf2::kShortestTimecents, sf2::kLongestTimecents);
}

// The seconds of a fall at `db_per_ms` that falls seqlib's sfz::kEnvelopeFallDb in its time. A rate of 0 never falls:
// it takes kLongestSfzSeconds.
double FallSeconds(double db_per_ms)
{
    return db_per_ms <= 0.0 ? kLongestSfzSeconds : seqlib::sfz::kEnvelopeFallDb / db_per_ms / 1000.0;
}

// The hold, up to the longest, that brings a SoundFont zone closest to `curve` by least squares in decibels. The
// slowest decay follows the hold down to the sustain of `shape`. The comparison runs from the peak until that decay
// reaches the sustain after the longest hold. A curve whose slow fall starts at once takes a long hold. One that drops
// quickly first and then falls slowly takes a short hold.
double SoundFontHold(const FadeCurve& curve, const FadeShape& shape)
{
    const double kSlowest = sf2::kEnvelopeFallDb / TimecentsMs(sf2::kLongestTimecents);
    const double kLongest = TimecentsMs(sf2::kLongestHoldTimecents);
    const double drop = -shape.sustain_db;
    const double span = kLongest + drop / kSlowest;
    double best = std::numeric_limits<double>::max();
    double best_hold = 0.0;
    for (int h = 0; h <= kSoundFontHolds; h++)
    {
        const double hold = kLongest * h / kSoundFontHolds;
        double error = 0.0;
        for (int i = 0; i < kSoundFontPoints; i++)
        {
            const double t = span * (i + 0.5) / kSoundFontPoints;
            const double curve_db =
                20.0 *
                std::log10(std::max(seqlib::FallAmplitude(curve, shape.attack_ms + t) / shape.peak, kLowestAmplitude));
            const double zone_db = -std::min(std::max(t - hold, 0.0) * kSlowest, drop);
            error += (curve_db - zone_db) * (curve_db - zone_db);
        }

        if (error < best)
        {
            best = error;
            best_hold = hold;
        }
    }

    return best_hold;
}

} // namespace

FadeShape FitFades(const FadeCurve& curve)
{
    FadeShape shape;
    std::size_t peak = 0;
    for (std::size_t i = 1; i < curve.size(); i++)
    {
        if (curve[i].amplitude > curve[peak].amplitude)
        {
            peak = i;
        }
    }

    shape.peak = curve.empty() ? 0.0 : curve[peak].amplitude;
    if (shape.peak <= 0.0)
    {
        shape.peak = 0.0;
        return shape;
    }

    shape.attack_ms = curve[peak].time;

    const double hold = curve.back().amplitude / shape.peak;
    shape.sustain_db = hold > 0.0 ? 20.0 * std::log10(hold) : -sf2::kMaxCentibels / 10.0;
    if (hold >= 1.0)
    {
        return shape;
    }

    const std::span<const seqlib::FallPoint> fall = std::span(curve).subspan(peak);
    const seqlib::HeldFall fit = seqlib::FitHeldFall(fall, kShortestSpanMs);
    shape.hold_ms = fit.hold;
    shape.decay_db_per_ms = fit.rate;

    // SoundFont's slowest decay falls faster than such a decay. A SoundFont zone then holds before it.
    if (shape.decay_db_per_ms < sf2::kEnvelopeFallDb / TimecentsMs(sf2::kLongestTimecents))
    {
        shape.soundfont_hold_ms = SoundFontHold(curve, shape);
    }

    return shape;
}

void SetEnvelope(const FadeShape& shape, sf2::ZoneValues& values)
{
    values.attack = sf2::ToTimecents(shape.attack_ms, sf2::kShortestTimecents, sf2::kLongestTimecents);
    values.hold = sf2::ToTimecents(shape.soundfont_hold_ms.value_or(shape.hold_ms), sf2::kShortestTimecents,
                                   sf2::kLongestHoldTimecents);
    values.decay = shape.decay_db_per_ms > 0.0 ? FallTimecents(shape.decay_db_per_ms) : sf2::kShortestTimecents;
    values.sustain = sf2::SustainCentibels(shape.sustain_db);
    values.release = FallTimecents(shape.release_db_per_ms);
}

seqlib::sfz::AmpEnvelope SfzEnvelope(const FadeShape& shape)
{
    return {.attack = shape.attack_ms / 1000.0,
            .hold = shape.hold_ms / 1000.0,
            .decay = shape.decay_db_per_ms > 0.0 ? FallSeconds(shape.decay_db_per_ms) : 0.0,
            .sustain = 100.0 * std::pow(10.0, shape.sustain_db / 20.0),
            .release = FallSeconds(shape.release_db_per_ms)};
}

} // namespace dolphinsf2
