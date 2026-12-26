// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// On-device macOS API verification suite for OPPO Pad Mini (OPD2515).
// Exercises VideoToolbox paravirtualized hardware H.264/HEVC encoding (both low-latency
// VCPRealtimeEncoder RTVC and standard AVE paths) + VTDecompressionSession decode roundtrip,
// IOKit arm-io,vmapple DeviceTree compatibility, CoreAudio Mic startIO restart + Opus conversion,
// osver-cap process version filtering, and Display/HID/Metal/HEVCWithAlpha APIs.
//
// Built and invoked via: python3 scripts/verify_macos_apis.py

#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreAudio/CoreAudio.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hidsystem/IOHIDLib.h>
#import <Metal/Metal.h>

#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <spawn.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern char **environ;

static int gPass = 0;
static int gFail = 0;
static std::vector<std::string> gFilters;
static std::string gExpectedOsver = "27.3";
static std::string gExpectedCap = "27.2";
static int gSoakSec = 0;
static int gSoakFps = 24;
static bool gSoakOnly = false;

static bool shouldRun(const char *caseName) {
    if (gFilters.empty()) return true;
    std::string name(caseName);
    for (const std::string &f : gFilters) {
        if (!f.empty() && name.find(f) != std::string::npos) return true;
    }
    return false;
}

static void reportCase(const char *name, bool ok, const std::string &detail) {
    if (ok) gPass++;
    else gFail++;
    printf("[%s] %s: %s\n", ok ? "PASS" : "FAIL", name, detail.c_str());
    fflush(stdout);
}

static std::string readSysctlStr(const char *name) {
    size_t sz = 0;
    if (sysctlbyname(name, nullptr, &sz, nullptr, 0) != 0 || sz == 0) return "";
    std::string out(sz, '\0');
    if (sysctlbyname(name, &out[0], &sz, nullptr, 0) != 0) return "";
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

// --- T1: P0-1 VTCopyVideoEncoderList ---
static void testT1_EncoderList() {
    const char *kName = "T1_P0-1_VTCopyVideoEncoderList";
    if (!shouldRun(kName)) return;
    CFArrayRef list = NULL;
    OSStatus st = VTCopyVideoEncoderList(NULL, &list);
    bool foundAvc = false, foundHevc = false;
    CFIndex count = 0;
    if (st == noErr && list) {
        count = CFArrayGetCount(list);
        for (CFIndex i = 0; i < count; ++i) {
            NSDictionary *d = (__bridge NSDictionary *)CFArrayGetValueAtIndex(list, i);
            NSString *eid = d[(id)kVTVideoEncoderList_EncoderID];
            if ([eid isEqualToString:@"paravirtualized:com.apple.videotoolbox.videoencoder.ave.avc"]) foundAvc = true;
            if ([eid isEqualToString:@"paravirtualized:com.apple.videotoolbox.videoencoder.ave.hevc"]) foundHevc = true;
        }
        CFRelease(list);
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "status=%d count=%ld ave.avc=%d ave.hevc=%d",
             (int)st, (long)count, foundAvc ? 1 : 0, foundHevc ? 1 : 0);
    reportCase(kName, st == noErr && foundAvc && foundHevc, buf);
}

// --- T2: P0-2 IODeviceTree:/arm-io compatible = "arm-io,vmapple" (exact 15 B) ---
static void testT2_ArmIoCompatible() {
    const char *kName = "T2_P0-2_IODeviceTree_arm_io_compatible";
    if (!shouldRun(kName)) return;
    io_registry_entry_t entry = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/arm-io");
    bool ok = false;
    char detail[256] = "entry=0";
    if (entry != IO_OBJECT_NULL) {
        CFTypeRef prop = IORegistryEntryCreateCFProperty(entry, CFSTR("compatible"), kCFAllocatorDefault, 0);
        if (prop && CFGetTypeID(prop) == CFDataGetTypeID()) {
            CFDataRef data = (CFDataRef)prop;
            CFIndex len = CFDataGetLength(data);
            const uint8_t *bytes = CFDataGetBytePtr(data);
            static const char kWant[15] = "arm-io,vmapple";
            ok = (len == 15 && memcmp(bytes, kWant, 15) == 0);
            snprintf(detail, sizeof(detail), "len=%ld str='%.*s'",
                     (long)len, (int)(len > 0 ? len - 1 : 0), (const char *)bytes);
        }
        if (prop) CFRelease(prop);
        IOObjectRelease(entry);
    }
    reportCase(kName, ok, detail);
}

// --- T3: P0-3 VTCompressionSession supported properties & set/copy roundtrip ---
static void testT3_EncoderProperties() {
    const char *kName = "T3_P0-3_VTProperties_esup_eset_ecop";
    if (!shouldRun(kName)) return;
    NSDictionary *spec = @{
        (id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @YES,
    };
    VTCompressionSessionRef sess = NULL;
    OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, 640, 480, kCMVideoCodecType_H264,
                                             (__bridge CFDictionaryRef)spec, NULL, NULL, NULL, NULL, &sess);
    if (st != noErr || !sess) {
        reportCase(kName, false, "Create=" + std::to_string(st));
        return;
    }

    CFDictionaryRef sup = NULL;
    OSStatus stSup = VTSessionCopySupportedPropertyDictionary(sess, &sup);
    const char *reqSupKeys[] = {
        "UsingHardwareAcceleratedVideoEncoder",
        "AllowTemporalCompression",
        "AllowFrameReordering",
        "AllowOpenGOP",
        "RealTime",
        "EnableLowLatencyRateControl",
        "AverageBitRate",
        "ConstantBitRate",
        "ExpectedFrameRate",
        "MaxKeyFrameInterval",
        "MaxKeyFrameIntervalDuration",
        "MinAllowedFrameQP",
        "MaxAllowedFrameQP",
        "Quality",
        "ProfileLevel",
        "H264EntropyMode",
        "FieldCount",
        "OutputBitDepth",
        "Priority",
        "MaxEncoderPixelRate",
        "NumberOfCores",
        "DPBRequirements",
    };
    int supMissing = 0;
    std::string missingList;
    if (stSup == noErr && sup) {
        NSDictionary *sd = (__bridge NSDictionary *)sup;
        for (const char *k : reqSupKeys) {
            if (!sd[[NSString stringWithUTF8String:k]]) {
                supMissing++;
                if (!missingList.empty()) missingList += ",";
                missingList += k;
            }
        }
        CFRelease(sup);
    } else {
        supMissing = 99;
    }

    int rwFails = 0;
    auto checkBool = [&](CFStringRef key, BOOL val) {
        if (VTSessionSetProperty(sess, key, val ? kCFBooleanTrue : kCFBooleanFalse) != noErr) { rwFails++; return; }
        CFTypeRef out = NULL;
        if (VTSessionCopyProperty(sess, key, kCFAllocatorDefault, &out) != noErr || !out) { rwFails++; return; }
        BOOL got = (CFGetTypeID(out) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)out));
        CFRelease(out);
        if (got != val) rwFails++;
    };
    auto checkInt = [&](CFStringRef key, int64_t val) {
        if (VTSessionSetProperty(sess, key, (__bridge CFTypeRef)@(val)) != noErr) { rwFails++; return; }
        CFTypeRef out = NULL;
        if (VTSessionCopyProperty(sess, key, kCFAllocatorDefault, &out) != noErr || !out) { rwFails++; return; }
        int64_t got = [(__bridge NSNumber *)out longLongValue];
        CFRelease(out);
        if (got != val) rwFails++;
    };
    auto checkROIntPos = [&](CFStringRef key) {
        CFTypeRef out = NULL;
        if (VTSessionCopyProperty(sess, key, kCFAllocatorDefault, &out) != noErr || !out) { rwFails++; return; }
        int64_t got = [(__bridge NSNumber *)out longLongValue];
        CFRelease(out);
        if (got <= 0) rwFails++;
    };

    checkBool(kVTCompressionPropertyKey_AllowTemporalCompression, YES);
    checkBool(kVTCompressionPropertyKey_RealTime, YES);
    checkBool(kVTCompressionPropertyKey_AllowFrameReordering, NO);
    checkBool(CFSTR("EnableLowLatencyRateControl"), YES);
    checkInt(kVTCompressionPropertyKey_AverageBitRate, 3500000);
    checkInt(kVTCompressionPropertyKey_ExpectedFrameRate, 30);
    checkInt(kVTCompressionPropertyKey_MaxKeyFrameInterval, 60);
    checkInt(CFSTR("MinAllowedFrameQP"), 12);
    checkInt(CFSTR("MaxAllowedFrameQP"), 42);
    checkInt(CFSTR("Priority"), 50);
    checkROIntPos(CFSTR("FieldCount"));
    checkROIntPos(CFSTR("OutputBitDepth"));
    checkROIntPos(CFSTR("MaxEncoderPixelRate"));
    checkROIntPos(CFSTR("NumberOfCores"));

    CFBooleanRef hw = NULL;
    BOOL isHW = (VTSessionCopyProperty(sess, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                       kCFAllocatorDefault, &hw) == noErr && hw && CFBooleanGetValue(hw));
    if (hw) CFRelease(hw);

    VTCompressionSessionInvalidate(sess);
    CFRelease(sess);

    char buf[512];
    snprintf(buf, sizeof(buf), "supMissing=%d[%s] rwFails=%d usingHW=%d",
             supMissing, missingList.c_str(), rwFails, isHW ? 1 : 0);
    reportCase(kName, supMissing == 0 && rwFails == 0 && isHW, buf);
}

