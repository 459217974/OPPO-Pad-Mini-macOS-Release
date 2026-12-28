// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): the data source control of the built-in microphone, so that Siri takes it.
// Free of the kernel: Opd2515AudioDevice.cpp and tests/mic_source_host_test.cpp build this file.
//
// Every program can record from the microphone without it. Siri looks closer: it asks a built-in microphone for its data source ('ssrc') and
// treats it as the internal one when that is 'imic'. Ours had no data source, and Siri closed at once with "NoValidMicrophone".
//
// CoreAudio makes 'ssrc' out of a control of class 'dsrc' in the property "controls" of the device. Such a control has the source that is
// chosen, the list of all with their names, and the names of its properties that programs may ask for. There is one microphone, so there is
// nothing to choose and the control is read only.
// Adapted from drivers/soc/audio/Sm8750Audio/AudioDataSource.h of the port for the OnePlus Pad 2 Pro (yzddmr6/onepluspad-2pro-macos,
// BSD-2-Clause-Patent), which found the cause (its issues 199 and 202). The four-letter codes are from Apple's AudioHardware.h,
// AudioHardwareBase.h and IOAudioTypes.h.
#pragma once
#include <stdint.h>

namespace opd2515_micsrc {

constexpr uint32_t code(const char (&c)[5]) {
    return static_cast<uint32_t>(static_cast<uint8_t>(c[0])) << 24 | static_cast<uint32_t>(static_cast<uint8_t>(c[1])) << 16 |
           static_cast<uint32_t>(static_cast<uint8_t>(c[2])) << 8 | static_cast<uint32_t>(static_cast<uint8_t>(c[3]));
}

constexpr uint32_t kInternalMic = code("imic");
constexpr uint32_t kControlID   = 3u;   // 1 and 2 are the volume and mute of the speakers: "set control" does not take this one

struct Field { const char *key; uint32_t value; };
constexpr Field kFields[] = {
    { "control ID", kControlID },
    { "base class", code("slct") },   // a choice from a list
    { "class",      code("dsrc") },   // of the data source
    { "scope",      code("inpt") },
    { "element",    0u },             // the whole device
    { "value",      kInternalMic },
};
constexpr uint32_t kProperties[] = { code("scci"), code("scai"), code("scin") };   // the chosen one, all of them, the name of one

// Adds the control to `controls`. `name` is what macOS shows for the source: the device's own, there is no other to tell it from.
// The types are the kernel's OSDictionary, OSArray, OSNumber, OSString; the test brings its own. false: no memory, nothing was added.
template <class Dictionary, class Number, class String, class Array, class Boolean>
bool add(Array *controls, const char *name, Boolean *yes) {
    Dictionary *control = Dictionary::withCapacity(9u), *item = Dictionary::withCapacity(2u);
    Array *items = Array::withCapacity(1u), *properties = Array::withCapacity(3u);
    String *text = String::withCString(name);
    bool ok = control && item && items && properties && text;
    const auto number = [](uint32_t value, auto put) {
        Number *n = Number::withNumber(value, 32u);
        const bool done = n && put(n);
        if (n) n->release();
        return done;
    };
    for (const Field &f : kFields) ok = ok && number(f.value, [&](Number *n) { return control->setObject(f.key, n); });
    for (const uint32_t p : kProperties) ok = ok && number(p, [&](Number *n) { return properties->setObject(n); });
    ok = ok && number(kInternalMic, [&](Number *n) { return item->setObject("value", n); }) && item->setObject("name", text) && items->setObject(item) &&
         control->setObject("read only", yes) && control->setObject("selectors", items) && control->setObject("property selectors", properties) &&
         controls->setObject(control);
    if (text) text->release();
    if (properties) properties->release();
    if (items) items->release();
    if (item) item->release();
    if (control) control->release();
    return ok;
}

} // namespace opd2515_micsrc
