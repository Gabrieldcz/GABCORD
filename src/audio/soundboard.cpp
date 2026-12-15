#include "audio/soundboard.hpp"
#include "common/realtime_thread.hpp"
#include "audio/audio_dsp.hpp"
#include "common/app_paths.hpp"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <opus.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numeric>
#include <random>

namespace velox {

// ------------------------------------------------------------------------------------------------
// Paleta de símbolos (todos no plano básico do Unicode, desenháveis pela Segoe UI Symbol)
// ------------------------------------------------------------------------------------------------
const char* const kSoundboardEmojiPalette[kSoundboardEmojiCount] = {
    "\xE2\x98\x85", // ★
    "\xE2\x99\xAA", // ♪
    "\xE2\x99\xAB", // ♫
    "\xE2\x99\xA5", // ♥
    "\xE2\x98\xBA", // ☺
    "\xE2\x98\xB9", // ☹
    "\xE2\x9A\xA1", // ⚡
    "\xE2\x98\x80", // ☀
    "\xE2\x98\x82", // ☂
    "\xE2\x9A\xBD", // ⚽
    "\xE2\x9C\x88", // ✈
    "\xE2\x98\x8E", // ☎
    "\xE2\x8F\xB0", // ⏰
    "\xE2\x9C\x94", // ✔
    "\xE2\x9C\x96", // ✖
    "\xE2\x9A\xA0", // ⚠
    "\xE2\x98\xA0", // ☠
    "\xE2\x99\x9B", // ♛
    "\xE2\x98\x95", // ☕
    "\xE2\x9A\x91", // ⚑
    "\xE2\x9C\xBF", // ✿
    "\xE2\x9D\x84", // ❄
    "\xE2\x98\xBE", // ☾
    "\xE2\x8C\x9B", // ⌛
};
const uint16_t kSoundboardEmojiCodepoints[kSoundboardEmojiCount] = {
    0x2605, 0x266A, 0x266B, 0x2665, 0x263A, 0x2639, 0x26A1, 0x2600, 0x2602, 0x26BD, 0x2708, 0x260E,
    0x23F0, 0x2714, 0x2716, 0x26A0, 0x2620, 0x265B, 0x2615, 0x2691, 0x273F, 0x2744, 0x263E, 0x231B,
};

// ------------------------------------------------------------------------------------------------
// Síntese dos sons padrão (mono 48 kHz)
// ------------------------------------------------------------------------------------------------
namespace {

constexpr double kSr = 48000.0;
constexpr double kTwoPi = 6.28318530717958647692;

void Ensure(std::vector<float>& v, double end_sec) {
    const size_t need = static_cast<size_t>(std::max(0.0, end_sec) * kSr) + 1;
    if (v.size() < need) v.resize(need, 0.0f);
}

double Saw(double ph) { return 2.0 * (ph - std::floor(ph + 0.5)); }
double Square(double ph) { return (ph - std::floor(ph)) < 0.5 ? 1.0 : -1.0; }

// Envelope simples: ataque linear, sustenta, solta em cosseno
double Env(double t, double dur, double attack, double release) {
    if (t < 0.0 || t > dur) return 0.0;
    double e = 1.0;
    if (t < attack) e = t / std::max(1e-4, attack);
    const double rem = dur - t;
    if (rem < release) e *= 0.5 * (1.0 - std::cos(3.14159265358979 * rem / std::max(1e-4, release)));
    return e;
}

// Nota "metálica" (dente de serra suavizado por passa-baixa de 1 polo) com glide opcional
void AddBrass(std::vector<float>& v, double start, double dur, double f0, double f1, float amp, double cutoff_hz,
              double vibrato_hz = 0.0, double vibrato_depth = 0.0, int voices = 1, double detune = 0.0) {
    Ensure(v, start + dur);
    const size_t s0 = static_cast<size_t>(start * kSr);
    const size_t n = static_cast<size_t>(dur * kSr);
    const double a = std::exp(-kTwoPi * cutoff_hz / kSr);
    for (int vo = 0; vo < voices; ++vo) {
        double ph = 0.13 * vo;
        double lp = 0.0;
        const double det = 1.0 + detune * (vo - (voices - 1) * 0.5);
        for (size_t i = 0; i < n; ++i) {
            const double t = static_cast<double>(i) / kSr;
            const double u = static_cast<double>(i) / static_cast<double>(std::max<size_t>(1, n));
            double f = (f0 + (f1 - f0) * u) * det;
            if (vibrato_hz > 0.0) f *= 1.0 + vibrato_depth * std::sin(kTwoPi * vibrato_hz * t);
            ph += f / kSr;
            const double x = Saw(ph);
            lp = (1.0 - a) * x + a * lp;
            v[s0 + i] += static_cast<float>(lp * Env(t, dur, 0.012, 0.04) * amp / voices);
        }
    }
}

void AddSine(std::vector<float>& v, double start, double dur, double f0, double f1, float amp, double attack,
             double decay_tau) {
    Ensure(v, start + dur);
    const size_t s0 = static_cast<size_t>(start * kSr);
    const size_t n = static_cast<size_t>(dur * kSr);
    double ph = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / kSr;
        const double u = static_cast<double>(i) / static_cast<double>(std::max<size_t>(1, n));
        ph += (f0 + (f1 - f0) * u) / kSr;
        double e = (decay_tau > 0.0) ? std::exp(-t / decay_tau) : 1.0;
        e *= Env(t, dur, attack, std::min(0.02, dur * 0.2));
        v[s0 + i] += static_cast<float>(std::sin(kTwoPi * ph) * e * amp);
    }
}

void AddSquare(std::vector<float>& v, double start, double dur, double f, float amp, double decay_tau) {
    Ensure(v, start + dur);
    const size_t s0 = static_cast<size_t>(start * kSr);
    const size_t n = static_cast<size_t>(dur * kSr);
    double ph = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / kSr;
        ph += f / kSr;
        double e = (decay_tau > 0.0) ? std::exp(-t / decay_tau) : 1.0;
        e *= Env(t, dur, 0.003, 0.015);
        v[s0 + i] += static_cast<float>(Square(ph) * e * amp);
    }
}

