// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// OPPO Pad Mini (OPD2515): password-bound account credentials for AppleKeyStore.
//
// Answers the credential selectors (74-78, 84, 85) used by opendirectoryd and coreautha, unless the boot argument aks-fv=0
// turns them off. Callers need com.apple.keystore.filevault, as on a Mac (fvCallerAllowed). A verified login that names an
// AppleCredentialManager (ACM) context is recorded there, which is what password dialogs look at. That needs
// acm_fastsim=1: without it ACM waits for a Secure Enclave that this device does not have.
//
// The device root is derived from the chip id, which is not secret: it ties a verifier to this tablet, and the password
// is the only secret in it. Passwords are never logged, and every buffer that held one is wiped.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/random.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "Opd2515AccountCredential.h"
#include "Opd2515FvCredential.h"

extern "C" size_t native_aks_device_id(uint8_t *out, size_t capacity);

using namespace opd2515_sec;

namespace {

IOLock *gLock;  // one password check at a time; guards gLimiter
FvLimiter gLimiter;

unsigned bootArgument(const char *name) {
    unsigned value = 0;
    return PE_parse_boot_argn(name, &value, sizeof(value)) ? value : 0;
}

bool lockCredentials() {
    IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        IOLock *fresh = IOLockAlloc();
        if (!fresh) return false;
        if (__atomic_compare_exchange_n(&gLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lock = fresh;
        } else {
            IOLockFree(fresh);
        }
    }
    IOLockLock(lock);
    return true;
}

bool copyRoot(void *, uint8_t out[32]) {
    uint8_t id[32];
    const size_t n = native_aks_device_id(id, sizeof(id));
    if (!n) return false;
    HmacSha256 mac(id, n);
    mac.update("OPD2515 chip id root v1", 23);
    mac.final(out);
    return true;
}

bool available() {
    unsigned fv = 0;
    const bool given = PE_parse_boot_argn("aks-fv", &fv, sizeof(fv));
    uint8_t id[32];
    return fvEnabled(given, fv, bootArgument("acm_fastsim")) && native_aks_device_id(id, sizeof(id));
}

bool randomBytes(void *, uint8_t *out, size_t n) {
    read_random(out, static_cast<u_int>(n));
    return true;
}

uint64_t seconds(void *) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns / NSEC_PER_SEC;
}

constexpr FvOps kFv = {nullptr, copyRoot, randomBytes, seconds, &gLimiter};

// ---- AppleCredentialManager ----

IOService *copyCredentialManager() {
    OSDictionary *matching = IOService::serviceMatching("AppleCredentialManager");
    if (!matching) return nullptr;
    OSIterator *found = IOService::getMatchingServices(matching);
    matching->release();
    if (!found) return nullptr;
    IOService *service = OSDynamicCast(IOService, found->getNextObject());
    if (service) service->retain();
    found->release();
    return service;
}

IOReturn addAcmCredential(IOService *acm, const OSSymbol *function, uint8_t *packet, size_t n) {
    IOMemoryDescriptor *in = IOMemoryDescriptor::withAddress(packet, n, kIODirectionOut);
    if (!in) return kIOReturnNoMemory;
    AcmCommandContext context = {};
    context.session = kAcmKernelSession;
    context.command = kAcmAddCredential;
    uint32_t outSize = 0;
    const IOReturn rc = acm->callPlatformFunction(function, true, in, nullptr, &outSize, &context);
    in->release();
    return rc;
}

// Reports the password as verified in the caller's ACM context: one record for the passcode, one for the SecureToken.
IOReturn authorize(const FvReply &reply) {
    IOService *acm = copyCredentialManager();
    const OSSymbol *function = OSSymbol::withCString("performCommandV3");
    IOReturn rc = kIOReturnNotReady;
    if (acm && function) {
        uint8_t packet[kAcmSecureTokenPacket];
        acmPasscodePacket(reply.acmHandle, packet);
        rc = addAcmCredential(acm, function, packet, kAcmPasscodePacket);
        if (rc == kIOReturnSuccess) {
            acmSecureTokenPacket(reply.acmHandle, reply.user, reply.token, packet);
            rc = addAcmCredential(acm, function, packet, kAcmSecureTokenPacket);
        }
        wipe(packet, sizeof(packet));
    }
    if (rc != kIOReturnSuccess) IOLog("OPD2515-FV: ACM did not take the credential, rc=0x%x\n", rc);
    OSSafeReleaseNULL(function);
    OSSafeReleaseNULL(acm);
    return rc;
}

IOReturn readAcmData(IOService *acm, const OSSymbol *function, const uint8_t *handle, uint32_t type, uint8_t *data,
                     size_t capacity, size_t *length) {
    uint8_t packet[kAcmGetDataPacket];
    acmGetDataPacket(handle, type, packet);
    IOMemoryDescriptor *in = IOMemoryDescriptor::withAddress(packet, sizeof(packet), kIODirectionOut);
    IOMemoryDescriptor *out = IOMemoryDescriptor::withAddress(data, capacity, kIODirectionIn);
    AcmCommandContext context = {};
    context.session = kAcmKernelSession;
    context.command = kAcmGetData;
    uint32_t size = static_cast<uint32_t>(capacity);
    const IOReturn rc = in && out ? acm->callPlatformFunction(function, true, in, out, &size, &context)
                                  : kIOReturnNoMemory;
    OSSafeReleaseNULL(in);
    OSSafeReleaseNULL(out);
    *length = rc == kIOReturnSuccess && size <= capacity ? size : 0;
    return rc;
}