// --- T4: P0-4 VideoToolbox LowLatency Encode + Decode Roundtrip ---
typedef struct {
    int encGood;
    int encBad;
    int decGood;
    int decBad;
    int nonBlankDec;
    int hasCfgAtom;
    size_t totalBytes;
    VTDecompressionSessionRef decSess;
} RtCtx;

static void rtDecCb(void *ref, void *src, OSStatus st, VTDecodeInfoFlags fl,
                    CVImageBufferRef img, CMTime pts, CMTime dur) {
    (void)src; (void)fl; (void)pts; (void)dur;
    RtCtx *c = (RtCtx *)ref;
    if (st == noErr && img) {
        c->decGood++;
        CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        uint8_t *y = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(img, 0));
        size_t w = CVPixelBufferGetWidthOfPlane(img, 0);
        size_t h = CVPixelBufferGetHeightOfPlane(img, 0);
        size_t stride = CVPixelBufferGetBytesPerRowOfPlane(img, 0);
        uint64_t sum = 0;
        if (y && w > 0 && h > 0) {
            for (size_t r = 0; r < h; r += 16)
                for (size_t x = 0; x < w; x += 16) sum += y[r * stride + x];
        }
        CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        if (sum > 0) c->nonBlankDec++;
    } else {
        c->decBad++;
    }
}

static void rtEncCb(void *ref, void *src, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb) {
    (void)src;
    RtCtx *c = (RtCtx *)ref;
    size_t bytes = 0;
    if (sb) {
        CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
        if (bb) bytes = CMBlockBufferGetDataLength(bb);
    }
    if (st == noErr && sb && !(fl & kVTEncodeInfo_FrameDropped) && bytes > 0) {
        c->encGood++;
        c->totalBytes += bytes;
        CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
        if (fd) {
            NSDictionary *ext = (__bridge NSDictionary *)CMFormatDescriptionGetExtension(
                fd, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
            if (ext[@"avcC"] || ext[@"hvcC"]) c->hasCfgAtom = 1;
            if (!c->decSess) {
                VTDecompressionOutputCallbackRecord cb = {rtDecCb, c};
                VTDecompressionSessionCreate(kCFAllocatorDefault, fd, NULL, NULL, &cb, &c->decSess);
            }
        }
        if (c->decSess) {
            VTDecodeInfoFlags df = 0;
            if (VTDecompressionSessionDecodeFrame(c->decSess, sb, 0, NULL, &df) != noErr) c->decBad++;
        }
    } else {
        c->encBad++;
    }
}

static CVPixelBufferRef makeFrame(int w, int h, int idx, OSType fmt) {
    NSDictionary *attrs = @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{} };
    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferCreate(kCFAllocatorDefault, w, h, fmt, (__bridge CFDictionaryRef)attrs, &pb) != kCVReturnSuccess || !pb)
        return NULL;
    CVPixelBufferLockBaseAddress(pb, 0);
    if (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        uint8_t *y = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        for (int r = 0; r < h; ++r)
            for (int x = 0; x < w; ++x) y[r * ys + x] = (uint8_t)(24 + ((r + x + idx * 19) % 200));
        uint8_t *uv = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        size_t uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        for (int r = 0; r < h / 2; ++r) memset(uv + r * uvs, 128, w);
    } else {
        uint8_t *bgra = static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(pb));
        size_t stride = CVPixelBufferGetBytesPerRow(pb);
        for (int r = 0; r < h; ++r) memset(bgra + r * stride, (uint8_t)(40 + idx * 15), w * 4);
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

