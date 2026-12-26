// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#pragma once

#include <stdint.h>

namespace opd2515_aks {

// The caller supplies the IOKit errors so this adapter can also run on a host.
struct ConfigErrors {
    int32_t badArgument;
    int32_t unsupported;
    int32_t noSpace;
    int32_t vmError;
};

// 26C5035r aks_get_configuration. Only the observed macOS device query is
// supported. Keep this independent of the state and key output paths.
// `seconds` is the time after the display went off until the password is needed: 0 at once, 0x7fffffff never.
template <typename Arguments>
static inline int32_t getConfiguration(Arguments &args, const ConfigErrors &errors, uint32_t seconds) {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    // MIG can supply an in-band pointer even when the input length is zero.
    if (args.scalarInputCount != 1 || !args.scalarInput || args.scalarOutputCount != 0 ||
        args.structureInputSize != 0 || args.structureInputDescriptor) {
        return errors.badArgument;
    }
    const uint32_t low = static_cast<uint32_t>(args.scalarInput[0]);
    int32_t handle;
    __builtin_memcpy(&handle, &low, sizeof(handle));
    if (handle != -3) return errors.unsupported;

    // DER SET OF SEQUENCE { UTF8String, INTEGER }. gracePeriodSet, then the seconds in the shortest form.
    if (seconds > 0x7fffffffu) return errors.badArgument;
    uint8_t config[23] = {
        0x31, 0x12,
        0x30, 0x07, 0x0c, 0x02, 'c', 'f', 0x02, 0x01, 0x01,
        0x30, 0x07, 0x0c, 0x02, 'g', 'p', 0x02, 0x01,
    };
    uint8_t length = 1;
    while (length < 4 && seconds >> (8 * length - 1)) ++length;
    for (uint8_t i = 0; i < length; ++i) config[19 + i] = static_cast<uint8_t>(seconds >> (8 * (length - 1 - i)));
    config[1] = static_cast<uint8_t>(0x11 + length);
    config[12] = static_cast<uint8_t>(0x06 + length);
    config[18] = length;
    const uint32_t n = 19u + length;
    if (auto *descriptor = args.structureOutputDescriptor) {
        if (args.structureOutputDescriptorSize < n || descriptor->getLength() < n) return errors.noSpace;
        const auto prepared = descriptor->prepare();
        if (prepared != 0) return prepared;
        const auto written = descriptor->writeBytes(0, config, n);
        const auto completed = descriptor->complete();
        if (written != n) return errors.vmError;
        if (completed != 0) return completed;
        args.structureOutputDescriptorSize = n;
    } else {
        if (!args.structureOutput || args.structureOutputSize < n) return errors.noSpace;
        __builtin_memcpy(args.structureOutput, config, n);
        args.structureOutputSize = n;
    }
    return 0;
#else
    (void)args;
    (void)seconds;
    return errors.unsupported;
#endif
}

} // namespace opd2515_aks
