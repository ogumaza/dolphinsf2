// SPDX-License-Identifier: MIT

// A song of the SDK's MIDI sequencer (SEQ), played as the sequencer and the synthesizer (SYN) play it, and its MIDI,
// SoundFont and SFZ files. ntdlib's syn/ headers give the rules of the game's code, with their addresses.
//
// The sequencer plays the song's MIDI file as it is, with two exceptions. Controllers 25 and 26 mark the loop of a
// track (ntdlib/syn/loop.h), and every time and rate plays kDspOutputRate / kAssumedRate faster than the file gives it
// (ntdlib/syn/voice.h). The velocity, CC7 and CC11 each give 40 log10(value / 127) dB in the synthesizer. The default
// modulators of a SoundFont and SFZ's defaults follow the same curve. The three therefore pass through unchanged. The
// mixer's pan table follows a sine law. CC10 contains the position of the two sides' levels on the sin/cos law of
// SoundFont's players (SidesOf). The SoundFont's zones contain the regions of the wavetable, their articulations and
// the song's level.

#include "syn_music.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "ntdlib/disc/game.h"
#include "ntdlib/dol.h"
#include "ntdlib/flipper/audio_interface.h"
#include "ntdlib/sequence_export/conversion.h"
#include "ntdlib/sequence_export/linear_pan.h"
#include "ntdlib/syn/game.h"
#include "ntdlib/syn/known_bugs.h"
#include "ntdlib/syn/loop.h"
#include "ntdlib/syn/samples.h"
#include "ntdlib/syn/voice.h"
#include "ntdlib/syn/wavetable.h"
#include "seqlib/midi/controllers.h"
#include "seqlib/midi/reader.h"
#include "seqlib/midi/recorder.h"
#include "seqlib/read_error.h"
#include "seqlib/sf2/presets.h"
#include "seqlib/sf2/soundfont.h"
#include "seqlib/sf2/units.h"
#include "seqlib/sfz/opcodes.h"
#include "seqlib/sfz/text.h"
#include "xsflib/known_bugs.h"
#include "xsflib/sha1.h"

#include "aux_a.h"
#include "fade_fit.h"
#include "instrument_files.h"
#include "output_units.h"

namespace dolphinsf2::syn
{
namespace
{

namespace cc = seqlib::midi::cc;
namespace midi = seqlib::midi;
namespace sf2 = seqlib::sf2;
namespace syn = ntdlib::syn;

using seqlib::midi::Recorder;
using seqlib::midi::TrackOutput;
using seqlib::sfz::Number;

// How much faster the DSP plays every time and rate than the sequencer and the synthesizer assume, and the milliseconds
// of an audio frame.
constexpr double kRateScale = ntdlib::flipper::kDspOutputRate / syn::kAssumedRate;
constexpr double kFrameMs = 1000.0 / syn::kFramesPerSecond;

// The channels of a MIDI file.
constexpr std::size_t kChannels = 16;

// The range of the bend before a song sets it, in cents. Every song of Pokémon Box sets the range of a channel before
// the channel's first bend.
constexpr int kDefaultBendCents = 200;

// The centre of the pitch bend.
constexpr int kBendCentre = 8192;

// A note that ends after the sequence stops sounds no longer than this.
constexpr double kHeldLimitSeconds = 10.0;

// An event of a track at its tick in the performance.
struct TimedEvent
{
    uint64_t tick = 0;
    const midi::Event* event = nullptr;
};

// Whether `e` is a control change, and its controller.
std::optional<uint8_t> ControllerOf(const midi::Event& e)
{
    if (e.bytes.size() < 3 || (e.bytes[0] & midi::status::kKindMask) != midi::status::kControl)
    {
        return std::nullopt;
    }

    return e.bytes[1];
}

// The events of `track` as the sequencer plays them, with its loop played `passes` times. The track stops at the loop
// end of its last pass. `loop` receives the track's loop, if it has one.
std::vector<TimedEvent> PlayedEvents(const midi::Track& track, int passes, std::optional<syn::Loop>& loop)
{
    std::vector<syn::ControlChange> changes;
    std::vector<std::size_t> change_events;
    for (std::size_t i = 0; i < track.events.size(); i++)
    {
        if (const std::optional<uint8_t> controller = ControllerOf(track.events[i]))
        {
            changes.push_back({track.events[i].tick, *controller});
            change_events.push_back(i);
        }
    }

    loop = syn::LoopOf(changes);
    std::vector<TimedEvent> played;
    if (!loop)
    {
        for (const midi::Event& e : track.events)
        {
            played.push_back({e.tick, &e});
        }

        return played;
    }

    // After the loop end, the track plays on from the event after the loop start.
    const std::size_t start = change_events[loop->start_change] + 1;
    const std::size_t end = change_events[loop->end_change];
    for (std::size_t i = 0; i <= end; i++)
    {
        played.push_back({track.events[i].tick, &track.events[i]});
    }

    uint64_t offset = 0;
    for (int pass = 1; pass < passes; pass++)
    {
        offset += loop->end - loop->start;
        for (std::size_t i = start; i <= end; i++)
        {
            played.push_back({track.events[i].tick + offset, &track.events[i]});
        }
    }

    return played;
}

// The amplitudes of the left and the right side at which the mixer plays a voice at `pan`.
struct Sides
{
    double left = 1.0;
    double right = 1.0;
};

// The game's pan table adds up to within 0.05 dB of the sin/cos law's level at every pan. The files therefore contain
// only the position of the two sides (ntdlib's SidesPanPosition and SidesPanController), and no gain of the pan.
Sides SidesOf(const syn::Mixer& mixer, uint8_t pan)
{
    return {std::pow(10.0, mixer.LeftDb(pan) / 20.0), std::pow(10.0, mixer.RightDb(pan) / 20.0)};
}

// A preset: a program of the melodic key maps, or of the percussive key maps for MIDI channel 10.
struct Program
{
    auto operator<=>(const Program&) const = default;

