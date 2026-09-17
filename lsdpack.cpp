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

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <string>
#include <vector>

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

// -w: помимо .s рендерим каждую записанную песню в 44.1 kHz stereo WAV-превью
// (<basename>-song<N>.wav). gambatte выдаёт звук на 2097152 Гц; приводим к 44100
// прямоугольным (box) фильтром — для превью более чем достаточно.
static int wav_seconds = 0;               // 0 = выключено
static const long WAV_IN_RATE = 2097152;
static const long WAV_OUT_RATE = 44100;
static bool wav_capturing = false;
static std::vector<int16_t> wav_pcm;       // interleaved L,R @ WAV_OUT_RATE
static double wav_acc_l = 0.0;
static double wav_acc_r = 0.0;
static long wav_acc_n = 0;
static double wav_frac = 0.0;              // накопленная доля входного шага

static void wav_reset() {
    wav_pcm.clear();
    wav_acc_l = wav_acc_r = 0.0;
    wav_acc_n = 0;
    wav_frac = 0.0;
}

static int16_t wav_clamp(double v) {
    if (v > 32767.0) return 32767;
    if (v < -32768.0) return -32768;
    return (int16_t)v;
}

// Прогоняет один кадр звука gambatte (interleaved uint32: младшее слово — левый
// канал, старшее — правый, signed 16-bit) через box-ресемплер в wav_pcm.
static void wav_feed(const gambatte::uint_least32_t* buf, std::size_t samples) {
    const double step = (double)WAV_IN_RATE / (double)WAV_OUT_RATE;
    const std::size_t want = (std::size_t)wav_seconds * (std::size_t)WAV_OUT_RATE * 2;
    for (std::size_t i = 0; i < samples; ++i) {
        wav_acc_l += (double)(int16_t)(buf[i] & 0xffff);
        wav_acc_r += (double)(int16_t)(buf[i] >> 16);
        ++wav_acc_n;
        wav_frac += 1.0;
        if (wav_frac >= step) {
            wav_frac -= step;
            const double inv = wav_acc_n ? 1.0 / (double)wav_acc_n : 0.0;
            wav_pcm.push_back(wav_clamp(wav_acc_l * inv));
            wav_pcm.push_back(wav_clamp(wav_acc_r * inv));
            wav_acc_l = wav_acc_r = 0.0;
            wav_acc_n = 0;
            if (wav_pcm.size() >= want) {
                wav_capturing = false;
                return;
            }
        }
    }
}

static void wav_write(const std::string& path) {
    std::size_t want = (std::size_t)wav_seconds * (std::size_t)WAV_OUT_RATE * 2;
    if (wav_pcm.size() < want) {
        wav_pcm.resize(want, 0); // добить тишиной, если песня короче
    } else if (wav_pcm.size() > want) {
        wav_pcm.resize(want);
    }
    const uint32_t data_bytes = (uint32_t)(wav_pcm.size() * sizeof(int16_t));
    const uint32_t byte_rate = (uint32_t)(WAV_OUT_RATE * 2 * 2);
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        fprintf(stderr, "Opening '%s' for write failed\n", path.c_str());
        return;
    }
    auto w32 = [&](uint32_t v) { unsigned char b[4] = { (unsigned char)v, (unsigned char)(v >> 8), (unsigned char)(v >> 16), (unsigned char)(v >> 24) }; fwrite(b, 1, 4, f); };
    auto w16 = [&](uint16_t v) { unsigned char b[2] = { (unsigned char)v, (unsigned char)(v >> 8) }; fwrite(b, 1, 2, f); };
    fwrite("RIFF", 1, 4, f);
    w32(36 + data_bytes);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);
    w32(16);                 // PCM chunk size
    w16(1);                  // PCM
    w16(2);                  // stereo
    w32((uint32_t)WAV_OUT_RATE);
    w32(byte_rate);
    w16(4);                  // block align
    w16(16);                 // bits per sample
    fwrite("data", 1, 4, f);
    w32(data_bytes);
    fwrite(wav_pcm.data(), sizeof(int16_t), wav_pcm.size(), f);
    fclose(f);
    printf("Preview WAV: %s\n", path.c_str());
}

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
    if (wav_capturing) {
        wav_feed(audioBuffer, samples);
    }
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

// "<out_path без .s>-song<one_based>.wav"
static std::string wav_path_for_song(int one_based) {
    std::string base = out_path;
    size_t dot = base.rfind('.');
    if (dot != std::string::npos) {
        base.erase(dot);
    }
    char suffix[24];
    snprintf(suffix, sizeof(suffix), "-song%d.wav", one_based);
    return base + suffix;
}

