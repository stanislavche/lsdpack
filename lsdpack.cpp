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

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <string>

#include "gambatte.h"

#include "input.h"
#include "writer.h"
#include "dumpwriter.h"
#include "getopt.h"

gambatte::GB gameboy;
Input input;
std::string out_path;

IWriter* writer;

// Forced slots: если не пуст, записываем только эти слоты (0-based индексы)
// Заполняется из --force-slots N1,N2,...
static std::set<int> forced_slots;

// Detects LSDj major version from ROM header.
// LSDj stores version string at $0134 (title area).
// Returns -1 if not detectable.
static int detect_lsdj_version(const char* path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return -1;
    // LSDj title at $0134, up to 15 chars
    char title[16];
    f.seekg(0x0134);
    f.read(title, 15);
    title[15] = 0;
    // e.g. "LSDj v9.2.6" or "LSDj vX.Y.Z"
    const char* v = strstr(title, "v");
    if (!v) return -1;
    int major = 0;
    if (sscanf(v + 1, "%d", &major) != 1) return -1;
    return major;
}

// True if this ROM uses timer-based ticking (LSDj 9+)
static bool lsdj_uses_timer(const char* path) {
    int ver = detect_lsdj_version(path);
    printf("Detected LSDj major version: %d\n", ver);
    return ver >= 9;
}

static bool use_timer_handler = false;

void run_one_frame() {
    size_t samples = 35112;
    static gambatte::uint_least32_t audioBuffer[35112 + 2064];
    gameboy.runFor(0, 0, &audioBuffer[0], samples);
}

void wait(float seconds) {
    for (float i = 0.f; i < 60.f * seconds; ++i) {
        run_one_frame();
    }
}

void press(unsigned key, float seconds = 0.1f) {
    input.press(key);
    if (!gameboy.isCgb() && seconds > 0.1f) {
        seconds *= 2; // compensates for slow CPU
    }
    wait(seconds);
}

bool load_song(int position) {
    press(SELECT);
    press(SELECT | UP);
    press(0);
    for (int i = 0; i < 16; ++i) {
        press(DOWN); // go to bottom
        press(0);
    }
    press(A);
    press(0);
    press(A);
    press(0);
    for (int i = 0; i < 32; ++i) {
        press(UP); // go to top
        press(0);
    }
    for (int i = 0; i < position; ++i) {
        press(DOWN);
        press(0);
    }
    // press song name
    press(A);
    press(0);
    // discard changes
    press(LEFT);
    press(0);
    press(A);
    // wait until song is loaded
    press(0, 5);
    if (gameboy.isSongEmpty()) {
        return false;
    }
    return true;
}

bool sound_enabled;

void play_song() {
    int seconds_elapsed = 0;
    sound_enabled = false;
    writer->record_song_start(out_path.c_str());
    press(START);
    if (!sound_enabled) {
        fputs("Aborted: Song did not start.\n", stderr);
        exit(1);
    }
    while (sound_enabled) {
        wait(1);

        if (++seconds_elapsed == 60 * 60) {
            fputs("Aborted: Song still playing after one hour. Please add a HFF command to song end to stop recording.\n", stderr);
            exit(1);
        }
    }
}

void on_ff_write(char p, char data, unsigned long cycle) {
    if (p < 0x10 || p >= 0x40) {
        return; // not sound
    }
    switch (p) {
        case 0x26:
            if (sound_enabled && !data) {
                writer->record_song_stop();
                sound_enabled = false;
                return;
            }
            sound_enabled = data;
            break;
    }
    if (sound_enabled) {
        writer->record_write(p, data, cycle);
    }
}

void on_lcd_interrupt() {
    if (sound_enabled) {
        writer->record_lcd();
    }
}

void on_timer_interrupt() {
    if (sound_enabled) {
        writer->record_lcd();
    }
}

void make_out_path(const char* in_path, std::string suffix) {
    if (strlen(in_path) < strlen("a.gb")) {
        return;
    }

    out_path = in_path;
    // Strip extension: .gbc (4 chars) or .gb (3 chars)
    size_t dot = out_path.rfind('.');
    if (dot != std::string::npos) {
        out_path.erase(dot);
    }
    out_path += suffix;
    out_path.replace(out_path.begin(), out_path.begin() + 1 + out_path.rfind('/'), "");
    out_path.replace(out_path.begin(), out_path.begin() + 1 + out_path.rfind('\\'), "");
    printf("Recording to '%s'\n", out_path.c_str());
}

void load_gb(const char* path, bool dmg_mode) {
    use_timer_handler = lsdj_uses_timer(path);

    // Always use FORCE_DMG: safe for all LSDj versions.
    // LSDj 9+ requires DMG to avoid double-speed CGB timer halving the tempo.
    // LSDj <9 works correctly in DMG mode as well (uses LCD interrupt, not timer).
    // This also avoids gambatte mode-switch failures when loading multiple ROMs.
    (void)dmg_mode;
    unsigned flags = gameboy.FORCE_DMG;
    if (gameboy.load(path, flags)) {
        fprintf(stderr, "Loading %s failed\n", path);
        exit(1);
    }
    printf("Loaded %s\n", path);

    // Connect correct tick handler based on LSDj version
    if (use_timer_handler) {
        puts("Using timer interrupt handler (LSDj 9+)");
        gameboy.setLcdHandler(0);
        gameboy.setTimerHandler(on_timer_interrupt);
    } else {
        puts("Using LCD interrupt handler (LSDj <9)");
        gameboy.setLcdHandler(on_lcd_interrupt);
        gameboy.setTimerHandler(0);
    }

    press(0, 3);

    /* Press B to skip the first LittleFM screen, if the ROM is patched with it */
    press(B);
    press(0);
}