// Ruído filtrado (prato, caixa, chiado); hp=true deixa só os agudos
void AddNoise(std::vector<float>& v, double start, double dur, float amp, double decay_tau, double cutoff_hz, bool hp,
              uint32_t seed) {
    Ensure(v, start + dur);
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
    const size_t s0 = static_cast<size_t>(start * kSr);
    const size_t n = static_cast<size_t>(dur * kSr);
    const double a = std::exp(-kTwoPi * cutoff_hz / kSr);
    double lp = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / kSr;
        const double x = dist(rng);
        lp = (1.0 - a) * x + a * lp;
        const double y = hp ? (x - lp) : lp;
        const double e = std::exp(-t / std::max(0.005, decay_tau)) * Env(t, dur, 0.001, 0.01);
        v[s0 + i] += static_cast<float>(y * e * amp);
    }
}

// Tambor: seno com queda de afinação + um estalo de ruído
void AddTom(std::vector<float>& v, double start, double f_hi, double f_lo, float amp, double decay) {
    AddSine(v, start, decay * 5.0, f_hi, f_lo, amp, 0.001, decay);
    AddNoise(v, start, 0.04, amp * 0.35f, 0.012, 2500.0, false, static_cast<uint32_t>(start * 1000.0) + 7u);
}

// Sino com parciais inarmônicos
void AddBell(std::vector<float>& v, double start, double f0, float amp, double dur) {
    static const double kPartials[] = {1.0, 2.0, 2.76, 4.07, 5.40, 8.93};
    static const double kAmps[] = {1.0, 0.55, 0.45, 0.25, 0.2, 0.1};
    static const double kDecay[] = {1.4, 0.9, 0.7, 0.45, 0.35, 0.2};
    for (size_t k = 0; k < 6; ++k) {
        AddSine(v, start, dur, f0 * kPartials[k], f0 * kPartials[k], static_cast<float>(amp * kAmps[k]), 0.002,
                kDecay[k] * dur / 2.0);
    }
}

void Normalize(std::vector<float>& v, float peak_target) {
    float peak = 0.0f;
    for (float s : v) peak = std::max(peak, std::fabs(s));
    if (peak < 1e-6f) return;
    const float k = peak_target / peak;
    for (float& s : v) s *= k;
    // Rampa curta no fim para não estalar
    const size_t fade = std::min<size_t>(v.size(), 480);
    for (size_t i = 0; i < fade; ++i) v[v.size() - 1 - i] *= static_cast<float>(i) / static_cast<float>(fade);
}

std::vector<float> SynthAirHorn() {
    std::vector<float> v;
    const double blasts[][2] = {{0.0, 0.32}, {0.40, 0.14}, {0.60, 0.85}};
    for (const auto& b : blasts) {
        AddBrass(v, b[0], b[1], 250.0, 236.0, 0.5f, 2600.0, 0.0, 0.0, 3, 0.012);
        AddBrass(v, b[0], b[1], 375.0, 354.0, 0.35f, 2600.0, 0.0, 0.0, 2, 0.010);
    }
    for (float& s : v) s = static_cast<float>(std::tanh(s * 2.2)); // saturação de buzina
    return v;
}