void play_song(int song_one_based) {
    int seconds_elapsed = 0;
    sound_enabled = false;
    if (wav_seconds > 0) {
        wav_reset();
        wav_capturing = true;
    }
    writer->record_song_start(out_path.c_str());
    press(START);
    if (!sound_enabled) {
        fputs("Aborted: Song did not start.\n", stderr);
        exit(1);
    }
    while (sound_enabled) {
        wait(1);

        if (wav_seconds > 0 && !wav_capturing) {
            break; // превью нужной длины собрано — дальше песню не гоняем
        }
        if (++seconds_elapsed == 60 * 60) {
            fputs("Aborted: Song still playing after one hour. Please add a HFF command to song end to stop recording.\n", stderr);
            exit(1);
        }
    }
    wav_capturing = false;

    if (wav_seconds > 0) {
        wav_write(wav_path_for_song(song_one_based));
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
                play_song(song_index + 1);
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

                play_song(song_index + 1);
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

                play_song(song_index + 1);
            }
        }
    }
    delete writer;
}

void print_help_and_exit() {
    puts("usage: lsdpack [-g] [-r] [-d] [-p] [-w seconds] [lsdj.gb[:slots] ...]");
    puts("");
    puts("-g: .gbs conversion");
    puts("-r: raw register dump; optimizations disabled");
    puts("-d: record using emulated DMG (default: CGB)");
    puts("-p: play a finished .gb ROM and render <name>-play.wav (no recording)");
    puts("-w: also render each selected song to a 44.1 kHz stereo WAV preview");
    exit(1);
}

// -p: не записываем. Грузим готовый .gb, мешаем кнопки, чтобы дойти до
// воспроизведения, и рендерим wav_seconds секунд в <name>-play.wav. Для
// A/B-сравнения "как играет собранный ROM" против LSDj-референса.
// С -p -r ещё и дампим все $FFxx-записи в <name>-play.txt (формат как у -r).
static FILE* g_play_trace = nullptr;
static unsigned long g_play_trace_last = 0;
static bool g_play_trace_armed = false;
void play_write_handler(char p, char data, unsigned long cc) {
    if (!g_play_trace_armed || !g_play_trace) return;
    unsigned reg = (unsigned char)p;
    if (reg < 0x10 || reg >= 0x40) return;
    if (g_play_trace_last == 0) g_play_trace_last = cc;
    fprintf(g_play_trace, "%08lx ff%02x=%02x\n", cc - g_play_trace_last, reg, (unsigned char)data);
    g_play_trace_last = cc;
}
void play_rom_to_wav(const char* path, bool trace) {
    if (gameboy.load(path, gameboy.FORCE_DMG)) {
        fprintf(stderr, "Loading %s failed\n", path);
        exit(1);
    }
    printf("Loaded %s (play-to-wav)\n", path);
    fflush(stdout);
    if (wav_seconds <= 0) wav_seconds = 30;

    std::string base = path;
    size_t dot = base.rfind('.');
    if (dot != std::string::npos) base.erase(dot);

    if (trace) {
        g_play_trace = fopen((base + "-play.txt").c_str(), "w");
        gameboy.setWriteHandler(play_write_handler);
        g_play_trace_armed = true; // arm from t=0 so the trace covers boot nav + song start
    }

    wait(2.f);
    for (int i = 0; i < 12; ++i) { press(A, 0.15f); press(0); }
    wait(1.f);
    wav_reset();
    wav_capturing = true;
    int guard = 0;
    while (wav_capturing && guard++ < 60 * (wav_seconds + 4)) run_one_frame();
    wav_capturing = false;
    g_play_trace_armed = false;
    if (g_play_trace) { fclose(g_play_trace); g_play_trace = nullptr; printf("Trace: %s-play.txt\n", base.c_str()); }
    wav_write(base + "-play.wav");
}

int main(int argc, char* argv[]) {
    bool gbs_mode = false;
    bool dump_mode = false;
    bool dmg_mode = false;
    bool play_mode = false;

    int c;
    while ((c = getopt(argc, argv, "grdpw:")) != -1) {
        switch (c) {
            case 'p':
                puts("play-to-wav mode");
                play_mode = true;
                break;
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
            case 'w':
                wav_seconds = optarg ? atoi(optarg) : 0;
                if (wav_seconds < 1 || wav_seconds > 600) {
                    fputs("Preview duration must be 1..600 seconds.\n", stderr);
                    exit(1);
                }
                printf("WAV preview: %d s per song\n", wav_seconds);
                break;
            default:
                print_help_and_exit();
        }
    }

    if (argc <= optind) {
        print_help_and_exit();
    }

    gameboy.setInputGetter(&input);

    if (play_mode) {
        gameboy.setWriteHandler([](char, char, unsigned long){});
        for (; optind < argc; ++optind) play_rom_to_wav(argv[optind], dump_mode);
        puts("OK");
        return 0;
    }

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