void record_gb(int argc, char* argv[], bool dmg_mode) {
    make_out_path(argv[optind], ".s");
    writer = new Writer(false);

    // Per-ROM forced slots: каждый ROM может иметь свой список через ":" разделитель
    // Формат аргументов: rom1.gb:1,2,3 rom2.gbc:1,2,4
    for (; optind < argc; ++optind) {
        // Разбиваем аргумент на путь и слоты: "path.gb:1,2,3" или просто "path.gb"
        std::string arg = argv[optind];
        std::set<int> this_forced;
        size_t colon = arg.rfind(':');
        // Проверяем что после ':' идут цифры (не часть пути на Windows C:\...)
        if (colon != std::string::npos && colon + 1 < arg.size() &&
            arg[colon + 1] >= '0' && arg[colon + 1] <= '9') {
            std::string slots_str = arg.substr(colon + 1);
            arg = arg.substr(0, colon);
            // Разбираем "1,2,3" → {0,1,2} (0-based)
            char* s = &slots_str[0];
            char* tok = strtok(s, ",");
            while (tok) {
                this_forced.insert(atoi(tok) - 1); // album.json: 1-based → 0-based
                tok = strtok(nullptr, ",");
            }
        } else {
            this_forced = forced_slots; // глобальный список если нет per-ROM
        }

        load_gb(arg.c_str(), dmg_mode);

        for (int song_index = 0; song_index < 32; ++song_index) {
            bool should_record;
            if (!this_forced.empty()) {
                // Записываем только указанные слоты, принудительно
                should_record = (this_forced.count(song_index) > 0);
                if (should_record) {
                    load_song(song_index); // загружаем невзирая на empty
                    // Проверяем что слот не абсолютно пустой (нет SAV файла вообще)
                    // но если пользователь явно указал слот — доверяем ему
                }
            } else {
                should_record = load_song(song_index);
            }
            if (should_record) {
                printf("Playing song %i...\n", song_index + 1);
                play_song();
            }
        }
    }
    writer->write_music_to_disk();

    delete writer;
}

void record_gbs(int argc, char* argv[], bool dmg_mode) {
    for (; optind < argc; ++optind) {
        load_gb(argv[optind], dmg_mode);

        for (int song_index = 0; song_index < 32; ++song_index) {
            writer = new Writer(true);

            if (load_song(song_index)) {
                printf("Playing song %i...\n", song_index + 1);

                char suffix[20];
                snprintf(suffix, sizeof(suffix), "-%i.s", song_index + 1);
                make_out_path(argv[optind], suffix);

                play_song();
                writer->write_music_to_disk();
            }

            delete writer;
        }
    }
}

void record_dump(int argc, char* argv[], bool dmg_mode) {
    writer = new DumpWriter();

    for (; optind < argc; ++optind) {
        load_gb(argv[optind], dmg_mode);

        for (int song_index = 0; song_index < 32; ++song_index) {
            if (load_song(song_index)) {
                printf("Playing song %i...\n", song_index + 1);

                char suffix[20];
                snprintf(suffix, sizeof(suffix), "-%i.txt", song_index + 1);
                make_out_path(argv[optind], suffix);

                play_song();
            }
        }
    }
    delete writer;
}

void print_help_and_exit() {
    puts("usage: lsdpack [-g] [-r] [-d] [lsdj.gb lsdj2.gb ...]");
    puts("");
    puts("-g: .gbs conversion");
    puts("-r: raw register dump; optimizations disabled");
    puts("-d: record using emulated DMG (default: CGB)");
    exit(1);
}

int main(int argc, char* argv[]) {
    bool gbs_mode = false;
    bool dump_mode = false;
    bool dmg_mode = false;

    int c;
    while ((c = getopt(argc, argv, "grd")) != -1) {
        switch (c) {
            case 'g':
                puts(".gbs mode enabled");
                gbs_mode = true;
                break;
            case 'r':
                puts("register dump mode enabled");
                dump_mode = true;
                break;
            case 'd':
                puts("recording using emulated DMG");
                dmg_mode = true;
                break;
            default:
                print_help_and_exit();
        }
    }

    if (argc <= optind) {
        print_help_and_exit();
    }

    gameboy.setInputGetter(&input);
    gameboy.setWriteHandler(on_ff_write);
    // Tick handlers (lcd/timer) are set dynamically in load_gb() based on LSDj version

    if (gbs_mode) {
        record_gbs(argc, argv, dmg_mode);
    } else if (dump_mode) {
        record_dump(argc, argv, dmg_mode);
    } else {
        record_gb(argc, argv, dmg_mode);
    }

    puts("OK");
}
