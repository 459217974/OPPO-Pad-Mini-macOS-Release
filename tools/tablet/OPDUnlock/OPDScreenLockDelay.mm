// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <OpenDirectory/OpenDirectory.h>
#include <membership.h>
#include <os/log.h>
#include <pwd.h>
#include <signal.h>
#include <uuid/uuid.h>
#include <chrono>
#include <mutex>
#include <thread>

#include "OPDScreenLockDelay.h"
#include "OPDUnlockSystem.h"

namespace opd_screen_lock {
namespace {

using namespace opd2515_grace;

constexpr char kPath[] = "/Library/Application Support/org.unixnu.OPDUnlock/screen_lock_delay";

io_connect_t openKeyStore() {
    const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleKeyStore"));
    if (!service) return IO_OBJECT_NULL;
    io_connect_t connect = IO_OBJECT_NULL;
    if (IOServiceOpen(service, mach_task_self(), 0, &connect) != KERN_SUCCESS) connect = IO_OBJECT_NULL;
    IOObjectRelease(service);
    return connect;
}

kern_return_t call(io_connect_t connect, uint32_t selector, uint64_t first, uint64_t second) {
    const uint64_t in[2] = {first, second};
    return IOConnectCallScalarMethod(connect, selector, in, 2, nullptr, nullptr);
}

std::string accountName(uint32_t uid) {
    char buffer[4096];
    passwd entry, *found = nullptr;
    return getpwuid_r(uid, &entry, buffer, sizeof(buffer), &found) == 0 && found ? found->pw_name : "";
}

std::string accountUuid(uint32_t uid) {
    uuid_t raw;
    uuid_string_t text;
    if (accountName(uid).empty() || mbr_uid_to_uuid(uid, raw) != 0) return "";
    uuid_unparse_upper(raw, text);
    return text;
}

// Only an answer about the password itself counts as wrong. Anything else means that nobody has checked it.
Check checkPassword(uint32_t uid, const uint8_t *password, size_t length) {
    @autoreleasepool {
        const std::string account = accountName(uid);
        if (account.empty()) return Check::unknown;
        NSString *name = @(account.c_str());
        NSString *secret = [[NSString alloc] initWithBytesNoCopy:const_cast<uint8_t *>(password) length:length
                                                        encoding:NSUTF8StringEncoding freeWhenDone:NO];
        if (!name || !secret) return Check::wrong;
        NSError *error = nil;
        ODNode *node = [ODNode nodeWithSession:ODSession.defaultSession type:kODNodeTypeLocalNodes error:&error];
        ODRecord *record = [node recordWithRecordType:kODRecordTypeUsers name:name attributes:nil error:&error];
        if (!record) return Check::unknown;
        if ([record verifyPassword:secret error:&error]) return Check::right;
        os_log(OS_LOG_DEFAULT, "[screen-lock] password of uid %u refused, code %ld", uid, (long)error.code);
        return error.code == kODErrorCredentialsInvalid ? Check::wrong : Check::unknown;
    }
}

const char *text(Outcome o) {
    switch (o) {
    case Outcome::changed: return "changed";
    case Outcome::unlocked: return "unlocked";
    case Outcome::wrongPassword: return "wrong password";
    case Outcome::unchecked: return "password not checked";
    case Outcome::notSaved: return "not saved";
    case Outcome::tooLate: return "caller gave up";
    }
    return "?";
}

std::mutex gMutex;  // a change and a restore must not mix: both go from the file to the kernel

Ops makeOps(io_connect_t connect) {
    Ops ops;
    ops.check = checkPassword;
    ops.uuid = accountUuid;
    ops.load = [] {
        std::string content;
        Entries entries;
        if (opd_unlock_sys::readTextFile(kPath, content) && !parse(content, entries))
            os_log_error(OS_LOG_DEFAULT, "[screen-lock] stored values are damaged and not used");
        return entries;
    };
    ops.save = [](const Entries &e) { return opd_unlock_sys::writeTextFileAtomic(kPath, serialize(e), 0600); };
    ops.answer = [connect](uint64_t id, uint32_t answer) { return call(connect, kSelGraceAnswer, id, answer); };
    ops.restore = [connect](uint32_t uid, uint32_t seconds) {
        return call(connect, kSelGraceRestore, uid, seconds) == kIOReturnSuccess;
    };
    return ops;
}

// opendirectoryd can come up after this daemon, so accounts that are not found are tried again for two minutes.
void restoreStored(io_connect_t connect) {
    const Ops ops = makeOps(connect);
    size_t restored = 0, stored = 0;
    for (int round = 0; round < 60; ++round) {
        if (round) std::this_thread::sleep_for(std::chrono::seconds(2));
        std::lock_guard<std::mutex> lock(gMutex);
        stored = ops.load().size();
        restored = restoreAll(ops);
        if (restored == stored) break;
    }
    IOServiceClose(connect);
    os_log(OS_LOG_DEFAULT, "[screen-lock] restored %zu of %zu", restored, stored);
}

void serve(io_connect_t connect) {
    const Ops ops = makeOps(connect);
    GraceRequest request;
    uint32_t selector = kSelGraceTakeAny;
    for (;;) {
        const kern_return_t rc = call(connect, selector, reinterpret_cast<uint64_t>(&request), sizeof(request));
        if (rc == kIOReturnAborted) continue;
        if (rc != kIOReturnSuccess) {
            if (const uint32_t next = nextTakeSelector(selector, rc, kIOReturnUnsupported)) {
                selector = next;
                continue;
            }
            os_log_error(OS_LOG_DEFAULT, "[screen-lock] the kernel does not offer this, rc=0x%x", rc);
            return;
        }
        const uint32_t uid = request.uid, seconds = request.seconds;
        const char *what = request.kind == kGraceUnlock ? "unlock" : "delay";
        Outcome outcome;
        {
            std::lock_guard<std::mutex> lock(gMutex);
            outcome = handle(request, ops);
        }
        opd_unlock::secureZero(&request, sizeof(request));
        os_log(OS_LOG_DEFAULT, "[screen-lock] %{public}s, uid %u, %u s: %{public}s", what, uid, seconds, text(outcome));
    }
}

} // namespace

void start() {
    std::thread([] {
        // SIGTERM is for the main thread, whose accept() it has to end.
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGTERM);
        sigaddset(&signals, SIGINT);
        pthread_sigmask(SIG_BLOCK, &signals, nullptr);
        io_connect_t connect = IO_OBJECT_NULL;
        for (int round = 0; !connect && round < 60; ++round) {
            if (round) std::this_thread::sleep_for(std::chrono::seconds(2));
            connect = openKeyStore();
        }
        if (!connect) {
            os_log_error(OS_LOG_DEFAULT, "[screen-lock] AppleKeyStore is not available");
            return;
        }
        // A connection of its own, because this thread waits inside the other one.
        if (const io_connect_t second = openKeyStore()) std::thread(restoreStored, second).detach();
        serve(connect);
        IOServiceClose(connect);
    }).detach();
}

} // namespace opd_screen_lock
