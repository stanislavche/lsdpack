/* lsdpack - standalone LSDj (Little Sound Dj) recorder + player {{{
   Copyright (C) 2018  Johan Kotlinski
   https://www.littlesounddj.com

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2 of the License, or
   (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License along
   with this program; if not, write to the Free Software Foundation, Inc.,
   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA. }}} */

#include "sample_rule.h"

#include <cassert>

SampleRule::SampleRule() :
    sample_count(0),
    curr_sample_bank(-1),
    curr_sample_address(-1),
    pitch_lsb_state(-1),
    pitch_msb_state(-1) {
        write_location.bank = 1;
        write_location.ptr = 0x4000;
    }

void SampleRule::transform(std::deque<unsigned int>& bytes) {
    // Classic LSDj (<9) pattern:
    //   [0]=0x25|F [1]=pan_data
    //   [2]=0x1a|F [3]=0x00 (mute)
    //   [4]=0x30|F [5]...[36]=wav data (16 bytes x2)
    //   [38]=pitch_cmd [39]=data [40]=pitch_cmd [41]=data
    //   [42]=0x25|F [43]=pan_restore
    const bool wav_write_classic =
        bytes[0] == (0x25 | FLAG_CMD) &&
        bytes[4] == (0x30 | FLAG_CMD) &&
        bytes[42] == (0x25 | FLAG_CMD);

    // LSDj 9+ pattern: $25 pan is still first, but $1A mute may be
    // at offset 2 OR $30 WAV write may start at offset 2 (no $1A mute before WAV block).
    // Pattern: [0]=0x25|F [1]=pan_data [2]=0x30|F ... [40]=0x25|F
    const bool wav_write_lsdj9 =
        bytes[0] == (0x25 | FLAG_CMD) &&
        bytes[2] == (0x30 | FLAG_CMD) &&
        bytes[40] == (0x25 | FLAG_CMD);

    int wav_start_offset;   // index of 0x30 cmd
    int pitch_offset;       // index of first pitch cmd
    int pan_end_offset;     // index of final 0x25 cmd

    if (wav_write_classic) {
        wav_start_offset = 4;
        pitch_offset = 38;
        pan_end_offset = 42;
    } else if (wav_write_lsdj9) {
        wav_start_offset = 2;
        pitch_offset = 36;
        pan_end_offset = 40;
    } else {
        return;
    }

    // Verify WAV register sequence (0x30..0x3F)
    for (int r = 0; r < 16; ++r) {
        if (bytes[wav_start_offset + r * 2] != ((unsigned)(0x30 + r) | FLAG_CMD)) {
            return;
        }
    }

    std::vector<unsigned char> sample_contents;
    for (int i = wav_start_offset + 1; i < wav_start_offset + 1 + 32; i += 2) {
        sample_contents.push_back(bytes[i]);
    }

    SampleLocations::iterator sample_location = sample_locations.find(sample_contents);
    if (sample_location == sample_locations.end()) {
        sample_location = sample_locations.insert(std::make_pair(sample_contents, write_location)).first;
        write_location.ptr += 0x10;
        if (write_location.ptr == 0x8000) {
            write_location.ptr = 0x4000;
            ++write_location.bank;
        }
        for (size_t i = 0; i < sample_contents.size(); ++i) {
            all_samples.push_back(sample_contents[i]);
        }
    }

    unsigned int new_pitch_lsb;
    unsigned int new_pitch_msb;

    // Sample pitch update differs between LSDj versions.
    if (bytes[pitch_offset] == (0x1d | FLAG_CMD) && bytes[pitch_offset + 2] == (0x1e | FLAG_CMD)) {
        new_pitch_lsb = bytes[pitch_offset + 1];
        new_pitch_msb = bytes[pitch_offset + 3];
    } else if (bytes[pitch_offset] == (0x1e | FLAG_CMD) && bytes[pitch_offset + 2] == (0x1d | FLAG_CMD)) {
        new_pitch_msb = bytes[pitch_offset + 1];
        new_pitch_lsb = bytes[pitch_offset + 3];
    } else {
        fprintf(stderr, "Sample pitch not found at offset %d (cmd=%02x/%02x)\n",
                pitch_offset,
                bytes[pitch_offset] & 0xff,
                bytes[pitch_offset + 2] & 0xff);
        return;
    }

    (void)pan_end_offset;
    bytes.clear();

    if (new_pitch_lsb == pitch_lsb_state && new_pitch_msb == pitch_msb_state &&
            curr_sample_bank == sample_location->second.bank &&
            curr_sample_address == sample_location->second.ptr - 0x10) {
        bytes.push_back(CMD_SAMPLE_NEXT | FLAG_CMD);
    } else {
        bytes.push_back(CMD_SAMPLE_START | FLAG_CMD);
        assert(sample_location->second.bank < 0x100);
        bytes.push_back(sample_location->second.bank);
        bytes.push_back(sample_location->second.ptr & 0xff);
        bytes.push_back(sample_location->second.ptr >> 8);
        bytes.push_back(new_pitch_msb);
        bytes.push_back(new_pitch_lsb);
    }

    pitch_lsb_state = new_pitch_lsb;
    pitch_msb_state = new_pitch_msb;
    curr_sample_bank = sample_location->second.bank;
    curr_sample_address = sample_location->second.ptr;
}