    bool percussive = false;
    uint8_t program = 0;
};

// The state of a channel of the sequencer.
struct Channel
{
    uint8_t program = 0;
    int bend = kBendCentre;
    uint8_t rpn = cc::kNullRpn;
    uint8_t rpn_fine = cc::kNullRpn;
    int range_semitones = kDefaultBendCents / 100;
    int range_cents = kDefaultBendCents % 100;

    // The notes that sound, by key: their ids in the recorder.
    std::map<uint8_t, uint32_t> held;
};

// A performance and the programs of its presets. Element i belongs to preset i.
struct Played
{
    Performance performance;
    std::vector<Program> programs;
    std::set<uint32_t> articulations; // the articulations of the regions that the notes play
};

// A run of a song's MIDI file through the sequencer.
class Performer
{
public:
    Performer(const midi::File& file, const syn::Wavetable& table, const syn::Mixer& mixer,
              const PerformOptions& options)
        : file_(file), table_(table), mixer_(mixer), options_(options)
    {
        for (std::size_t c = 0; c < kChannels; c++)
        {
            outputs_[c].midi_track = static_cast<uint8_t>(c);
        }
    }

    Played Run();

private:
    void Play(const midi::Event& e);
    void NoteOn(uint8_t channel, uint8_t key, uint8_t velocity);
    void NoteOff(uint8_t channel, uint8_t key);
    void EndNotes(uint8_t channel);
    void Control(uint8_t channel, uint8_t controller, uint8_t value);
    void SendPitch(uint8_t channel);
    void SetTempo(uint32_t micros_per_quarter);
    void Advance(uint64_t tick);
    uint32_t PresetOf(Program program);