std::vector<float> SynthBaDumTss() {
    std::vector<float> v;
    AddTom(v, 0.00, 190.0, 120.0, 0.9f, 0.08);
    AddTom(v, 0.22, 140.0, 85.0, 1.0f, 0.10);
    AddTom(v, 0.52, 95.0, 55.0, 0.8f, 0.10);
    AddNoise(v, 0.52, 1.4, 0.75f, 0.35, 6000.0, true, 99u); // prato
    return v;
}

std::vector<float> SynthBell() {
    std::vector<float> v;
    AddBell(v, 0.0, 880.0, 0.6f, 2.4);
    AddBell(v, 0.0, 1318.5, 0.25f, 2.0);
    return v;
}

std::vector<float> SynthErrorBuzzer() {
    std::vector<float> v;
    AddSquare(v, 0.00, 0.42, 110.0, 0.45f, 0.0);
    AddSquare(v, 0.00, 0.42, 116.0, 0.35f, 0.0);
    AddSquare(v, 0.50, 0.75, 92.0, 0.45f, 0.0);
    AddSquare(v, 0.50, 0.75, 97.5, 0.35f, 0.0);
    return v;
}

std::vector<float> SynthDrumRoll() {
    std::vector<float> v;
    double t = 0.0;
    double gap = 0.11;
    uint32_t seed = 11;
    float amp = 0.35f;
    while (t < 1.5) {
        AddNoise(v, t, 0.09, amp, 0.03, 1800.0, false, seed++);
        AddSine(v, t, 0.06, 210.0, 160.0, amp * 0.6f, 0.001, 0.02);
        t += gap;
        gap = std::max(0.035, gap * 0.93);
        amp = std::min(0.8f, amp * 1.04f);
    }
    AddTom(v, 1.55, 110.0, 60.0, 1.0f, 0.12);
    AddNoise(v, 1.55, 1.6, 0.9f, 0.45, 5500.0, true, 777u); // prato de ataque
    return v;
}

std::vector<float> SynthSiren() {
    std::vector<float> v;
    const double dur = 2.4;
    Ensure(v, dur);
    double ph = 0.0;
    const size_t n = static_cast<size_t>(dur * kSr);
    for (size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / kSr;
        const double sweep = 0.5 - 0.5 * std::cos(kTwoPi * t / 1.2); // sobe e desce a cada 1,2 s
        const double f = 620.0 + 640.0 * sweep;
        ph += f / kSr;
        const double x = std::sin(kTwoPi * ph) + 0.25 * std::sin(2.0 * kTwoPi * ph) + 0.1 * std::sin(3.0 * kTwoPi * ph);
        v[i] = static_cast<float>(x * Env(t, dur, 0.05, 0.15) * 0.5);
    }
    return v;
}

std::vector<float> SynthFanfare() {
    std::vector<float> v;
    // Ta-ta-ta-taaa (Dó, Mi, Sol, Dó agudo) em metal com vibrato no fim
    AddBrass(v, 0.00, 0.13, 523.25, 523.25, 0.5f, 3200.0, 0.0, 0.0, 2, 0.004);
    AddBrass(v, 0.15, 0.13, 659.25, 659.25, 0.5f, 3200.0, 0.0, 0.0, 2, 0.004);
    AddBrass(v, 0.30, 0.13, 783.99, 783.99, 0.5f, 3200.0, 0.0, 0.0, 2, 0.004);
    AddBrass(v, 0.45, 0.85, 1046.5, 1046.5, 0.55f, 3600.0, 5.5, 0.008, 2, 0.004);
    AddBrass(v, 0.45, 0.85, 523.25, 523.25, 0.3f, 2400.0, 5.5, 0.008, 1, 0.0);
    return v;
}

std::vector<float> SynthSadTrombone() {
    std::vector<float> v;
    // "wah wah wah waaaah": Si bemol, Lá, Lá bemol, Sol com vibrato
    AddBrass(v, 0.00, 0.42, 233.08, 228.0, 0.55f, 1300.0, 0.0, 0.0, 2, 0.006);
    AddBrass(v, 0.48, 0.42, 220.00, 215.0, 0.55f, 1300.0, 0.0, 0.0, 2, 0.006);
    AddBrass(v, 0.96, 0.42, 207.65, 203.0, 0.55f, 1300.0, 0.0, 0.0, 2, 0.006);
    AddBrass(v, 1.44, 1.30, 196.00, 190.0, 0.6f, 1300.0, 6.0, 0.025, 2, 0.006);
    return v;
}

