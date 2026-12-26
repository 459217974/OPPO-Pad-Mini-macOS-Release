// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515CameraUse.h: who may use the cameras.
#include "../board/opd2515/package/Opd2515CameraUse.h"

#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace use = opd2515_cam_use;

static int gFail = 0;

#define EXPECT_TRUE(x) do { \
    if (!(x)) { \
        if (++gFail <= 20) std::fprintf(stderr, "FAIL %s:%d: !(%s)\n", __FILE__, __LINE__, #x); \
    } \
} while (0)

// ---- Who may open the driver ----
struct Rights {
    std::map<std::string, std::string> list;   // name -> "true", or the texts of a list, each between two '|'
    bool isTrue(const char *name) const { return list.count(name) != 0u && list.at(name) == "true"; }
    bool lists(const char *name, const char *text) const {
        return list.count(name) != 0u && list.at(name).find("|" + std::string(text) + "|") != std::string::npos;
    }
};

// What build_and_install.sh gives a program: the property list after `cat > "$OUT_DIR/<file>"`.
static Rights rightsOf(const std::string &file) {
    const std::string here = __FILE__;
    const size_t dir = here.find_last_of("/\\");
    std::ifstream in((dir == std::string::npos ? std::string() : here.substr(0u, dir + 1u)) +
                     "../tools/tablet/OPDCamera/build_and_install.sh");
    std::stringstream all;
    all << in.rdbuf();
    const std::string s = all.str();
    Rights r;
    const size_t from = s.find("cat > \"$OUT_DIR/" + file + "\"");
    EXPECT_TRUE(from != std::string::npos);
    if (from == std::string::npos) return r;
    const size_t end = s.find("</plist>", from);
    for (size_t at = s.find("<key>", from); at != std::string::npos && at < end; at = s.find("<key>", at + 1u)) {
        const size_t stop = s.find("</key>", at);
        const std::string name = s.substr(at + 5u, stop - at - 5u);
        const size_t value = s.find('<', stop + 6u);
        if (s.compare(value, 7u, "<true/>") == 0) r.list[name] = "true";
        if (s.compare(value, 7u, "<array>") != 0) continue;
        std::string texts = "|";
        const size_t last = s.find("</array>", value);
        for (size_t t = s.find("<string>", value); t < last; t = s.find("<string>", t + 1u)) {
            texts += s.substr(t + 8u, s.find("</string>", t) - t - 8u) + "|";
        }
        r.list[name] = texts;
    }
    return r;
}

static void testRights() {
    const Rights ours = rightsOf("opd-camera.entitlements");
    EXPECT_TRUE(ours.list.size() == 4u);
    EXPECT_TRUE(use::mayOpen(ours));

    EXPECT_TRUE(!use::mayOpen(Rights{}));                      // any program, also as root
    for (const char *without : { use::kRightExtension, use::kRightClasses }) {
        Rights r = ours;
        r.list.erase(without);
        EXPECT_TRUE(!use::mayOpen(r));
    }
    Rights other = ours;                                       // an extension for another camera
    other.list[use::kRightClasses] = "|IOSurfaceRootUserClient|";
    EXPECT_TRUE(!use::mayOpen(other));
    other.list[use::kRightClasses] = "|Opd2515CameraUserClientX|";
    EXPECT_TRUE(!use::mayOpen(other));
    other = ours;
    other.list[use::kRightExtension] = "false";
    EXPECT_TRUE(!use::mayOpen(other));
}

int main() {
    testRights();
    if (gFail != 0) {
        std::fprintf(stderr, "camera_use_host_test: %d FAILURES\n", gFail);
        return 1;
    }
    std::printf("camera_use_host_test: all passed\n");
    return 0;
}
