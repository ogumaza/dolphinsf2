// SPDX-License-Identifier: MIT

// The music of a GameCube game that plays Standard MIDI Files through the SDK's MIDI sequencer (SEQ) and synthesizer
// (SYN): Pokémon Box: Ruby and Sapphire. A song is a MIDI file with a wavetable (.wt) and a file of samples. dolphinsf2
// finds the game by the SHA-1 of its main.dol, and reads its song table, the levels of its songs and their reverbs
// through ntdlib's syn/game.h. It lists each song by the name of its MIDI file without the extension, such as
// "title3_pb".

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "ntdlib/disc/game.h"
#include "ntdlib/dol.h"
#include "ntdlib/syn/game.h"
#include "ntdlib/syn/voice.h"

#include "aux_a.h"
#include "jaudio.h"

namespace dolphinsf2::syn
{

// The files of a song and what the game's code sets for it: its MIDI file, its wavetable, its file of samples, the
// level of the sequence's volume in decibels and the effect on aux A.
struct SongFiles
{
    std::span<const uint8_t> midi;
    std::span<const uint8_t> wavetable;
    std::span<const uint8_t> samples;
    double level_db = 0.0;
    AuxA aux_a;
};

// Convert the song `name` from `files`, through the game's mixer `mixer`. Throw FormatError if its files can't be read
// or played.
Conversion ConvertSong(const std::string& name, const SongFiles& files, const ntdlib::syn::Mixer& mixer,
                       const PerformOptions& perform);

// A game with the SDK's MIDI sequencer being converted.
class GameInput
{
public:
    // Open the game whose files `disc` contains. Return nullptr if ntdlib knows no song table for its main.dol. Throw
    // FormatError if its song table or its archives of sound files can't be read.
    static std::unique_ptr<GameInput> Open(const std::shared_ptr<ntdlib::disc::GameFiles>& disc);

    // The labels of the songs, in the order of the song table.
    const std::vector<std::string>& Songs() const
    {
        return labels_;
    }

    // Convert song `index`. Throw FormatError if its files can't be read or played.
    Conversion Convert(std::size_t index, const PerformOptions& perform);

private:
    GameInput(std::shared_ptr<ntdlib::disc::GameFiles> disc, const ntdlib::syn::Game& game,
              std::vector<ntdlib::syn::Song> songs);

    // The bytes of a file in the game's archive, or of a song's file of samples: from the ARAM archive where it
    // contains the file, or else from the disc's root. Throw FormatError if neither contains it.
    std::span<const uint8_t> ArchiveFile(const std::string& name) const;
    std::span<const uint8_t> SamplesOf(const ntdlib::syn::Song& song);

    std::shared_ptr<ntdlib::disc::GameFiles> disc_;
    const ntdlib::syn::Game& game_;
    ntdlib::Dol dol_;
    std::vector<ntdlib::syn::Song> songs_;
    std::vector<std::string> labels_;

    // The archives of sound files as the disc stores them, decoded where Yaz0 compresses them, and their files.
    std::vector<uint8_t> archive_;
    std::vector<uint8_t> aram_archive_;
    std::vector<uint8_t> decoded_archive_;
    std::vector<uint8_t> decoded_aram_archive_;
    std::map<std::string, std::span<const uint8_t>, std::less<>> files_;
    std::map<std::string, std::span<const uint8_t>, std::less<>> aram_files_;

    // The files of samples that the game reads from the disc's root, by name.
    std::map<std::string, std::vector<uint8_t>, std::less<>> root_samples_;
};

} // namespace dolphinsf2::syn