std::vector<float> SynthCoin() {
    std::vector<float> v;
    AddSquare(v, 0.00, 0.08, 987.77, 0.35f, 0.0);
    AddSquare(v, 0.08, 0.55, 1318.51, 0.35f, 0.16);
    return v;
}

std::vector<float> SynthCrickets() {
    std::vector<float> v;
    // Grilos (silêncio constrangedor): pulsos de 4,6 kHz em grupos de 3
    const double groups[] = {0.0, 0.55, 1.1, 1.65};
    for (double g : groups) {
        for (int k = 0; k < 3; ++k) {
            const double t0 = g + k * 0.055;
            AddSine(v, t0, 0.04, 4600.0, 4500.0, 0.4f, 0.004, 0.0);
        }
    }
    Ensure(v, 2.2);
    return v;
}

struct BuiltinEntry {
    BuiltinSoundDef def;
    std::vector<float> (*synth)();
};

const std::array<BuiltinEntry, 10>& Entries() {
    static const std::array<BuiltinEntry, 10> kEntries = {{
        {{"builtin:buzina", "Buzina", "\xE2\x9A\x91"}, &SynthAirHorn},
        {{"builtin:badumtss", "Ba dum tss", "\xE2\x98\xBA"}, &SynthBaDumTss},
        {{"builtin:sino", "Sino", "\xE2\x99\xAA"}, &SynthBell},
        {{"builtin:erro", "Erro", "\xE2\x9C\x96"}, &SynthErrorBuzzer},
        {{"builtin:rufar", "Rufar de tambor", "\xE2\x8C\x9B"}, &SynthDrumRoll},
        {{"builtin:sirene", "Sirene", "\xE2\x9A\xA0"}, &SynthSiren},
        {{"builtin:fanfarra", "Fanfarra", "\xE2\x98\x85"}, &SynthFanfare},
        {{"builtin:trombone", "Trombone triste", "\xE2\x98\xB9"}, &SynthSadTrombone},
        {{"builtin:moeda", "Moeda", "\xE2\x99\x9B"}, &SynthCoin},
        {{"builtin:grilos", "Grilos", "\xE2\x98\xBE"}, &SynthCrickets},
    }};
    return kEntries;
}

} // namespace

const std::vector<BuiltinSoundDef>& BuiltinSounds() {
    static const std::vector<BuiltinSoundDef> kDefs = [] {
        std::vector<BuiltinSoundDef> d;
        for (const auto& e : Entries()) d.push_back(e.def);
        return d;
    }();
    return kDefs;
}

SoundPcm BuiltinSoundPcm(size_t index) {
    static std::mutex mtx;
    static std::array<SoundPcm, 10> cache;
    if (index >= Entries().size()) return nullptr;
    std::lock_guard<std::mutex> lk(mtx);
    if (!cache[index]) {
        std::vector<float> pcm = Entries()[index].synth();
        Normalize(pcm, 0.70f);
        const size_t max_n = static_cast<size_t>(kSoundClipMaxMs) * 48u;
        if (pcm.size() > max_n) pcm.resize(max_n);
        cache[index] = std::make_shared<const std::vector<float>>(std::move(pcm));
    }
    return cache[index];
}

// ------------------------------------------------------------------------------------------------
// Contêiner GSB1 (Opus mono)
// ------------------------------------------------------------------------------------------------
std::vector<uint8_t> EncodeSoundClip(const std::vector<float>& mono48k) {
    std::vector<uint8_t> out;
    if (mono48k.empty()) return out;
    const size_t max_n = static_cast<size_t>(kSoundClipMaxMs) * 48u;
    const size_t n = std::min(mono48k.size(), max_n);
    const size_t frames = (n + kAudioFrameSamples - 1) / kAudioFrameSamples;
    OpusCodec enc;
    if (!enc.InitEncoder(1, 64000, true)) return out;
    out.reserve(8 + frames * 170);
    out.resize(8, 0);
    const uint32_t magic = kSoundClipMagic;
    std::memcpy(out.data(), &magic, 4);
    out[4] = static_cast<uint8_t>(frames & 0xFF);
    out[5] = static_cast<uint8_t>((frames >> 8) & 0xFF);
    std::vector<float> frame(kAudioFrameSamples);
    uint8_t pkt[1500];
    for (size_t f = 0; f < frames; ++f) {
        const size_t off = f * kAudioFrameSamples;
        const size_t take = std::min<size_t>(kAudioFrameSamples, n - off);
        std::fill(frame.begin(), frame.end(), 0.0f);
        std::copy_n(mono48k.begin() + static_cast<std::ptrdiff_t>(off), take, frame.begin());
        const int len = enc.Encode(frame.data(), kAudioFrameSamples, pkt, 1275);
        if (len <= 0) return {};
        out.push_back(static_cast<uint8_t>(len & 0xFF));
        out.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
        out.insert(out.end(), pkt, pkt + len);
    }
    if (out.size() > kSoundClipMaxBytes) return {};
    return out;
}

