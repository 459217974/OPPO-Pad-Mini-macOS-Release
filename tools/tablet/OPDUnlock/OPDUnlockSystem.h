// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared macOS system utilities for opd-unlock-ctl and opd-unlockd:
//   - OpenDirectory ODRecordVerifyPassword (real macOS password verification)
//   - IOPlatformUUID hardware binding AAD
//   - CSPRNG salt/IV generation (SecRandomCopyBytes)
//   - Atomic 0600 root:wheel Vault & Lockout persistence
//   - AuthorizationDB backup/enable/disable with SHA-256 verification
//   - Installing and removing OPDUnlockPlugin.bundle
//   - Zero-TCC root IOKit HID kDevControl (0x27c6:0x9969) touch mode save/restore

#pragma once

#import <Foundation/Foundation.h>
#import <OpenDirectory/OpenDirectory.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDManager.h>
#import <Security/Security.h>

#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/stdio.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <map>
#include <mutex>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "OPDPeerIdentity.h"
#include "OPDPluginSetup.h"
#include "OPDUnlockCore.h"
#include "Opd2515TouchGesture.h"

namespace opd_unlock_sys {

static constexpr const char *kBaseDir         = "/Library/Application Support/org.unixnu.OPDUnlock";
static constexpr const char *kBackupDir       = "/Library/Application Support/org.unixnu.OPDUnlock/backup";
static constexpr const char *kVaultPath       = "/Library/Application Support/org.unixnu.OPDUnlock/vault.json";
static constexpr const char *kLockoutPath     = "/Library/Application Support/org.unixnu.OPDUnlock/lockout.json";
using opd_unlock::kDisplayStatePath;
static constexpr const char *kPowerPrefsPath  = "/Library/Application Support/org.unixnu.OPDUnlock/power_prefs.json";
static constexpr const char *kPowerLongPressSysctl = "kern.opd2515.power_long_press";
static constexpr const char *kAutoBrightnessSysctl = "kern.opd2515.als_enable";
static constexpr const char *kChargeLimitSysctl    = "kern.opd2515.charge_limit";
static constexpr const char *kHallCoverSysctl      = "kern.opd2515.hall_enable";
static constexpr const char *kAutoRefreshSysctl    = "kern.opd2515.auto_refresh";
static constexpr const char *kWifiAutoRejoinSysctl = "kern.opd2515.wifi_auto_rejoin";
static constexpr const char *kGpuRecoverSysctl     = "kern.opd2515.gpu_recover";
static constexpr const char *kIdleDisplayPath  = "/Library/Application Support/org.unixnu.OPDUnlock/idle_display.json";
static constexpr const char *kSockPath            = "/var/run/org.unixnu.opdunlock.sock";
static constexpr const char *kBootAutoLoginMarker = "/var/run/org.unixnu.opdunlock.boot_autologin_done";
static constexpr const char *kKcPasswordPath      = "/etc/kcpassword";
static constexpr const char *kAutoLoginAddonUser  = "/Library/Application Support/UniXNU/AutoLogin/user";
static constexpr const char *kAutoLoginAddonPassword = "/Library/Application Support/UniXNU/AutoLogin/kcpassword";
static constexpr const char *kAutoLoginAddonJob   = "/Library/LaunchDaemons/org.unixnu.autologin.plist";
static constexpr const char *kDisabledJobsPath    = "/private/var/db/com.apple.xpc.launchd/disabled.plist";
static constexpr const char *kPluginBundle        = "/Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle";
// The copy that came with opd-unlockd. macOS does not look here, so an optional plugin that is not wanted stays inert.
static constexpr const char *kPackagedPlugin      = "/Library/Application Support/org.unixnu.OPDUnlock/plugin/OPDUnlockPlugin.bundle";
static constexpr const char *kConfirmedUiPath     = "/Library/Application Support/org.unixnu.OPDUnlock/confirmed_control_center";
static constexpr const char *kPluginMechanism     = "OPDUnlockPlugin:pin";
static constexpr const char *kSetupLockPath       = "/Library/Application Support/org.unixnu.OPDUnlock/setup.lock";
static constexpr const char *kAuthDbPath          = "/var/db/auth.db"; // where authd keeps the login rights

inline std::string getHardwareUuid() {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("IOPlatformExpertDevice"));
    if (!svc) return "";
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("IOPlatformUUID"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop) return "";
    std::string out;
    if (CFGetTypeID(prop) == CFStringGetTypeID()) {
        const char *cstr = [(__bridge NSString *)prop UTF8String];
        if (cstr) out = cstr;
    }
    CFRelease(prop);
    return out;
}

inline bool randomBytes(uint8_t *buf, size_t len) {
    return SecRandomCopyBytes(kSecRandomDefault, len, buf) == errSecSuccess;
}

inline bool verifyMacOSPassword(const std::string &username, const std::string &password) {
    if (username.empty() || password.empty()) return false;
    @autoreleasepool {
        NSError *err = nil;
        ODSession *session = [ODSession defaultSession];
        ODNode *node = [ODNode nodeWithSession:session type:kODNodeTypeLocalNodes error:&err];
        if (!node) return false;
        NSString *u = [NSString stringWithUTF8String:username.c_str()];
        NSString *p = [NSString stringWithUTF8String:password.c_str()];
        if (!u || !p) return false;
        ODRecord *rec = [node recordWithRecordType:kODRecordTypeUsers name:u attributes:nil error:&err];
        if (!rec) return false;
        BOOL ok = [rec verifyPassword:p error:&err];
        return ok == YES;
    }
}

inline bool ensureBaseDir() {
    struct stat st = {};
    if (stat(kBaseDir, &st) != 0) {
        if (mkdir(kBaseDir, 0700) != 0) return false;
    }
    chmod(kBaseDir, 0700);
    chown(kBaseDir, 0, 0);
    return true;
}

inline bool readTextFile(const char *path, std::string &out) {
    out.clear();
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > 1024 * 1024) { close(fd); out.clear(); return false; }
    }
    close(fd);
    return n == 0;
}

