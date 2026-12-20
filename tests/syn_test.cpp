// SPDX-License-Identifier: MIT

// Unit tests of the conversion of the SDK's MIDI sequencer and synthesizer, with MIDI files built in memory, the made-up
// wavetable of ntdlib's tests and a made-up pan table of the mixer.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include "ntdlib/dol.h"
#include "ntdlib/flipper/audio_interface.h"
#include "ntdlib/syn/game.h"
#include "ntdlib/syn/known_bugs.h"
#include "ntdlib/syn/voice.h"
#include "ntdlib/testing/syn_files.h"
#include "seqlib/midi/encoder.h"
#include "xsflib/bytes.h"
#include "xsflib/known_bugs.h"
#include "xsflib/testing/check.h"

#include "jaudio.h"
#include "syn_music.h"
#include "test_helpers.h"
#include "unit_tests.h"

namespace dolphinsf2::testing
{
namespace
{

using xsflib::testing::Check;

constexpr uint16_t kDivision = 480;
constexpr uint32_t kPanTable = 0x80000000;

// A mixer's pan table on a sine law, in tenths of a decibel: the left side's level at each pan.
std::vector<uint8_t> SinePanTable()
{
    std::vector<uint8_t> table(128 * 4);
    for (std::size_t p = 0; p < 128; p++)
    {
        const double level = std::cos(static_cast<double>(p) / 127.0 * std::numbers::pi / 2.0);
        const double tenths = p == 127 ? -904.0 : 200.0 * std::log10(level);
        xsflib::StoreBe32(&table[4 * p], static_cast<uint32_t>(static_cast<int32_t>(std::lround(tenths))));
    }

    return table;
}

// A song of one track at 120 beats a minute, with `events` at their ticks, ending at `end`.
std::vector<uint8_t> Song(const std::vector<std::pair<uint64_t, std::vector<uint8_t>>>& events, uint64_t end)
{
    seqlib::midi::TrackEncoder track;
    track.Tempo(0, 120.0);
    for (const auto& [tick, bytes] : events)
    {
        track.Event(tick, bytes);
    }
    track.End(end);

    std::vector<uint8_t> file;
    seqlib::midi::AppendHeader(file, 0, 1, kDivision);
    track.AppendTo(file);

    return file;
}

// The conversion of `song` with the made-up wavetable and samples.
Conversion ConvertMadeUp(const std::vector<uint8_t>& song, const PerformOptions& options = {})
{
    const std::vector<uint8_t> dol_file = DolWithData(kPanTable, SinePanTable());
    const ntdlib::Dol dol = ntdlib::Dol::ParseMain(dol_file);
    const ntdlib::syn::Game game = {.name = "made-up", .pan_table = kPanTable};
    const ntdlib::syn::Mixer mixer(dol, game);
    const std::vector<uint8_t> table = ntdlib::testing::syn_files::MadeUpWavetable();
    const std::vector<uint8_t> samples = ntdlib::testing::syn_files::MadeUpSamples();

    return syn::ConvertSong("song", {.midi = song, .wavetable = table, .samples = samples}, mixer, options);
}

// Controllers 25 and 26 loop the song. Each pass plays the events after the loop start again, spaced as before, and the
// song stops at the loop end of its last pass. The tempo plays at the DSP's rate.
void TestSynLoop()
{
    const std::vector<uint8_t> song = Song({{240, {0xB0, 25, 0}},
                                            {240, {0x90, 60, 100}},
                                            {480, {0x80, 60, 0}},
                                            {960, {0xB0, 26, 0}},
                                            {1200, {0x90, 61, 100}}},
                                           1440);

    const Conversion once = ConvertMadeUp(song);
    const Conversion twice = ConvertMadeUp(song, {.loops = 2});

    const std::optional<Performance::Loop> loop = once.performance.loop;
    Check(loop && loop->start == 240 && loop->end == 960, "the loop runs from controller 25 to controller 26");
    Check(once.performance.end_tick == 960, "one pass ends at the loop end");
    Check(twice.performance.end_tick == 1680, "a second pass adds the loop's length");
    Check(KeysOf(twice.performance, 0, EventKind::kNoteOn) ==
              std::vector<std::pair<uint32_t, int>>{{240, 60}, {960, 60}},
          "each pass plays the loop's note, and the note after the loop end never plays");
    const double bpm = 120.0 * ntdlib::flipper::kDspOutputRate / ntdlib::syn::kAssumedRate;
    Check(!once.performance.tempo.empty() && std::abs(once.performance.tempo[0].bpm - bpm) < 1e-9,
          "the tempo plays at the DSP's rate");
}

// A key without a region plays nothing. The percussive channel takes the percussive key maps. Its notes sound at the
// articulation's pan, and the zone leaves out CC10.
void TestSynKeys()
{
    const std::vector<uint8_t> song = Song({{0, {0x90, 60, 100}},
                                            {0, {0x90, 62, 100}},
                                            {0, {0x90, 63, 100}},
                                            {0, {0x99, 36, 100}},
                                            {0, {0x99, 60, 100}},
                                            {480, {0x80, 60, 0}},
                                            {480, {0x80, 62, 0}},
                                            {480, {0x80, 63, 0}},
                                            {480, {0x89, 36, 0}},
                                            {480, {0x89, 60, 0}}},
                                           960);

    const Conversion c = ConvertMadeUp(song);

    Check(KeysOf(c.performance, 0, EventKind::kNoteOn) == std::vector<std::pair<uint32_t, int>>{{0, 60}},
          "melodic key 60 plays, and keys 62 and 63 play nothing");
    Check(KeysOf(c.performance, 9, EventKind::kNoteOn) == std::vector<std::pair<uint32_t, int>>{{0, 36}},
          "percussive key 36 plays, and key 60 plays nothing");
    Check(c.performance.presets.size() == 2 && c.performance.presets[0].bank == 0 &&
              c.performance.presets[1].bank == 1,
          "a preset for the melodic program and one for the percussive program");
}

// CC10 places a voice where the mixer's pan table does, by the SoundFont's default CC10 modulator: (value - 64) / 64.
// Each channel with notes starts without reverb.
void TestSynPanAndReverb()
{
    const std::vector<uint8_t> song =
        Song({{0, {0xB0, 10, 0}}, {0, {0x90, 60, 100}}, {240, {0xB0, 10, 64}}, {480, {0x80, 60, 0}}}, 960);

    const Conversion c = ConvertMadeUp(song);

    Check(ValuesOf(c.performance, 0, EventKind::kPan) == std::vector<int>{0, 64}, "CC10 0 and 64 place the voice");
    Check(ValuesOf(c.performance, 0, EventKind::kReverb) == std::vector<int>{0}, "the channel starts without reverb");
}

// RPN 0 sets the range of the bend. A new range acts from the next bend, and leaves the bend that sounds as it is.
void TestSynBendRange()
{
    const std::vector<uint8_t> song = Song({{0, {0xB0, 101, 0}},
                                            {0, {0xB0, 100, 0}},
                                            {0, {0xB0, 6, 2}},
                                            {0, {0x90, 60, 100}},
                                            {120, {0xE0, 0x7F, 0x7F}},
                                            {240, {0xB0, 6, 12}},
                                            {360, {0xE0, 0x00, 0x60}},
                                            {480, {0x80, 60, 0}}},
                                           960);

    const Conversion c = ConvertMadeUp(song);

    const std::vector<float> bends = BendsOf(c.performance);
    Check(bends.size() == 2, "the range's change sends no bend");
    Check(bends.size() == 2 && std::abs(bends[0] - 2.0f * 8191.0f / 8192.0f) < 1e-4f,
          "the first bend takes the range of 2 semitones");
    Check(bends.size() == 2 && std::abs(bends[1] - 6.0f) < 1e-4f, "the second bend takes the range of 12 semitones");
}

// The known bug kLfoPitchDepthLost plays by default. --fix-driver-bugs plays its fix for an articulation with an LFO
// depth on the pitch, as the made-up articulation has.
void TestSynKnownBug()
{
    const std::vector<uint8_t> song = Song({{0, {0x90, 60, 100}}, {480, {0x80, 60, 0}}}, 960);

    const Conversion played = ConvertMadeUp(song);
    const Conversion fixed = ConvertMadeUp(song, {.known_bugs = xsflib::KnownBugSetting::kFix});

    Check(played.performance.fixed_bugs.empty(), "the bug plays by default");
    Check(fixed.performance.fixed_bugs.size() == 1 &&
              fixed.performance.fixed_bugs[0].id == ntdlib::syn::kLfoPitchDepthLost.id,
          "--fix-driver-bugs fixes it");
}

} // namespace

void RunSynTests()
{
    TestSynLoop();
    TestSynKeys();
    TestSynPanAndReverb();
    TestSynBendRange();
    TestSynKnownBug();
}

} // namespace dolphinsf2::testing