static void runVideoRoundtrip(const char *caseName, CMVideoCodecType codec, BOOL lowLatency, int w, int h, int count) {
    if (!shouldRun(caseName)) return;
    NSMutableDictionary *spec = [@{
        (id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @YES,
    } mutableCopy];
    if (lowLatency) spec[(id)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = @YES;

    RtCtx ctx = {};
    VTCompressionSessionRef sess = NULL;
    OSStatus stCreate = VTCompressionSessionCreate(kCFAllocatorDefault, w, h, codec,
                                                   (__bridge CFDictionaryRef)spec, NULL, NULL, rtEncCb, &ctx, &sess);
    if (stCreate != noErr || !sess) {
        reportCase(caseName, false, "Create=" + std::to_string(stCreate));
        return;
    }
    CFStringRef encID = NULL;
    VTSessionCopyProperty(sess, CFSTR("EncoderID"), kCFAllocatorDefault, &encID);

    VTSessionSetProperty(sess, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_AllowTemporalCompression, kCFBooleanTrue);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(3000000));
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(30));
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@(60));
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, (__bridge CFTypeRef)@(2.0));
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_ProfileLevel,
                         codec == kCMVideoCodecType_HEVC ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel);
    OSStatus stPrep = VTCompressionSessionPrepareToEncodeFrames(sess);

    for (int i = 0; i < count; ++i) {
        CVPixelBufferRef pb = makeFrame(w, h, i, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        NSDictionary *fp = (i == count / 2) ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame : @YES} : nil;
        VTEncodeInfoFlags info = 0;
        VTCompressionSessionEncodeFrame(sess, pb, CMTimeMake(i, 30), CMTimeMake(1, 30),
                                        (__bridge CFDictionaryRef)fp, NULL, &info);
        CVPixelBufferRelease(pb);
        usleep(16000);
    }
    VTCompressionSessionCompleteFrames(sess, kCMTimeInvalid);
    if (ctx.decSess) {
        VTDecompressionSessionWaitForAsynchronousFrames(ctx.decSess);
        VTDecompressionSessionInvalidate(ctx.decSess);
        CFRelease(ctx.decSess);
    }
    VTCompressionSessionInvalidate(sess);
    CFRelease(sess);

    char buf[512];
    snprintf(buf, sizeof(buf), "encID=%s prep=%d enc=%d/%d(bad=%d) dec=%d/%d(nonBlank=%d,bad=%d) cfg=%d bytes=%zu",
             encID ? [(__bridge NSString *)encID UTF8String] : "(nil)",
             (int)stPrep, ctx.encGood, count, ctx.encBad,
             ctx.decGood, count, ctx.nonBlankDec, ctx.decBad, ctx.hasCfgAtom, ctx.totalBytes);
    if (encID) CFRelease(encID);
    bool ok = (stCreate == noErr && stPrep == noErr &&
               ctx.encGood == count && ctx.encBad == 0 &&
               ctx.decGood == count && ctx.decBad == 0 &&
               ctx.nonBlankDec == count && ctx.hasCfgAtom == 1 && ctx.totalBytes > 0);
    reportCase(caseName, ok, buf);
}

// --- T5: P1-1 CoreAudio Mic + startIO restart + AVAudioConverter Opus ---
static void testT5_AudioAndOpus() {
    const char *kName = "T5_P1-1_CoreAudio_Mic_Restart_And_Opus";
    if (!shouldRun(kName)) return;
    AudioObjectPropertyAddress devAddr = {
        kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
    };
    UInt32 dataSize = 0;
    AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &devAddr, 0, NULL, &dataSize);
    uint32_t devCount = dataSize / sizeof(AudioDeviceID);
    AudioDeviceID devs[32] = {};
    if (devCount > 32) devCount = 32;
    dataSize = devCount * sizeof(AudioDeviceID);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &devAddr, 0, NULL, &dataSize, devs);

    bool foundMic = false;
    double micRate = 0.0;
    for (uint32_t i = 0; i < devCount; ++i) {
        CFStringRef name = NULL;
        UInt32 ns = sizeof(name);
        AudioObjectPropertyAddress nAddr = {kAudioDevicePropertyDeviceNameCFString, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        if (AudioObjectGetPropertyData(devs[i], &nAddr, 0, NULL, &ns, &name) == noErr && name) {
            AudioObjectPropertyAddress inAddr = {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain};
            UInt32 inSz = 0;
            AudioObjectGetPropertyDataSize(devs[i], &inAddr, 0, NULL, &inSz);
            if (inSz > 0 && [(__bridge NSString *)name containsString:@"Mic"]) {
                foundMic = true;
                Float64 sr = 0;
                UInt32 srs = sizeof(sr);
                AudioObjectPropertyAddress srAddr = {kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain};
                AudioObjectGetPropertyData(devs[i], &srAddr, 0, NULL, &srs, &sr);
                micRate = sr;
            }
            CFRelease(name);
        }
    }

    // Two start/stop cycles to exercise Opd2515AudioDevice::startIO() stale buffer flush
    uint64_t cycleFrames[2] = {0, 0};
    bool engineOk = true;
    for (int c = 0; c < 2; ++c) {
        AVAudioEngine *eng = [[AVAudioEngine alloc] init];
        AVAudioInputNode *in = eng.inputNode;
        AVAudioFormat *fmt = [in outputFormatForBus:0];
        __block uint64_t cnt = 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        [in installTapOnBus:0 bufferSize:1024 format:fmt block:^(AVAudioPCMBuffer *b, AVAudioTime *w) {
            (void)w;
            cnt += b.frameLength;
        }];
#pragma clang diagnostic pop
        NSError *err = nil;
        if (![eng startAndReturnError:&err]) engineOk = false;
        usleep(400000);
        [in removeTapOnBus:0];
        [eng stop];
        cycleFrames[c] = cnt;
        if (c == 0) usleep(300000);
    }

    // AVAudioConverter 48kHz PCM -> Opus
    AVAudioFormat *pcmFmt = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
                                                             sampleRate:48000 channels:1 interleaved:NO];
    AudioStreamBasicDescription opusAsbd = {};
    opusAsbd.mSampleRate = 48000;
    opusAsbd.mFormatID = kAudioFormatOpus;
    opusAsbd.mChannelsPerFrame = 1;
    opusAsbd.mFramesPerPacket = 960;
    AVAudioFormat *opusFmt = [[AVAudioFormat alloc] initWithStreamDescription:&opusAsbd];
    AVAudioConverter *conv = [[AVAudioConverter alloc] initFromFormat:pcmFmt toFormat:opusFmt];
    AVAudioPCMBuffer *inBuf = [[AVAudioPCMBuffer alloc] initWithPCMFormat:pcmFmt frameCapacity:960];
    inBuf.frameLength = 960;
    for (int i = 0; i < 960; ++i) inBuf.floatChannelData[0][i] = sinf(2.0f * (float)M_PI * 440.0f * i / 48000.0f) * 0.25f;
    AVAudioCompressedBuffer *outBuf = [[AVAudioCompressedBuffer alloc] initWithFormat:opusFmt packetCapacity:1 maximumPacketSize:1275];
    __block BOOL fed = NO;
    NSError *convErr = nil;
    AVAudioConverterOutputStatus cst = [conv convertToBuffer:outBuf error:&convErr withInputFromBlock:^AVAudioBuffer *(AVAudioPacketCount p, AVAudioConverterInputStatus *os) {
        (void)p;
        if (!fed) { fed = YES; *os = AVAudioConverterInputStatus_HaveData; return inBuf; }
        *os = AVAudioConverterInputStatus_EndOfStream;
        return nil;
    }];
    bool opusOk = (conv != nil && convErr == nil && cst == AVAudioConverterOutputStatus_HaveData && outBuf.byteLength > 0);

    char buf[256];
    snprintf(buf, sizeof(buf), "mic=%d(%.0fHz) cycles=(%llu,%llu) opusOk=%d(%uB)",
             foundMic ? 1 : 0, micRate, (unsigned long long)cycleFrames[0],
             (unsigned long long)cycleFrames[1], opusOk ? 1 : 0, (unsigned)outBuf.byteLength);
    reportCase(kName, foundMic && engineOk && cycleFrames[0] > 0 && cycleFrames[1] > 0 && opusOk, buf);
}