inline bool writeTextFileAtomic(const char *path, const std::string &content, mode_t mode) {
    if (!ensureBaseDir()) return false;
    std::string tmpPath = std::string(path) + ".tmp.XXXXXX";
    int fd = mkstemp(tmpPath.data());
    if (fd < 0) return false;
    if (fchown(fd, 0, 0) != 0 || fchmod(fd, mode) != 0) {
        close(fd);
        unlink(tmpPath.c_str());
        return false;
    }
    size_t off = 0;
    while (off < content.size()) {
        ssize_t w = write(fd, content.data() + off, content.size() - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { close(fd); unlink(tmpPath.c_str()); return false; }
        off += static_cast<size_t>(w);
    }
    const bool synced = fsync(fd) == 0;
    if (close(fd) != 0 || !synced || rename(tmpPath.c_str(), path) != 0) {
        unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

inline bool loadVault(opd_unlock::VaultEnvelope &out) {
    std::string json;
    if (!readTextFile(kVaultPath, json)) return false;
    return opd_unlock::parseVaultJson(json, out);
}

inline bool saveVault(const opd_unlock::VaultEnvelope &v) {
    return writeTextFileAtomic(kVaultPath, opd_unlock::serializeVaultJson(v), 0600);
}

inline opd_unlock::LockoutState loadLockout() {
    opd_unlock::LockoutState st;
    std::string json;
    if (readTextFile(kLockoutPath, json)) {
        opd_unlock::LockoutState parsed;
        if (opd_unlock::parseLockoutJson(json, parsed)) st = parsed;
    }
    return st;
}

inline bool saveLockout(const opd_unlock::LockoutState &st) {
    return writeTextFileAtomic(kLockoutPath, opd_unlock::serializeLockoutJson(st), 0600);
}

inline bool loadDisplayState(opd_unlock::DisplayAlignState &out) {
    out = opd_unlock::DisplayAlignState{};
    std::string json;
    if (!readTextFile(kDisplayStatePath, json)) return false;
    return opd_unlock::parseDisplayStateJson(json, out);
}

inline bool saveDisplayState(const opd_unlock::DisplayAlignState &st) {
    return writeTextFileAtomic(kDisplayStatePath, opd_unlock::serializeDisplayStateJson(st), 0600);
}

inline bool loadPowerPrefs(opd_unlock::PowerPrefs &out) {
    out = opd_unlock::PowerPrefs{};
    std::string json;
    if (!readTextFile(kPowerPrefsPath, json)) return false;
    return opd_unlock::parsePowerPrefsJson(json, out);
}

inline bool savePowerPrefs(const opd_unlock::PowerPrefs &p) {
    return writeTextFileAtomic(kPowerPrefsPath, opd_unlock::serializePowerPrefsJson(p), 0600);
}

// Writes the given fields and returns those the kernel does not have afterwards. Only the value read back counts:
// charge_limit accepts a write without keeping it while the battery driver is not up yet, and auto_refresh refuses even
// "off" while the display driver is not up, although it is off then.
inline uint32_t applyPowerPrefs(const opd_unlock::PowerPrefs &p, uint32_t fields) {
    uint32_t failed = 0u;
    auto put = [&](uint32_t bit, const char *name, int32_t want) {
        if (!(fields & bit)) return;
        int32_t got = -1;
        size_t len = sizeof(got);
        (void)sysctlbyname(name, nullptr, nullptr, &want, sizeof(want));
        if (sysctlbyname(name, &got, &len, nullptr, 0) != 0 || got != want) failed |= bit;
    };
    put(opd_unlock::kPowerPrefLongPress, kPowerLongPressSysctl, p.longPressShutdown ? 1 : 0);
    put(opd_unlock::kPowerPrefAutoBrightness, kAutoBrightnessSysctl, p.autoBrightness);
    put(opd_unlock::kPowerPrefChargeLimit, kChargeLimitSysctl, p.chargeLimit);
    put(opd_unlock::kPowerPrefHallCover, kHallCoverSysctl, p.hallCover);
    put(opd_unlock::kPowerPrefAutoRefresh, kAutoRefreshSysctl, p.autoRefresh);
    put(opd_unlock::kPowerPrefWifiAutoRejoin, kWifiAutoRejoinSysctl, p.wifiAutoRejoin);
    put(opd_unlock::kPowerPrefGpuRecover, kGpuRecoverSysctl, p.gpuRecover);
    return failed;
}

// Current kernel values, for undoing a change that could not be saved.
inline opd_unlock::PowerPrefs readKernelPowerPrefs() {
    auto get = [](const char *name) {
        int32_t v = opd_unlock::kPowerPrefUnset;
        size_t len = sizeof(v);
        return sysctlbyname(name, &v, &len, nullptr, 0) == 0 ? v : opd_unlock::kPowerPrefUnset;
    };
    opd_unlock::PowerPrefs p;
    p.longPressShutdown = get(kPowerLongPressSysctl) == 1;
    p.autoBrightness = get(kAutoBrightnessSysctl);
    p.chargeLimit = get(kChargeLimitSysctl);
    p.hallCover = get(kHallCoverSysctl);
    p.autoRefresh = get(kAutoRefreshSysctl);
    p.wifiAutoRejoin = get(kWifiAutoRejoinSysctl);
    p.gpuRecover = get(kGpuRecoverSysctl);
    return p;
}

// Resolve the built-in BOE OLED's IOMFBUUID from IORegistry (NativeLegacyDisplay without external=true).
// Works even during early boot before WindowServer starts, preventing opd-unlockd from ever
// overwriting external USB-C DP/HDMI displays' Rotation or CurrentInfo in WindowServer plists.
inline std::string resolveBuiltinDisplayUuidFromIORegistry() {
    CFMutableDictionaryRef match = IOServiceMatching("NativeLegacyDisplay");
    if (!match) return {};
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) {
        return {};
    }
    std::string out;
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) {
        CFTypeRef extRef = IORegistryEntryCreateCFProperty(svc, CFSTR("external"), kCFAllocatorDefault, 0);
        bool isExt = (extRef && CFGetTypeID(extRef) == CFBooleanGetTypeID() &&
                      CFBooleanGetValue(static_cast<CFBooleanRef>(extRef)));
        if (extRef) CFRelease(extRef);
        if (!isExt) {
            CFTypeRef uRef = IORegistryEntryCreateCFProperty(svc, CFSTR("IOMFBUUID"), kCFAllocatorDefault, 0);
            if (uRef && CFGetTypeID(uRef) == CFStringGetTypeID()) {
                char buf[96] = {};
                if (CFStringGetCString(static_cast<CFStringRef>(uRef), buf, sizeof(buf), kCFStringEncodingUTF8) &&
                    buf[0] != '\0') {
                    out = buf;
                }
            }
            if (uRef) CFRelease(uRef);
            IOObjectRelease(svc);
            if (!out.empty()) break;
        } else {
            IOObjectRelease(svc);
        }
    }
    IOObjectRelease(iter);
    return out;
}

// Sync macOS system-wide /Library/Preferences/com.apple.windowserver.displays.plist
// ("DisplaySets" & "DisplayAnyUserSets") via native CFPreferences so WindowServer's
// pre-login / cold-boot & SACSwitchToLoginWindow display configuration strictly matches
// the desktop orientation AND HiDPI resolution/scale (preventing tiny 1x loginwindow UI
// and forced mode 0 <-> 4 display reconfigures on lock/unlock).
// Strictly scoped to the built-in display UUID so external DP/HDMI monitors are NEVER mutated.
inline bool syncSystemWindowServerDisplayRotation(uint32_t rotDeg,
                                                  uint32_t scaleMilli = 0u,
                                                  bool *outChanged = nullptr,
                                                  const std::string &builtinUuidHint = {}) {
    if (outChanged) *outChanged = false;
    const int targetRot = static_cast<int>(opd_unlock::normalizeDisplayRotationDeg(static_cast<int>(rotDeg)));
    const uint32_t targetScale = opd_unlock::clampDisplayScaleMilli(scaleMilli);
    const std::string builtinUuid = !builtinUuidHint.empty()
                                        ? builtinUuidHint
                                        : resolveBuiltinDisplayUuidFromIORegistry();
    @autoreleasepool {
        CFStringRef domain = CFSTR("com.apple.windowserver.displays");
        CFPreferencesSynchronize(domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);

        auto copyMutableDict = [&](CFStringRef key) -> NSMutableDictionary * {
            CFPropertyListRef raw = CFPreferencesCopyValue(key, domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
            if (!raw) return nil;
            NSMutableDictionary *mut = nil;
            if (CFGetTypeID(raw) == CFDictionaryGetTypeID()) {
                mut = CFBridgingRelease(CFPropertyListCreateDeepCopy(
                    kCFAllocatorDefault, raw, kCFPropertyListMutableContainersAndLeaves));
            }
            CFRelease(raw);
            return [mut isKindOfClass:[NSMutableDictionary class]] ? mut : nil;
        };

        NSMutableDictionary *anyUserSets = copyMutableDict(CFSTR("DisplayAnyUserSets"));
        NSMutableDictionary *displaySets = copyMutableDict(CFSTR("DisplaySets"));
        if (!displaySets && anyUserSets) {
            displaySets = CFBridgingRelease(CFPropertyListCreateDeepCopy(
                kCFAllocatorDefault, (__bridge CFPropertyListRef)anyUserSets,
                kCFPropertyListMutableContainersAndLeaves));
        }
        if (!displaySets && !anyUserSets) {
            return false;
        }

        // Collect all valid CurrentInfo candidates per display UUID from DisplayAnyUserSets
        // and pick the preferred desktop HiDPI config via opd_unlock::selectPreferredDisplayCandidateIndex
        // (MRU-first, single-display, matching desktop scaleMilli — never letting trailing stale 1x entries win).
        NSMutableDictionary<NSString *, NSDictionary *> *bestInfoByUuid = [NSMutableDictionary dictionary];
        if (anyUserSets) {
            NSArray *configs = anyUserSets[@"Configs"];
            if ([configs isKindOfClass:[NSArray class]]) {
                struct UuidPool {
                    std::vector<opd_unlock::DisplayConfigCandidate> metas;
                    std::vector<NSDictionary *> dicts;
                };
                std::map<std::string, UuidPool> pools;
                uint32_t cfgIdx = 0u;
                for (id cfgObj in configs) {
                    const uint32_t thisIdx = cfgIdx++;
                    if (![cfgObj isKindOfClass:[NSDictionary class]]) continue;
                    NSArray *dcs = cfgObj[@"DisplayConfig"];
                    if (![dcs isKindOfClass:[NSArray class]]) continue;
                    const uint32_t dispCount = static_cast<uint32_t>(dcs.count);
                    for (id dcObj in dcs) {
                        if (![dcObj isKindOfClass:[NSDictionary class]]) continue;
                        NSString *uuid = dcObj[@"UUID"];
                        NSDictionary *ci = dcObj[@"CurrentInfo"];
                        if (![uuid isKindOfClass:[NSString class]] || ![ci isKindOfClass:[NSDictionary class]]) continue;
                        const std::string uuidStr([uuid UTF8String] ?: "");
                        if (!opd_unlock::shouldPatchWindowServerDisplayEntry(uuidStr, builtinUuid, dispCount)) continue;
                        NSNumber *w = ci[@"Wide"];
                        NSNumber *h = ci[@"High"];
                        NSNumber *sc = ci[@"Scale"];
                        if (![w isKindOfClass:[NSNumber class]] || ![h isKindOfClass:[NSNumber class]]) continue;
                        if (w.intValue <= 100 || h.intValue <= 100) continue;
                        opd_unlock::DisplayConfigCandidate cand;
                        cand.wide         = static_cast<uint32_t>(w.intValue);
                        cand.high         = static_cast<uint32_t>(h.intValue);
                        cand.scale        = ([sc isKindOfClass:[NSNumber class]] && sc.intValue > 0)
                                                ? static_cast<uint32_t>(sc.intValue)
                                                : 1u;
                        cand.displayCount = dispCount;
                        cand.configIndex  = thisIdx;
                        auto &pool = pools[std::string([uuid UTF8String])];
                        pool.metas.push_back(cand);
                        pool.dicts.push_back(ci);
                    }
                }
                for (const auto &kv : pools) {
                    const int pick = opd_unlock::selectPreferredDisplayCandidateIndex(kv.second.metas, targetScale);
                    if (pick >= 0 && static_cast<size_t>(pick) < kv.second.dicts.size()) {
                        NSString *nsUuid = [NSString stringWithUTF8String:kv.first.c_str()];
                        if (nsUuid) {
                            bestInfoByUuid[nsUuid] = kv.second.dicts[static_cast<size_t>(pick)];
                        }
                    }
                }
            }
        }

        auto patchSet = [&](NSMutableDictionary *root, BOOL syncCurrentInfo) -> BOOL {
            if (!root) return NO;
            BOOL mutated = NO;
            NSMutableArray *configs = root[@"Configs"];
            if (![configs isKindOfClass:[NSMutableArray class]]) return NO;
            for (id cfgObj in configs) {
                if (![cfgObj isKindOfClass:[NSMutableDictionary class]]) continue;
                NSMutableArray *dcs = cfgObj[@"DisplayConfig"];
                if (![dcs isKindOfClass:[NSMutableArray class]]) continue;
                const uint32_t dispCount = static_cast<uint32_t>(dcs.count);
                for (id dcObj in dcs) {
                    if (![dcObj isKindOfClass:[NSMutableDictionary class]]) continue;
                    NSMutableDictionary *dc = (NSMutableDictionary *)dcObj;
                    NSString *uuid = dc[@"UUID"];
                    const std::string uuidStr([uuid isKindOfClass:[NSString class]] ? ([uuid UTF8String] ?: "") : "");
                    if (!opd_unlock::shouldPatchWindowServerDisplayEntry(uuidStr, builtinUuid, dispCount)) {
                        continue;
                    }
                    NSNumber *curRot = dc[@"Rotation"];
                    if (![curRot isKindOfClass:[NSNumber class]] || curRot.intValue != targetRot) {
                        dc[@"Rotation"] = @(targetRot);
                        mutated = YES;
                    }
                    if (syncCurrentInfo) {
                        NSDictionary *wantCi = ([uuid isKindOfClass:[NSString class]]) ? bestInfoByUuid[uuid] : nil;
                        if (wantCi) {
                            NSDictionary *curCi = dc[@"CurrentInfo"];
                            if (![curCi isEqual:wantCi]) {
                                dc[@"CurrentInfo"] = [wantCi mutableCopy];
                                mutated = YES;
                            }
                            NSDictionary *curUm = dc[@"UnmirrorInfo"];
                            if ([curUm isKindOfClass:[NSDictionary class]]) {
                                NSNumber *uw = curUm[@"Wide"];
                                if ([uw isKindOfClass:[NSNumber class]] && uw.intValue > 100 && ![curUm isEqual:wantCi]) {
                                    dc[@"UnmirrorInfo"] = [wantCi mutableCopy];
                                    mutated = YES;
                                }
                            }
                        }
                    }
                }
            }
            return mutated;
        };

        BOOL dsChanged = patchSet(displaySets, YES);
        BOOL auChanged = patchSet(anyUserSets, NO);
        if (!dsChanged && !auChanged) {
            return true;
        }
        if (displaySets && dsChanged) {
            CFPreferencesSetValue(CFSTR("DisplaySets"), (__bridge CFPropertyListRef)displaySets,
                                  domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
        }
        if (anyUserSets && auChanged) {
            CFPreferencesSetValue(CFSTR("DisplayAnyUserSets"), (__bridge CFPropertyListRef)anyUserSets,
                                  domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
        }
        bool syncOk = CFPreferencesSynchronize(domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost) ? true : false;
        if (outChanged) *outChanged = (dsChanged || auChanged);
        return syncOk;
    }
}

inline bool runTask(NSString *launchPath, NSArray<NSString *> *args, NSData *stdinData, std::string *outStdout) {
    @autoreleasepool {
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:launchPath];
        task.arguments = args;
        NSPipe *outPipe = [NSPipe pipe];
        NSPipe *errPipe = [NSPipe pipe];
        task.standardOutput = outPipe;
        task.standardError = errPipe;
        NSPipe *inPipe = nil;
        if (stdinData) {
            inPipe = [NSPipe pipe];
            task.standardInput = inPipe;
        }
        NSError *err = nil;
        if (![task launchAndReturnError:&err]) return false;
        if (inPipe && stdinData) {
            [[inPipe fileHandleForWriting] writeData:stdinData];
            [[inPipe fileHandleForWriting] closeFile];
        }
        NSData *out = [[outPipe fileHandleForReading] readDataToEndOfFile];
        (void)[[errPipe fileHandleForReading] readDataToEndOfFile];
        [task waitUntilExit];
        if (outStdout) {
            if (out && out.length > 0) {
                outStdout->assign(static_cast<const char *>(out.bytes), out.length);
            } else {
                outStdout->clear();
            }
        }
        return task.terminationStatus == 0;
    }
}

inline bool isAuthDbEnabled() {
    @autoreleasepool {
        std::string xml;
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"read", @"system.login.console"], nil, &xml) || xml.empty()) {
            return false;
        }
        NSData *data = [NSData dataWithBytes:xml.data() length:xml.size()];
        NSDictionary *plist = [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil];
        if (![plist isKindOfClass:[NSDictionary class]]) return false;
        NSArray *mechs = plist[@"mechanisms"];
        if (![mechs isKindOfClass:[NSArray class]]) return false;
        return [mechs containsObject:@(kPluginMechanism)];
    }
}

