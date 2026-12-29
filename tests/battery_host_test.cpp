// SPDX-License-Identifier: BSD-2-Clause-Patent
// What powerd of macOS 27.3 needs in a pack's BatteryData before it keeps a health record. The list is not ours:
// commit bc56bc28 of yzddmr6/onepluspad-2pro-macos names it (a non-empty Serial, CycleCount, MaxCapacity in mAh,
// AverageCurrent, InstantAmperage, and FullyCharged as the number 0 or 1).
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <map>
#include <string>

#include "../board/opd2515/package/Opd2515BatteryPack.h"

using namespace opd2515_battery;

namespace {

struct Dict {
    std::map<std::string, int64_t> numbers;
    std::map<std::string, std::string> strings;
    void operator()(const char *key, int64_t v) { assert(numbers.emplace(key, v).second); }
    void operator()(const char *key, const char *v) { assert(strings.emplace(key, v).second); }
};

Dict describe(const PackReading &r) {
    Dict d;
    describePack(r, d);
    return d;
}

// 72 %, on battery: 850 mA flow out.
constexpr PackReading kOnBattery = {72, 3915, -850, 3300, 5869, 8131, 8152, 3, false};
constexpr PackReading kCharged   = {100, 4450, 0, 2950, 8131, 8131, 8152, 4, true};

void testHealthRecordHasASerialNumber() {
    const Dict a = describe(kOnBattery), b = describe(kCharged);
    assert(a.strings.count("Serial") == 1 && !a.strings.at("Serial").empty());
    assert(a.strings.at("Serial") == b.strings.at("Serial")); // another one would start another record
}

void testWhatPowerdNeeds() {
    const Dict a = describe(kOnBattery), b = describe(kCharged);
    assert(a.numbers.at("CycleCount") == 3);
    assert(a.numbers.at("MaxCapacity") == 8131);      // mAh, not percent
    assert(a.numbers.at("DesignCapacity") == 8152);
    assert(a.numbers.at("RemainingCapacity") == 5869 && a.numbers.at("AppleRawCurrentCapacity") == 5869);
    assert(a.numbers.at("StateOfCharge") == 72 && a.numbers.at("Voltage") == 3915);
    assert(a.numbers.at("DesignCycleCount9C") == 1000);
    assert(a.numbers.at("AverageCurrent") == -850);   // drawn from the battery: stays negative
    assert(a.numbers.at("InstantAmperage") == -850);
    assert(a.numbers.at("FullyCharged") == 0 && b.numbers.at("FullyCharged") == 1);
    assert(a.numbers.at("PermanentFailureStatus") == 0);
}

void testReadingsOutOfRange() {
    assert(packTemperatureValid(3300) && packTemperatureValid(-1999) && packTemperatureValid(7999));
    assert(!packTemperatureValid(-2000) && !packTemperatureValid(8000) && !packTemperatureValid(-27315));
}

void testPackTemperatureFields() {
    Dict expected = describe(kCharged);
    assert(expected.numbers.erase("Temperature") == 1);
    assert(expected.numbers.erase("VirtualTemperature") == 1);
    const int64_t invalid[] = {-2000, 8000, -27315, 65535};
    for (const auto temp : invalid) {
        PackReading r = kCharged;
        r.centiC = temp;
        const Dict d = describe(r);
        assert(d.numbers == expected.numbers && d.strings == expected.strings);
    }
    const int64_t valid[] = {-1999, 0, 7999};
    for (const auto temp : valid) {
        PackReading r = kOnBattery;
        r.centiC = temp;
        const Dict d = describe(r);
        assert(d.numbers.at("Temperature") == temp && d.numbers.at("VirtualTemperature") == temp);
    }
}

void testFullAgreesWithStateOfCharge() {
    assert(packFull(true, 99) && packFull(false, 100));
    assert(!packFull(false, 91)); // still on the charger, the menu bar shows 100 %
}

} // namespace

int main() {
    testReadingsOutOfRange();
    testPackTemperatureFields();
    testFullAgreesWithStateOfCharge();
    testWhatPowerdNeeds();
    testHealthRecordHasASerialNumber();
    std::printf("  PASS: battery_host_test\n");
    return 0;
}
