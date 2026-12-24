// SPDX-License-Identifier: BSD-2-Clause-Patent
// Facts about the caller for the decisions in OPDPeerTrust.h: the challenge on the socket and code signatures.

#pragma once

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <bsm/libbsm.h>
#include <cerrno>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "OPDPeerTrust.h"
#include "OPDPluginSetup.h"
#include "OPDUnlockCore.h"

namespace opd_unlock_sys {

inline bool readPeerToken(int fd, audit_token_t &out) {
    socklen_t len = sizeof(out);
    return getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &out, &len) == 0 && len == sizeof(out);
}

// The kernel names the process that used the other end of the socket last and returns the token that process has now. A
// process can write a request and then start another program, which would be taken for the sender.
//
// The nonce goes out after the token was read, so whoever sends it back has seen it later than that. If the token is
// still the same then, the sender has been running the same program all along.
class PeerChallenge {
public:
    std::string issue(int fd) {
        uint8_t raw[16];
        nonce_.clear();
        if (readPeerToken(fd, token_) && SecRandomCopyBytes(kSecRandomDefault, sizeof(raw), raw) == errSecSuccess) {
            nonce_ = opd_unlock::toHex(raw, sizeof(raw));
        }
        return nonce_;
    }

    // `now` is the token read after the request arrived.
    bool answered(const std::string &request, const audit_token_t &now) const {
        std::string got;
        return !nonce_.empty() && opd_unlock::json_detail::findJsonString(request, "nonce", got) && got == nonce_ &&
               std::memcmp(&token_, &now, sizeof(token_)) == 0;
    }

private:
    audit_token_t token_{};
    std::string   nonce_;
};

inline SecRequirementRef createRequirement(const std::string &text) CF_RETURNS_RETAINED {
    SecRequirementRef req = nullptr;
    if (text.empty() ||
        SecRequirementCreateWithString((__bridge CFStringRef)@(text.c_str()), kSecCSDefaultFlags, &req) != errSecSuccess) {
        return nullptr;
    }
    return req;
}

inline NSDictionary *signingInfo(SecStaticCodeRef code) {
    CFDictionaryRef info = nullptr;
    if (SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info) != errSecSuccess) return nil;
    return CFBridgingRelease(info);
}

inline std::string cdHashOf(SecStaticCodeRef code) {
    NSData *hash = signingInfo(code)[(__bridge NSString *)kSecCodeInfoUnique];
    std::string out;
    const uint8_t *p = static_cast<const uint8_t *>(hash.bytes);
    for (NSUInteger i = 0; i < hash.length; ++i) {
        char hex[3];
        snprintf(hex, sizeof(hex), "%02x", p[i]);
        out += hex;
    }
    return out;
}

inline bool hasLibraryValidation(SecStaticCodeRef code) {
    NSNumber *flags = signingInfo(code)[(__bridge NSString *)kSecCodeInfoFlags];
    return (flags.unsignedIntValue & (kSecCodeSignatureLibraryValidation | kSecCodeSignatureRuntime)) != 0u;
}

// Checks the running process against `requirement` and returns its code hash, or "" when it does not satisfy it.
inline std::string runningCodeHash(const audit_token_t &token, const std::string &requirement, bool needsLibraryValidation) {
    @autoreleasepool {
        SecRequirementRef req = createRequirement(requirement);
        if (!req) return "";
        NSDictionary *attrs = @{(__bridge NSString *)kSecGuestAttributeAudit :
                                    [NSData dataWithBytes:&token length:sizeof(token)]};
        SecCodeRef code = nullptr;
        std::string hash;
        if (SecCodeCopyGuestWithAttributes(nullptr, (__bridge CFDictionaryRef)attrs, kSecCSDefaultFlags, &code) == errSecSuccess &&
            SecCodeCheckValidity(code, kSecCSDefaultFlags, req) == errSecSuccess) {
            SecStaticCodeRef onDisk = nullptr;
            if (SecCodeCopyStaticCode(code, kSecCSDefaultFlags, &onDisk) == errSecSuccess) {
                if (!needsLibraryValidation || hasLibraryValidation(onDisk)) hash = cdHashOf(onDisk);
                CFRelease(onDisk);
            }
        }
        if (code) CFRelease(code);
        CFRelease(req);
        return hash;
    }
}