    const midi::File& file_;
    const syn::Wavetable& table_;
    const syn::Mixer& mixer_;
    const PerformOptions& options_;
    std::array<TrackOutput, kChannels> outputs_{};
    std::array<Channel, kChannels> channels_{};
    Recorder recorder_;
    Played out_;
    std::map<Program, uint32_t> presets_;
    std::map<std::string, uint32_t> approximations_;
    uint32_t tick_ = 0;
    uint64_t at_ = 0; // the tick that `seconds_` counts to
    double seconds_ = 0.0;
    uint32_t micros_per_quarter_ = midi::kDefaultMicrosPerQuarter;
};

Played Performer::Run()
{
    if (file_.division == 0 || (file_.division & 0x8000) != 0)
    {
        throw FormatError("a song's MIDI file doesn't count its time in ticks per quarter note");
    }

    // Each track plays its loop. The performance takes the loop of the first track that has one.
    std::vector<TimedEvent> events;
    std::optional<syn::Loop> loop;
    uint64_t end = 0;
    for (const midi::Track& track : file_.tracks)
    {
        std::optional<syn::Loop> track_loop;
        std::vector<TimedEvent> played = PlayedEvents(track, std::max(options_.loops, 1), track_loop);
        end = std::max(end, track_loop ? played.back().tick : track.end_tick);
        if (track_loop && !loop)
        {
            loop = track_loop;
        }
        else if (track_loop && *track_loop != *loop)
        {
            approximations_["tracks whose loops differ"]++;
        }

        events.insert(events.end(), played.begin(), played.end());
    }

    const auto earlier = [](const TimedEvent& a, const TimedEvent& b)
    {
        return a.tick < b.tick;
    };
    std::stable_sort(events.begin(), events.end(), earlier);
    if (end > UINT32_MAX)
    {
        throw FormatError("a song runs past the ticks of a MIDI file");
    }

    // The synthesizer starts each channel with no reverb, where General MIDI 2 starts it at 40.
    Performance& perf = out_.performance;
    perf.timebase = file_.division;
    for (const TimedEvent& e : events)
    {
        const std::optional<midi::NoteEvent> note = midi::AsNoteEvent(e.event->bytes);
        if (note && note->on)
        {
            recorder_.SendSetting(perf, outputs_[note->channel], 0, EventKind::kReverb, 0);
        }
    }

    // The events in order of tick.
    SetTempo(midi::kDefaultMicrosPerQuarter);
    for (const TimedEvent& e : events)
    {
        Advance(e.tick);
        Play(*e.event);
    }

    // Every note still sounding ends at the end.
    Advance(end);
    for (uint8_t c = 0; c < kChannels; c++)
    {
        EndNotes(c);
    }

    perf.end_tick = tick_;
    if (loop)
    {
        perf.loop = midi::Performance::Loop{static_cast<uint32_t>(loop->start), static_cast<uint32_t>(loop->end)};
        perf.loops = std::max(options_.loops, 1);
    }

    // A note's release falls to the voice's end (kVoiceOffDb).
    double tail = 0.0;
    for (const uint32_t a : out_.articulations)
    {
        const double release = syn::VolumeEnvelopeOf(table_.articulations[a], 60, 127).release_db_per_frame;
        tail = std::max(tail, release < 0.0 ? syn::kVoiceOffDb / release / syn::kFramesPerSecond : kHeldLimitSeconds);
    }
    perf.seconds = seconds_ + std::min(tail, kHeldLimitSeconds);

    for (const auto& [what, count] : approximations_)
    {
        perf.approximations[what] += count;
    }
    perf.approximations.insert(recorder_.Approximations().begin(), recorder_.Approximations().end());

    return std::move(out_);
}

void Performer::Advance(uint64_t tick)
{
    seconds_ += static_cast<double>(tick - at_) * micros_per_quarter_ / file_.division / 1.0e6 / kRateScale;
    at_ = tick;
    tick_ = static_cast<uint32_t>(tick);
}

void Performer::SetTempo(uint32_t micros_per_quarter)
{
    micros_per_quarter_ = std::max<uint32_t>(micros_per_quarter, 1);
    recorder_.SetTempo(out_.performance, tick_, 60.0e6 / micros_per_quarter_ * kRateScale);
}

void Performer::Play(const midi::Event& e)
{
    const std::vector<uint8_t>& b = e.bytes;
    if (b[0] == midi::status::kMeta)
    {
        const std::vector<uint8_t> data = midi::MetaData(e);
        if (b.size() > 1 && b[1] == midi::meta::kTempo && data.size() == 3)
        {
            SetTempo(static_cast<uint32_t>(data[0] << 16 | data[1] << 8 | data[2]));
        }

        return;
    }

    if (b[0] == midi::status::kSysEx || b[0] == midi::status::kSysExEnd)
    {
        approximations_["system exclusive messages"]++;
        return;
    }

    const auto channel = static_cast<uint8_t>(b[0] & midi::status::kChannelMask);
    switch (b[0] & midi::status::kKindMask)
    {
    case midi::status::kNoteOff:
        NoteOff(channel, b[1]);
        break;

    case midi::status::kNoteOn:
        if (b[2] == 0)
        {
            NoteOff(channel, b[1]);
        }
        else
        {
            NoteOn(channel, b[1], b[2]);
        }
        break;

    case midi::status::kControl:
        Control(channel, b[1], b[2]);
        break;

    case midi::status::kProgram:
        channels_[channel].program = b[1];
        break;

    // The bend takes the channel's range at the time of the bend (0x80146C58).
    case midi::status::kPitchBend:
        channels_[channel].bend = b[1] | b[2] << 7;
        SendPitch(channel);
        break;

    default:
        approximations_["aftertouch"]++;
        break;
    }
}

uint32_t Performer::PresetOf(Program program)
{
    const auto [found, inserted] = presets_.emplace(program, static_cast<uint32_t>(out_.programs.size()));
    if (inserted)
    {
        out_.programs.push_back(program);
        out_.performance.presets.push_back({.bank = program.percussive ? 1u : 0u, .program = program.program});
    }

    return found->second;
}

// A note of a key that sounds already releases the note before it (0x801468CC). It does so even where no region of the
// channel's program plays the key (0x801482A4). Such a key then makes no sound.
void Performer::NoteOn(uint8_t channel, uint8_t key, uint8_t velocity)
{
    NoteOff(channel, key);
    Channel& c = channels_[channel];
    const std::optional<uint32_t> region = table_.RegionOf(channel, c.program, key);
    if (!region)
    {
        return;
    }

    out_.articulations.insert(table_.regions[*region].articulation);
    TrackOutput& out = outputs_[channel];
    recorder_.SendPreset(out_.performance, out, tick_, PresetOf({channel == syn::kPercussionChannel, c.program}));
    c.held[key] = recorder_.NoteOn(out_.performance, out, tick_, key, velocity);
}

void Performer::NoteOff(uint8_t channel, uint8_t key)
{
    Channel& c = channels_[channel];
    const auto found = c.held.find(key);
    if (found == c.held.end())
    {
        return;
    }

    const TrackOutput& out = outputs_[channel];
    recorder_.NoteOff(out_.performance, out.midi_track, tick_, out.part, key, found->second);
    c.held.erase(found);
}

void Performer::EndNotes(uint8_t channel)
{
    while (!channels_[channel].held.empty())
    {
        NoteOff(channel, channels_[channel].held.begin()->first);
    }
}

void Performer::SendPitch(uint8_t channel)
{
    const Channel& c = channels_[channel];
    const double cents =
        static_cast<double>(c.bend - kBendCentre) / kBendCentre * (c.range_semitones * 100 + c.range_cents);
    recorder_.SendPitch(out_.performance, outputs_[channel], tick_, static_cast<float>(cents / 100.0));
}

// The synthesizer's controllers (0x80146048). CC7 and CC11 scale the level, and CC91 sends to the reverb. CC64 under 64
// releases the notes that it holds (0x8014616C). CC120 and CC123 to CC127 release the channel's notes. RPN 0 sets the
// range of the bend from CC6 and CC38 (0x80145FE8). The new range acts from the next bend. No song of Pokémon Box uses
// CC64, CC120 or a later controller: no run of the game checks those reads.
void Performer::Control(uint8_t channel, uint8_t controller, uint8_t value)
{
    Channel& c = channels_[channel];
    TrackOutput& out = outputs_[channel];
    Performance& perf = out_.performance;
    switch (controller)
    {
    case cc::kModulation:
        recorder_.SendSetting(perf, out, tick_, EventKind::kModulation, value);
        break;

    case cc::kVolume:
        recorder_.SendSetting(perf, out, tick_, EventKind::kVolume, value);
        break;

    case cc::kExpression:
        recorder_.SendSetting(perf, out, tick_, EventKind::kExpression, value);
        break;

    case cc::kPan:
        {
            const Sides sides = SidesOf(mixer_, value);
            recorder_.SendSetting(perf, out, tick_, EventKind::kPan,
                                  ntdlib::sequence_export::SidesPanController(sides.left, sides.right));
        }
        break;

    case cc::kReverb:
        recorder_.SendSetting(perf, out, tick_, EventKind::kReverb, value);
        break;

    case cc::kSustain:
        recorder_.SendSetting(perf, out, tick_, midi::ControlKind(cc::kSustain), value);
        break;

    case cc::kRpnMsb:
        c.rpn = value;
        break;

    case cc::kRpnLsb:
        c.rpn_fine = value;
        break;

    case cc::kNrpnMsb:
    case cc::kNrpnLsb:
        c.rpn = cc::kNullRpn;
        c.rpn_fine = cc::kNullRpn;
        break;

    case cc::kDataEntry:
    case cc::kDataEntryLsb:
        if (c.rpn == 0 && c.rpn_fine == 0)
        {
            (controller == cc::kDataEntry ? c.range_semitones : c.range_cents) = value;
        }
        break;

    // The loop's controllers act in PlayedEvents. The synthesizer has no chorus.
    case syn::kLoopStartController:
    case syn::kLoopEndController:
    case cc::kChorus:
        break;

    case cc::kResetAllControllers:
        approximations_["reset all controllers"]++;
        break;

    default:
        if (controller == cc::kAllSoundOff || (controller >= cc::kAllNotesOff && controller <= cc::kPolyOn))
        {
            EndNotes(channel);
        }
        else
        {
            approximations_["controller " + std::to_string(controller)]++;
        }
        break;
    }
}

// The volume envelope of articulation `a` in the form of a fit. The envelope is the same for every key and velocity
// where the articulation has no scale of its decay by the key or of its attack by the velocity.
FadeShape ShapeOf(const syn::Articulation& a)
{
    const syn::VolumeEnvelope e = syn::VolumeEnvelopeOf(a, 60, 127);
    FadeShape shape;
    shape.attack_ms = e.attack_frames * kFrameMs;
    shape.decay_db_per_ms = -e.decay_db_per_frame / kFrameMs;
    shape.sustain_db = e.sustain_db <= syn::kVoiceOffDb ? syn::kSilenceDb : e.sustain_db;
    shape.release_db_per_ms = -e.release_db_per_frame / kFrameMs;

    return shape;
}

// The level of a region in decibels, with the song's level.
double LevelDb(const syn::Region& r, double song_db)
{
    return r.attenuation / 65536.0 / 10.0 + song_db;
}

// The pan of a region of the percussive key maps, from -1 at the left to 1 at the right. The melodic key maps take the
// channel's CC10.
std::optional<double> FixedPan(const syn::Articulation& a, const syn::Mixer& mixer, bool percussive)
{
    if (!percussive)
    {
        return std::nullopt;
    }

    const Sides sides = SidesOf(mixer, syn::PanOf(a, syn::kPercussionChannel, 0));

    return ntdlib::sequence_export::SidesPanPosition(sides.left, sides.right);
}

// The name of the samples of region `r`: the sample, then the region's loop where it has one.
std::string SampleName(const syn::Region& r)
{
    const std::string name = "w" + std::to_string(r.sample);
    if (!r.Looped())
    {
        return name;
    }

    return name + "_l" + std::to_string(r.loop_start) + "_" + std::to_string(r.loop_length);
}

// Adds the LFO `lfo` to `zone`: the vibrato LFO for the pitch and the modulation LFO for the level. The LFO adds to the
// level in decibels (0x80147788). A positive modLfoToVolume makes a positive excursion louder. The depths therefore
// keep their sign.
void AddLfo(sf2::Zone& zone, const syn::Lfo& lfo)
{
    const int frequency = sf2::LfoFrequency(lfo.cycles_per_frame * syn::kFramesPerSecond);
    const int delay =
        sf2::ToTimecents(lfo.delay_frames * kFrameMs, sf2::kShortestTimecents, sf2::kLongestHoldTimecents);
    if (lfo.pitch_cents != 0.0 || lfo.mod_wheel_pitch_cents != 0.0)
    {
        sf2::AddGenerator(zone, sf2::kFreqVibLfo, frequency);
        sf2::AddGenerator(zone, sf2::kDelayVibLfo, delay);
        if (lfo.pitch_cents != 0.0)
        {
            sf2::AddGenerator(zone, sf2::kVibLfoToPitch, ClampedCents(lfo.pitch_cents));
        }
        if (lfo.mod_wheel_pitch_cents != 0.0)
        {
            zone.modulators.push_back(
                {sf2::kSrcModWheel, sf2::kVibLfoToPitch, sf2::ToAmount(lfo.mod_wheel_pitch_cents), 0});
        }
    }

    if (lfo.attenuation_db != 0.0 || lfo.mod_wheel_attenuation_db != 0.0)
    {
        sf2::AddGenerator(zone, sf2::kFreqModLfo, frequency);
        sf2::AddGenerator(zone, sf2::kDelayModLfo, delay);
        if (lfo.attenuation_db != 0.0)
        {
            sf2::AddGenerator(zone, sf2::kModLfoToVolume, static_cast<int>(std::lround(lfo.attenuation_db * 10.0)));
        }
        if (lfo.mod_wheel_attenuation_db != 0.0)
        {
            zone.modulators.push_back(
                {sf2::kSrcModWheel, sf2::kModLfoToVolume, sf2::ToAmount(lfo.mod_wheel_attenuation_db * 10.0), 0});
        }
    }
}

// The opcodes of the sine of LFO `name` at the rate and the delay of `lfo`.
std::string SfzLfoShape(const std::string& name, const syn::Lfo& lfo)
{
    std::string s = " " + name + "_wave=1 " + name + "_freq=" + Number(lfo.cycles_per_frame * syn::kFramesPerSecond, 6);
    if (lfo.delay_frames != 0)
    {
        s += " " + name + "_delay=" + Number(lfo.delay_frames * kFrameMs / 1000.0, 6);
    }

    return s;
}

// The opcodes of the LFO `lfo`: LFO 1 for the pitch and LFO 2 for the level. sfizz divides the mod wheel by 127, the
// synthesizer by 128.
std::string SfzLfo(const syn::Lfo& lfo)
{
    std::string s;
    if (lfo.pitch_cents != 0.0 || lfo.mod_wheel_pitch_cents != 0.0)
    {
        s += SfzLfoShape("lfo1", lfo);
        if (lfo.pitch_cents != 0.0)
        {
            s += " lfo1_pitch=" + Number(lfo.pitch_cents, 3);
        }
        if (lfo.mod_wheel_pitch_cents != 0.0)
        {
            s += " lfo1_pitch_oncc1=" + Number(lfo.mod_wheel_pitch_cents * 127.0 / 128.0, 6);
        }
    }

    if (lfo.attenuation_db != 0.0 || lfo.mod_wheel_attenuation_db != 0.0)
    {
        s += SfzLfoShape("lfo2", lfo);
        if (lfo.attenuation_db != 0.0)
        {
            s += " lfo2_volume=" + Number(lfo.attenuation_db, 3);
        }
        if (lfo.mod_wheel_attenuation_db != 0.0)
        {
            s += " lfo2_volume_oncc1=" + Number(lfo.mod_wheel_attenuation_db * 127.0 / 128.0, 6);
        }
    }

    return s;
}

// What the conversion of a song reads: its wavetable, its file of samples, the mixer, its level and the known bugs that
// it plays.
struct SongSound
{
    const syn::Wavetable& table;
    std::span<const uint8_t> samples;
    const syn::Mixer& mixer;
    double level_db = 0.0;
    xsflib::KnownBugs bugs;
};

// A region of a preset: its keys and the region that they play.
struct KeyRun
{
    uint8_t low = 0;
    uint8_t high = 0;
    uint32_t region = 0;
};

// The regions that `program` plays, each over a run of neighbouring keys.
std::vector<KeyRun> KeyRuns(const syn::Wavetable& table, const Program& program)
{
    const uint8_t channel = program.percussive ? syn::kPercussionChannel : 0;
    std::vector<KeyRun> runs;
    for (std::size_t k = 0; k < syn::kKeys; k++)
    {
        const auto key = static_cast<uint8_t>(k);
        const std::optional<uint32_t> region = table.RegionOf(channel, program.program, key);
        if (!region)
        {
            continue;
        }

        if (!runs.empty() && runs.back().region == *region && runs.back().high + 1 == key)
        {
            runs.back().high = key;
        }
        else
        {
            runs.push_back({key, key, *region});
        }
    }

    return runs;
}

// Whether `lfo` moves the pitch or the level.
bool Moves(const syn::Lfo& lfo)
{
    return lfo.pitch_cents != 0.0 || lfo.mod_wheel_pitch_cents != 0.0 || lfo.attenuation_db != 0.0 ||
           lfo.mod_wheel_attenuation_db != 0.0;
}

// The zones and the files of a played song.
class Instruments
{
public:
    explicit Instruments(const SongSound& sound) : sound_(sound)
    {
    }