// --- T6: P1-2 osver-cap process filter (normal vs Skydive vs SkyComputerUseClient) ---
static std::string runOsverChild(const char *execPath) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return "";
    posix_spawn_file_actions_t act;
    posix_spawn_file_actions_init(&act);
    posix_spawn_file_actions_adddup2(&act, pipefd[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&act, pipefd[0]);
    posix_spawn_file_actions_addclose(&act, pipefd[1]);
    char *argv[] = { const_cast<char *>(execPath), const_cast<char *>("--check-osver"), nullptr };
    pid_t pid = 0;
    int rc = posix_spawn(&pid, execPath, &act, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&act);
    close(pipefd[1]);
    std::string out;
    if (rc == 0) {
        char tmp[256];
        ssize_t n;
        while ((n = read(pipefd[0], tmp, sizeof(tmp))) > 0) out.append(tmp, size_t(n));
        int status = 0;
        waitpid(pid, &status, 0);
    }
    close(pipefd[0]);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

static void testT6_OsverCap(const char *selfPath) {
    const char *kName = "T6_P1-2_osver_cap_proc_filter";
    if (!shouldRun(kName)) return;
    std::string normalVer = readSysctlStr("kern.osproductversion");
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *src = [NSString stringWithUTF8String:selfPath];
    auto spawnAs = [&](const char *procName) -> std::string {
        NSString *dst = [NSString stringWithFormat:@"/tmp/%s", procName];
        [fm removeItemAtPath:dst error:nil];
        [fm copyItemAtPath:src toPath:dst error:nil];
        std::string res = runOsverChild(dst.UTF8String);
        [fm removeItemAtPath:dst error:nil];
        return res;
    };
    std::string skyVer = spawnAs("Skydive");
    std::string cuaVer = spawnAs("SkyComputerUseClient");
    std::string wantCap = "sysctl=" + gExpectedCap;
    bool normalOk = (normalVer == gExpectedOsver);
    bool skyCapped = (skyVer.find(wantCap) != std::string::npos);
    bool cuaCapped = (cuaVer.find(wantCap) != std::string::npos);

    char buf[512];
    snprintf(buf, sizeof(buf), "normal=%s | Skydive=[%s] | SkyComputerUseClient=[%s]",
             normalVer.c_str(), skyVer.c_str(), cuaVer.c_str());
    reportCase(kName, normalOk && skyCapped && cuaCapped, buf);
}

// --- T7: Display / HID / Metal / HEVCWithAlpha ---
static void testT7_DisplayMetalMuxa() {
    const char *kName = "T7_Display_HID_Metal_HEVCWithAlpha";
    if (!shouldRun(kName)) return;
    CGDirectDisplayID d = CGMainDisplayID();
    CGRect bounds = CGDisplayBounds(d);
    double rot = CGDisplayRotation(d);
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(d);
    size_t pw = mode ? CGDisplayModeGetPixelWidth(mode) : 0;
    size_t ph = mode ? CGDisplayModeGetPixelHeight(mode) : 0;
    if (mode) CGDisplayModeRelease(mode);
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    IOHIDAccessType hidPost = IOHIDCheckAccess(kIOHIDRequestTypePostEvent);

    __block int muxaGood = 0;
    VTCompressionSessionRef sess = NULL;
    OSStatus stM = VTCompressionSessionCreate(kCFAllocatorDefault, 320, 240, kCMVideoCodecType_HEVCWithAlpha,
                                              NULL, NULL, NULL, NULL, NULL, &sess);
    if (stM == noErr && sess) {
        for (int i = 0; i < 2; ++i) {
            CVPixelBufferRef pb = makeFrame(320, 240, i, kCVPixelFormatType_32BGRA);
            VTCompressionSessionEncodeFrameWithOutputHandler(
                sess, pb, CMTimeMake(i, 30), CMTimeMake(1, 30), NULL, NULL,
                ^(OSStatus s, VTEncodeInfoFlags f, CMSampleBufferRef sb) {
                    if (s == noErr && sb && !(f & kVTEncodeInfo_FrameDropped)) muxaGood++;
                });
            CVPixelBufferRelease(pb);
        }
        VTCompressionSessionCompleteFrames(sess, kCMTimeInvalid);
        VTCompressionSessionInvalidate(sess);
        CFRelease(sess);
    }

    bool ok = (bounds.size.width > 0 && bounds.size.height > 0 && dev != nil && stM == noErr && muxaGood == 2);
    char buf[512];
    snprintf(buf, sizeof(buf), "bounds=(%.0fx%.0f) px=%zux%zu rot=%.1f hidPost=%d metal=%s muxa=%d/2",
             bounds.size.width, bounds.size.height, pw, ph, rot, (int)hidPost,
             dev ? dev.name.UTF8String : "nil", muxaGood);
    reportCase(kName, ok, buf);
}

static double currentRssMb() {
    mach_task_basic_info_data_t info = {};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
        return 0.0;
    }
    return double(info.resident_size) / (1024.0 * 1024.0);
}