inline bool readRight(const char *right, std::string &xml) {
    return runTask(@"/usr/bin/security", @[@"authorizationdb", @"read", @(right)], nil, &xml);
}

inline bool writeRight(const char *right, const std::string &xml) {
    return runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @(right)],
                   [NSData dataWithBytes:xml.data() length:xml.size()], nil);
}

inline opd_unlock::AuthDbState readAuthDbState() {
    return opd_unlock::authDbStateFrom(readRight);
}

inline bool getAutoLoginUser(std::string &outUser) {
    outUser.clear();
    @autoreleasepool {
        NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:@"/Library/Preferences/com.apple.loginwindow.plist"];
        NSString *u = d[@"autoLoginUser"];
        if (![u isKindOfClass:[NSString class]] || u.length == 0) return false;
        const char *cs = [u UTF8String];
        if (!cs || !*cs) return false;
        outUser = cs;
        return true;
    }
}

inline bool isAutoLoginEnabled() {
    std::string u;
    return getAutoLoginUser(u);
}

inline std::string readBootArgs() {
    char buf[2048] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("kern.bootargs", buf, &len, nullptr, 0) != 0) {
        return "";
    }
    buf[len] = '\0';
    return std::string(buf);
}

inline bool isDevAutoLoginBootArgEnabled() {
    return opd_unlock::bootArgsHasFlag(readBootArgs(), "autologin", "1");
}

inline bool hasBootAutoLoginMarker() {
    return access(kBootAutoLoginMarker, F_OK) == 0;
}

inline bool markBootAutoLoginDone() {
    int fd = open(kBootAutoLoginMarker, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    fchmod(fd, 0600);
    fchown(fd, 0, 0);
    const char msg[] = "1\n";
    (void)write(fd, msg, sizeof(msg) - 1);
    close(fd);
    return true;
}

inline bool readKcPasswordFile(std::string &outPass, const char *path = kKcPasswordPath) {
    outPass.clear();
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    uint8_t buf[opd_unlock::kKcPasswordMaxFile] = {};
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n <= 0) {
        opd_unlock::secureZero(buf, sizeof(buf));
        return false;
    }
    bool ok = opd_unlock::decodeKcPassword(buf, static_cast<size_t>(n), outPass);
    opd_unlock::secureZero(buf, sizeof(buf));
    return ok;
}

