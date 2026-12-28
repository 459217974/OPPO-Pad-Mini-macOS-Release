// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for Opd2515MicSource.h: the control is built with small stand-ins for the kernel's collections and then read as macOS
// reads it. The numbers are written out here, from Apple's AudioHardwareBase.h and IOAudioTypes.h.
#include "../board/opd2515/package/Opd2515MicSource.h"
#include <cassert>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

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
    uint32_t v = 0;
    static Num *withNumber(unsigned long long value, unsigned bits) {
        assert(bits == 32u);
        if (!memory()) return nullptr;
        Num *n = new Num;
        n->v = static_cast<uint32_t>(value);
        return n;
    }
};
struct Str : Obj {
    std::string s;
    static Str *withCString(const char *c) {
        if (!memory()) return nullptr;
        Str *n = new Str;
        n->s = c;
        return n;
    }
};
struct Bool : Obj {};
struct Arr : Obj {
    std::vector<Obj *> v;
    static Arr *withCapacity(unsigned n) { assert(n > 0); return memory() ? new Arr : nullptr; }
    bool setObject(Obj *o) { if (!memory()) return false; o->retain(); v.push_back(o); return true; }
    ~Arr() override { for (Obj *o : v) o->release(); }
};
struct Dict : Obj {
    std::map<std::string, Obj *> m;
    static Dict *withCapacity(unsigned n) { assert(n > 0); return memory() ? new Dict : nullptr; }
    bool setObject(const char *k, Obj *o) { if (!memory()) return false; assert(!m.count(k)); o->retain(); m[k] = o; return true; }
    ~Dict() override { for (auto &e : m) e.second->release(); }
    uint32_t number(const char *k) const { return dynamic_cast<Num *>(m.at(k))->v; }
};

static bool build(Arr *controls, Bool *yes) { return opd2515_micsrc::add<Dict, Num, Str>(controls, "Test Microphone", yes); }

int main() {
    Bool *yes = new Bool;
    Arr *controls = Arr::withCapacity(1);
    made = 0;
    assert(build(controls, yes) && controls->v.size() == 1u);
    const int all = made;
    const Dict *c = dynamic_cast<Dict *>(controls->v[0]);
    // macOS finds the data source of the input by class, scope and element
    assert(c->number("base class") == 0x736c6374u && c->number("class") == 0x64737263u);
    assert(c->number("scope") == 0x696e7074u && c->number("element") == 0u);
    assert(c->number("control ID") > 2u);   // not one that "set control" of the driver takes
    // kAudioSelectorControlPropertyCurrentItem, AvailableItems, ItemName
    const Arr *p = dynamic_cast<Arr *>(c->m.at("property selectors"));
    assert(p->v.size() == 3u && dynamic_cast<Num *>(p->v[0])->v == 0x73636369u && dynamic_cast<Num *>(p->v[1])->v == 0x73636169u &&
           dynamic_cast<Num *>(p->v[2])->v == 0x7363696eu);
    // kIOAudioSelectorControlSelectionValueInternalMicrophone; its name is looked up in the list
    const uint32_t chosen = c->number("value");
    assert(chosen == 0x696d6963u && c->m.at("read only") == yes);
    const Arr *s = dynamic_cast<Arr *>(c->m.at("selectors"));
    assert(s->v.size() == 1u);
    const Dict *item = dynamic_cast<Dict *>(s->v[0]);
    assert(item->number("value") == chosen && dynamic_cast<Str *>(item->m.at("name"))->s == "Test Microphone");
    controls->release();
    assert(alive == 1 && yes->refs == 1);

    // Memory runs out at every single place in turn: no control, nothing left behind, the array is as it was
    for (int at = 1; at <= all; ++at) {
        failAt = 0;
        controls = Arr::withCapacity(1);
        made = 0;
        failAt = at;
        assert(!build(controls, yes) && controls->v.empty());
        controls->release();
        assert(alive == 1 && yes->refs == 1);
    }
    failAt = 0;
    yes->release();
    puts("mic_source_host_test: ALL PASSED");
}