// Realistic desktop/app dynamic scene generator (static+cursor -> scroll/drag -> scene cut)
static void fillAppSceneFrame(CVPixelBufferRef pb, int w, int h, int frameIdx, int phase) {
    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *y = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    uint8_t *uv = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    size_t uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

    if (phase == 0) {
        // Static desktop with small blinking status/cursor patch (tests low-motion P-frames)
        for (int r = 0; r < h; ++r) {
            uint8_t bg = (r < 28) ? 44 : 28;
            memset(y + r * ys, bg, size_t(w));
        }
        int bx = (w > 220) ? (w - 200) : 16;
        int bw = (w > 220) ? 160 : (w / 2);
        uint8_t blink = ((frameIdx / 4) & 1) ? 220 : 60;
        for (int r = 4; r < 24 && r < h; ++r) memset(y + r * ys + bx, blink, size_t(bw));
        int cx = 80 + (frameIdx % 12) * 8;
        if (cx + 12 < w) {
            for (int r = 120; r < 148 && r < h; ++r) memset(y + r * ys + cx, 235, 10);
        }
        for (int r = 0; r < h / 2; ++r) memset(uv + r * uvs, 128, size_t(w));
    } else if (phase == 1) {
        // Smooth vertical text scroll + moving window drag (tests motion estimation & sustained VBV)
        int scroll = (frameIdx * 6) % 256;
        int winX = (frameIdx * 9) % (w > 320 ? (w - 300) : 1);
        int winY = (frameIdx * 5) % (h > 220 ? (h - 200) : 1);
        for (int r = 0; r < h; ++r) {
            uint8_t base = ((r + scroll) % 24 < 3) ? 185 : 36;
            memset(y + r * ys, base, size_t(w));
            if (r >= winY && r < winY + 180 && winX + 280 <= w) {
                uint8_t wv = (r - winY < 24) ? 88 : 210;
                memset(y + r * ys + winX, wv, 280);
            }
        }
        for (int r = 0; r < h / 2; ++r) memset(uv + r * uvs, uint8_t(116 + (r + frameIdx) % 24), size_t(w));
    } else {
        // High-frequency scene cut / UI switch (tests IDR & VBV peak recovery)
        int shift = (frameIdx * 17) & 0xff;
        for (int r = 0; r < h; ++r) {
            uint8_t *row = y + r * ys;
            uint8_t vA = uint8_t(32 + ((r * 3 + shift) % 180));
            uint8_t vB = uint8_t(220 - ((r * 3 + shift) % 160));
            for (int x = 0; x < w; x += 16) {
                int len = (x + 16 <= w) ? 16 : (w - x);
                memset(row + x, (((x >> 4) + (r >> 4) + frameIdx) & 1) ? vA : vB, size_t(len));
            }
        }
        for (int r = 0; r < h / 2; ++r) memset(uv + r * uvs, uint8_t(100 + ((frameIdx * 11) % 56)), size_t(w));
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
}

// --- Concurrent Audio Voice-Call Soak Worker (S2) ---
struct AudioSoakStats {
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> pcmFrames{0};
    std::atomic<uint64_t> opusPackets{0};
    std::atomic<uint64_t> opusErrors{0};
    std::atomic<uint64_t> restarts{0};
    std::atomic<uint64_t> startFails{0};
    std::atomic<double> maxGapMs{0.0};
};

static void runAudioSoakThread(AudioSoakStats *st, int soakSec) {
    @autoreleasepool {
        AVAudioFormat *pcmFmt = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
                                                                 sampleRate:48000 channels:1 interleaved:NO];
        AudioStreamBasicDescription opusAsbd = {};
        opusAsbd.mSampleRate = 48000;
        opusAsbd.mFormatID = kAudioFormatOpus;
        opusAsbd.mChannelsPerFrame = 1;
        opusAsbd.mFramesPerPacket = 960;
        AVAudioFormat *opusFmt = [[AVAudioFormat alloc] initWithStreamDescription:&opusAsbd];
        AVAudioConverter *conv = [[AVAudioConverter alloc] initFromFormat:pcmFmt toFormat:opusFmt];
        AVAudioPCMBuffer *chunk = [[AVAudioPCMBuffer alloc] initWithPCMFormat:pcmFmt frameCapacity:960];
        AVAudioCompressedBuffer *outBuf = [[AVAudioCompressedBuffer alloc] initWithFormat:opusFmt packetCapacity:1 maximumPacketSize:1275];

        struct AudioTapState {
            std::mutex accMu;
            std::vector<float> accum;
            std::atomic<int64_t> lastTapNs{0};
        };
        AudioTapState tapState;
        tapState.accum.reserve(4096);
        AudioTapState *tap = &tapState;

        const int restartPeriodSec = (soakSec >= 20) ? 15 : 0;
        auto startAll = std::chrono::steady_clock::now();

        while (!st->stop.load(std::memory_order_acquire)) {
            AVAudioEngine *eng = [[AVAudioEngine alloc] init];
            AVAudioInputNode *in = eng.inputNode;
            AVAudioFormat *tapFmt = [in outputFormatForBus:0];
            tap->lastTapNs.store(0, std::memory_order_relaxed);
            const auto segStart = std::chrono::steady_clock::now();

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            [in installTapOnBus:0 bufferSize:1024 format:tapFmt block:^(AVAudioPCMBuffer *b, AVAudioTime *w) {
                (void)w;
                auto nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                int64_t prev = tap->lastTapNs.exchange(nowNs, std::memory_order_relaxed);
                if (prev > 0) {
                    double gapMs = double(nowNs - prev) / 1e6;
                    double curMax = st->maxGapMs.load(std::memory_order_relaxed);
                    while (gapMs > curMax && !st->maxGapMs.compare_exchange_weak(curMax, gapMs)) {}
                }
                AVAudioFrameCount n = b.frameLength;
                st->pcmFrames.fetch_add(n, std::memory_order_relaxed);
                if (!conv || !b.floatChannelData || b.format.channelCount == 0) return;

                std::lock_guard<std::mutex> lk(tap->accMu);
                const float *src = b.floatChannelData[0];
                tap->accum.insert(tap->accum.end(), src, src + n);
                while (tap->accum.size() >= 960) {
                    chunk.frameLength = 960;
                    memcpy(chunk.floatChannelData[0], tap->accum.data(), 960 * sizeof(float));
                    tap->accum.erase(tap->accum.begin(), tap->accum.begin() + 960);
                    __block BOOL fed = NO;
                    NSError *ce = nil;
                    outBuf.byteLength = 0;
                    AVAudioConverterOutputStatus os = [conv convertToBuffer:outBuf error:&ce withInputFromBlock:^AVAudioBuffer *(AVAudioPacketCount p, AVAudioConverterInputStatus *is) {
                        (void)p;
                        if (!fed) { fed = YES; *is = AVAudioConverterInputStatus_HaveData; return chunk; }
                        *is = AVAudioConverterInputStatus_EndOfStream;
                        return nil;
                    }];
                    if (ce == nil && os == AVAudioConverterOutputStatus_HaveData && outBuf.byteLength > 0) {
                        st->opusPackets.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        st->opusErrors.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }];
#pragma clang diagnostic pop

            NSError *err = nil;
            if (![eng startAndReturnError:&err]) {
                st->startFails.fetch_add(1, std::memory_order_relaxed);
                usleep(200000);
                continue;
            }
            st->restarts.fetch_add(1, std::memory_order_relaxed);

            while (!st->stop.load(std::memory_order_acquire)) {
                usleep(100000);
                if (restartPeriodSec > 0) {
                    double segEl = std::chrono::duration<double>(std::chrono::steady_clock::now() - segStart).count();
                    double totEl = std::chrono::duration<double>(std::chrono::steady_clock::now() - startAll).count();
                    if (segEl >= double(restartPeriodSec) && (double(soakSec) - totEl) > 4.0) {
                        break;  // Simulate mute/unmute or voice reconnect -> exercises startIO() flush
                    }
                }
            }
            [in removeTapOnBus:0];
            [eng stop];
            if (!st->stop.load(std::memory_order_acquire)) usleep(250000);
        }
    }
}

struct SoakEncCtx {
    std::mutex mu;
    int encGood = 0;
    int encBad = 0;
    int decGood = 0;
    int decBad = 0;
    int nonBlankDec = 0;
    int forcedKeyHits = 0;
    size_t totalBytes = 0;
    std::vector<double> latMs;
    VTDecompressionSessionRef decSess = NULL;
};

struct FrameSubmitMeta {
    std::chrono::steady_clock::time_point submitTs;
    bool requestedKey;
};

static void soakDecCb(void *ref, void *src, OSStatus st, VTDecodeInfoFlags fl,
                      CVImageBufferRef img, CMTime pts, CMTime dur) {
    (void)src; (void)fl; (void)pts; (void)dur;
    SoakEncCtx *c = static_cast<SoakEncCtx *>(ref);
    bool nonBlank = false;
    if (st == noErr && img) {
        CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        uint8_t *y = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(img, 0));
        size_t w = CVPixelBufferGetWidthOfPlane(img, 0);
        size_t h = CVPixelBufferGetHeightOfPlane(img, 0);
        size_t stride = CVPixelBufferGetBytesPerRowOfPlane(img, 0);
        uint64_t sum = 0;
        if (y && w > 0 && h > 0) {
            for (size_t r = 0; r < h; r += 32)
                for (size_t x = 0; x < w; x += 32) sum += y[r * stride + x];
        }
        CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        nonBlank = (sum > 0);
    }
    std::lock_guard<std::mutex> lk(c->mu);
    if (st == noErr && img) {
        c->decGood++;
        if (nonBlank) c->nonBlankDec++;
    } else {
        c->decBad++;
    }
}

static void soakEncCb(void *ref, void *src, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb) {
    SoakEncCtx *c = static_cast<SoakEncCtx *>(ref);
    FrameSubmitMeta *meta = static_cast<FrameSubmitMeta *>(src);
    double lat = 0.0;
    bool reqKey = false;
    if (meta) {
        lat = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - meta->submitTs).count();
        reqKey = meta->requestedKey;
        delete meta;
    }
    size_t bytes = 0;
    bool isSync = false;
    if (sb) {
        CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
        if (bb) bytes = CMBlockBufferGetDataLength(bb);
        isSync = true;
        CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
        if (atts && CFArrayGetCount(atts) > 0) {
            CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
            CFBooleanRef ns = (CFBooleanRef)CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync);
            if (ns && CFBooleanGetValue(ns)) isSync = false;
        }
    }
    VTDecompressionSessionRef dec = NULL;
    {
        std::lock_guard<std::mutex> lk(c->mu);
        if (st == noErr && sb && !(fl & kVTEncodeInfo_FrameDropped) && bytes > 0) {
            c->encGood++;
            c->totalBytes += bytes;
            c->latMs.push_back(lat);
            if (reqKey && isSync) c->forcedKeyHits++;
            if (!c->decSess) {
                CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
                if (fd) {
                    VTDecompressionOutputCallbackRecord cb = {soakDecCb, c};
                    VTDecompressionSessionCreate(kCFAllocatorDefault, fd, NULL, NULL, &cb, &c->decSess);
                }
            }
            dec = c->decSess;
        } else {
            c->encBad++;
        }
    }
    if (dec && sb) {
        VTDecodeInfoFlags df = 0;
        if (VTDecompressionSessionDecodeFrame(dec, sb, 0, NULL, &df) != noErr) {
            std::lock_guard<std::mutex> lk(c->mu);
            c->decBad++;
        }
    }
}