// The new file is staged beside the old one, readable by root only, under a fixed name: the next call removes what a
// crash left behind.
inline bool writeKcPasswordFile(const std::string &password,
                                const char *path = kKcPasswordPath,
                                uid_t uid = 0,
                                gid_t gid = 0) {
    std::vector<uint8_t> raw;
    if (!opd_unlock::encodeKcPassword(password, raw)) return false;
    const std::string staged = std::string(path) + ".opd-new";
    unlink(staged.c_str());
    const int fd = open(staged.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    bool ok = fd >= 0 && fchown(fd, uid, gid) == 0 && fchmod(fd, 0600) == 0 &&
              write(fd, raw.data(), raw.size()) == static_cast<ssize_t>(raw.size()) && fsync(fd) == 0;
    opd_unlock::secureZero(raw.data(), raw.size());
    if (fd >= 0 && close(fd) != 0) ok = false;
    if (!ok || rename(staged.c_str(), path) != 0) {
        unlink(staged.c_str());
        return false;
    }
    return true;
}

// The account the UniXNU AutoLogin addon turns automatic login on for at the next boot. enableAuthDb() clears
// autoLoginUser but keeps /etc/kcpassword, and the addon then logs in with that file. Without the file the user has
// turned automatic login off, so there is nothing to keep up to date.
inline bool getNextBootAutoLoginUser(std::string &outUser,
                                     const char *addonUserPath = kAutoLoginAddonUser,
                                     const char *kcPasswordPath = kKcPasswordPath) {
    outUser.clear();
    std::string text;
    if (access(kcPasswordPath, F_OK) != 0 || !readTextFile(addonUserPath, text)) return false;
    outUser = text.substr(0, text.find_first_of("\r\n"));
    return !outUser.empty();
}

// The auto-login account, or the first account created on the tablet when automatic login is off or names an account
// that does not exist. Returns false while no account can be looked up.
inline bool getMainLocalUser(std::string &outUser) {
    std::vector<char> buf(4096);
    struct passwd pw = {}, *found = nullptr;
    if (getAutoLoginUser(outUser) &&
        getpwnam_r(outUser.c_str(), &pw, buf.data(), buf.size(), &found) == 0 && found) return true;
    outUser.clear();
    if (getpwuid_r(501, &pw, buf.data(), buf.size(), &found) != 0 || !found) return false;
    outUser = pw.pw_name;
    return !outUser.empty();
}

// The kernel registers this sysctl before launchd starts, and only when AppleKeyStore answers the account credential
// selectors (Opd2515AccountCredential.cpp). The boot arguments cannot tell: the kernel may lack the selectors, and it
// has its own rules for repeated arguments. A failed read counts as unavailable, which keeps every account able to
// log in with its password hash.
inline bool accountCredentialsAvailable() {
    int value = 0;
    size_t len = sizeof(value);
    return sysctlbyname("kern.opd2515_aks_fv", &value, &len, nullptr, 0) == 0 && len == sizeof(value) && value == 1;
}

// Adds the tag of needsSecureTokenDisabledTag() to the main account, so that its password can be changed in System
// Settings, and to every account with a SecureToken, so that only its hash counts without the credential selectors.
// Returns false when an account could not be read or changed. `added` counts the changed accounts.
inline bool ensureLocalPasswordsUsable(int &added) {
    const bool credentialsAvailable = accountCredentialsAvailable();
    std::string mainUser;
    bool ok = getMainLocalUser(mainUser), mainSeen = false;
    @autoreleasepool {
        ODNode *node = [ODNode nodeWithSession:[ODSession defaultSession] type:kODNodeTypeLocalNodes error:nil];
        ODQuery *query = node ? [ODQuery queryWithNode:node
                                       forRecordTypes:kODRecordTypeUsers
                                            attribute:nil
                                            matchType:kODMatchAny
                                          queryValues:nil
                                     returnAttributes:kODAttributeTypeAuthenticationAuthority
                                       maximumResults:0
                                                error:nil] : nil;
        NSArray *records = [query resultsAllowingPartial:NO error:nil];
        if (!records) return false;
        for (ODRecord *rec in records) {
            NSString *name = rec.recordName;
            if (!name.length || [name containsString:@"/"]) continue;
            const bool isMain = ok && mainUser == name.UTF8String;
            std::vector<std::string> authorities;
            for (id v in [rec valuesForAttribute:kODAttributeTypeAuthenticationAuthority error:nil]) {
                if ([v isKindOfClass:[NSString class]]) authorities.push_back([v UTF8String]);
            }
            if (isMain) mainSeen = !authorities.empty();
            if (!isMain && !opd_unlock::hasSecureToken(authorities)) continue;
            if (!opd_unlock::needsSecureTokenDisabledTag(authorities, credentialsAvailable)) continue;
            if (runTask(@"/usr/bin/dscl",
                        @[@".", @"-append", [@"/Users/" stringByAppendingString:name],
                          @"AuthenticationAuthority", @(opd_unlock::kSecureTokenDisabledTag)],
                        nil, nil)) {
                ++added;
            } else {
                ok = false;
            }
        }
    }
    return ok && mainSeen;
}

inline bool setAutoLogin(bool enable, const std::string &username = "macos") {
    @autoreleasepool {
        if (enable) {
            return runTask(@"/usr/bin/defaults",
                           @[@"write", @"/Library/Preferences/com.apple.loginwindow",
                             @"autoLoginUser", @"-string", @(username.c_str())],
                           nil, nil);
        } else {
            // Delete key; returns non-zero if already absent, so check after
            (void)runTask(@"/usr/bin/defaults",
                          @[@"delete", @"/Library/Preferences/com.apple.loginwindow", @"autoLoginUser"],
                          nil, nil);
            return !isAutoLoginEnabled();
        }
    }
}

inline bool ensureAuthDbBackupDir(std::string &errMsg) {
    // Ensure the parent (/Library/Application Support/org.unixnu.OPDUnlock)
    // first: mkdir(kBackupDir) alone fails ENOENT when the base dir is absent
    // (standalone call / future vault-less mode).
    if (!ensureBaseDir()) {
        errMsg = std::string("ensure parent dir ") + kBaseDir + " failed";
        return false;
    }
    if (mkdir(kBackupDir, 0700) != 0) {
        if (errno != EEXIST) {
            errMsg = std::string("mkdir ") + kBackupDir + " failed: " + std::strerror(errno);
            return false;
        }
        // EEXIST: validate it is actually a directory (concurrent callers / a
        // stray file must not make later backup writes fail obscurely).
        struct stat st = {};
        if (stat(kBackupDir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            errMsg = std::string(kBackupDir) + " exists and is not a directory";
            return false;
        }
    }
    (void)chmod(kBackupDir, 0700);
    (void)chown(kBackupDir, 0, 0);
    return true;
}

// Ensure the pristine AuthorizationDB backup for one right exists. An existing
// backup is the immutable restore point and is never overwritten. When missing,
// snapshot the LIVE right via `security authorizationdb read`; for
// system.login.console the pure planConsoleBackup() policy refuses to snapshot
// an already-plugin-modified DB (which would destroy the ability to restore the
// stock mechanism). The blob is validated as a plist and written atomically
// with 0600 root:wheel permissions.
inline bool ensureAuthDbBackup(const char *right, const char *backupPath,
                                std::string &errMsg) {
    @autoreleasepool {
        if (!right || !*right || !backupPath || !*backupPath) {
            errMsg = "ensureAuthDbBackup: bad arguments";
            return false;
        }
        // Self-contained: ensure the backup directory (and its parent) even if
        // this helper is invoked without enableAuthDb()'s explicit preparation.
        std::string dirErr;
        if (!ensureAuthDbBackupDir(dirErr)) {
            errMsg = dirErr;
            return false;
        }
        // A backup is the immutable restore point: accept only a real,
        // non-empty regular file. lstat (instead of fileExistsAtPath:) rejects
        // a symlink/directory placeholder, and st_size>0 rejects truncated
        // leftovers from a crashed writer. Anything else fails closed rather
        // than being silently reused as the "pristine" restore point.
        struct stat bakSt = {};
        if (lstat(backupPath, &bakSt) == 0) {
            if (S_ISREG(bakSt.st_mode) && bakSt.st_size > 0) return true;
            errMsg = std::string("backup path ") + backupPath +
                     " exists but is not a non-empty regular file; refusing to reuse";
            return false;
        } else if (errno != ENOENT) {
            errMsg = std::string("lstat ") + backupPath + " failed: " + std::strerror(errno);
            return false;
        }

        std::string xml;
        if (!runTask(@"/usr/bin/security",
                     @[@"authorizationdb", @"read", [NSString stringWithUTF8String:right]],
                     nil, &xml) || xml.empty()) {
            errMsg = std::string("failed to read current ") + right + " for pristine backup";
            return false;
        }

        if (std::strcmp(right, "system.login.console") == 0) {
            opd_unlock::AuthDbBackupPlan plan = opd_unlock::planConsoleBackup(
                false, xml, "loginwindow:login", kPluginMechanism);
            if (plan.action != opd_unlock::AuthDbBackupAction::CreateFromCurrent) {
                errMsg = std::string("refusing to snapshot ") + right + " as pristine backup: " +
                         (plan.reason ? plan.reason : "unrecognized authorizationdb");
                return false;
            }
        }

        NSData *data = [NSData dataWithBytes:xml.data() length:xml.size()];
        NSError *perr = nil;
        id plist = [NSPropertyListSerialization propertyListWithData:data
                                                             options:0 format:nil error:&perr];
        if (!plist) {
            errMsg = std::string("current ") + right + " is not a valid plist: " +
                     (perr ? perr.localizedDescription.UTF8String : "unknown error");
            return false;
        }
        // Shape validation. Every authorizationdb right entry is a dictionary.
        // system.login.console additionally carries the `mechanisms` array that
        // enableAuthDb() rewrites. system.login.screensaver instead carries a
        // `rule` array (verified verbatim on macOS 27), so requiring
        // `mechanisms` for it would reject a valid stock screensaver backup.
        if (![plist isKindOfClass:[NSDictionary class]]) {
            errMsg = std::string("current ") + right + " plist is not a dictionary";
            return false;
        }
        if (std::strcmp(right, "system.login.console") == 0) {
            id mechanisms = [(NSDictionary *)plist objectForKey:@"mechanisms"];
            if (![mechanisms isKindOfClass:[NSArray class]]) {
                errMsg = "current system.login.console plist lacks an NSArray mechanisms";
                return false;
            }
        }

        // Atomic 0600 root:wheel write. writeTextFileAtomic() fchmod/fchown the
        // temp fd BEFORE rename, so the file is never world-readable.
        if (!writeTextFileAtomic(backupPath, xml, 0600)) {
            errMsg = std::string("failed writing backup ") + backupPath;
            return false;
        }
        return true;
    }
}

inline bool isPluginBundle(const std::string &path) {
    struct stat st = {};
    return stat((path + "/Contents/MacOS/OPDUnlockPlugin").c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
           (st.st_mode & S_IXUSR) && access((path + "/Contents/Info.plist").c_str(), R_OK) == 0;
}

inline bool enableAuthDb(std::string &errMsg) {
    @autoreleasepool {
        // Safety check: refuse to enable if macOS could not load the plugin, the backup is missing or no vault slot is enabled
        if (!opd_unlock::pluginUsable(pluginHealth(kPluginBundle), errMsg)) return false;
        opd_unlock::VaultEnvelope env;
        if (!loadVault(env) || (!env.pinSlot.enabled && !env.patternSlot.enabled)) {
            errMsg = "no_secret: no PIN or pattern configured in vault";
            return false;
        }

        // Snapshot the live stock rights if they have no backup yet; an existing
        // backup is kept. restore_authdb.sh and disableAuthDb need both rights.
        std::string backupErr;
        const std::string consoleBak = std::string(kBackupDir) + "/system.login.console.plist";
        const std::string screensaverBak = std::string(kBackupDir) + "/system.login.screensaver.plist";
        if (!ensureAuthDbBackupDir(backupErr) ||
            !ensureAuthDbBackup("system.login.console", consoleBak.c_str(), backupErr) ||
            !ensureAuthDbBackup("system.login.screensaver", screensaverBak.c_str(), backupErr)) {
            errMsg = "backup_failed: " + backupErr;
            return false;
        }

        NSString *bakPath = [NSString stringWithFormat:@"%s/system.login.console.plist", kBackupDir];
        NSData *bakData = [NSData dataWithContentsOfFile:bakPath];
        if (!bakData) {
            errMsg = "backup_failed: missing backup system.login.console.plist after auto-backup";
            return false;
        }

        NSError *err = nil;
        NSMutableDictionary *plist = [NSPropertyListSerialization
            propertyListWithData:bakData
                         options:NSPropertyListMutableContainersAndLeaves
                          format:nil
                           error:&err];
        if (![plist isKindOfClass:[NSMutableDictionary class]]) {
            errMsg = "backup_failed: failed to parse backup system.login.console.plist";
            return false;
        }
        NSMutableArray *mechs = plist[@"mechanisms"];
        if (![mechs isKindOfClass:[NSMutableArray class]]) {
            errMsg = "backup_failed: invalid mechanisms array in backup";
            return false;
        }

        // Replace loginwindow:login with OPDUnlockPlugin:pin
        NSUInteger idx = [mechs indexOfObject:@"loginwindow:login"];
        if (idx == NSNotFound) {
            errMsg = "backup_failed: loginwindow:login not found in backup mechanisms";
            return false;
        }
        [mechs replaceObjectAtIndex:idx withObject:@(kPluginMechanism)];

        NSData *xml = [NSPropertyListSerialization dataWithPropertyList:plist
                                                                 format:NSPropertyListXMLFormat_v1_0
                                                                options:0
                                                                  error:&err];
        if (!xml) {
            errMsg = "backup_failed: failed to serialize modified system.login.console plist";
            return false;
        }
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.console"], xml, nil)) {
            errMsg = "rights_write: security authorizationdb write system.login.console failed";
            return false;
        }
        // Disable AutoLogin so cold boot lands on our PIN/Pattern screen
        setAutoLogin(false);
        if (isAuthDbEnabled()) return true;
        errMsg = "rights_unchanged: system.login.console does not name the plugin after the change";
        return false;
    }
}

inline NSMutableDictionary *parseRight(const std::string &xml) {
    id plist = [NSPropertyListSerialization propertyListWithData:[NSData dataWithBytes:xml.data() length:xml.size()]
                                                         options:NSPropertyListMutableContainersAndLeaves format:nil error:nil];
    return [plist isKindOfClass:NSMutableDictionary.class] ? plist : nil;
}

// The text that puts one login right back to stock: its backup when there is a usable one. Otherwise `current` with the
// one replacement of enableAuthDb() reversed. Empty when neither is possible.
inline std::string stockRight(const std::string &backup, const std::string &current) {
    @autoreleasepool {
        if (parseRight(backup) && backup.find("OPDUnlockPlugin:") == std::string::npos) return backup;
        NSMutableDictionary *right = parseRight(current);
        if (!right || current.find("OPDUnlockPlugin:") == std::string::npos) return right ? current : "";
        NSMutableArray *mechs = right[@"mechanisms"];
        if (![mechs isKindOfClass:NSMutableArray.class]) return "";
        const NSUInteger at = [mechs indexOfObject:@(kPluginMechanism)];
        if (at == NSNotFound) return "";
        if ([mechs containsObject:@"loginwindow:login"]) {
            [mechs removeObjectAtIndex:at];
        } else {
            mechs[at] = @"loginwindow:login";
        }
        NSData *xml = [NSPropertyListSerialization dataWithPropertyList:right format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
        std::string out(static_cast<const char *>(xml.bytes), xml.length);
        return out.find("OPDUnlockPlugin:") == std::string::npos ? out : "";
    }
}

struct RightsAccess {
    std::function<bool(const char *right, std::string &xml)>       read       = readRight;
    std::function<bool(const char *right, const std::string &xml)> write      = writeRight;
    std::function<void(const char *right, std::string &xml)>       readBackup = [](const char *right, std::string &xml) {
        (void)readTextFile((std::string(kBackupDir) + "/" + right + ".plist").c_str(), xml);
    };
};

inline bool restoreLoginRights(std::string &err, const RightsAccess &access = {}) {
    for (const char *right : {"system.login.console", "system.login.screensaver"}) {
        std::string backup, current;
        access.readBackup(right, backup);
        (void)access.read(right, current);
        const std::string stock = stockRight(backup, current);
        if (stock.empty()) {
            err = std::string("backup_missing: no backup of ") + right + ", and the current right cannot be converted";
            return false;
        }
        if (stock != current && !access.write(right, stock)) {
            err = std::string("rights_write: failed to restore ") + right;
            return false;
        }
    }
    if (opd_unlock::authDbStateFrom(access.read) == opd_unlock::AuthDbState::Stock) return true;
    err = "rights_unchanged: the login rights are not back to stock after the restore";
    return false;
}

inline bool disableAuthDb(bool reenableAutoLogin, std::string &errMsg) {
    if (!restoreLoginRights(errMsg)) return false;
    if (reenableAutoLogin) setAutoLogin(true, "macos");
    return true;
}

// The UniXNU AutoLogin addon is a launchd job that the kernel puts on the Data volume at every boot. Unless it is disabled
// in launchd it sets autoLoginUser and fills in a missing /etc/kcpassword, so automatic login is on at the next boot
// whatever is stored now.
inline bool isAutoLoginAddonActive(const char *userPath = kAutoLoginAddonUser,
                                   const char *jobPath = kAutoLoginAddonJob,
                                   const char *disabledPath = kDisabledJobsPath) {
    if (access(userPath, F_OK) != 0 || access(jobPath, F_OK) != 0) return false;
    @autoreleasepool {
        id off = [NSDictionary dictionaryWithContentsOfFile:@(disabledPath)][@"org.unixnu.autologin"];
        return !([off isKindOfClass:[NSNumber class]] && [off boolValue]);
    }
}

// Without a look at the password itself, which takes root.
inline bool isAutoLoginOnAtNextBoot() {
    return opd_unlock::nextBootAutoLogin(isAutoLoginEnabled(), isAutoLoginAddonActive(),
                                         access(kKcPasswordPath, F_OK) == 0, true) == opd_unlock::NextBootAutoLogin::On;
}

// A password change touches the account's record and a sync replaces /etc/kcpassword, so the password is only tried again
// when one of these files has changed: every try is slow, and a wrong one counts as a failed login. Needs root.
inline bool automaticLoginPasswordOpens(const std::string &user, const char *path) {
    static std::mutex lock;
    static std::string checked;
    static bool opens = false;
    const std::string record = "/var/db/dslocal/nodes/Default/users/" + user + ".plist";
    const auto stamp = [&] {
        std::string s = user;
        for (const char *p : {path, record.c_str()}) {
            struct stat st = {};
            if (stat(p, &st) != 0) return std::string(); // nothing to notice a change by
            s += "|" + std::to_string(st.st_ino) + ":" + std::to_string(st.st_mtimespec.tv_sec) + ":" +
                 std::to_string(st.st_mtimespec.tv_nsec);
        }
        return s;
    };
    std::lock_guard<std::mutex> guard(lock);
    if (!checked.empty() && checked == stamp()) return opens;
    std::string password;
    opens = readKcPasswordFile(password, path) && verifyMacOSPassword(user, password);
    opd_unlock::secureZeroString(password);
    checked = stamp(); // a failed try is itself written to the record
    return opens;
}

inline opd_unlock::NextBootAutoLogin checkNextBootAutoLogin() {
    const bool addon = isAutoLoginAddonActive(), saved = access(kKcPasswordPath, F_OK) == 0;
    std::string user;
    const bool userSet = getAutoLoginUser(user);
    if (addon) {
        std::string text;
        if (readTextFile(kAutoLoginAddonUser, text)) user = text.substr(0, text.find_first_of("\r\n"));
    }
    if (opd_unlock::nextBootAutoLogin(userSet, addon, saved, true) == opd_unlock::NextBootAutoLogin::Off)
        return opd_unlock::NextBootAutoLogin::Off;
    return opd_unlock::nextBootAutoLogin(userSet, addon, saved,
                                         automaticLoginPasswordOpens(user, saved ? kKcPasswordPath : kAutoLoginAddonPassword));
}

inline bool setAutoLoginAddonEnabled(bool on) {
    if (!runTask(@"/bin/launchctl", @[on ? @"enable" : @"disable", @"system/org.unixnu.autologin"], nil, nil)) return false;
    // launchd writes its list of disabled jobs on its own.
    for (int i = 0; i < 20 && access(kAutoLoginAddonJob, F_OK) == 0 && isAutoLoginAddonActive() != on; ++i) usleep(50000);
    return true;
}

struct AutoLoginAccess {
    std::function<bool()> addonActive    = [] { return isAutoLoginAddonActive(); };
    std::function<bool()> disableAddon   = [] { return setAutoLoginAddonEnabled(false); };
    std::function<bool()> clearUser      = [] { return setAutoLogin(false); };
    std::function<bool()> removePassword = [] { return unlink(kKcPasswordPath) == 0 || errno == ENOENT; };
};

// Turns automatic login off for good, like System Settings does, and keeps the addon from turning it on again. The addon
// goes first: a missing password file is what it fills in.
inline bool turnOffAutoLogin(std::string &err, const AutoLoginAccess &access = {}) {
    if (access.addonActive() && !access.disableAddon()) {
        err = "autologin_addon: launchctl disable org.unixnu.autologin failed";
        return false;
    }
    if (!access.clearUser()) {
        err = "autologin_user: autoLoginUser is still set";
        return false;
    }
    if (!access.removePassword()) {
        err = "autologin_password: /etc/kcpassword could not be removed";
        return false;
    }
    return true;
}

// opd_unlock::autoLoginBlockedByUnlock() for the stored PIN and pattern and the login rights in use. `pluginInUse` is
// true when the plugin's mechanism is the caller: the login rights then use it whatever `security authorizationdb read`
// answers, which can fail while authd is still starting.
inline bool isAutoLoginBlockedByUnlock(bool pluginInUse = false) {
    opd_unlock::VaultEnvelope env;
    const bool vault = loadVault(env);
    if (!vault || (!env.pinSlot.enabled && !env.patternSlot.enabled)) return false;
    return opd_unlock::autoLoginBlockedByUnlock(pluginInUse || isAuthDbEnabled(), env.pinSlot.enabled,
                                                env.patternSlot.enabled);
}

// Anything that would log in at the next boot: the account, the saved password or the addon that sets both.
inline bool hasAutoLoginLeft() {
    return isAutoLoginEnabled() || isAutoLoginAddonActive() || access(kKcPasswordPath, F_OK) == 0;
}

// Turns automatic login off while the PIN or pattern screen is in use. `changed` tells whether it was on.
inline bool keepAutoLoginOffWhileBlocked(bool &changed, std::string &err) {
    changed = false;
    if (!hasAutoLoginLeft() || !isAutoLoginBlockedByUnlock()) return true;
    changed = true;
    return turnOffAutoLogin(err);
}

// -----------------------------------------------------------------------------
// Writing to the disk
// -----------------------------------------------------------------------------
// fsync() hands the data to the drive; F_FULLFSYNC also makes the drive write out everything it was given so far.
inline bool syncPath(const std::string &path, bool full) {
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = full ? fcntl(fd, F_FULLFSYNC) == 0 : fsync(fd) == 0;
    const int saved = errno;
    close(fd);
    errno = saved;
    return ok;
}

// authd commits to a write-ahead log and need not wait for the disk, so a change it reports can still be lost.
inline bool persistAuthDb(std::string &err, const std::string &db = kAuthDbPath,
                          const std::function<bool(const std::string &, bool)> &sync = syncPath) {
    const std::string wal = db + "-wal";
    const bool ok = (sync(wal, false) || errno == ENOENT) && sync(std::filesystem::path(db).parent_path(), false) &&
                    sync(db, true);
    if (!ok) err = "not_saved: writing the login rights to the disk failed: " + std::string(std::strerror(errno));
    return ok;
}

// -----------------------------------------------------------------------------
// One installation, removal or change of the login rights at a time, across opd-unlockd and opd-unlock-ctl
// -----------------------------------------------------------------------------
class SetupLock {
public:
    explicit SetupLock(std::string &err, const char *path = kSetupLockPath, double timeoutSec = 20.0) {
        fd_ = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd_ < 0) {
            err = std::string("setup_lock: opening ") + path + " failed: " + std::strerror(errno);
            return;
        }
        for (double waited = 0.0;; waited += 0.1) {
            if (flock(fd_, LOCK_EX | LOCK_NB) == 0) return;
            if (errno != EINTR && (errno != EWOULDBLOCK || waited >= timeoutSec)) break;
            usleep(100000);
        }
        err = "setup_busy: another installation, removal or change of the login rights is running";
        close(fd_);
        fd_ = -1;
    }
    ~SetupLock() {
        if (fd_ >= 0) close(fd_);
    }
    SetupLock(const SetupLock &) = delete;
    SetupLock &operator=(const SetupLock &) = delete;

    explicit operator bool() const { return fd_ >= 0; }

private:
    int fd_ = -1;
};

// -----------------------------------------------------------------------------
// OPDUnlockPlugin.bundle (optional PIN and pattern lock screen)
// -----------------------------------------------------------------------------
// `staged` and `retired` have to be on the same volume as `live`, which makes every change of `live` a single rename.
struct PluginPaths {
    std::string packaged = kPackagedPlugin;
    std::string live     = kPluginBundle;
    std::string staged   = std::string(kBaseDir) + "/OPDUnlockPlugin.staged";
    std::string retired  = std::string(kBaseDir) + "/OPDUnlockPlugin.retired";
    uid_t       uid      = 0;
    gid_t       gid      = 0;
    std::function<bool(const std::string &path, bool full)> sync = syncPath;
};

inline bool removeTree(const std::string &path) {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    return !ec;
}

// `requirement` is what the copy has to satisfy. The packaged plugin sits in a directory only root can write to.
inline bool stagePlugin(const PluginPaths &p, const std::string &requirement, std::string &err) {
    if (!isPluginBundle(p.packaged)) {
        err = "not_packaged: the package of opd-unlockd does not contain the plugin";
        return false;
    }
    if (!removeTree(p.staged) ||
        copyfile(p.packaged.c_str(), p.staged.c_str(), nullptr, COPYFILE_ALL | COPYFILE_RECURSIVE | COPYFILE_NOFOLLOW) != 0) {
        err = std::string("copy_failed: copying the plugin failed: ") + std::strerror(errno);
        return false;
    }
    std::error_code ec;
    std::vector<std::string> items = {p.staged};
    for (std::filesystem::recursive_directory_iterator it(p.staged, ec), end; !ec && it != end; it.increment(ec)) {
        items.push_back(it->path());
    }
    bool ok = !ec;
    for (const std::string &item : items) {
        struct stat st = {};
        ok = ok && lstat(item.c_str(), &st) == 0 && (S_ISDIR(st.st_mode) || S_ISREG(st.st_mode)) &&
             lchown(item.c_str(), p.uid, p.gid) == 0 && chmod(item.c_str(), 0755) == 0;
    }
    if (!ok) {
        err = "copy_failed: setting the owner of the plugin failed";
        return false;
    }
    // Before the check, so that what is checked and later put in place is what a power loss leaves behind.
    for (const std::string &item : items) ok = ok && p.sync(item, false);
    if (!ok || !p.sync(p.staged, true)) {
        err = std::string("not_saved: writing the plugin to the disk failed: ") + std::strerror(errno);
        return false;
    }
    if (!isPluginBundle(p.staged) || storedCodeHash(p.staged, requirement).empty()) {
        err = "bad_signature: the signature of the plugin does not match opd-unlockd";
        return false;
    }
    return true;
}

inline bool syncPluginDirs(const PluginPaths &p) {
    return p.sync(std::filesystem::path(p.staged).parent_path(), false) &&
           p.sync(std::filesystem::path(p.live).parent_path(), true);
}

inline bool publishPlugin(const PluginPaths &p, std::string &err) {
    const std::string dir = std::filesystem::path(p.live).parent_path();
    struct stat st = {};
    if (mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) {
        err = "place_failed: creating " + dir + " failed: " + std::strerror(errno);
        return false;
    }
    const bool replace = lstat(p.live.c_str(), &st) == 0;
    if (renamex_np(p.staged.c_str(), p.live.c_str(), replace ? RENAME_SWAP : RENAME_EXCL) != 0) {
        err = std::string("place_failed: putting the plugin in place failed: ") + std::strerror(errno);
        return false;
    }
    // The caller deletes the replaced plugin next, so the rename has to be on the disk first.
    if (!syncPluginDirs(p)) {
        err = std::string("not_saved: writing the plugin folder to the disk failed: ") + std::strerror(errno);
        (void)(replace ? renamex_np(p.staged.c_str(), p.live.c_str(), RENAME_SWAP)
                       : renamex_np(p.live.c_str(), p.staged.c_str(), RENAME_EXCL));
        return false;
    }
    return true;
}

inline bool retirePlugin(const PluginPaths &p, std::string &err) {
    if (!removeTree(p.retired) || (rename(p.live.c_str(), p.retired.c_str()) != 0 && errno != ENOENT)) {
        err = std::string("place_failed: taking the plugin out of place failed: ") + std::strerror(errno);
        return false;
    }
    (void)removeTree(p.retired); // out of reach of macOS either way; the next removal tries again
    return true;
}

inline opd_unlock::PluginSteps pluginSteps(const std::string &team, const PluginPaths &p = {}) {
    using opd_unlock::kPluginId;
    const std::string req = team.empty() ? std::string("identifier \"") + kPluginId + "\""
                                         : opd_unlock::teamRequirement(kPluginId, team);
    opd_unlock::PluginSteps s;
    s.stage = [p, req](std::string &err) { return stagePlugin(p, req, err); };
    s.publish = [p](std::string &err) { return publishPlugin(p, err); };
    s.discardStaged = [p] { (void)removeTree(p.staged); };
    s.health = [p] { return pluginHealth(p.live); };
    s.readAuthDb = readAuthDbState;
    s.restoreAuthDb = [](std::string &err) { return restoreLoginRights(err); };
    s.persistAuthDb = [](std::string &err) { return persistAuthDb(err); };
    s.retire = [p](std::string &err) { return retirePlugin(p, err); };
    s.forgetSecrets = [](std::string &err) {
        for (const char *path : {kVaultPath, kLockoutPath}) {
            if (unlink(path) != 0 && errno != ENOENT) {
                err = std::string("secrets_left: deleting ") + path + " failed: " + std::strerror(errno);
                return false;
            }
        }
        return true;
    };
    return s;
}

// -----------------------------------------------------------------------------
// The control center a self-built opd-unlockd accepts, see controlCenterRequirement()
// -----------------------------------------------------------------------------
inline std::string loadConfirmedControlCenter() {
    std::string text;
    if (!readTextFile(kConfirmedUiPath, text)) return "";
    text = text.substr(0, text.find('\n'));
    return opd_unlock::isCdHash(text) ? text : "";
}

inline bool saveConfirmedControlCenter(const std::string &cdHash) {
    return opd_unlock::isCdHash(cdHash) && writeTextFileAtomic(kConfirmedUiPath, cdHash + "\n", 0600);
}

// The name of the account when it is an administrator, otherwise "".
inline std::string administratorName(uid_t uid) {
    std::vector<char> buf(4096);
    struct passwd pw = {}, *found = nullptr;
    if (getpwuid_r(uid, &pw, buf.data(), buf.size(), &found) != 0 || !found) return "";
    int groups[128];
    int n = 128;
    (void)getgrouplist(pw.pw_name, static_cast<int>(pw.pw_gid), groups, &n);
    for (int i = 0; i < n && i < 128; ++i) {
        if (groups[i] == 80) return pw.pw_name;
    }
    return "";
}

// -----------------------------------------------------------------------------
// Root IOKit HID kDevControl (0x27c6:0x9969) Touch Mode Guard
// Opt-in L1 macOS VM Sandbox Mock: if `OPD_UNLOCK_MOCK_HID_PATH` is explicitly
// set in the environment, read/write a JSON state file at that path instead of
// opening physical 0x27c6:0x9969 IOHIDDevice. Strictly inactive when unset.
// -----------------------------------------------------------------------------
class HidTouchModeGuard {
    static const char *mockHidPath() {
        const char *p = getenv("OPD_UNLOCK_MOCK_HID_PATH");
        return (p && p[0] != '\0') ? p : nullptr;
    }

    static bool mockReadState(const char *path, uint32_t &mode, opd2515_touch::GestureConfig &cfg) {
        mode = opd2515_touch::kModeTrackpad;
        cfg = opd2515_touch::defaultGestureConfig();
        struct stat st = {};
        if (lstat(path, &st) != 0) {
            return errno == ENOENT; // only missing file defaults to fresh state; other errors fail
        }
        if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
            return false; // refuse symlinks and non-regular files (root safety)
        }
        int fd = open(path, O_RDONLY | O_NOFOLLOW);
        if (fd < 0) return false;
        std::string txt;
        char buf[1024];
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            txt.append(buf, static_cast<size_t>(n));
            if (txt.size() > 65536u) { close(fd); return false; }
        }
        close(fd);
        if (n < 0) return false;
        if (txt.empty()) return false;

        @autoreleasepool {
            NSData *data = [NSData dataWithBytes:txt.data() length:txt.size()];
            NSError *err = nil;
            id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:&err];
            if (!obj || ![obj isKindOfClass:[NSDictionary class]]) return false;
            NSDictionary *dict = (NSDictionary *)obj;
            if ([dict[@"mode"] isKindOfClass:[NSNumber class]]) {
                mode = [dict[@"mode"] unsignedIntValue];
            }
            if ([dict[@"rot"] isKindOfClass:[NSNumber class]]) {
                uint32_t norm = opd_unlock::normalizeDisplayRotationDeg([dict[@"rot"] intValue]);
                cfg.displayRotation = static_cast<uint8_t>((norm / 90u) & 3u);
            }
            if ([dict[@"auto_rot"] isKindOfClass:[NSNumber class]]) {
                cfg.autoRotateEnable = [dict[@"auto_rot"] boolValue];
            }
            if ([dict[@"rot_lock"] isKindOfClass:[NSNumber class]]) {
                cfg.rotationLocked = [dict[@"rot_lock"] boolValue];
            }
            if ([dict[@"dyn_vol"] isKindOfClass:[NSNumber class]]) {
                cfg.dynamicVolumeKeys = [dict[@"dyn_vol"] boolValue];
            }
        }
        return true;
    }

    static bool mockWriteState(const char *path, uint32_t mode, const opd2515_touch::GestureConfig &cfg) {
        struct stat st = {};
        if (lstat(path, &st) == 0 && (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode))) {
            return false; // never follow or overwrite symlinks
        }
        char buf[192];
        int n = snprintf(buf, sizeof(buf),
                         "{\"mode\":%u,\"rot\":%u,\"auto_rot\":%u,\"rot_lock\":%u,\"dyn_vol\":%u}\n",
                         mode,
                         static_cast<unsigned>(cfg.displayRotation & 3u) * 90u,
                         cfg.autoRotateEnable ? 1u : 0u,
                         cfg.rotationLocked ? 1u : 0u,
                         cfg.dynamicVolumeKeys ? 1u : 0u);
        if (n <= 0 || n >= static_cast<int>(sizeof(buf))) return false;

        std::string tmpPath = std::string(path) + ".tmp.XXXXXX";
        std::vector<char> tmpl(tmpPath.begin(), tmpPath.end());
        tmpl.push_back('\0');
        int fd = mkstemp(tmpl.data());
        if (fd < 0) return false;
        (void)fchmod(fd, 0600);
        size_t off = 0u;
        const size_t total = static_cast<size_t>(n);
        while (off < total) {
            ssize_t w = write(fd, buf + off, total - off);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                close(fd);
                unlink(tmpl.data());
                return false;
            }
            off += static_cast<size_t>(w);
        }
        close(fd);
        if (rename(tmpl.data(), path) != 0) {
            unlink(tmpl.data());
            return false;
        }
        return true;
    }

