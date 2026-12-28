// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for Opd2515MicGain.h: the gain on the samples against the floating-point formula, and the volume control as CoreAudio
// reads it. The four-letter codes are written out from Apple's AudioHardwareBase.h.
#include "../board/opd2515/package/Opd2515MicGain.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

using namespace opd2515_micgain;

static int alive = 0, made = 0, failAt = 0;   // objects that exist; objects asked for; the one that gets no memory
struct Obj {
    int refs = 1;
    Obj() { ++alive; }
    virtual ~Obj() { --alive; }
    void retain() { ++refs; }
    void release() { assert(refs > 0); if (--refs == 0) delete this; }
    static bool memory() { return ++made != failAt; }
};
struct Num : Obj {
    unsigned long long v = 0;
    unsigned bits = 0;
    static Num *withNumber(unsigned long long value, unsigned bits) {
        if (!memory()) return nullptr;
        Num *n = new Num;
        n->v = value;
        n->bits = bits;
        return n;
    }
};
struct Bool : Obj {};
struct Arr : Obj {
    std::vector<Obj *> v;
    static Arr *withCapacity(unsigned) { return memory() ? new Arr : nullptr; }
    bool setObject(Obj *o) { if (!memory()) return false; o->retain(); v.push_back(o); return true; }
    ~Arr() override { for (Obj *o : v) o->release(); }
};
struct Dict : Obj {
    std::map<std::string, Obj *> m;
    static Dict *withCapacity(unsigned) { return memory() ? new Dict : nullptr; }
    bool setObject(const char *k, Obj *o) { if (!memory()) return false; assert(!m.count(k)); o->retain(); m[k] = o; return true; }
    ~Dict() override { for (auto &e : m) e.second->release(); }
    unsigned long long number(const char *k, unsigned bits = 32) const { const Num *n = dynamic_cast<Num *>(m.at(k)); assert(n->bits == bits); return n->v; }
};

static void samples() {
    for (int s = -20; s <= 20; ++s) {
        const double exact = 65536.0 * std::pow(10.0, 1.5 * s / 20.0);
        assert(std::fabs(factor(s) - exact) <= 1.0 + exact * 1e-5);
    }
    assert(factor(0) == 65536u && factor(21) == factor(20) && factor(-21) == factor(-20));
    // The amplifier's 12 steps of 1.5 dB are in already: position 12 changes nothing, 20 adds 12 dB, 1 takes 16.5 dB away, 0 is silence
    assert(gain(12) == 65536u && gain(20) == factor(8) && gain(1) == factor(-11) && gain(0) == 0u);

    Ramp r;
    int16_t p[960], q[960];
    for (int i = 0; i < 960; ++i) p[i] = q[i] = static_cast<int16_t>(i * 37 - 17000);
    apply(r, 12, p, 480, 2);
    for (int i = 0; i < 960; ++i) assert(p[i] == q[i]);          // no difference: nothing happens

    // Up by 6 dB (4 steps) in the middle of a recording: no jump, done after 10 ms, then exact
    int16_t m[960];
    for (auto &x : m) x = 1000;
    apply(r, 16, m, 960, 1);
    int before = 1000;
    for (int i = 0; i < 960; ++i) { assert(m[i] >= before && m[i] - before <= 4); before = m[i]; }
    assert(m[0] <= 1004 && m[470] < 1995 && m[479] == 1995 && m[959] == 1995);    // 1000 * 10^(6/20) = 1995.26
    // Another change before the first one is through goes on from where it is
    for (auto &x : m) x = 1000;
    apply(r, 12, m, 240, 1);
    const int half = m[239];
    assert(half > 1400 && half < 1600);
    apply(r, 16, m + 240, 240, 1);
    assert(std::abs(m[240] - half) <= 4 && m[479] > half);
    // Both channels of a frame get the same gain, and what is too loud is cut, not wrapped
    start(r, 20);
    int16_t s[8] = { 9000, 9000, -9000, -9000, 500, -500, 0, 0 };
    apply(r, 20, s, 4, 2);
    assert(s[0] == 32767 && s[1] == 32767 && s[2] == -32768 && s[3] == -32768 && s[4] == 1991 && s[5] == -1991 && s[6] == 0);   // 500 * 10^(12/20) = 1990.5
    start(r, 8);
    int16_t d[2] = { 1000, -1000 };
    apply(r, 8, d, 2, 1);
    assert(d[0] == 501 && d[1] == -501);
    // Down to silence without a click, and back
    int16_t z[1200];
    for (auto &x : z) x = 20000;
    apply(r, 0, z, 600, 1);
    for (int i = 1; i < 600; ++i) assert(z[i] <= z[i - 1] && z[i - 1] - z[i] <= 22);
    assert(z[0] > 9900 && z[479] == 0 && z[599] == 0);
    apply(r, 12, z + 600, 600, 1);
    assert(z[600] < 50 && z[1079] == 20000 && z[1199] == 20000);
}

static bool build(Arr *controls, Bool *no) { return add<Dict, Num>(controls, 7u, 48000ull << 32, no); }

static void control() {
    Bool *no = new Bool;
    Arr *controls = Arr::withCapacity(1);
    made = 0;
    assert(build(controls, no) && controls->v.size() == 1u);
    const int all = made;
    const Dict *c = dynamic_cast<Dict *>(controls->v[0]);
    assert(c->number("base class") == 0x6c65766cu && c->number("class") == 0x766c6d65u);      // kAudioLevelControlClassID, kAudioVolumeControlClassID
    assert(c->number("scope") == 0x696e7074u && c->number("element") == 0u);                  // kAudioObjectPropertyScopeInput, the main element
    assert(c->number("control ID") == 4u && c->number("value") == 7u);
    for (const char *side : { "left value", "center value", "right value" }) assert(c->number(side) == 7u);
    assert(c->number("minimum value") == 0u && c->number("maximum value") == 20u && c->m.at("read only") == no);
    assert(c->number("SampleRate", 64) == 48000ull << 32);
    const Arr *p = dynamic_cast<Arr *>(c->m.at("property selectors"));
    assert(p->v.size() == 2u && dynamic_cast<Num *>(p->v[0])->v == 0x6376616cu && dynamic_cast<Num *>(p->v[1])->v == 0x63726e67u);
    // The decibels of the slider's ends as the HAL counts them: start + steps * dB per step, 32.32
    const Arr *map = dynamic_cast<Arr *>(c->m.at("range map"));
    const Dict *range = dynamic_cast<Dict *>(map->v[0]);
    assert(map->v.size() == 1u && range->number("start int value") == 0u && range->number("start db value", 64) == 0u && range->number("integer steps") == 20u);
    assert(static_cast<double>(range->number("db per step", 64)) / 4294967296.0 * 20.0 == 30.0);
    controls->release();
    assert(alive == 1);
    // Every single allocation fails once: no half control, nothing lost
    for (failAt = 1; failAt <= all; ++failAt) {
        made = -1000;
        Arr *a = Arr::withCapacity(1);
        made = 0;
        assert(!build(a, no) && a->v.empty());
        a->release();
        assert(alive == 1);
    }
    no->release();
}

int main() {
    samples();
    control();
    puts("mic_gain_host_test: ok");
}
