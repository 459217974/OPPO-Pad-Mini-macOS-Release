// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for Opd2515AgxRoute.h: which processes get NativeMetal, and when the window server's ends turn it off.
#include "Opd2515AgxRoute.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

static void testNames() {
    CHECK(agx_nm_listed("Safari,WindowServer", "WindowServer") && agx_nm_listed("Safari,WindowServer", "Safari"));
    CHECK(!agx_nm_listed("Safari,WindowServer", "Window") && !agx_nm_listed("Safari", "SafariX"));
    CHECK(agx_nm_listed(",,Safari", "Safari") && !agx_nm_listed(",,Safari", "") && !agx_nm_listed("", "Safari"));
    CHECK(agx_nm_listed("com.apple.WebKit.GPU", "com.apple.WebKit.GPU"));
    // Everyone, and everyone but some.
    CHECK(agx_nm_listed("/", "Dock") && !agx_nm_listed("/", ""));
    CHECK(agx_nm_listed("/,-WindowServer", "Dock") && !agx_nm_listed("/,-WindowServer", "WindowServer"));
    CHECK(!agx_nm_listed("/,-A,-B", "B") && agx_nm_listed("/,-A,-B", "-B"));
    // Without the leading "/" a '-' is a part of the name.
    CHECK(!agx_nm_listed("-WindowServer", "Dock") && !agx_nm_listed("-WindowServer", "WindowServer"));
    CHECK(agx_nm_listed("-odd", "-odd"));
}

static void testWhichListCounts() {
    agx_nm_list l{};
    const char *boot = "OPDMark";
    CHECK(agx_nm_active_list(&l, 1u, boot) == nullptr);  // the default line: AdrenoMetal for everyone
    CHECK(agx_nm_active_list(&l, 0u, boot) == boot && agx_nm_active_list(&l, 0u, nullptr) == nullptr);
    CHECK(!agx_nm_way_back(&l, 1u, 1) && !agx_nm_way_back(&l, 0u, -1) && !agx_nm_way_back(&l, 0u, 0));
    CHECK(agx_nm_way_back(&l, 0u, 1));

    CHECK(agx_nm_list_set(&l, "Safari") && l.set);
    CHECK(!std::strcmp(agx_nm_active_list(&l, 0u, "/"), "Safari") && !std::strcmp(agx_nm_active_list(&l, 1u, nullptr), "Safari"));
    CHECK(agx_nm_way_back(&l, 1u, -1) && agx_nm_way_back(&l, 0u, 1) && !agx_nm_way_back(&l, 1u, 0));

    CHECK(agx_nm_list_set(&l, "off") && l.set && l.names[0] == '\0');
    CHECK(!agx_nm_listed(agx_nm_active_list(&l, 0u, "/"), "Dock"));  // "off" also ends a list of the line
    CHECK(agx_nm_list_set(&l, "") && l.set && l.names[0] == '\0');
    CHECK(agx_nm_list_set(&l, "boot") && !l.set && agx_nm_active_list(&l, 0u, boot) == boot);

    CHECK(agx_nm_list_set(&l, "/"));
    CHECK(!agx_nm_list_set(&l, "a\nb") && !std::strcmp(l.names, "/"));  // refused: nothing changes
    CHECK(!agx_nm_list_set(&l, std::string(sizeof(l.names), 'a').c_str()) && !std::strcmp(l.names, "/"));
    CHECK(agx_nm_list_set(&l, std::string(sizeof(l.names) - 1u, 'a').c_str()) && std::strlen(l.names) == sizeof(l.names) - 1u);
}

static void testWayBack() {
    const uint64_t live = kAGXNmfbLiveMs;
    // Two ends before a picture.
    agx_nmfb s{};
    agx_nmfb_told(&s, 100, 5u, 1000u);
    agx_nmfb_told(&s, 100, 9u, 2000u);  // it asks more than once; the first time counts
    CHECK(s.swaps == 5u && s.at_ms == 1000u);
    CHECK(agx_nmfb_left(&s, 100, 5u, 1000u + 10u * live, true) == kAGXNmfbStrike && s.off == 0u && s.pid == 0);
    agx_nmfb_told(&s, 101, 5u, 2000u);
    CHECK(agx_nmfb_left(&s, 101, 5u, 3000u, true) == kAGXNmfbOff && s.off == 1u);
    // A picture, but less than a minute.
    s = {};
    for (int pid = 200; pid < 202; ++pid) {
        agx_nmfb_told(&s, pid, 5u, 0u);
        CHECK(agx_nmfb_left(&s, pid, 50u, live - 1u, true) == (pid == 200 ? kAGXNmfbStrike : kAGXNmfbOff));
    }
    // A working minute between two early ends.
    s = {};
    agx_nmfb_told(&s, 300, 0u, 0u);
    CHECK(agx_nmfb_left(&s, 300, 0u, 1u, true) == kAGXNmfbStrike);
    agx_nmfb_told(&s, 301, 0u, 0u);
    CHECK(agx_nmfb_left(&s, 301, 1u, live, true) == kAGXNmfbCleared && s.strikes == 0u);
    agx_nmfb_told(&s, 302, 1u, 0u);
    CHECK(agx_nmfb_left(&s, 302, 1u, 1u, true) == kAGXNmfbStrike && s.off == 0u);
    // Not armed: counted only. Another process's end is nobody's strike.
    s = {};
    for (int pid = 400; pid < 410; ++pid) {
        agx_nmfb_told(&s, pid, 0u, 0u);
        CHECK(agx_nmfb_left(&s, 1, 0u, 1u, false) == kAGXNmfbNone);
        CHECK(agx_nmfb_left(&s, pid, 0u, 1u, false) == kAGXNmfbStrike);
    }
    CHECK(s.strikes == 10u && s.off == 0u);
}

int main() {
    testNames();
    testWhichListCounts();
    testWayBack();
    std::printf("agx_route_host_test: OK\n");
    return 0;
}