public:
    bool readMode(uint32_t &outMode, opd2515_touch::GestureConfig *outCfg = nullptr) {
        if (const char *mp = mockHidPath()) {
            opd2515_touch::GestureConfig cfg = opd2515_touch::defaultGestureConfig();
            if (!mockReadState(mp, outMode, cfg)) return false;
            if (outCfg) *outCfg = cfg;
            return true;
        }
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!mgr) return false;
        NSDictionary *match = @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9969) };
        IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
        bool ok = false;
        if (IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            CFSetRef devs = IOHIDManagerCopyDevices(mgr);
            if (devs && CFSetGetCount(devs) > 0) {
                IOHIDDeviceRef arr[4] = {};
                CFSetGetValues(devs, (const void **)arr);
                if (IOHIDDeviceOpen(arr[0], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
                    uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {};
                    CFIndex len = sizeof(buf);
                    if (IOHIDDeviceGetReport(arr[0], kIOHIDReportTypeFeature,
                                             opd2515_touch::kTouchCtrlReportId, buf, &len) == kIOReturnSuccess &&
                        len == (CFIndex)sizeof(buf)) {
                        opd2515_touch::TouchControlDecoded dec = {};
                        if (opd2515_touch::decodeTouchControlReport(buf, opd2515_touch::defaultGestureConfig(), dec)) {
                            outMode = dec.mode;
                            if (outCfg) *outCfg = dec.cfg;
                            ok = true;
                        }
                    }
                    IOHIDDeviceClose(arr[0], kIOHIDOptionsTypeNone);
                }
            }
            if (devs) CFRelease(devs);
            IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        }
        CFRelease(mgr);
        return ok;
    }

    bool writeMode(uint32_t newMode) {
        if (const char *mp = mockHidPath()) {
            uint32_t curMode = 0u;
            opd2515_touch::GestureConfig cfg = opd2515_touch::defaultGestureConfig();
            (void)mockReadState(mp, curMode, cfg);
            return mockWriteState(mp, newMode, cfg);
        }
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!mgr) return false;
        NSDictionary *match = @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9969) };
        IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
        bool ok = false;
        if (IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            CFSetRef devs = IOHIDManagerCopyDevices(mgr);
            if (devs && CFSetGetCount(devs) > 0) {
                IOHIDDeviceRef arr[4] = {};
                CFSetGetValues(devs, (const void **)arr);
                if (IOHIDDeviceOpen(arr[0], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
                    uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {};
                    opd2515_touch::encodeTouchControlReport(
                        newMode, 0u, opd2515_touch::defaultGestureConfig(),
                        opd2515_touch::kCtrlApplyMode, buf);
                    ok = (IOHIDDeviceSetReport(arr[0], kIOHIDReportTypeFeature,
                                               opd2515_touch::kTouchCtrlReportId,
                                               buf, sizeof(buf)) == kIOReturnSuccess);
                    IOHIDDeviceClose(arr[0], kIOHIDOptionsTypeNone);
                }
            }
            if (devs) CFRelease(devs);
            IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        }
        CFRelease(mgr);
        return ok;
    }

    // Sync rotation & dynamic-volume-key flags to kernel kDevControl (0x27c6:0x9969)
    // using ONLY kCtrlApplyRotation so existing trackpad gesture settings stay untouched.
    bool writeRotation(uint32_t rotDeg, bool autoRotate, bool rotLocked, bool dynVol) {
        if (const char *mp = mockHidPath()) {
            uint32_t curMode = opd2515_touch::kModeTrackpad;
            opd2515_touch::GestureConfig cfg = opd2515_touch::defaultGestureConfig();
            (void)mockReadState(mp, curMode, cfg);
            uint32_t norm = opd_unlock::normalizeDisplayRotationDeg(static_cast<int>(rotDeg));
            cfg.displayRotation   = static_cast<uint8_t>((norm / 90u) & 3u);
            cfg.autoRotateEnable  = autoRotate;
            cfg.rotationLocked    = rotLocked;
            cfg.dynamicVolumeKeys = dynVol;
            return mockWriteState(mp, curMode, cfg);
        }
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!mgr) return false;
        NSDictionary *match = @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9969) };
        IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
        bool ok = false;
        if (IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            CFSetRef devs = IOHIDManagerCopyDevices(mgr);
            if (devs && CFSetGetCount(devs) > 0) {
                IOHIDDeviceRef arr[4] = {};
                CFSetGetValues(devs, (const void **)arr);
                if (IOHIDDeviceOpen(arr[0], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
                    opd2515_touch::GestureConfig cfg = opd2515_touch::defaultGestureConfig();
                    uint32_t norm = opd_unlock::normalizeDisplayRotationDeg(static_cast<int>(rotDeg));
                    cfg.displayRotation   = static_cast<uint8_t>((norm / 90u) & 3u);
                    cfg.autoRotateEnable  = autoRotate;
                    cfg.rotationLocked    = rotLocked;
                    cfg.dynamicVolumeKeys = dynVol;
                    uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {};
                    opd2515_touch::encodeTouchControlReport(
                        opd2515_touch::kModeTouch, 0u, cfg,
                        opd2515_touch::kCtrlApplyRotation, buf);
                    ok = (IOHIDDeviceSetReport(arr[0], kIOHIDReportTypeFeature,
                                               opd2515_touch::kTouchCtrlReportId,
                                               buf, sizeof(buf)) == kIOReturnSuccess);
                    if (!ok) {
                        ok = (IOHIDDeviceSetReport(arr[0], kIOHIDReportTypeFeature,
                                                   opd2515_touch::kTouchCtrlReportId,
                                                   buf + 1, sizeof(buf) - 1) == kIOReturnSuccess);
                    }
                    IOHIDDeviceClose(arr[0], kIOHIDOptionsTypeNone);
                }
            }
            if (devs) CFRelease(devs);
            IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        }
        CFRelease(mgr);
        return ok;
    }

    // Acquire direct touch for lockscreen: if currently trackpad (4), save and switch to touch (1).
    uint32_t acquireDirectTouch() {
        uint32_t cur = opd2515_touch::kModeTouch;
        if (!readMode(cur)) return 0u;
        if (cur == opd2515_touch::kModeTrackpad) {
            savedMode_ = cur;
            hasSaved_ = true;
            writeMode(opd2515_touch::kModeTouch);
        }
        return cur;
    }

    // Restore previous mode (e.g., trackpad) when leaving unlock UI.
    uint32_t releaseDirectTouch() {
        if (!hasSaved_) return 0u;
        uint32_t target = savedMode_;
        hasSaved_ = false;
        savedMode_ = 0u;
        writeMode(target);
        return target;
    }

private:
    bool     hasSaved_  = false;
    uint32_t savedMode_ = 0u;
};

} // namespace opd_unlock_sys
