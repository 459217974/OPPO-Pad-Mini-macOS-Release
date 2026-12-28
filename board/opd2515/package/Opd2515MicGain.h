// SPDX-License-Identifier: BSD-2-Clause-Patent
// The input volume of the built-in microphone: the slider in System Settings > Sound > Input and in call programs.
// Free of the kernel: Opd2515AudioDevice.cpp and tests/mic_gain_host_test.cpp build this file.
//
// The slider has the 21 positions of the amplifier in front of the converter of the WCD9378, 1.5 dB apart, from 0 to +30 dB. The amplifier
// gets +18 dB whenever the microphones start (Opd2515Stage6.cpp) and stays there; the difference is multiplied into the samples. What is
// too loud for the converter at +18 dB stays distorted, also with the slider further down.
// All the way down is silence, as with the speakers: some programs mute a microphone that way.
#pragma once
#include <stdint.h>

namespace opd2515_micgain {

constexpr uint32_t kSteps = 20u, kAmplifierStep = 12u;   // +18 dB: where the slider starts, nothing is multiplied there
constexpr uint32_t kControlID = 4u;                      // 1 and 2 belong to the speakers, 3 to the data source (Opd2515MicSource.h)

// 2^16 * 10^(1.5 dB * steps / 20) for -20..20 steps
inline uint32_t factor(int32_t steps) {
    constexpr uint64_t kUp = 1276144550u, kDown = 903441154u;   // 2^30 * 10^(+-1.5 / 20)
    if (steps > static_cast<int32_t>(kSteps)) steps = static_cast<int32_t>(kSteps);
    if (steps < -static_cast<int32_t>(kSteps)) steps = -static_cast<int32_t>(kSteps);
    uint64_t g = 1u << 26;
    for (; steps > 0; --steps) g = (g * kUp + (1u << 29)) >> 30;
    for (; steps < 0; ++steps) g = (g * kDown + (1u << 29)) >> 30;
    return static_cast<uint32_t>((g + (1u << 9)) >> 10);
}

// For a position of the slider: how much more or less than the amplifier gives
inline uint32_t gain(uint32_t step) { return step == 0u ? 0u : factor(static_cast<int32_t>(step) - static_cast<int32_t>(kAmplifierStep)); }

constexpr uint32_t kUnity = 1u << 16;
constexpr uint32_t kRampFrames = 480u;    // 10 ms from one gain to the next: no click
struct Ramp { uint32_t from = kUnity, to = kUnity, at = kRampFrames; };

inline void start(Ramp &r, uint32_t step) { r.from = r.to = gain(step); r.at = kRampFrames; }

// One period in place, for a position of the slider. Nothing is touched where the slider starts.
inline void apply(Ramp &r, uint32_t step, int16_t *pcm, uint32_t frames, uint32_t channels) {
    const uint32_t want = gain(step);
    const auto now = [&r] { return static_cast<uint32_t>(r.from + (static_cast<int64_t>(r.to) - r.from) * r.at / kRampFrames); };
    if (want != r.to) { r.from = now(); r.to = want; r.at = 0u; }
    if (r.at >= kRampFrames && r.to == kUnity) return;
    for (uint32_t i = 0u; i < frames; ++i) {
        if (r.at < kRampFrames) ++r.at;
        const int64_t g = now();
        for (uint32_t c = 0u; c < channels; ++c, ++pcm) {
            const int64_t v = (*pcm * g + (1 << 15)) >> 16;
            *pcm = static_cast<int16_t>(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
    }
}

// The volume control for the device's property "controls", built like the one of the speakers: HALS_IOA2Control of macOS reads both the same way.
struct Field { const char *key; uint32_t value; };
constexpr Field kFields[] = {
    { "control ID", kControlID }, { "UsageCase", 1u },
    { "base class", 0x6c65766cu },        // 'levl'
    { "class", 0x766c6d65u },             // 'vlme'
    { "scope", 0x696e7074u },             // 'inpt'
    { "element", 0u },                    // the whole device
    { "minimum value", 0u }, { "maximum value", kSteps },
    { "left channel", 1u }, { "right channel", 1u },   // there is one
    { "IOAudioEngineDescription", 0u }, { "selectors", 0u }, { "mapping options", 0u }, { "descriptor", 0u },
    { "transfer function", 0u },
};
constexpr const char *kValues[] = { "value", "left value", "center value", "right value" };
constexpr uint32_t kProperties[] = { 0x6376616cu, 0x63726e67u };       // 'cval', 'crng'
constexpr uint64_t kStepDb32 = 3ull << 31;                             // 1.5 dB, 32 bits before and 32 after the point

// false: no memory, nothing was added. The types are the kernel's; the test brings its own.
template <class Dictionary, class Number, class Array, class Boolean>
bool add(Array *controls, uint32_t step, uint64_t rate64, Boolean *no) {
    Dictionary *control = Dictionary::withCapacity(26u), *range = Dictionary::withCapacity(4u);
    Array *ranges = Array::withCapacity(1u), *properties = Array::withCapacity(2u);
    const auto number = [](uint64_t value, uint32_t bits, auto put) {
        Number *n = Number::withNumber(value, bits);
        const bool done = n && put(n);
        if (n) n->release();
        return done;
    };
    bool ok = control && range && ranges && properties;
    for (const Field &f : kFields) ok = ok && number(f.value, 32u, [&](Number *n) { return control->setObject(f.key, n); });
    for (const char *key : kValues)
        ok = ok && number(step, 32u, [&](Number *n) { return control->setObject(key, n); });
    for (const uint32_t p : kProperties) ok = ok && number(p, 32u, [&](Number *n) { return properties->setObject(n); });
    ok = ok && number(rate64, 64u, [&](Number *n) { return control->setObject("SampleRate", n); }) &&
         number(0u, 32u, [&](Number *n) { return range->setObject("start int value", n); }) &&
         number(0u, 64u, [&](Number *n) { return range->setObject("start db value", n); }) &&
         number(kSteps, 32u, [&](Number *n) { return range->setObject("integer steps", n); }) &&
         number(kStepDb32, 64u, [&](Number *n) { return range->setObject("db per step", n); }) &&
         ranges->setObject(range) && control->setObject("range map", ranges) && control->setObject("read only", no) &&
         control->setObject("property selectors", properties) && controls->setObject(control);
    if (properties) properties->release();
    if (ranges) ranges->release();
    if (range) range->release();
    if (control) control->release();
    return ok;
}

} // namespace opd2515_micgain