static int runAlphaBurst() {
    __block int okCount = 0;
    VTCompressionSessionRef sess = NULL;
    if (VTCompressionSessionCreate(kCFAllocatorDefault, 320, 240, kCMVideoCodecType_HEVCWithAlpha,
                                   NULL, NULL, NULL, NULL, NULL, &sess) != noErr || !sess) return 0;
    for (int i = 0; i < 2; ++i) {
        CVPixelBufferRef pb = makeFrame(320, 240, i, kCVPixelFormatType_32BGRA);
        VTCompressionSessionEncodeFrameWithOutputHandler(
            sess, pb, CMTimeMake(i, 30), CMTimeMake(1, 30), NULL, NULL,
            ^(OSStatus s, VTEncodeInfoFlags f, CMSampleBufferRef sb) {
                if (s == noErr && sb && !(f & kVTEncodeInfo_FrameDropped)) okCount++;
            });
        CVPixelBufferRelease(pb);
    }
    VTCompressionSessionCompleteFrames(sess, kCMTimeInvalid);
    VTCompressionSessionInvalidate(sess);
    CFRelease(sess);
    return okCount;
}

static void runLongApplicationSoak(int soakSec, int targetFps) {
    if (soakSec <= 0) return;
    if (targetFps < 5) targetFps = 5;
    if (targetFps > 60) targetFps = 60;

    printf("=== STARTING LONG-RUNNING APPLICATION SOAK (%ds @ %dfps) ===\n", soakSec, targetFps);
    fflush(stdout);

    // Start concurrent S2 Voice-Call Mic + Opus worker
    AudioSoakStats audioStats;
    std::thread audioThread(runAudioSoakThread, &audioStats, soakSec);

    struct SegPlan { CMVideoCodecType codec; const char *name; int w; int h; };
    const SegPlan plans[4] = {
        {kCMVideoCodecType_H264, "H264_LL_1260x840", 1260, 840},
        {kCMVideoCodecType_HEVC, "HEVC_LL_1260x840", 1260, 840},
        {kCMVideoCodecType_H264, "H264_LL_640x480",  640,  480},
        {kCMVideoCodecType_HEVC, "HEVC_LL_1920x1080", 1920, 1080},
    };
    const int bitrates[4] = {3000000, 1200000, 800000, 5000000};

    const auto soakStart = std::chrono::steady_clock::now();
    const int segDurationSec = (soakSec >= 30) ? 15 : soakSec;

    uint64_t totalEncGood = 0, totalEncBad = 0, totalDecGood = 0, totalDecBad = 0, totalNonBlank = 0;
    uint64_t totalForcedKeysReq = 0, totalForcedKeysHit = 0, totalBytes = 0;
    int sessionsCycled = 0, sessionCreateFails = 0, dynamicPropFails = 0;
    int alphaBurstsRun = 0, alphaBurstGood = 0;
    std::vector<double> allLatMs;
    allLatMs.reserve(size_t(soakSec * targetFps + 64));

    double rssWarmupMb = 0.0;
    double rssEndMb = 0.0;
    const double framePeriodUs = 1e6 / double(targetFps);

    for (int segIdx = 0; ; ++segIdx) {
        double elapsedNow = std::chrono::duration<double>(std::chrono::steady_clock::now() - soakStart).count();
        if (elapsedNow >= double(soakSec)) break;
        double segTarget = std::min(double(segDurationSec), double(soakSec) - elapsedNow);
        if (segTarget < 1.0 && segIdx > 0) break;

        const SegPlan &pl = plans[segIdx % 4];
        SoakEncCtx ctx;
        NSDictionary *spec = @{
            (id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @YES,
            (id)kVTVideoEncoderSpecification_EnableLowLatencyRateControl : @YES,
        };
        VTCompressionSessionRef sess = NULL;
        OSStatus stC = VTCompressionSessionCreate(kCFAllocatorDefault, pl.w, pl.h, pl.codec,
                                                  (__bridge CFDictionaryRef)spec, NULL, NULL,
                                                  soakEncCb, &ctx, &sess);
        if (stC != noErr || !sess) {
            sessionCreateFails++;
            usleep(500000);
            continue;
        }
        sessionsCycled++;
        VTSessionSetProperty(sess, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        VTSessionSetProperty(sess, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
        VTSessionSetProperty(sess, kVTCompressionPropertyKey_AllowTemporalCompression, kCFBooleanTrue);
        VTSessionSetProperty(sess, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(bitrates[0]));
        VTSessionSetProperty(sess, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(targetFps));
        VTSessionSetProperty(sess, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@(targetFps * 2));
        VTSessionSetProperty(sess, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, (__bridge CFTypeRef)@(2.0));
        VTSessionSetProperty(sess, kVTCompressionPropertyKey_ProfileLevel,
                             pl.codec == kCMVideoCodecType_HEVC ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel);
        if (VTCompressionSessionPrepareToEncodeFrames(sess) != noErr) sessionCreateFails++;

        CVPixelBufferPoolRef pool = NULL;
        NSDictionary *pbAttrs = @{
            (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
            (id)kCVPixelBufferWidthKey : @(pl.w),
            (id)kCVPixelBufferHeightKey : @(pl.h),
            (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
        };
        CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, (__bridge CFDictionaryRef)pbAttrs, &pool);

        const auto segStart = std::chrono::steady_clock::now();
        int fIdx = 0;
        int lastBrStep = -1;
        while (true) {
            auto frameStart = std::chrono::steady_clock::now();
            double segEl = std::chrono::duration<double>(frameStart - segStart).count();
            if (segEl >= segTarget) break;

            // Dynamic WebRTC GCC bitrate + QP adaptation every 5s
            int brStep = int(segEl / 5.0) % 4;
            if (brStep != lastBrStep) {
                lastBrStep = brStep;
                if (VTSessionSetProperty(sess, kVTCompressionPropertyKey_AverageBitRate,
                                         (__bridge CFTypeRef)@(bitrates[brStep])) != noErr) {
                    dynamicPropFails++;
                }
                int minQp = 10 + brStep * 2;
                int maxQp = 42 - brStep * 2;
                VTSessionSetProperty(sess, CFSTR("MinAllowedFrameQP"), (__bridge CFTypeRef)@(minQp));
                VTSessionSetProperty(sess, CFSTR("MaxAllowedFrameQP"), (__bridge CFTypeRef)@(maxQp));
            }

            CVPixelBufferRef pb = NULL;
            if (!pool || CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) != kCVReturnSuccess || !pb) {
                pb = makeFrame(pl.w, pl.h, fIdx, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
            }
            if (!pb) { totalEncBad++; break; }
            int phase = int(segEl / 3.0) % 3;
            fillAppSceneFrame(pb, pl.w, pl.h, fIdx, phase);

            bool wantKey = (fIdx > 0 && (fIdx % 45) == 0);
            if (wantKey) totalForcedKeysReq++;
            NSDictionary *fp = wantKey ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame : @YES} : nil;
            auto *meta = new FrameSubmitMeta{std::chrono::steady_clock::now(), wantKey};
            VTEncodeInfoFlags info = 0;
            OSStatus er = VTCompressionSessionEncodeFrame(
                sess, pb, CMTimeMake(fIdx, targetFps), CMTimeMake(1, targetFps),
                (__bridge CFDictionaryRef)fp, meta, &info);
            CVPixelBufferRelease(pb);
            if (er != noErr) {
                delete meta;
                std::lock_guard<std::mutex> lk(ctx.mu);
                ctx.encBad++;
            }
            fIdx++;

            double spentUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - frameStart).count();
            if (spentUs < framePeriodUs) usleep(useconds_t(framePeriodUs - spentUs));
        }

        VTCompressionSessionCompleteFrames(sess, kCMTimeInvalid);
        if (ctx.decSess) {
            VTDecompressionSessionWaitForAsynchronousFrames(ctx.decSess);
            VTDecompressionSessionInvalidate(ctx.decSess);
            CFRelease(ctx.decSess);
            ctx.decSess = NULL;
        }
        VTCompressionSessionInvalidate(sess);
        CFRelease(sess);
        if (pool) { CVPixelBufferPoolFlush(pool, kCVPixelBufferPoolFlushExcessBuffers); CVPixelBufferPoolRelease(pool); }

        // Segment-boundary HEVCWithAlpha (muxa) burst (simulates CUA/overlay screenshot burst)
        alphaBurstsRun++;
        alphaBurstGood += runAlphaBurst();

        totalEncGood += uint64_t(ctx.encGood);
        totalEncBad += uint64_t(ctx.encBad);
        totalDecGood += uint64_t(ctx.decGood);
        totalDecBad += uint64_t(ctx.decBad);
        totalNonBlank += uint64_t(ctx.nonBlankDec);
        totalForcedKeysHit += uint64_t(ctx.forcedKeyHits);
        totalBytes += ctx.totalBytes;
        allLatMs.insert(allLatMs.end(), ctx.latMs.begin(), ctx.latMs.end());

        double curRss = currentRssMb();
        if (segIdx == 0) rssWarmupMb = curRss;
        rssEndMb = curRss;
        double elTotal = std::chrono::duration<double>(std::chrono::steady_clock::now() - soakStart).count();
        printf("[SOAK-PROGRESS] t=%.1fs/%ds seg=%d(%s) enc=%llu(bad=%llu) dec=%llu(bad=%llu) opus=%llu rss=%.1fMB\n",
               elTotal, soakSec, segIdx, pl.name,
               (unsigned long long)totalEncGood, (unsigned long long)totalEncBad,
               (unsigned long long)totalDecGood, (unsigned long long)totalDecBad,
               (unsigned long long)audioStats.opusPackets.load(std::memory_order_relaxed),
               curRss);
        fflush(stdout);
    }

    audioStats.stop.store(true, std::memory_order_release);
    audioThread.join();

    double totalEl = std::chrono::duration<double>(std::chrono::steady_clock::now() - soakStart).count();
    double effFps = (totalEl > 0.1) ? double(totalEncGood) / totalEl : 0.0;
    double p50 = 0.0, p95 = 0.0, p99 = 0.0;
    if (!allLatMs.empty()) {
        std::sort(allLatMs.begin(), allLatMs.end());
        auto pct = [&](double q) -> double {
            size_t idx = size_t(q * double(allLatMs.size() - 1));
            return allLatMs[idx];
        };
        p50 = pct(0.50);
        p95 = pct(0.95);
        p99 = pct(0.99);
    }
    double rssGrowthMb = (rssWarmupMb > 0.0) ? (rssEndMb - rssWarmupMb) : 0.0;

    char s1Buf[512];
    snprintf(s1Buf, sizeof(s1Buf),
             "dur=%.1fs enc=%llu(bad=%llu) dec=%llu(nonBlank=%llu,bad=%llu) fps=%.1f lat_ms=(p50=%.1f,p95=%.1f,p99=%.1f) pli=%llu/%llu dynPropFails=%d rss=(%.1f->%.1fMB,d=%+.1fMB) bytes=%llu",
             totalEl,
             (unsigned long long)totalEncGood, (unsigned long long)totalEncBad,
             (unsigned long long)totalDecGood, (unsigned long long)totalNonBlank, (unsigned long long)totalDecBad,
             effFps, p50, p95, p99,
             (unsigned long long)totalForcedKeysHit, (unsigned long long)totalForcedKeysReq,
             dynamicPropFails, rssWarmupMb, rssEndMb, rssGrowthMb,
             (unsigned long long)totalBytes);
    bool s1Ok = (totalEncGood > 0 && totalEncBad == 0 &&
                 totalDecGood == totalEncGood && totalDecBad == 0 &&
                 totalNonBlank == totalDecGood &&
                 dynamicPropFails == 0 && rssGrowthMb <= 64.0 &&
                 (totalForcedKeysReq == 0 || totalForcedKeysHit == totalForcedKeysReq));
    reportCase("S1_WebRTC_ScreenShare_Soak", s1Ok, s1Buf);

    uint64_t opusPkts = audioStats.opusPackets.load();
    uint64_t opusErrs = audioStats.opusErrors.load();
    uint64_t pcmF = audioStats.pcmFrames.load();
    uint64_t micRestarts = audioStats.restarts.load();
    uint64_t startFails = audioStats.startFails.load();
    double maxGap = audioStats.maxGapMs.load();
    char s2Buf[512];
    snprintf(s2Buf, sizeof(s2Buf),
             "pcmFrames=%llu opusPkts=%llu opusErr=%llu restarts=%llu startFails=%llu maxGapMs=%.1f",
             (unsigned long long)pcmF, (unsigned long long)opusPkts,
             (unsigned long long)opusErrs, (unsigned long long)micRestarts,
             (unsigned long long)startFails, maxGap);
    bool s2Ok = (pcmF > 0 && opusPkts > 0 && opusErrs == 0 && startFails == 0 && maxGap < 2000.0);
    reportCase("S2_Voice_Call_Mic_Opus_Soak", s2Ok, s2Buf);

    char s3Buf[256];
    snprintf(s3Buf, sizeof(s3Buf),
             "sessionsCycled=%d createFails=%d alphaBursts=%d(%d/%d)",
             sessionsCycled, sessionCreateFails, alphaBurstsRun, alphaBurstGood, alphaBurstsRun * 2);
    bool s3Ok = (sessionsCycled > 0 && sessionCreateFails == 0 && alphaBurstGood == alphaBurstsRun * 2);
    reportCase("S3_Codec_Resolution_Alpha_Churn", s3Ok, s3Buf);
}

static void printCaseList() {
    const char *all[] = {
        "T1_P0-1_VTCopyVideoEncoderList",
        "T2_P0-2_IODeviceTree_arm_io_compatible",
        "T3_P0-3_VTProperties_esup_eset_ecop",
        "T4a_P0-4_H264_LL_ON_1260x840",
        "T4b_P0-4_HEVC_LL_ON_1260x840",
        "T4c_P0-4_H264_LL_OFF_640x480",
        "T4d_P0-4_HEVC_LL_OFF_640x480",
        "T5_P1-1_CoreAudio_Mic_Restart_And_Opus",
        "T6_P1-2_osver_cap_proc_filter",
        "T7_Display_HID_Metal_HEVCWithAlpha",
        "S1_WebRTC_ScreenShare_Soak (--soak-sec N)",
        "S2_Voice_Call_Mic_Opus_Soak (--soak-sec N)",
        "S3_Codec_Resolution_Alpha_Churn (--soak-sec N)",
    };
    for (const char *c : all) printf("%s\n", c);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--check-osver") == 0) {
                std::string sv = readSysctlStr("kern.osproductversion");
                NSOperatingSystemVersion ov = [NSProcessInfo processInfo].operatingSystemVersion;
                printf("sysctl=%s ns=%ld.%ld.%ld\n", sv.c_str(),
                       (long)ov.majorVersion, (long)ov.minorVersion, (long)ov.patchVersion);
                return 0;
            }
            if (strcmp(argv[i], "--list") == 0) {
                printCaseList();
                return 0;
            }
            if (strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
                const char *p = argv[++i];
                while (*p) {
                    const char *comma = strchr(p, ',');
                    if (comma) {
                        gFilters.emplace_back(p, size_t(comma - p));
                        p = comma + 1;
                    } else {
                        gFilters.emplace_back(p);
                        break;
                    }
                }
            } else if (strcmp(argv[i], "--expected-osver") == 0 && i + 1 < argc) {
                gExpectedOsver = argv[++i];
            } else if (strcmp(argv[i], "--expected-cap") == 0 && i + 1 < argc) {
                gExpectedCap = argv[++i];
            } else if (strcmp(argv[i], "--soak-sec") == 0 && i + 1 < argc) {
                gSoakSec = atoi(argv[++i]);
            } else if (strcmp(argv[i], "--soak-fps") == 0 && i + 1 < argc) {
                gSoakFps = atoi(argv[++i]);
            } else if (strcmp(argv[i], "--soak-only") == 0) {
                gSoakOnly = true;
            }
        }
        printf("=== OPD2515 macOS API Verification Suite ===\n");
        if (!gSoakOnly) {
            testT1_EncoderList();
            testT2_ArmIoCompatible();
            testT3_EncoderProperties();
            runVideoRoundtrip("T4a_P0-4_H264_LL_ON_1260x840", kCMVideoCodecType_H264, YES, 1260, 840, 15);
            runVideoRoundtrip("T4b_P0-4_HEVC_LL_ON_1260x840", kCMVideoCodecType_HEVC, YES, 1260, 840, 15);
            runVideoRoundtrip("T4c_P0-4_H264_LL_OFF_640x480", kCMVideoCodecType_H264, NO, 640, 480, 6);
            runVideoRoundtrip("T4d_P0-4_HEVC_LL_OFF_640x480", kCMVideoCodecType_HEVC, NO, 640, 480, 6);
            testT5_AudioAndOpus();
            testT6_OsverCap(argv[0]);
            testT7_DisplayMetalMuxa();
        }
        if (gSoakSec > 0) {
            runLongApplicationSoak(gSoakSec, gSoakFps);
        }
        printf("=== SUMMARY: %d passed, %d failed ===\n", gPass, gFail);
        return (gFail == 0 && gPass > 0) ? 0 : 1;
    }
}