// ---- AppleKeyStore user client ----

IOReturn writeReply(IOExternalMethodArguments *args, const void *data, size_t n) {
    if (IOMemoryDescriptor *memory = args->structureOutputDescriptor) {
        if (n > memory->getLength()) return kIOReturnNoSpace;
        IOReturn rc = memory->prepare();
        if (rc != kIOReturnSuccess) return rc;
        const IOByteCount written = memory->writeBytes(0, data, n);
        rc = memory->complete();
        if (written != n) return kIOReturnVMError;
        args->structureOutputDescriptorSize = static_cast<uint32_t>(n);
        return rc;
    }
    if (!args->structureOutput || n > args->structureOutputSize) return kIOReturnNoSpace;
    memcpy(args->structureOutput, data, n);
    args->structureOutputSize = static_cast<uint32_t>(n);
    return kIOReturnSuccess;
}

struct FvWork {
    uint8_t request[kFvMaxRequest];
    FvReply reply;
};

IOReturn fvCall(uint32_t selector, IOExternalMethodArguments *args, FvWork &work) {
    const uint32_t scalars = fvScalarCount(selector);
    if (args->scalarInputCount != scalars || (scalars && !args->scalarInput)) return kIOReturnBadArgument;
    size_t n;
    if (!fvRequestByAddress(selector)) {
        n = args->structureInputSize;
        if ((n && !args->structureInput) || n > sizeof(work.request)) return kIOReturnBadArgument;
        if (n) memcpy(work.request, args->structureInput, n);
    } else {
        const uint32_t at = fvAddressScalar(selector);
        const uint64_t address = args->scalarInput[at], length = args->scalarInput[at + 1];
        if (!address || !length || length > sizeof(work.request)) return kIOReturnBadArgument;
        n = static_cast<size_t>(length);
        if (copyin(static_cast<user_addr_t>(address), work.request, n)) return kIOReturnVMError;
    }
    if (!lockCredentials()) return kIOReturnNoMemory;
    IOReturn rc = handleFv(kFv, selector, scalars ? args->scalarInput[0] : 0, {work.request, n}, work.reply);
    IOLockUnlock(gLock);
    if (rc == kIOReturnSuccess && work.reply.authorize) rc = authorize(work.reply);
    if (rc != kIOReturnSuccess) return rc;
    if (work.reply.hasScalar) {
        if (!args->scalarOutput || args->scalarOutputCount < 1) return kIOReturnBadArgument;
        args->scalarOutput[0] = work.reply.scalar;
        args->scalarOutputCount = 1;
        return kIOReturnSuccess;
    }
    args->scalarOutputCount = 0;
    return writeReply(args, work.reply.data, work.reply.size);
}

bool entitled(const char *name) {
    OSObject *value = IOUserClient::copyClientEntitlement(current_task(), name);
    const bool granted = value == kOSBooleanTrue;
    OSSafeReleaseNULL(value);
    return granted;
}

struct sysctl_oid gOid;

} // namespace

extern "C" void opd2515_fv_publish(void) {
    if (gOid.oid_name || !available()) return;
    gOid.oid_parent = &sysctl__kern_children;
    gOid.oid_number = OID_AUTO;
    gOid.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gOid.oid_arg2 = 1;  // what sysctl_handle_int returns without oid_arg1
    gOid.oid_name = "opd2515_aks_fv";
    gOid.oid_handler = sysctl_handle_int;
    gOid.oid_fmt = "I";
    gOid.oid_descr = "OPD2515 account credentials are available";
    gOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gOid);
}

extern "C" IOReturn opd2515_acm_copy_password(const uint8_t handle[16], uint8_t *out, size_t capacity, size_t *length) {
    *length = 0;
    if (bootArgument("acm_fastsim") != 1) return kIOReturnNotReady;  // ACM would wait for a Secure Enclave
    if (capacity < kAcmMaxPassword) return kIOReturnNoSpace;
    IOService *acm = copyCredentialManager();
    const OSSymbol *function = OSSymbol::withCString("performCommandV3");
    IOReturn rc = kIOReturnNotReady;
    if (acm && function) {
        constexpr uint32_t types[] = {kAcmSecurePassword, kAcmPassword};
        for (const uint32_t type : types) {
            rc = readAcmData(acm, function, handle, type, out, capacity, length);
            if (*length) break;
        }
        // An unknown context and one without a password are the same to the caller: there is no password to check.
        if (!*length) {
            IOLog("OPD2515-GRACE: no password in the ACM context, rc=0x%x\n", rc);
            rc = kIOReturnNotPermitted;
        }
    }
    OSSafeReleaseNULL(function);
    OSSafeReleaseNULL(acm);
    return rc;
}

extern "C" IOReturn opd2515_fv_external_method(uint32_t selector, IOExternalMethodArguments *args) {
    if (!isFvSelector(selector) || !available()) return static_cast<IOReturn>(kFvUnsupported);
    if (!fvCallerAllowed(entitled)) return kIOReturnNotPrivileged;
    FvWork *work = static_cast<FvWork *>(IOMallocData(sizeof(FvWork)));
    if (!work) return kIOReturnNoMemory;
    bzero(work, sizeof(*work));
    const IOReturn rc = fvCall(selector, args, *work);
    wipe(work, sizeof(*work));
    IOFreeData(work, sizeof(*work));
    return rc;
}