    // Finds the regions of the presets of `played`, and decodes their samples. Adds to its performance the
    // approximations, the warnings of the samples that can't be decoded and the known bugs whose fixes the zones play.
    // Returns the loudest level of a zone, as an amplitude.
    double Build(Played& played);

    void Write(Conversion& c, const MidiReport& midi, const std::string& name, double quieter);

private:
    sf2::Zone SoundFontZone(const KeyRun& run, bool percussive, const SoundFontSamples::Sample& sample,
                            double quieter) const;
    std::string SfzRegion(const KeyRun& run, bool percussive, const SfzSamples::Wave& wave) const;
    const Pcm* Samples(const syn::Region& r, std::vector<std::string>& warnings);

    const SongSound& sound_;
    std::vector<Program> programs_;
    std::vector<std::vector<KeyRun>> runs_;
    std::map<std::tuple<uint32_t, uint32_t, uint32_t>, std::optional<Pcm>> samples_;
};

double Instruments::Build(Played& played)
{
    Performance& perf = played.performance;
    programs_ = played.programs;
    double loudest = 0.0;
    for (const Program& program : programs_)
    {
        runs_.push_back(KeyRuns(sound_.table, program));
        for (const KeyRun& run : runs_.back())
        {
            const syn::Region& r = sound_.table.regions[run.region];
            const syn::Articulation& a = sound_.table.articulations[r.articulation];
            loudest = std::max(loudest, std::pow(10.0, LevelDb(r, sound_.level_db) / 20.0));
            Samples(r, perf.warnings);
            if (a.volume.velocity_to_attack != syn::kNoTime || a.volume.key_to_decay != syn::kNoTime)
            {
                perf.approximations["envelopes scaled by the key or the velocity, at key 60 and velocity 127"]++;
            }
            if (a.pitch_envelope_to_pitch != 0)
            {
                perf.approximations["pitch envelopes"]++;
            }
            if (Moves(syn::LfoOf(a, sound_.bugs)))
            {
                perf.approximations["LFOs, sines in the game, as triangles in the SoundFont"]++;
            }
            if (!sound_.bugs.Plays(syn::kLfoPitchDepthLost) && a.lfo[3] != 0)
            {
                perf.AddFixedBug(syn::kLfoPitchDepthLost);
            }
        }
    }

    return loudest;
}

const Pcm* Instruments::Samples(const syn::Region& r, std::vector<std::string>& warnings)
{
    const std::tuple<uint32_t, uint32_t, uint32_t> key{r.sample, r.loop_start, r.loop_length};
    auto found = samples_.find(key);
    if (found == samples_.end())
    {
        std::optional<Pcm> pcm;
        try
        {
            syn::RegionSamples decoded = syn::DecodeRegion(sound_.table, r, sound_.samples);
            pcm.emplace();
            pcm->loop = decoded.looped && decoded.loop_start < decoded.pcm.size();
            pcm->loop_start = decoded.loop_start;
            pcm->loop_end = static_cast<uint32_t>(decoded.pcm.size());
            pcm->sample_rate = static_cast<float>(decoded.rate * kRateScale);
            pcm->channels.push_back(std::move(decoded.pcm));
        }
        catch (const FormatError& e)
        {
            warnings.push_back("sample " + std::to_string(r.sample) + ": " + e.what());
        }
        found = samples_.emplace(key, std::move(pcm)).first;
    }

    return found->second ? &*found->second : nullptr;
}

sf2::Zone Instruments::SoundFontZone(const KeyRun& run, bool percussive, const SoundFontSamples::Sample& sample,
                                     double quieter) const
{
    const syn::Region& r = sound_.table.regions[run.region];
    const syn::Articulation& a = sound_.table.articulations[r.articulation];
    const std::optional<double> pan = FixedPan(a, sound_.mixer, percussive);
    const int cents = ClampedCents(r.fine_tune);

    sf2::ZoneValues values;
    values.keys = {run.low, run.high};
    values.attenuation = -LevelDb(r, sound_.level_db) * 10.0 + quieter;
    if (pan)
    {
        values.pan = static_cast<int>(std::lround(*pan * kPanRange));
    }

    SetEnvelope(ShapeOf(a), values);
    values.root_key = r.unity_note;
    values.coarse_tune = cents / 100;
    values.fine_tune = cents % 100;
    values.loop = sample.loop;
    values.exclusive_class = r.key_group;
    values.sample = sample.id;
    sf2::Zone zone = sf2::RegionZone(values);
    AddLfo(zone, syn::LfoOf(a, sound_.bugs));

    // A fixed pan leaves out the channel's. A modulator of this kind in a zone replaces the global zone's.
    if (pan)
    {
        sf2::Modulator fixed = sf2::kCc10ToPan;
        fixed.amount = 0;
        zone.modulators.push_back(fixed);
    }

    return zone;
}

std::string Instruments::SfzRegion(const KeyRun& run, bool percussive, const SfzSamples::Wave& wave) const
{
    const syn::Region& r = sound_.table.regions[run.region];
    const syn::Articulation& a = sound_.table.articulations[r.articulation];
    std::string s = "<region> sample=" + wave.name + " lokey=" + std::to_string(run.low) +
                    " hikey=" + std::to_string(run.high) + " pitch_keycenter=" + std::to_string(r.unity_note);
    s += seqlib::sfz::TuneOpcodes(ClampedCents(r.fine_tune));
    s += SfzVolume(LevelDb(r, sound_.level_db));
    if (const std::optional<double> pan = FixedPan(a, sound_.mixer, percussive))
    {
        s += " pan=" + Number(*pan * 100.0, 1) + " pan_oncc10=0";
    }
    if (r.key_group != 0)
    {
        s += " group=" + std::to_string(r.key_group) + " off_by=" + std::to_string(r.key_group);
    }

    s += seqlib::sfz::AmpEnvelopeOpcodes(SfzEnvelope(ShapeOf(a)));
    s += SfzLfo(syn::LfoOf(a, sound_.bugs));
    s += seqlib::sfz::LoopOpcodes(wave.loop, wave.loop_start, wave.loop_end);

    return s + "\n";
}

void Instruments::Write(Conversion& c, const MidiReport& midi, const std::string& name, double quieter)
{
    std::vector<std::string> names;
    std::vector<std::vector<InstrumentZone>> files;
    std::vector<std::string> unused;
    for (std::size_t p = 0; p < programs_.size(); p++)
    {
        const bool percussive = programs_[p].percussive;
        names.push_back((percussive ? "Percussion program " : "Program ") + std::to_string(programs_[p].program));
        std::vector<InstrumentZone>& zones = files.emplace_back();
        for (const KeyRun& run : runs_[p])
        {
            const syn::Region& r = sound_.table.regions[run.region];
            const auto soundfont = [this, &run, percussive, quieter](const SoundFontSamples::Sample& added)
            {
                return SoundFontZone(run, percussive, added, quieter);
            };
            const auto sfz = [this, &run, percussive](const SfzSamples::Wave& wave)
            {
                return SfzRegion(run, percussive, wave);
            };
            const auto pcm = [this, &r, &unused]
            {
                return Samples(r, unused);
            };
            zones.push_back(
                {.sample = SampleName(r), .root_key = r.unity_note, .pcm = pcm, .soundfont = soundfont, .sfz = sfz});
        }
    }

    WriteInstrumentFiles(c, midi, name, name, names, NoModVibratoGlobalZone(), files);
}

} // namespace

Conversion ConvertSong(const std::string& name, const SongFiles& files, const ntdlib::syn::Mixer& mixer,
                       const PerformOptions& perform)
{
    midi::File file;
    try
    {
        file = midi::Read(files.midi);
    }
    catch (const seqlib::ReadError& e)
    {
        throw FormatError(name + "'s MIDI file: " + e.what());
    }

    const syn::Wavetable table = syn::ReadWavetable(files.wavetable);
    const SongSound sound{.table = table,
                          .samples = files.samples,
                          .mixer = mixer,
                          .level_db = files.level_db,
                          .bugs = xsflib::KnownBugs(perform.known_bugs, false)};
    Performer performer(file, table, mixer, perform);
    Played played = performer.Run();
    Instruments instruments(sound);
    const double loudest = instruments.Build(played);

    Conversion c;
    c.performance = std::move(played.performance);
    SetAuxATime(c.performance, files.aux_a);
    const MidiReport midi = ntdlib::sequence_export::WriteMidiFile(c, name);
    const double quieter = ntdlib::sequence_export::CutAboveFullLevel(c, loudest);
    instruments.Write(c, midi, name, quieter);

    return c;
}

GameInput::GameInput(std::shared_ptr<ntdlib::disc::GameFiles> disc, const ntdlib::syn::Game& game,
                     std::vector<ntdlib::syn::Song> songs)
    : disc_(std::move(disc)), game_(game), dol_(ntdlib::Dol::ParseMain(disc_->dol)), songs_(std::move(songs))
{
    for (const ntdlib::syn::Song& song : songs_)
    {
        labels_.push_back(song.Label());
    }

    // The spans of the files point into the archives, which stay in place for the input's life.
    archive_ = ntdlib::disc::ReadGameFile(*disc_, std::string(game_.archive));
    files_ = ntdlib::syn::ArchiveFiles(archive_, decoded_archive_);
    aram_archive_ = ntdlib::disc::ReadGameFile(*disc_, std::string(game_.aram_archive));
    aram_files_ = ntdlib::syn::ArchiveFiles(aram_archive_, decoded_aram_archive_);
}

std::unique_ptr<GameInput> GameInput::Open(const std::shared_ptr<ntdlib::disc::GameFiles>& disc)
{
    const ntdlib::syn::Game* game = ntdlib::syn::GameOf(xsflib::Sha1::Hex(xsflib::Sha1::Of(disc->dol)));
    if (game == nullptr)
    {
        return nullptr;
    }

    std::vector<ntdlib::syn::Song> songs = ntdlib::syn::Songs(ntdlib::Dol::ParseMain(disc->dol), *game);
    return std::unique_ptr<GameInput>(new GameInput(disc, *game, std::move(songs)));
}

Conversion GameInput::Convert(std::size_t index, const PerformOptions& perform)
{
    if (index >= songs_.size())
    {
        throw FormatError("the game has no song " + std::to_string(index));
    }

    const ntdlib::syn::Song& song = songs_[index];
    const SongFiles files{.midi = ArchiveFile(song.midi),
                          .wavetable = ArchiveFile(song.wavetable),
                          .samples = SamplesOf(song),
                          .level_db = ntdlib::syn::SongLevel(dol_, game_, index) / 10.0,
                          .aux_a = {.reverb = game_.reverbs[index]}};

    return ConvertSong(labels_[index], files, ntdlib::syn::Mixer(dol_, game_), perform);
}

std::span<const uint8_t> GameInput::ArchiveFile(const std::string& name) const
{
    const auto found = files_.find(name);
    if (found == files_.end())
    {
        throw FormatError("the archive " + std::string(game_.archive) + " has no file " + name);
    }

    return found->second;
}

std::span<const uint8_t> GameInput::SamplesOf(const ntdlib::syn::Song& song)
{
    if (const auto found = aram_files_.find(song.samples); found != aram_files_.end())
    {
        return found->second;
    }

    auto found = root_samples_.find(song.samples);
    if (found == root_samples_.end())
    {
        found = root_samples_.emplace(song.samples, ntdlib::disc::ReadGameFile(*disc_, song.samples)).first;
    }

    return found->second;
}

} // namespace dolphinsf2::syn