bool DecodeSoundClip(const uint8_t* data, size_t len, std::vector<float>& out) {
    out.clear();
    uint32_t dur = 0;
    if (!ValidateSoundClip(data, len, dur)) return false;
    const uint32_t frames = static_cast<uint32_t>(data[4]) | (static_cast<uint32_t>(data[5]) << 8);
    OpusCodec dec;
    if (!dec.InitDecoder(1)) return false;
    out.reserve(static_cast<size_t>(frames) * kAudioFrameSamples);
    std::vector<float> frame(kAudioFrameSamples);
    size_t off = 8;
    for (uint32_t i = 0; i < frames; ++i) {
        const size_t fl = static_cast<size_t>(data[off]) | (static_cast<size_t>(data[off + 1]) << 8);
        off += 2;
        const int d = dec.Decode(data + off, static_cast<int>(fl), frame.data(), kAudioFrameSamples, false);
        off += fl;
        if (d != kAudioFrameSamples) return false;
        out.insert(out.end(), frame.begin(), frame.end());
    }
    return true;
}

// ------------------------------------------------------------------------------------------------
// Arquivo de áudio -> mono 48 kHz (Media Foundation Source Reader; Ogg/Opus com o nosso decodificador)
// ------------------------------------------------------------------------------------------------
namespace {

// Ogg com Opus dentro (.opus e os áudios do WhatsApp em .ogg): o Windows não abre, mas o decodificador da call sim.
// Devolve false se o arquivo não for isso (Ogg Vorbis, por exemplo). Só mono e estéreo, que é o que existe na prática.
bool ReadOggOpus(const std::filesystem::path& p, size_t max_samples, std::vector<float>& mono) {
    std::ifstream in(p, std::ios::binary);
    char magic[4]{};
    if (!in.read(magic, 4) || std::memcmp(magic, "OggS", 4) != 0) return false;
    in.seekg(0);
    const std::vector<uint8_t> f((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> dec(nullptr, &opus_decoder_destroy);
    int channels = 0;
    size_t skip = 0, packets = 0;
    uint32_t serial = 0;
    uint64_t end_samples = 0; // posição da última página: o fim exato do áudio
    std::vector<uint8_t> pkt; // pacote grande continua na página seguinte
    std::vector<float> pcm;
    bool bad = false;
    const auto packet = [&] {
        const size_t n = packets++;
        if (n == 0) {
            if (pkt.size() < 19 || std::memcmp(pkt.data(), "OpusHead", 8) != 0 || pkt[18] != 0 || pkt[9] < 1 || pkt[9] > 2) { bad = true; return; }
            channels = pkt[9];
            skip = static_cast<size_t>(pkt[10] | (pkt[11] << 8));
            int e = OPUS_OK;
            dec.reset(opus_decoder_create(48000, channels, &e));
            if (e != OPUS_OK || !dec) { bad = true; return; }
            opus_decoder_ctl(dec.get(), OPUS_SET_GAIN(static_cast<int16_t>(pkt[16] | (pkt[17] << 8))));
            pcm.resize(5760u * static_cast<size_t>(channels)); // 120 ms, o maior pacote que existe
            return;
        }
        if (n == 1) return; // nome da música, artista...
        const int got = opus_decode_float(dec.get(), pkt.data(), static_cast<opus_int32>(pkt.size()), pcm.data(), 5760, 0);
        for (int i = 0; i < got && mono.size() < max_samples; ++i) {
            if (skip > 0) { --skip; continue; }
            mono.push_back(channels == 2 ? (pcm[static_cast<size_t>(i) * 2] + pcm[static_cast<size_t>(i) * 2 + 1]) * 0.5f : pcm[static_cast<size_t>(i)]);
        }
    };
    size_t pre_skip = 0;
    for (size_t at = 0; at + 27 <= f.size() && !bad && mono.size() < max_samples;) {
        const uint8_t* h = f.data() + at;
        if (std::memcmp(h, "OggS", 4) != 0) { ++at; continue; } // trecho estragado: procura a próxima página
        const size_t segs = h[26];
        if (at + 27 + segs > f.size()) break;
        uint32_t ser = 0;
        uint64_t granule = 0;
        std::memcpy(&granule, h + 6, 8);
        std::memcpy(&ser, h + 14, 4);
        size_t body = at + 27 + segs, len = 0;
        for (size_t i = 0; i < segs; ++i) len += h[27 + i];
        if (body + len > f.size()) break;
        at = body + len;
        if (packets == 0 && pkt.empty()) serial = ser;
        if (ser != serial) continue;
        bool lost = (h[5] & 1) != 0 && pkt.empty(); // continua um pacote cujo começo não temos
        if ((h[5] & 1) == 0) pkt.clear();
        for (size_t i = 0; i < segs && !bad; ++i) {
            const uint8_t n = h[27 + i];
            if (!lost) pkt.insert(pkt.end(), f.begin() + static_cast<std::ptrdiff_t>(body), f.begin() + static_cast<std::ptrdiff_t>(body + n));
            body += n;
            if (n == 255) continue;
            if (!lost) packet();
            if (packets == 1) pre_skip = skip;
            lost = false;
            pkt.clear();
        }
        if (granule != ~0ull) end_samples = granule;
    }
    if (bad || packets < 3) return false;
    if (end_samples > pre_skip && end_samples - pre_skip < mono.size()) mono.resize(static_cast<size_t>(end_samples - pre_skip));
    return true;
}

// Corta o silêncio do começo e o que passa do limite, e leva para 48 kHz
bool FinishMono(const std::vector<float>& mono, uint32_t rate, uint32_t max_ms, std::vector<float>& out, std::string& err) {
    // Tira o silêncio do começo (abaixo de -50 dBFS)
    size_t lead = 0;
    while (lead < mono.size() && std::fabs(mono[lead]) < 0.0032f) ++lead;
    if (lead >= mono.size()) { err = "O arquivo está em silêncio."; return false; }
    lead = (lead > static_cast<size_t>(rate) / 100u) ? lead - static_cast<size_t>(rate) / 100u : 0;

    out = ResampleTo48k(mono.data() + lead, mono.size() - lead, rate, static_cast<size_t>(max_ms) * 48u);
    // Rampa de 20 ms no fim para o corte nos 5 s não estalar
    const size_t fade = std::min<size_t>(out.size(), 960);
    for (size_t i = 0; i < fade; ++i) out[out.size() - 1 - i] *= static_cast<float>(i) / static_cast<float>(fade);
    if (out.empty()) err = "Não consegui ler o áudio do arquivo.";
    return !out.empty();
}

} // namespace

bool DecodeAudioFileToMono48k(const std::string& utf8_path, uint32_t max_ms, std::vector<float>& out, std::string& err, uint64_t max_bytes) {
    out.clear();
    err.clear();
    std::error_code ec;
    const std::filesystem::path p = PathFromUtf8(utf8_path);
    const auto fsize = std::filesystem::file_size(p, ec);
    if (ec) { err = "Não consegui abrir o arquivo."; return false; }
    if (fsize > max_bytes) { err = "O arquivo passa de " + std::to_string(max_bytes / 1024) + " KB."; return false; }

    if (std::vector<float> mono; ReadOggOpus(p, static_cast<size_t>(max_ms + 3000u) * 48u, mono)) return FinishMono(mono, 48000, max_ms, out, err);

    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool co_ok = SUCCEEDED(co);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        if (co_ok) CoUninitialize();
        err = "O Media Foundation não está disponível neste Windows.";
        return false;
    }

    bool ok = false;
    IMFSourceReader* reader = nullptr;
    IMFMediaType* want = nullptr;
    IMFMediaType* got = nullptr;
    do {
        if (FAILED(MFCreateSourceReaderFromURL(p.wstring().c_str(), nullptr, &reader)) || !reader) {
            err = "Formato de áudio não suportado (use .wav, .mp3 ou .ogg).";
            break;
        }
        reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE))) {
            err = "O arquivo não tem áudio.";
            break;
        }
        if (FAILED(MFCreateMediaType(&want))) break;
        want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        want->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        if (FAILED(reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, want))) {
            err = "Formato de áudio não suportado (use .wav, .mp3 ou .ogg).";
            break;
        }
        if (FAILED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &got)) || !got) break;
        UINT32 ch = 0, rate = 0;
        got->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
        got->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
        if (ch == 0 || rate < 8000 || rate > 384000) { err = "Formato de áudio estranho."; break; }

        // Lê até um pouco mais que o limite (o silêncio do começo ainda vai ser cortado)
        const size_t max_src = static_cast<size_t>(rate) * (max_ms + 3000u) / 1000u;
        std::vector<float> mono;
        mono.reserve(std::min<size_t>(max_src, static_cast<size_t>(rate) * 10u));
        for (;;) {
            DWORD flags = 0;
            IMFSample* sample = nullptr;
            if (FAILED(reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, nullptr, &flags,
                                          nullptr, &sample))) {
                break;
            }
            if (sample) {
                IMFMediaBuffer* buf = nullptr;
                if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                    BYTE* bytes = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(buf->Lock(&bytes, nullptr, &len)) && bytes) {
                        const float* f = reinterpret_cast<const float*>(bytes);
                        const size_t frames = len / (sizeof(float) * ch);
                        for (size_t i = 0; i < frames && mono.size() < max_src; ++i) {
                            float acc = 0.0f;
                            for (UINT32 c = 0; c < ch; ++c) acc += f[i * ch + c];
                            mono.push_back(acc / static_cast<float>(ch));
                        }
                        buf->Unlock();
                    }
                    buf->Release();
                }
                sample->Release();
            }
            if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) || mono.size() >= max_src) break;
        }

        ok = FinishMono(mono, rate, max_ms, out, err);
    } while (false);

    if (got) got->Release();
    if (want) want->Release();
    if (reader) reader->Release();
    MFShutdown();
    if (co_ok) CoUninitialize();
    return ok;
}