// Same as above, remembering the last processes that passed. An audit token names one program run: the kernel changes it
// when the process starts another program.
inline bool runningCodeSatisfies(const audit_token_t &token, const std::string &requirement, bool needsLibraryValidation) {
    struct Passed {
        audit_token_t token;
        std::string   requirement;
    };
    static std::mutex lock;
    static std::vector<Passed> passed;
    std::lock_guard<std::mutex> guard(lock);
    for (const Passed &p : passed) {
        if (std::memcmp(&p.token, &token, sizeof(token)) == 0 && p.requirement == requirement) return true;
    }
    if (runningCodeHash(token, requirement, needsLibraryValidation).empty()) return false;
    if (passed.size() >= 8u) passed.erase(passed.begin());
    passed.push_back({token, requirement});
    return true;
}

// Checks code on disk and returns its code hash, or "" when it does not satisfy `requirement`.
inline std::string storedCodeHash(const std::string &path, const std::string &requirement, bool needsLibraryValidation = false) {
    @autoreleasepool {
        SecRequirementRef req = createRequirement(requirement);
        if (!req) return "";
        SecStaticCodeRef code = nullptr;
        std::string hash;
        if (SecStaticCodeCreateWithPath((__bridge CFURLRef)[NSURL fileURLWithPath:@(path.c_str())], kSecCSDefaultFlags, &code) == errSecSuccess &&
            SecStaticCodeCheckValidity(code, kSecCSStrictValidate | kSecCSCheckAllArchitectures, req) == errSecSuccess &&
            (!needsLibraryValidation || hasLibraryValidation(code))) {
            hash = cdHashOf(code);
        }
        if (code) CFRelease(code);
        CFRelease(req);
        return hash;
    }
}

// Whether the plugin at `path` is complete and as it was signed, by whomever. Only a definite answer about the plugin
// itself counts as damage: the check can also fail because a service it needs is not up yet.
inline opd_unlock::PluginHealth pluginHealth(const std::string &path) {
    using opd_unlock::PluginHealth;
    struct stat st = {};
    if (lstat(path.c_str(), &st) != 0) return errno == ENOENT || errno == ENOTDIR ? PluginHealth::Missing : PluginHealth::Unknown;
    for (const char *file : {"/Contents/MacOS/OPDUnlockPlugin", "/Contents/Info.plist"}) {
        if (stat((path + file).c_str(), &st) != 0) {
            return errno == ENOENT || errno == ENOTDIR ? PluginHealth::Damaged : PluginHealth::Unknown;
        }
        if (!S_ISREG(st.st_mode) || st.st_size == 0) return PluginHealth::Damaged;
    }
    @autoreleasepool {
        SecStaticCodeRef code = nullptr;
        OSStatus rc = SecStaticCodeCreateWithPath((__bridge CFURLRef)[NSURL fileURLWithPath:@(path.c_str())], kSecCSDefaultFlags, &code);
        if (rc == errSecSuccess) rc = SecStaticCodeCheckValidity(code, kSecCSStrictValidate | kSecCSCheckAllArchitectures, nullptr);
        if (code) CFRelease(code);
        switch (rc) {
        case errSecSuccess: return PluginHealth::Good;
        case errSecCSUnsigned:
        case errSecCSSignatureFailed:
        case errSecCSSignatureInvalid:
        case errSecCSBadBundleFormat:
        case errSecCSBadDictionaryFormat:
        case errSecCSResourceDirectoryFailed:
        case errSecCSBadMainExecutable:
        case errSecCSBadObjectFormat:
        case errSecCSBadResource:
        case errSecCSInfoPlistFailed:
        case errSecCSNoMainExecutable:
        case errSecCSResourcesInvalid:
        case errSecCSResourcesNotFound:
        case errSecCSResourcesNotSealed:
        case errSecCSUnsealedAppRoot:
        case errSecCSUnsealedFrameworkRoot: return PluginHealth::Damaged;
        default: return PluginHealth::Unknown;
        }
    }
}

// The team this process is signed with, or "" for an ad-hoc or self-signed build.
inline std::string ownTeam() {
    @autoreleasepool {
        SecCodeRef self = nullptr;
        SecStaticCodeRef onDisk = nullptr;
        std::string team;
        if (SecCodeCopySelf(kSecCSDefaultFlags, &self) == errSecSuccess &&
            SecCodeCopyStaticCode(self, kSecCSDefaultFlags, &onDisk) == errSecSuccess) {
            NSString *t = signingInfo(onDisk)[(__bridge NSString *)kSecCodeInfoTeamIdentifier];
            if ([t isKindOfClass:NSString.class] && opd_unlock::isTeamId(t.UTF8String)) team = t.UTF8String;
        }
        if (onDisk) CFRelease(onDisk);
        if (self) CFRelease(self);
        return team;
    }
}

} // namespace opd_unlock_sys