// ------------------------------------------------------------------------------------------------
// Mixer e anti-spam
// ------------------------------------------------------------------------------------------------
namespace {
constexpr size_t kVoiceStealFade = 480; // 10 ms
}

float PcmOneShotMixer::GainAt(const Voice& v, size_t p) {
    if (p < v.fade_from) return v.gain;
    return v.gain * static_cast<float>(v.end - p) / static_cast<float>(kVoiceStealFade);
}

std::vector<float> ResampleTo48k(const float* in, size_t n, uint32_t rate, size_t max_out) {
    std::vector<float> out;
    if (!in || n == 0 || rate == 0) return out;
    if (rate == 48000) {
        out.assign(in, in + std::min(n, max_out));
        for (float& s : out) s = std::clamp(s, -1.0f, 1.0f);
        return out;
    }
    const double step = static_cast<double>(rate) / 48000.0;
    // Corte um pouco abaixo da metade da menor das duas taxas (1 = metade da taxa do arquivo)
    const double cutoff = 0.95 * std::min(1.0, 1.0 / step);
    const int half = static_cast<int>(std::ceil(16.0 / cutoff));
    const size_t total = std::min(max_out, static_cast<size_t>(static_cast<double>(n) / step));
    out.reserve(total);
    const double pi = 3.14159265358979323846;
    const size_t taps = static_cast<size_t>(half) * 2u;
    // Pesos para quem cai frac depois da amostra c: g[0] é o da amostra c - half + 1. Já divididos pela soma
    const auto weights = [&](double frac, double* g) {
        double norm = 0.0;
        for (size_t t = 0; t < taps; ++t) {
            const double d = static_cast<double>(static_cast<long long>(t) - half + 1) - frac;
            const double r = d / static_cast<double>(half);
            if (r <= -1.0 || r >= 1.0) { g[t] = 0.0; continue; }
            const double x = pi * d * cutoff;
            const double sinc = (std::fabs(x) < 1e-9) ? 1.0 : std::sin(x) / x;
            g[t] = sinc * (0.42 + 0.5 * std::cos(pi * r) + 0.08 * std::cos(2.0 * pi * r)); // Blackman
            norm += g[t];
        }
        for (size_t t = 0; t < taps; ++t) g[t] = norm > 1e-9 ? g[t] / norm : 0.0;
    };
    // As posições se repetem (160 diferentes de 44,1 para 48 kHz): calcula cada uma uma vez só. Uma música de
    // 4 minutos levava mais de 6 s só de seno e cosseno
    const uint64_t div = std::gcd(static_cast<uint64_t>(rate), uint64_t{48000});
    const size_t phases = static_cast<size_t>(48000u / div);
    const bool table = phases <= 1000;
    std::vector<double> g(taps * (table ? phases : 1u));
    if (table) for (size_t p = 0; p < phases; ++p) weights(static_cast<double>(p) / static_cast<double>(phases), &g[p * taps]);
    for (size_t k = 0; k < total; ++k) {
        const uint64_t at = static_cast<uint64_t>(k) * rate;
        const long long first = static_cast<long long>(at / 48000u) - half + 1;
        const uint64_t rest = at % 48000u;
        if (!table) weights(static_cast<double>(rest) / 48000.0, g.data());
        const double* w = table ? &g[static_cast<size_t>(rest / div) * taps] : g.data();
        const size_t from = first < 0 ? static_cast<size_t>(-first) : 0u;
        const size_t to = static_cast<size_t>(std::clamp<long long>(static_cast<long long>(n) - first, 0, static_cast<long long>(taps)));
        double acc = 0.0;
        for (size_t t = from; t < to; ++t) acc += w[t] * static_cast<double>(in[first + static_cast<long long>(t)]);
        out.push_back(std::clamp(static_cast<float>(acc), -1.0f, 1.0f));
    }
    return out;
}

void PcmOneShotMixer::Play(SoundPcm pcm, float gain) {
    if (!pcm || pcm->empty()) return;
    const RealtimeLock lk(mtx_);
    // Limite de 4 sons ao mesmo tempo. O mais antigo era apagado no meio da onda (clique na call e no
    // seu fone); agora ele sai numa rampa de 10 ms enquanto o novo já começa.
    size_t playing = 0;
    for (const auto& v : voices_) playing += (v.fade_from == static_cast<size_t>(-1)) ? 1u : 0u;
    if (playing >= 4) {
        for (auto& v : voices_) {
            if (v.fade_from != static_cast<size_t>(-1)) continue;
            v.end = std::min(v.end, v.pos + kVoiceStealFade);
            v.fade_from = v.end - std::min(v.end, kVoiceStealFade);
            break;
        }
    }
    if (voices_.size() >= 8) voices_.erase(voices_.begin()); // trava de segurança (só com rajada absurda)
    Voice nv{std::move(pcm), 0, std::clamp(gain, 0.0f, 2.0f)};
    nv.end = nv.pcm->size();
    voices_.push_back(std::move(nv));
    active_.store(true, std::memory_order_release);
}

bool PcmOneShotMixer::MixMono(float* out, size_t frames) {
    if (!HasActive()) return false;
    const RealtimeLock lk(mtx_);
    bool any = false;
    for (auto& v : voices_) {
        const size_t n = std::min(frames, v.end - v.pos);
        const float* src = v.pcm->data() + v.pos;
        for (size_t i = 0; i < n; ++i) out[i] += src[i] * GainAt(v, v.pos + i);
        v.pos += n;
        any = any || n > 0;
    }
    voices_.erase(std::remove_if(voices_.begin(), voices_.end(), [](const Voice& v) { return v.pos >= v.end; }),
                  voices_.end());
    active_.store(!voices_.empty(), std::memory_order_release);
    return any;
}

bool PcmOneShotMixer::MixStereo(float* out_lr, size_t frames) {
    if (!HasActive()) return false;
    const RealtimeLock lk(mtx_);
    bool any = false;
    for (auto& v : voices_) {
        const size_t n = std::min(frames, v.end - v.pos);
        const float* src = v.pcm->data() + v.pos;
        for (size_t i = 0; i < n; ++i) {
            const float s = src[i] * GainAt(v, v.pos + i);
            out_lr[i * 2] += s;
            out_lr[i * 2 + 1] += s;
        }
        v.pos += n;
        any = any || n > 0;
    }
    voices_.erase(std::remove_if(voices_.begin(), voices_.end(), [](const Voice& v) { return v.pos >= v.end; }),
                  voices_.end());
    active_.store(!voices_.empty(), std::memory_order_release);
    return any;
}

void PcmOneShotMixer::Clear() {
    const RealtimeLock lk(mtx_);
    voices_.clear();
    active_.store(false, std::memory_order_release);
}

bool MixSoundboardIntoVoiceFrame(PcmOneShotMixer& mixer, float* mono_frame, size_t frames, bool muted) {
    if (muted) {
        if (mixer.HasActive()) mixer.Clear();
        return false;
    }
    if (!mixer.HasActive()) return false;
    const bool mixed = mixer.MixMono(mono_frame, frames);
    if (mixed) {
        // Voz + efeito pode passar de 1: satura suave em vez de cortar reto (o corte reto chiava nos sons altos)
        for (size_t i = 0; i < frames; ++i) mono_frame[i] = SoftClipSample(mono_frame[i], 0.80f, 0.98f);
    }
    return mixed;
}

bool SoundboardCooldown::TryAcquire(uint32_t now_ms) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (used_ && (now_ms - last_ms_) < cooldown_ms_) return false;
    used_ = true;
    last_ms_ = now_ms;
    return true;
}

uint32_t SoundboardCooldown::RemainingMs(uint32_t now_ms) const {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!used_) return 0;
    const uint32_t el = now_ms - last_ms_;
    return el >= cooldown_ms_ ? 0u : cooldown_ms_ - el;
}

void SoundboardCooldown::Reset() {
    std::lock_guard<std::mutex> lk(mtx_);
    used_ = false;
}

} // namespace velox
