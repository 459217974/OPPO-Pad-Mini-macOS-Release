// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// The host half of VideoToolbox's paravirtualized decoder and encoder, in the guest's own kernel: what a Mac running an Apple
// virtual machine answers, played over the board's stateful V4L2 decoder device (IrisMedia.cpp, the iris VPU). The encoder's half is described where it begins ("The encoder").
// VtParavirt.cpp is the transport (Apple's AppleVideoToolboxParavirtualizationDriver user client) and hands every message
// here. The messages and their parameters are those a loopback of VideoToolbox's own guest and host halves exchanges on macOS 27
// (VtWire.h for the format):
//   decs   the decoder list: one entry per coded format the iris media decoder offers that VideoToolbox can describe (H.264,
//          HEVC). The guest registers each as "paravirtualized:<CMClassImplementationID>" (rating 400, above its software ones).
//   +dec   a decoder instance (,cod the codec type, ,cid the ID): answered with ,err ,ver ,hin.
//   dset dcop dsup   properties: taken; the supported list (dsup) names UsingHardwareAcceleratedVideoDecoder alone, which dcop
//          answers true (esup/ecop: the encoder's, UsingHardwareAcceleratedVideoEncoder).
//   dsta   the session's format (,fds an ImageDescription with avcC or hvcC): a iris media session is opened, its OUTPUT queue set
//          up and streaming; the guest is told the pixel buffers it should allocate (Dpba, 420v of the coded size) before the
//          answer. What the device cannot decode (outside its frame sizes, not 4:2:0) is refused here, and VideoToolbox takes its
//          software decoder instead: refused later, frame by frame, it would not.
//   dfrm   a frame (,frm its ID, ,sbf the sample buffer): its NAL units, from length-prefixed to Annex B (the parameter sets
//          before the first), kept for the worker, which puts it in a free OUTPUT buffer with the frame ID as its timestamp;
//          answered at once, asynchronous (,inf 1). One larger than 2 MiB comes in several messages (VtPieces.h). One that cannot
//          be decoded is handed over with the error (Demt) before it is answered.
//   dfin   answered by the worker once the frames given so far are handed over (at most two seconds later): a codec keeps
//          frames back (the codec holds even a lone IDR), so the decoder is drained (V4L2_DEC_CMD_STOP, until a LAST buffer
//          or EOS) and started again (V4L2_DEC_CMD_START); dinv tears the V4L2 session down; -dec forgets the instance.
// Nothing here waits, on the guest's thread, for anything the guest must answer first: VideoToolboxParavirtualizationSupport
// holds its lock across the whole send (selector 3), so a wait there for a Dbuf reply the guest cannot send would hang both.
// The session's worker thread takes the device's events: SOURCE_CHANGE sets the CAPTURE queue up (G_FMT, REQBUFS MMAP, every
// buffer queued, STREAMON); each decoded CAPTURE buffer asks the guest for a pixel buffer (Dbuf, the host's request; the guest's
// reply carries the pixel buffer's UUID and its IOSurface), copies the NV12 into that IOSurface, hands it over (Demt) and queues
// the CAPTURE buffer again.
//
// The IOSurface arrives as an ID. An IOSurfaceRootUserClient the kernel opens for the guest process looks it up (the process's
// own refuses surfaces it already holds; an IOUserClient2022's 2022 externalMethod; selector 4, IOSurface.framework's
// IOSurfaceClientLookup: a 0xc68-byte lock result whose fields IOSurfaceClientGet* read, at the client object's offsets less
// 0x70), which maps it into that process and reports where and how its planes lie; the copy goes through that mapping. The
// client is the session's: a lookup of a surface it already holds is refused, and the guest's pool hands the same few surfaces
// out again and again, so what each lookup found is kept by surface ID (the client's reference keeps the surface, and so its
// ID, alive), and closing the client at the session's end gives every reference and mapping back. A frame to encode is the app's
// surface, handed to the codec process over XPC: IOSurfaceRoot lets a client look a surface up only when the client's task made
// it, it is global, or the client knows it already, so it goes as IOSurfaceLookupFromMachPort does, through a send right made by
// the process's own client (which knows it; found by its IOUserClientCreator) and looked up by the kernel's (selectors 0x23,
// 0x22); the right is dropped from the process's space at once.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSString.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/vm_region.h>
#include <stdarg.h>
#include "VtWire.h"
#include "VtEncode.h"
#include "VtLost.h"
#include "VtPieces.h"
#include "VtReplies.h"
#include "VtRoom.h"
#include "VtSurface.h"
#include "IrisMedia.h"
#include "VtKeep.h"
#include "QcomIrisAv1.h"
#include "QcomIrisColor.h"
#include <pexpert/pexpert.h>

using namespace vtwire;

extern "C" {

int proc_selfpid(void);
ipc_space_t get_task_ipcspace(task_t task);
vm_map_t get_task_map(task_t task);
// osfmk/vm/vm_map_internal.h, where the addresses are vm_map_offset_ut and vm_map_size_ut: a struct of the one value.
kern_return_t vm_map_region_recurse_64(vm_map_t map, uint64_t *address, uint64_t *size, natural_t *depth,
                                       vm_region_submap_info_64_t info, mach_msg_type_number_t *count);
extern unsigned int memorystatus_vm_pressure_level;   // bsd/kern/kern_memorystatus_notify.c: vm_pressure_level_t, 0 normal
kern_return_t mach_port_deallocate(ipc_space_t space, mach_port_name_t name);

// For the boot log: sessions made, frames given, frames emitted, errors; the last error's stage and value.
volatile uint32_t vt_host_sessions, vt_host_frames_in, vt_host_frames_out, vt_host_errors;
volatile uint32_t vt_host_frames_dropped;   // handed over as dropped (frame thinning), no pixels
volatile uint32_t vt_host_frames_skipped;   // of those, never given to the device (a temporal layer above the kept ones)
volatile uint32_t vt_host_frames_joined;    // given in several messages (VtPieces.h)
volatile uint32_t vt_host_frames_copied;    // decoded into a buffer of the host's own and copied into the player's by the processor
volatile uint32_t vt_host_error_stage;
// kern.opd2515.vt_enc_props, for the encoder sessions made from then on. VideoToolbox sends esta inside VTCompressionSessionCreate,
// before the app can set a property. 0: the device streams from esta on, and the properties it takes only before that (profile,
// level, frame rate, colours) stay as they were then. 1: it streams from the first frame on, with what the app set. 2: and the frame
// rate and the colours are told again when they change; the firmware ends a session over a property it does not take.
volatile uint32_t vt_host_encoder_props = 2;
// kern.opd2515.vt_size_change. A stream that changes its picture size or bit depth inside it, which VP9 and AV1 do at a key picture
// without a word of the container's. 0: CAPTURE stays as it was set up and the device waits. 1: it is set up again (changeCapture).
volatile uint32_t vt_host_size_change = 1;
// kern.opd2515.vt_lost_frame. After a frame that did not get to the device (no memory, a piece missing, too many waiting) 1: the frames
// kept to start a session again from go, that one being missing among them, and where no frame after it can be decoded right
// (LostFrame) they are dropped up to the next sync sample. 0: only a frame too large for the device lets the kept ones go.
volatile uint32_t vt_host_lost_frame = 0;
// kern.opd2515.vt_keep, `video keep`; from the next picture on. 1: the guest's pool surfaces stay wired and mapped for the device between
// pictures (VtKeep.h), while the system has enough memory; the default. 0: each is made ready for its picture and let go after it.
volatile uint32_t vt_host_keep = 1;
// kern.opd2515.vt_anew, `video anew`. 1: a sync sample after a drain, into a device session still open, gets a new one (beginsAnew); the
// default. 0: the decoder is told to go on in the old one. A jump after a dfin (beginsAnew's `jump`) gets a new one either way.
volatile uint32_t vt_host_anew = 1;
KeepCounts vt_host_kept;
volatile int32_t vt_host_error_value;
volatile uint32_t vt_host_replies, vt_host_unknown, vt_host_last_unknown;
// The host's last diagnostic lines, a ring of 64 (the kernel's message buffer turns over too fast to keep them).
char vt_host_trace[64][112];
volatile uint32_t vt_host_trace_count;
volatile uint32_t qcom_iris_av1_superseded_frames, qcom_iris_av1_timed_out_frames, qcom_iris_av1_restarts;
}

namespace {

void trace(const char *format, ...) __attribute__((format(printf, 1, 2)));
void trace(const char *format, ...) {
    const uint32_t n = __atomic_fetch_add(&vt_host_trace_count, 1, __ATOMIC_RELAXED);
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(vt_host_trace[n % 64], sizeof vt_host_trace[0], format, arguments);
    va_end(arguments);
}

// Every line the host writes to the kernel's message buffer is kept in the ring too: the buffer is gone at a reset, and the
// system log does not hold kernel messages of this kind.
#define IOLog(...) (trace(__VA_ARGS__), IOLog(__VA_ARGS__))

void failed(uint32_t stage, int32_t value) {
    vt_host_errors = vt_host_errors + 1;
    vt_host_error_stage = stage;
    vt_host_error_value = value;
    if (vt_host_errors < 40) IOLog("vt: stage %u failed: %d\n", stage, value);
}

// Hardware H.264/HEVC encoder over iris media encoder (IrisMediaEncoder=1). Default ON; vt-enc=0 disables.
bool encoderOffered() {
    static int offered = -1;
    if (offered < 0) {
        int value = 1;
        PE_parse_boot_argn("vt-enc", &value, sizeof value);
        offered = value != 0;
    }
    return offered != 0;
}
bool vp9Offered() {
    static int offered = -1;
    if (offered < 0) {
        int value = 1;
        PE_parse_boot_argn("vt-vp9", &value, sizeof value);
        offered = value != 0;
    }
    return offered != 0;
}
bool av1Offered() {
    static int offered = -1;
    if (offered < 0) {
        int value = 1;
        PE_parse_boot_argn("vt-av1", &value, sizeof value);
        offered = value != 0;
    }
    return offered != 0;
}

// --- V4L2 over iris media (64-bit Linux layouts) ----------------------------------------------------------------------------
enum : uint32_t {
    IocGFmt = 4, IocSFmt = 5, IocReqbufs = 8, IocQuerybuf = 9, IocQbuf = 15, IocStreamon = 18, IocStreamoff = 19, IocSParm = 22, IocGCtrl = 27,
    IocSCtrl = 28,
    IocSubscribeEvent = 90, IocGSelection = 94, IocDecoderCmd = 96, IocEnumFramesizes = 74,
    TypeCapture = 1, SelectionCompose = 0x100, TypeCaptureMplane = 9, TypeOutputMplane = 10, MemoryMmap = 1, MemoryUserPtr = 2,
    EventEos = 2, EventSourceChange = 5,
    BufFlagLast = 0x00100000, BufFlagError = 0x40,
    CidMinBuffersForCapture = 0x00980927,
    CidBFrames = 0x009909ca, CidGopSize = 0x009909cb, CidBitrateMode = 0x009909ce, CidBitrate = 0x009909cf,
    CidBitratePeak = 0x009909d0, CidHeaderMode = 0x009909d8, CidForceKeyFrame = 0x009909e5, CidPrependSpsPps = 0x009909e8,
    CidH264Entropy = 0x00990a61, CidH264Level = 0x00990a67, CidH264Profile = 0x00990a6b,
    CidHevcProfile = 0x00990b67, CidHevcLevel = 0x00990b68,
    CidSignalColor = 0x0099f001,   // IrisMedia's own: H.273 primaries << 16 | transfer << 8 | matrix, full range bit 25
    CidDecDisplayDelay = 0x00990b8d, CidDecDisplayDelayEnable = 0x00990b8e,   // V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY(_ENABLE)
    DecCmdStart = 0, DecCmdStop = 1,
    MediaEvtError = 0, MediaEvtDqbuf = 1, MediaEvtEvent = 2,
};
struct V4l2Buffer {   // struct v4l2_buffer, then one struct v4l2_plane
    uint32_t index, type, bytesused, flags, field, pad0;
    int64_t sec, usec;
    uint8_t timecode[16];
    uint32_t sequence, memory;
    uint64_t m;
    uint32_t length, reserved2, request_fd, pad1;
    struct { uint32_t bytesused, length; uint64_t m; uint32_t data_offset, reserved[11]; } plane;
};
static_assert(sizeof(V4l2Buffer) == 88 + 64, "v4l2_buffer + v4l2_plane");
struct V4l2Format {   // struct v4l2_format with v4l2_pix_format_mplane
    uint32_t type, pad;
    uint32_t width, height, pixelformat, field, colorspace;
    struct { uint32_t sizeimage, bytesperline; uint16_t reserved[6]; } planes[8];
    uint8_t num_planes, flags, ycbcr, quantization, xfer, reserved[7];
    uint8_t rest[200 - 192];
};
static_assert(sizeof(V4l2Format) == 208, "v4l2_format");

constexpr unsigned OutputBuffers = 4, MaxCaptureBuffers = 32, MaxInputs = 4096;
// CAPTURE buffers queued at once. the reference decoder asks for 12 (MIN_BUFFERS_FOR_CAPTURE) and is given 14, but decodes the aerials with
// 6 queued (5 with layers 0-1; none with 4). Direct, each held a 4K P010 pool surface
// (26.7 MB) of the player's: four sessions' 14 were the aerials' 1.49 GB, killed at its memory limit (11-04 on the reference device).
constexpr unsigned CaptureInFlight = 6;
constexpr unsigned Av1CaptureInFlight = 14;   // with the AV1 switch "capture"
// Asynchronous frames given and not handed over before a dfrm's reply waits (Apple's host: at most 3 in flight).
constexpr unsigned AsyncInFlight = 3;
constexpr uint32_t AsyncDemtMs = 2000;
constexpr uint32_t CloseMs = 2000;   // a dinv waits no longer for the guest to answer its Demts (closeLater)
constexpr uint32_t IdleCloseMs = 1000;   // workerMain: the lock screen's player opens a new session every 3 s or so
constexpr uint32_t FinishMs = 2000;   // a dfin with no frame coming out for this long drops what is left (answerFinish)
// Device sessions held at once (makeRoom). The lock screen's player starts a session for every clip and lets the old ones go
// only much later; each held a 4K decoder on the host (one of the reference decoder's eight) and, copying, 14 CAPTURE buffers of 26.7 MB in
// the guest -- five of them left VideoToolbox no memory for pixel buffers, its Dbuf answers stopped, no session's frames came
// out and none went quiet enough to be closed. A new session closes the least recently fed other
// one with every frame handed over once room is tight and that one has had no frame for EvictIdleMs, or whatever
// its age once there is none (makeRoom); a session closed so starts again at its next sync sample, or from the frames
// since its last (MaxReplay).
// deviceRoom (VtRoom.h) counts macroblocks: with a fixed number of sessions, four small videos kept taking each other's place.
constexpr uint32_t EvictIdleMs = 500;
// A session let go is drained first (its last frames, which the codec keeps for reordering till the stream ends, handed over with
// pixels): for at most EvictDrainMs, and only one with at most EvictFrames still to hand over. The player gives no dfin till much
// later, and these frames kept every session from counting as done: eight open, the aerials' pool surfaces 1.22 GB (11-04).
constexpr uint32_t EvictDrainMs = 500;
// A session given nothing for IdleDrainMs with frames still inside the codec is drained (workerMain): the codec keeps the last
// few back for reordering till more come, and the lock screen's player reads a clip in at once and lets the session go once it
// has what it waited for -- a frame handed over after that ended the session inside the Demt, under the decoder's lock, and its
// VTDecompressionSessionInvalidate took that lock again: os_unfair_lock_recursive_abort (11-04 on the reference device, v6). After the
// drain the device goes on (DEC_CMD_START) from the next frame, a few frames flagged ERROR (handed over dropped).
// IdleDrainMs, EvictDrainMs and MaxBacklog are for display order only (a device without the display delay control: the codec,
// a device without the control): in decode order every frame comes out as soon as decoded and a synchronous player waits for each (dfrm).
constexpr uint32_t IdleDrainMs = 200;
// In decode order the frames inside the codec come out without a drain. A dfin only starts one when none came for this long: after a drain the
// device begins again (DEC_CMD_START), which it does badly (beginsAnew), and a player may wait like that after every few frames.
constexpr uint32_t FinishDrainMs = 200;
constexpr unsigned EvictFrames = 16;
// Frames waiting for an OUTPUT buffer (queueFrame): past MaxBacklog the session is behind (its worker waiting on the guest, the
// device slower than the stream) and sheds one more temporal layer (keptLayer), at most every ShedMs -- never a frame another
// refers to: the aerials' clips have one sync sample, their first frame, and a stretch dropped up to the next one was the rest
// of the clip black (11-04 on the reference device).
constexpr unsigned MaxBacklog = 32;
// The frames since the last sync sample kept to start a session let go again from (queueFrame): the next clip's session, opened
// ahead with its first frame, then let go for a third -- the clip's one sync sample gone with it, the clip was black (11-04).
constexpr unsigned MaxReplay = 16;
constexpr uint32_t MaxReplayBytes = 16 << 20;
constexpr uint32_t ShedMs = 500;
constexpr uint32_t DbufPauseMs = 500;
// vt-max-fps=N selects an explicit delivery limit. Sessions otherwise deliver
// decoded frames at the stream's rate. Reference pictures remain in the decoder.
constexpr unsigned FrameTimes = 256;   // frames given to the device and not yet out: OUTPUT + the codec's delay + CAPTURE   // Qualcomm's AVC decoder asks 21 output slots at 720p
constexpr uint32_t OutputBytes = 2u << 20;   // asked for at S_FMT; the device answers with its own size, 6.75 MiB for H.264 and HEVC up to 4K
constexpr int32_t FrameTooLarge = -12911;    // kVTVideoDecoderMalfunctionErr: a frame larger than the device's OUTPUT buffer

// --- IOSurface, through the guest process's own IOSurfaceRootUserClient ----------------------------------------------------
struct SurfaceView {
    uint64_t base = 0, size = 0;
    uint32_t id = 0, format = 0, planes = 0;
    struct { uint64_t width, height, offset, bytesPerRow; } plane[2] = {};
};
constexpr uint32_t LockResultBytes = 0xc68;

IOService *surfaceRoot() {
    static IOService *root;
    if (!root) {
        // by class: iPadOS names the service IOCoreSurfaceRoot, macOS leaves it the class's name
        OSDictionary *matching = IOService::serviceMatching("IOSurfaceRoot");
        IOService *found = matching ? IOService::waitForMatchingService(matching, 1000000000ULL) : nullptr;
        OSSafeReleaseNULL(matching);
        if (found && !OSCompareAndSwapPtr(nullptr, found, &root)) found->release();
    }
    return root;
}

// An IOSurfaceRootUserClient of the kernel's own for the guest process `task`, as IOSurface.framework opens one (type 0): the
// process's own client already holds the surfaces it made, and answers a lookup of one with kIOReturnBadArgument (the framework
// asks the kernel only for surfaces it does not know), while a second client of the same task looks any of them up.
IOUserClient *openSurfaceClient(task_t task) {
    IOService *root = surfaceRoot();
    if (!root) return nullptr;
    IOUserClient *client = nullptr;
    const IOReturn r = root->newUserClient(task, task, 0, nullptr, &client);
    trace("surface client: %#x %s", r, client ? client->getMetaClass()->getClassName() : "none");
    if (r != kIOReturnSuccess) { OSSafeReleaseNULL(client); return nullptr; }
    return client;
}

// IOSurface.framework's selectors (IOSurfaceRootUserClient, macOS/iPadOS 27).
enum : uint32_t {
    SurfaceRelease = 1, SurfaceLock = 2, SurfaceUnlock = 3, SurfaceLookup = 4, SurfaceIsTiled = 0x17, SurfaceLookupFromPort = 0x22,
    SurfaceCreatePort = 0x23, SurfaceInvalidate = 0x38,
};

IOReturn surfaceMethod(IOUserClient *client, uint32_t selector, const uint64_t *input, uint32_t inputCount, uint64_t *output,
                       uint32_t outputCount, void *structure, uint32_t structureSize,
                       const void *inStructure = nullptr, uint32_t inStructureSize = 0) {
    IOExternalMethodArguments arguments = {};
    arguments.version = kIOExternalMethodArgumentsCurrentVersion;
    arguments.selector = selector;
    arguments.scalarInput = input;
    arguments.scalarInputCount = inputCount;
    arguments.structureInput = inStructure;
    arguments.structureInputSize = inStructureSize;
    arguments.scalarOutput = output;
    arguments.scalarOutputCount = outputCount;
    arguments.structureOutput = structure;
    arguments.structureOutputSize = structureSize;
    // IOSurfaceRootUserClient is an IOUserClient2022, whose legacy externalMethod panics; a client the kernel opened itself has
    // not been through is_io_service_open_extended, which tells callExternalMethod so, hence the 2022 method, directly.
    IOUserClient2022 *client2022 = OSDynamicCast(IOUserClient2022, client);
    return client2022 ? client2022->externalMethod(selector, reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&arguments))
                      : client->callExternalMethod(selector, &arguments);
}

// Whether `client` holds the surface: SurfaceIsTiled answers kIOReturnBadArgument for an ID the client's own table does not have, as
// SurfaceCreatePort does, and a restricted client may call it too. It makes nothing in the client's task.
bool knowsSurface(IOUserClient *client, uint32_t id) {
    const uint64_t input = id;
    uint64_t tiled = 0;
    return surfaceMethod(client, SurfaceIsTiled, &input, 1, &tiled, 1, nullptr, 0) == kIOReturnSuccess;
}

// Who holds a surface: the clients the process opened, how many of them know it, and the other processes' that do.
struct SurfaceHolders {
    unsigned clients = 0, knowing = 0, elsewhere = 0;
    char other[32] = "";   // the first of those: "pid N, name"
};

// The IOSurfaceRootUserClient the process `pid` opened itself (IOSurface.framework opens one, once) that holds surface `id`,
// retained: the one with the surfaces the process was given by another (a frame to encode comes from the app, through XPC), which
// IOSurfaceRoot lets a client look up only when the client knows the surface already, it is global, or the client's task made it.
// Clients the kernel opened (openSurfaceClient) have no creator.
__attribute__((noinline)) IOUserClient *surfaceHolder(int pid, uint32_t id, SurfaceHolders &seen) {
    IOService *root = surfaceRoot();
    OSIterator *clients = root ? root->getClientIterator() : nullptr;
    if (!clients) return nullptr;
    char prefix[24];
    snprintf(prefix, sizeof prefix, "pid %d,", pid);
    IOUserClient *found = nullptr;
    while (OSObject *object = clients->getNextObject()) {
        IOUserClient *client = OSDynamicCast(IOUserClient, object);
        OSString *creator = client ? OSDynamicCast(OSString, client->getProperty(kIOUserClientCreatorKey)) : nullptr;
        if (!creator) continue;
        const bool own = !strncmp(creator->getCStringNoCopy(), prefix, strlen(prefix));
        const bool knows = knowsSurface(client, id);
        if (own) {
            ++seen.clients;
            if (knows && !seen.knowing++) { found = client; found->retain(); }
        } else if (knows && !seen.elsewhere++) {
            strlcpy(seen.other, creator->getCStringNoCopy(), sizeof seen.other);
        }
    }
    clients->release();
    return found;
}

bool lookupSurface(IOUserClient *client, uint32_t id, SurfaceView &view, IOUserClient *holder = nullptr) {
    uint8_t *result = static_cast<uint8_t *>(IOMallocZero(LockResultBytes));
    if (!result) return false;
    IOReturn status;
    if (holder) {
        // A surface this process was given: a send right to it made by the client that holds it, in the process (whose thread
        // this is), and looked up through that, as IOSurfaceLookupFromMachPort does; the right is the process's to drop.
        const uint64_t create[2] = {id, 0};
        uint64_t port = 0;
        status = surfaceMethod(holder, SurfaceCreatePort, create, 2, &port, 1, nullptr, 0);
        if (status == kIOReturnSuccess) {
            status = surfaceMethod(client, SurfaceLookupFromPort, &port, 1, nullptr, 0, result, LockResultBytes);
            mach_port_deallocate(get_task_ipcspace(current_task()), mach_port_name_t(port));
        } else {
            failed(46, status);
        }
    } else {
        const uint64_t input = id;
        status = surfaceMethod(client, SurfaceLookup, &input, 1, nullptr, 0, result, LockResultBytes);
    }
    bool good = status == kIOReturnSuccess;
    if (good) {
        auto u64 = [&](uint32_t at) { uint64_t v; memcpy(&v, result + at, 8); return v; };
        auto u32 = [&](uint32_t at) { uint32_t v; memcpy(&v, result + at, 4); return v; };
        view.base = u64(0x00);
        view.id = u32(0x18);
        view.size = u64(0x20);
        view.format = u32(0x48);
        view.planes = u32(0x58);
        for (uint32_t p = 0; p < 2 && p < view.planes; ++p) {
            const uint32_t at = 0x88 + p * 0x98;
            view.plane[p] = {u64(at), u64(at + 0x08), u64(at + 0x18), u64(at + 0x20)};
        }
        good = view.id == id && view.base && view.size && view.planes == 2;
        if (!good) failed(40, int32_t(view.planes));
    } else {
        failed(41, status);
    }
    trace("lookup %u: %#x planes %u base %#llx size %#llx", id, status, view.planes, view.base, view.size);
    IOFree(result, LockResultBytes);
    return good;
}


// --- Sessions ---------------------------------------------------------------------------------------------------------------
struct Client;

// A buffer of a queue: guest memory of ours the device reads or writes in place (USERPTR), given to it by the scatter list of its
// pages at every QBUF. Not MMAP: a host buffer comes out of the media_host pool, which a virtual device shares once at boot and two 4K
// decoders (a lock screen's video and its still) outgrew; ours come from the guest's memory, as many as the codec asks.
struct Mapped {
    uint64_t length = 0;
    IOBufferMemoryDescriptor *buffer = nullptr, *sg = nullptr;   // the bytes; their {start, length} list (physically contiguous)
    uint64_t sgAddress = 0;
    uint32_t sgBytes = 0, sgCapacity = 0;   // sgCapacity: what m.sg holds (a direct slot keeps its list from surface to surface)
    bool sharedSg = false;                  // m.sg is one of gSgLists', given back, not freed
    uint8_t *bytes = nullptr;
    bool queued = false;
    // A CAPTURE buffer that is one of the guest's pool surfaces (Session::direct): its pages in the guest process, wired; the
    // pixel buffer's UUID, which the frame decoded into it is handed over (Demt) with.
    IOMemoryDescriptor *memory = nullptr;
    int keep = -1;   // its place in Session::kept, which then has the memory and the device's mapping of it
    uint32_t surfaceId = 0;
    uint8_t uuid[16] = {};
};

// The entry of the task's map at `at`, or the next one; false: none, or a submap. With the short information nothing of the entry's
// pages is looked at.
__attribute__((noinline)) bool mapRegion(task_t task, uint64_t at, MapRegion &region) {
    vm_region_submap_short_info_data_64_t info = {};
    uint64_t start = at, size = 0;
    natural_t depth = 0;
    mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    if (vm_map_region_recurse_64(get_task_map(task), &start, &size, &depth, reinterpret_cast<vm_region_submap_info_64_t>(&info),
                                 &count) != KERN_SUCCESS || info.is_submap) return false;
    region = {start, start + size, info.offset, info.object_id};
    return true;
}

uint64_t physicalAt(IOMemoryDescriptor *memory, uint64_t offset) {
    IOByteCount length = 0;
    return memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
}

// The physical address the task's `at` leads to, the page wired for writing meanwhile; 0: none.
__attribute__((noinline)) uint64_t pageAt(task_t task, uint64_t at) {
    IOMemoryDescriptor *page = IOMemoryDescriptor::withAddressRange(at, 4096, kIODirectionInOut, task);
    uint64_t physical = 0;
    if (page && page->prepare() == kIOReturnSuccess) {
        physical = physicalAt(page, 0);
        page->complete();
    }
    OSSafeReleaseNULL(page);
    return physical;
}

// A pool surface ready for the device (Session::kept): its pages in the guest process, wired, and the device's mapping of them. The
// descriptor is a kIOMemoryPersistent one: it holds a reference to the pages' VM object, which so outlives the guest's own mapping.
struct ReadySurface {
    IOMemoryDescriptor *memory = nullptr;
    QcomIrisBuffer *map = nullptr;
    task_t task = nullptr;
    uint64_t address = 0;
    MapRegion region = {};   // the guest's at `address` when it was wired
    KeepDiffers differs() const {
        return compareMemory(address, memory->getLength(), region,
                             [this](uint64_t at, MapRegion &r) { return mapRegion(task, at, r); },
                             [this](uint64_t at) { return pageAt(task, at); },
                             [this](uint64_t offset) { return physicalAt(memory, offset); });
    }
    void release() {
        iris_media_unmap(map);
        if (memory) { memory->complete(); memory->release(); }
        *this = ReadySurface();
    }
};

struct Event {
    uint32_t kind, type, index, bytesused, flags;
    int64_t sec;
    uint32_t record;   // the number of a CAPTURE buffer's AV1 record (0: none)
};

struct PieceMemory {
    static void *allocate(uint32_t bytes) { return IOMallocData(bytes); }
    static void release(void *memory, uint32_t bytes) { IOFreeData(memory, bytes); }
};

struct Session {
    Session *next = nullptr;
    Client *client = nullptr;
    uint8_t uuid[16] = {};
    uint32_t codec = 0, width = 0, height = 0;
    bool encoder = false;
    uint32_t nalLength = 4;
    bool tenBit = false;   // hvcC's bitDepthLumaMinus8 above 0: the pixel buffers asked for are x420
    // Temporal layers (hvcC's numTemporalLayers; 0 unknown, 1 none). The lock screen's aerials are five: TID 0-1 are 30 of the
    // 240 frames a second, and no frame of a lower layer refers to a higher one (any sub-layer cut is a stream), so the layers
    // above the ones that make about 30 a second are never given to the device: neither decoded nor copied (Z0).
    uint8_t temporalLayers = 0;
    int64_t lastInputUs = INT64_MIN, minStepUs = INT64_MAX;   // the frame period, the least step between two inputs' times
    unsigned steps = 0;
    bool skipLogged = false;
    uint8_t *parameterSets = nullptr;
    uint32_t parameterSetsSize = 0, parameterSetsCapacity = 0;
    ~Session() {
        if (parameterSets) IOFree(parameterSets, parameterSetsCapacity);
    }
    // A dfrm coming in several messages (Client::lock). Not teardown's to clear: queueFrame, with the message it holds, starts the
    // device session again.
    MessagePieces<PieceMemory> pieces;
    bool parametersSent = false;

    unsigned device = ~0u;
    uint32_t v4l2 = 0;
    bool open = false, outputStreaming = false, captureStreaming = false, fast = false;
    bool streamChange = false;   // a SOURCE_CHANGE while CAPTURE streams: the pictures up to the LAST buffer are still the old ones
    Mapped output[OutputBuffers];
    Mapped capture[MaxCaptureBuffers];
    unsigned captureCount = 0;
    uint32_t captureWidth = 0, captureHeight = 0, captureStride = 0;
    uint32_t encStride = 0, encScanline = 0;
    bool captureP010 = false;   // CAPTURE is P010 (16 bits a sample, the value in the top 10), not NV12: a 10-bit stream on the reference decoder
    // P3: the CAPTURE buffers are the guest's own pool surfaces, taken ahead with Dbuf (which the guest answers from the pool,
    // whatever the frame), the device decoding into them in place: a decoded frame goes over with its buffer's UUID, no copy,
    // and the slot takes another surface; a frame thinned out keeps its surface. Unused ones go back with Dfub. Only where the
    // surface's planes lie as the device's single-plane layout has them (the luma rows the device pads to, the chroma right
    // after): Dpba asks for ExtendedPixelsBottom up to the padded height.
    bool direct = false;
    // The surfaces kept ready between pictures (VtKeep.h; vt_host_keep). The pool cannot free one under the device: `surfaces` holds a
    // reference to every surface it looked up, and sessionSurface lets none go that is still here. They need no lock: the worker's
    // alone, or the thread's that closes the device session after it.
    SurfaceKeeper<ReadySurface> kept;
    uint32_t extendBottom = 0;   // the ExtendedPixelsBottom the last Dpba asked for
    uint32_t colorSpace = 0;     // V4L2 colorspace (colr/nclx or Iris HFI_PROP_SIGNAL_COLOR_INFO)
    uint8_t  colorYcbcr = 0, colorXfer = 0, colorQuant = 0;
    bool     colorChanged = false;

    IOLock *lock = nullptr;
    // Frames given (dfrm) and not yet in an OUTPUT buffer: Annex B, IOMalloc'd.
    // The frames sent and not yet given to the device. MaxInputs, not 128: the lock screen's video player sends 100-200 frames at
    // once when a session starts; refused at 128 (-12911), VideoToolbox opened another session without invalidating the first, every
    // few seconds, and each kept a 4K hardware decoder and its buffers on the host (500 MB apiece) until the host ran out of memory.
    struct Input { int64_t frame; uint8_t *bytes; uint32_t size, capacity; int64_t ptsUs; uint8_t tid; } inputs[MaxInputs];
    // The presentation times (microseconds, -1 unknown) of the frames given to the device, by frame % FrameTimes; and that of the
    // last frame handed over with pixels (INT64_MIN: none yet). `sequence`: the how-manyth given.
    struct FrameTime { int64_t frame = -1, ptsUs = -1; uint32_t sequence = 0; } frameTimes[FrameTimes];
    uint32_t givenCount = 0;
    // AV1's frames without an answer (av1Unanswered): when a picture last came or, with none waiting before it, a frame was
    // given; the verdicts since pictures last came steadily, kept when the device session is started again (resumeSession); the
    // pictures since the last verdict.
    uint64_t av1QuietSince = 0;
    unsigned av1Stalls = 0, av1Pictures = 0;
    int64_t lastShownUs = INT64_MIN;
    uint32_t deliveryLimitFps = 0;
    unsigned inputHead = 0, inputTail = 0;
    // An outstanding dfin: its request, answered when pendingFrames is 0 or at finishDeadline.
    bool finishWanted = false, draining = false;
    uint64_t finishRequest = 0;
    uint64_t finishDeadline = 0;
    uint32_t pendingAtDeadline = 0;   // pendingFrames when finishDeadline was last set: fewer since, the deadline moves on
    Event events[64];
    unsigned eventHead = 0, eventTail = 0;
    bool stopping = false, workerRunning = false;
    // The device session let go while VideoToolbox's lives on (workerMain): the dsta that started it, to start it again with.
    bool idleClosed = false, finished = false;
    // evict: makeRoom (or a device error) asks the worker to let the device session go as when idle; resync: frames are
    // dropped until a sync sample, which (re)starts the device session if it was let go.
    bool evict = false, resync = false;
    bool drained = false;           // a drain has ended, the decoder is told to go on with the next frame (goOn)
    // The player waits for its pictures every so often and goes on (a dfin after at most MaxReplay frames: ffmpeg, so mpv and IINA, after
    // every single one). Its device session stays open like any other's: closed at each dfin it began again from the last sync sample for
    // every picture, slower each time, and MaxReplay pictures later there was nothing to begin from.
    bool waits = false;
    unsigned sinceFinish = 0;       // frames given since the last dfin
    uint64_t evictDrainUntil = 0;   // evicted with frames inside the codec: drained first, till then (evictNow)
    bool idleDrained = false;   // drained for having been given nothing for IdleDrainMs, since the last frame given
    // Under Client::lock, as the dfrms are; teardown clears `lost`, a new device session starting at a sync sample or with the frames
    // kept. pieceSync: the frame coming in pieces is a sync sample, as far as its first piece tells.
    LostFrame lost;
    bool pieceSync = false;
    // Decode order (the device's display delay 0, set at startSession): a frame out for every one given, as soon as it is
    // decoded -- what Apple's host does. Only then is a synchronous dfrm answered after its frame's Demt (replies); in
    // display order the device keeps frames back till later ones come, and a player waiting on each would wait for ever.
    bool decodeOrder = false;
    // The dfrms not answered yet: synchronous ones till their frame's Demt is (in display order those of failed frames only),
    // asynchronous ones while AsyncInFlight frames are out (releaseAsync).
    FrameReplies replies;
    // Demts of asynchronous frames sent and not yet answered by the guest (request, when sent): out still, as VideoToolbox sees
    // it (its queue behind). One unanswered for AsyncDemtMs no longer counts (an answer lost must not hold the player for ever).
    struct SentDemt { uint64_t request, at; } sentDemts[32];
    unsigned sentDemtCount = 0;
    // The Demts sent, of whatever frame, that the guest has not answered yet, and the dinvs that wait for that (closeLater).
    uint32_t openDemts = 0;
    uint64_t closeRequests[4];
    unsigned closeCount = 0;
    thread_call_t closeLimit = nullptr;   // they are answered after CloseMs all the same; made by the first that waits
    bool dflLogged = false;
    // For the life log at its end (logEnd): frames given to the device, handed over with pixels, handed over dropped; when the
    // last went out with pixels.
    uint32_t statIn = 0, statOut = 0, statDropped = 0;
    uint64_t lastOutAt = 0;
    uint64_t backAt = 0;       // when the device last gave a picture back, decoded or not (the worker's)
    uint8_t shed = 0;          // temporal layers given up below keptLayer's own choice because the session fell behind
    uint64_t shedAfter = 0;    // the next shedding not before this (mach_absolute_time)
    uint64_t resumeAfter = 0;   // a start again the device refused: the next try not before this (mach_absolute_time)
    uint64_t dbufPauseUntil = 0;   // emitFrame: no Dbuf before this, after one went unanswered
    uint8_t *startMessage = nullptr;
    uint32_t startSize = 0;
    // The frames given to the device since the last sync sample (Annex B, no parameter sets; AV1 as the player gave it), while
    // MaxReplay and MaxReplayBytes hold them all (replayable): a session let go with these behind it starts again from them, at any frame (queueFrame).
    struct Saved { int64_t frame; uint8_t *bytes; uint32_t size; int64_t ptsUs; uint8_t tid; } replay[MaxReplay];
    unsigned replayCount = 0;
    uint32_t replaySize = 0;
    bool replayable = false;
    uint64_t lastInputAt = 0;   // mach_absolute_time of the last dfrm queued
    thread_t worker = nullptr;
    uint32_t pendingFrames = 0;
    // The frames given and not yet handed over, by ID: at dfin's deadline each gets a Demt with an error, or VideoToolbox would
    // wait for it forever.
    int64_t outstanding[MaxInputs];
    unsigned outstandingCount = 0;

    // The session's IOSurfaceRootUserClient (opened at its first pixel buffer) and the surfaces it looked up, by ID.
    IOUserClient *surfaces = nullptr;
    IOUserClient *holder = nullptr;   // the process's own client that held the last of those (an encoder's frames are the app's)
    IOLock *surfaceLock = nullptr;
    uint8_t *lockResultBuf = nullptr;
    KnownSurfaces<SurfaceView> known;

    // An encoder's frames (efrm), in the order given: the frame ID, its pixel buffer's UUID, its times, its IOSurface; fed once
    // copied into an OUTPUT buffer, forgotten once handed over (Eemt).
    struct Frame {
        int64_t frame;
        uint8_t uuid[16];
        uint8_t pts[24], duration[24];   // CMTime, as the 'para' carried it (big endian)
        SurfaceView view;
        bool fed;
        bool forceKeyFrame;
        uint32_t colour;   // encToldColour when it was fed
        bool attachDpb;
        bool nonRefFrame;
    } frames[64];
    unsigned frameHead = 0, frameTail = 0;
    // The device session failed: every frame was handed back, and the next ones are refused until esta makes a new one.
    bool encFailed = false;
    vtwire::EncodeGate heldEncodes;
    // The stream's parameter sets (Annex B NAL units, without start codes) and whether the guest has the description made of them.
    uint8_t sps[256] = {}, pps[256] = {}, vps[256] = {};
    uint32_t spsSize = 0, ppsSize = 0, vpsSize = 0;
    bool describedToGuest = false;
    uint32_t describedColour = 0;
    // Encoder properties set via eset/emul (kept across startEncoder; applied at start and dynamically).
    uint32_t encBitrate = 0;         // bits/s (AverageBitRate / ConstantBitRate; 0 = Iris default)
    uint32_t encPeakBitrate = 0;     // bits/s (VBVMaxBitRate; 0 = unset)
    uint32_t encDataRateBps = 0;     // bits/s derived from DataRateLimits
    uint32_t encBitrateMode = 0;     // 0 = VBR, 1 = CBR
    uint32_t encProps = 0;           // vt_host_encoder_props at esta
    bool encWaiting = false;         // set up at esta, to stream from the first frame on (streamEncoder)
    uint32_t encFps = 30;            // ExpectedFrameRate, whole
    uint32_t encExpectedRate = 0;    // ExpectedFrameRate, 16.16 (0 = unset)
    uint32_t encToldRate = 0;        // the rate the firmware has, 16.16 (applyEncoderFrameRate)
    FrameRateMeter encMeter;         // the rate of the frames given (the worker's, encProps 2 only)
    uint32_t encGopFrames = 0;       // MaxKeyFrameInterval (frames; 0 = unset)
    uint32_t encGopDurationMs = 0;   // MaxKeyFrameIntervalDuration (ms; 0 = unset)
    uint32_t encProfile = 0;         // V4L2 H.264/HEVC profile enum (valid when encProfileSet)
    int32_t encLevel = -1;           // V4L2 H.264/HEVC level enum (-1 = AutoLevel)
    const char *encProfileLevelName = nullptr;
    uint8_t encColour[3] = {};       // ColorPrimaries, TransferFunction, YCbCrMatrix as H.273 code points (0 = unset)
    uint32_t encToldColour = 0;      // CidSignalColor as the firmware has it (applyEncoderColour)
    uint32_t encRefusedColour = 0;   // one it did not take
    int8_t encEntropyMode = -1;      // -1 = default (CABAC), 0 = CAVLC, 1 = CABAC
    bool encProfileSet = false;
    bool encRealTime = false;
    bool encLowLatency = false;
    bool encAllowReordering = false;
    bool encAllowTemporal = true;    // AllowTemporalCompression (false => all-intra, gop=0)
    bool encAllowOpenGop = false;
    bool encPrioritizeSpeed = false;
    uint32_t encMinQp = 0;           // MinAllowedFrameQP (1..51; 0 = unset)
    uint32_t encMaxQp = 0;           // MaxAllowedFrameQP (1..51; 0 = unset)
    uint32_t encPriority = 0;
    int32_t encQualityMilli = -1;    // Quality (0..1000; -1 = unset)
    bool encDpbEnabled = false;      // true once DPBRequirements or AttachDPB/SetDPB seen (VCPRealtimeEncoder RTVC)
    bool encHasPendingSetDpb = false;
    vtwire::DpbState encDpb = {};
    vtwire::DpbState encPendingSetDpb = {};

    // The host's own requests to the guest (Dbuf, Demt) and the guest's replies to them.
    uint64_t nextHostRequest = 100;
    uint64_t awaitedRequest = 0;
    bool replied = false;
    int32_t replyError = 0;
    uint8_t replyUuid[16] = {};
    bool replyHasSurface = false;
    SurfaceView replySurface;
};

struct Client {
    void *transport;
    bool (*send)(void *transport, const uint8_t *bytes, uint32_t size);
    task_t task;
    int pid;
    IOLock *lock;
    // The sessions list, against the guest's replies (vt_host_message), which come on another guest thread than its
    // requests and take no `lock` (a dinv holds that while its worker waits): a -dec freed the session a reply had found.
    IOLock *listLock;
    Session *sessions;
};

// Every session the device's events may name, by V4L2 session ID.
IOLock *gTableLock;
Session *gTable[32];

void registerSession(Session *s) {
    IOLockLock(gTableLock);
    for (Session *&slot : gTable) if (!slot) { slot = s; break; }
    IOLockUnlock(gTableLock);
}
void unregisterSession(Session *s) {
    IOLockLock(gTableLock);
    for (Session *&slot : gTable) if (slot == s) slot = nullptr;
    IOLockUnlock(gTableLock);
}

// The device's events (with its lock held): copied into their session's ring.
void mediaSink(void *context, const uint8_t *event, uint32_t size) {
    const unsigned device = unsigned(uintptr_t(context));
    if (size < 8) return;
    uint32_t kind, session;
    memcpy(&kind, event, 4);
    memcpy(&session, event + 4, 4);
    Event e = {kind, 0, 0, 0, 0, 0, 0};
    if (kind == MediaEvtDqbuf && size >= 8 + sizeof(V4l2Buffer)) {
        V4l2Buffer b;
        memcpy(&b, event + 8, 88);
        memcpy(&b.plane, event + 8 + 88, sizeof b.plane);
        e.type = b.type; e.index = b.index; e.bytesused = b.plane.bytesused; e.flags = b.flags; e.sec = b.sec;
        e.record = b.sequence;
    } else if (kind == MediaEvtEvent && size >= 12) {
        memcpy(&e.type, event + 8, 4);
    }
    IOLockLock(gTableLock);
    for (Session *s : gTable) {
        if (!s || !s->open || s->device != device || s->v4l2 != session) continue;
        IOLockLock(s->lock);
        if (s->eventHead - s->eventTail < 64) s->events[s->eventHead++ % 64] = e;
        IOLockUnlock(s->lock);
        IOLockWakeup(s->lock, &s->events, false);
    }
    IOLockUnlock(gTableLock);
}

unsigned decoderDevice() {
    static unsigned device = ~0u;
    if (device != ~0u) return device;
    for (unsigned d = 0; d < iris_media_devices(); ++d) {
        if (!iris_media_is_up(d) || !strnstr(iris_media_card(d), "decoder", 33)) continue;
        iris_media_set_sink(d, mediaSink, reinterpret_cast<void *>(uintptr_t(d)));
        device = d;
        break;
    }
    return device;
}

unsigned encoderDevice() {
    static unsigned device = ~0u;
    if (device != ~0u) return device;
    for (unsigned d = 0; d < iris_media_devices(); ++d) {
        if (!iris_media_is_up(d) || !strnstr(iris_media_card(d), "encoder", 33)) continue;
        iris_media_set_sink(d, mediaSink, reinterpret_cast<void *>(uintptr_t(d)));
        device = d;
        break;
    }
    return device;
}

int ioctl(Session *s, uint32_t code, void *payload, uint32_t out, uint32_t in) {
    return iris_media_ioctl(s->device, s->v4l2, code, payload, out, in);
}

struct SgEntry { uint64_t start; uint32_t length, padding; };   // one run of a buffer's pages

// The lists of direct slots: physically contiguous (the device reads each from one descriptor), about 100 KB for a 4K P010
// frame whose pages are all apart, and a guest that has been up a while has no such run free; made once and kept for every
// session after (MaxSgLists of them, any session's slots).
constexpr unsigned MaxSgLists = 64;
constexpr uint32_t SgListBytes = 128u << 10;   // 8192 entries: 32 MiB of pages
IOLock *gSgLock;
IOBufferMemoryDescriptor *gSgLists[MaxSgLists];
bool gSgBusy[MaxSgLists];

IOBufferMemoryDescriptor *takeSgList() {
    IOLockLock(gSgLock);
    IOBufferMemoryDescriptor *list = nullptr;
    for (unsigned i = 0; i < MaxSgLists && !list; ++i) {
        if (gSgBusy[i]) continue;
        if (!gSgLists[i])
            gSgLists[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionOut) |
                                                                           IOOptionBits(kIOMemoryPhysicallyContiguous), SgListBytes,
                                                                           0x0000fffffffff000ULL);
        if (gSgLists[i]) { gSgBusy[i] = true; list = gSgLists[i]; }
        else break;
    }
    IOLockUnlock(gSgLock);
    return list;
}

void giveSgList(IOBufferMemoryDescriptor *list) {
    IOLockLock(gSgLock);
    for (unsigned i = 0; i < MaxSgLists; ++i) if (gSgLists[i] == list) gSgBusy[i] = false;
    IOLockUnlock(gSgLock);
}

void unmapBuffer(Session *s, Mapped &m) {
    if (m.buffer) { m.buffer->complete(); m.buffer->release(); }
    if (m.keep >= 0) s->kept.park(vt_host_kept, m.keep);   // let go by the caller, once the device's queue is gone
    else if (m.memory) { m.memory->complete(); m.memory->release(); }
    if (m.sharedSg && m.sg) { giveSgList(m.sg); m.sg = nullptr; }
    OSSafeReleaseNULL(m.sg);
    m = Mapped();
}

// Buffer `index` of the queue (after REQBUFS with USERPTR): as long as the device says (QUERYBUF's plane length, the queue's
// sizeimage, which a USERPTR buffer must give exactly), wired, and the list of its pages, adjacent ones merged.
// Pageable kernel memory that prepare() wires: the wiring waits for the pageout daemon to reclaim and compress pages where few are
// free. A wired allocation (inTaskWithOptions without kIOMemoryPageable) does not: at the lock screen, with 20-50 MB free, every
// 4K buffer (13 MB capture, 6.6 MB bitstream) came back null, and VideoToolbox fell back to software decoding.
bool scatter(Mapped &m, IOMemoryDescriptor *memory);
bool mapBuffer(Session *s, uint32_t type, uint32_t index, Mapped &m) {
    V4l2Buffer b = {};
    b.index = index; b.type = type; b.memory = MemoryUserPtr; b.length = 1;
    int r = ioctl(s, IocQuerybuf, &b, sizeof b, sizeof b);
    if (r || !b.plane.length) { failed(10, r ? r : -1); return false; }
    m.length = b.plane.length;
    m.buffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPageable),
                                                           m.length, 16384);
    if (!m.buffer || m.buffer->prepare() != kIOReturnSuccess) { OSSafeReleaseNULL(m.buffer); failed(11, int32_t(m.length)); return false; }
    m.bytes = static_cast<uint8_t *>(m.buffer->getBytesNoCopy());
    if (!scatter(m, m.buffer)) { unmapBuffer(s, m); return false; }
    return true;
}

// The list of the pages of `memory` (prepared), adjacent ones merged, for the device: m.sg, m.sgAddress, m.sgBytes.
bool scatter(Mapped &m, IOMemoryDescriptor *memory) {
    // The device maps a queued buffer from its memory descriptor (iris_media_qbuf): no list of pages is made here.
    return memory != nullptr && m.length != 0;
}

// QBUF of a buffer of ours: the v4l2_buffer names it by its kernel address (the device only echoes it) and its pages follow.
int queueBuffer(Session *s, V4l2Buffer &b, const Mapped &m) {
    b.memory = MemoryUserPtr;
    b.length = 1;
    b.plane.m = uint64_t(uintptr_t(m.bytes));
    b.plane.length = uint32_t(m.length);
    return iris_media_qbuf(s->device, s->v4l2, &b, m.buffer ? static_cast<IOMemoryDescriptor *>(m.buffer) : m.memory,
                           m.keep >= 0 ? s->kept.at(m.keep).map : nullptr);
}

// The parameter sets of an avcC or hvcC, as Annex B, and the NAL length size.
bool parameterSets(Session *s, const ImageDescription &d) {
    s->tenBit = false;
    s->temporalLayers = 0;
    s->colorSpace = 0;
    s->colorYcbcr = 0;
    s->colorXfer = 0;
    s->colorQuant = 0;
    s->colorChanged = false;
    Atom ext;
    if (find(d.extensions, d.extensionsSize, cc("colr"), ext) && ext.size >= 10) {
        const bool isNclx = ext.size >= 11 && memcmp(ext.body, "nclx", 4) == 0;
        const bool isNclc = memcmp(ext.body, "nclc", 4) == 0;
        if (isNclx || isNclc) {
            const bool fullRange = isNclx && ((ext.body[10] & 0x80u) != 0u);
            const struct qcom_iris_color_v4l2 ci = qcom_iris_cicp_to_v4l2(
                be16(ext.body + 4), be16(ext.body + 6), be16(ext.body + 8), fullRange);
            if (ci.valid) {
                s->colorSpace = ci.colorspace;
                s->colorYcbcr = ci.ycbcr;
                s->colorXfer  = ci.xfer;
                s->colorQuant = ci.quantization;
            }
        }
    }
    const uint8_t start[4] = {0, 0, 0, 1};
    s->parameterSetsSize = 0;
    auto add = [&](const uint8_t *nal, uint32_t n) {
        if (s->parameterSetsSize > OutputBytes - 4 || n > OutputBytes - 4 - s->parameterSetsSize) return false;
        const uint32_t required = s->parameterSetsSize + 4 + n;
        if (required > s->parameterSetsCapacity) {
            uint32_t capacity = s->parameterSetsCapacity ? s->parameterSetsCapacity : 512;
            while (capacity < required) capacity = capacity > OutputBytes / 2 ? OutputBytes : capacity * 2;
            uint8_t *bytes = static_cast<uint8_t *>(IOMalloc(capacity));
            if (!bytes) return false;
            if (s->parameterSetsSize) memcpy(bytes, s->parameterSets, s->parameterSetsSize);
            if (s->parameterSets) IOFree(s->parameterSets, s->parameterSetsCapacity);
            s->parameterSets = bytes;
            s->parameterSetsCapacity = capacity;
        }
        memcpy(s->parameterSets + s->parameterSetsSize, start, 4);
        memcpy(s->parameterSets + s->parameterSetsSize + 4, nal, n);
        s->parameterSetsSize += 4 + n;
        return true;
    };
    if (find(d.extensions, d.extensionsSize, cc("avcC"), ext)) {
        const uint8_t *p = ext.body, *end = ext.body + ext.size;
        if (ext.size < 7) return false;
        s->nalLength = (p[4] & 3) + 1;
        unsigned count = p[5] & 0x1f;
        p += 6;
        for (int set = 0; set < 2; ++set) {
            for (unsigned i = 0; i < count; ++i) {
                if (end - p < 2) return false;
                const uint32_t n = be16(p);
                if (uint32_t(end - p) < 2 + n || !add(p + 2, n)) return false;
                p += 2 + n;
            }
            if (set == 0) { if (p >= end) return false; count = *p++; }
        }
        return true;
    }
    if (find(d.extensions, d.extensionsSize, cc("hvcC"), ext)) {
        const uint8_t *p = ext.body, *end = ext.body + ext.size;
        if (ext.size < 23) return false;
        s->nalLength = (p[21] & 3) + 1;
        s->tenBit = (p[17] & 7) != 0;
        s->temporalLayers = (p[21] >> 3) & 7;
        const unsigned arrays = p[22];
        p += 23;
        for (unsigned a = 0; a < arrays; ++a) {
            if (end - p < 3) return false;
            const unsigned count = be16(p + 1);
            p += 3;
            for (unsigned i = 0; i < count; ++i) {
                if (end - p < 2) return false;
                const uint32_t n = be16(p);
                if (uint32_t(end - p) < 2 + n || !add(p + 2, n)) return false;
                p += 2 + n;
            }
        }
        return true;
    }
    if (find(d.extensions, d.extensionsSize, cc("av1C"), ext)) {
        if (ext.size < 4) return false;
        const uint8_t *p = ext.body;
        s->tenBit = (p[2] & 0x40u) != 0u;   // high_bitdepth=1 (10-bit; twelve_bit rejected in decodableFormat)
        s->nalLength = 0;
        if (ext.size > 4 && ext.size - 4 <= OutputBytes) {
            const uint32_t obus = ext.size - 4;
            if (obus > s->parameterSetsCapacity) {
                uint32_t capacity = s->parameterSetsCapacity ? s->parameterSetsCapacity : 512;
                while (capacity < obus) capacity = capacity > OutputBytes / 2 ? OutputBytes : capacity * 2;
                uint8_t *bytes = static_cast<uint8_t *>(IOMalloc(capacity));
                if (!bytes) return false;
                if (s->parameterSets) IOFree(s->parameterSets, s->parameterSetsCapacity);
                s->parameterSets = bytes;
                s->parameterSetsCapacity = capacity;
            }
            memcpy(s->parameterSets, p + 4, obus);
            s->parameterSetsSize = obus;
        }
        return true;
    }
    if (find(d.extensions, d.extensionsSize, cc("vpcC"), ext)) {
        if (ext.size < 8) return false;
        const uint8_t profile = ext.body[4];
        const uint8_t bitDepth = ext.body[6] >> 4;
        s->tenBit = (profile == 2 || bitDepth == 10);
        s->nalLength = 0;
        return true;
    }
    if (d.codec == cc("av01") || d.codec == cc("vp09")) {
        s->nalLength = 0;
        return true;
    }
    return false;
}

// --- Messages to the guest -----------------------------------------------------------------------------------------------
bool sendToGuest(Client *c, const Writer &w, const uint8_t *buffer) {
    if (!w.ok()) { failed(20, int32_t(w.size())); return false; }
    vt_host_replies = vt_host_replies + 1;
    return c->send(c->transport, buffer, w.size());
}

__attribute__((noinline)) void replyStatus(Client *c, const Header &h, int32_t error) {
    uint8_t buffer[128];
    Writer w(buffer, sizeof buffer);
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.s32(cc(",err"), error);
    sendToGuest(c, w, buffer);
}

// A request of the host's (Dbuf, Demt) and the guest's reply to it (up to two seconds). `sent`: whether it went, so that its reply may still
// come after a false.
bool hostRequest(Session *s, Writer &w, const uint8_t *buffer, uint64_t request, bool *sent = nullptr) {
    IOLockLock(s->lock);
    s->awaitedRequest = request;
    s->replied = false;
    s->replyHasSurface = false;
    IOLockUnlock(s->lock);
    if (!sendToGuest(s->client, w, buffer)) return false;
    if (sent) *sent = true;
    IOLockLock(s->lock);
    AbsoluteTime deadline;
    clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
    while (!s->replied && !s->stopping && !s->evict)
        if (IOLockSleepDeadline(s->lock, &s->replied, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    const bool replied = s->replied;
    s->awaitedRequest = 0;
    IOLockUnlock(s->lock);
    if (!replied && !s->stopping) failed(30, int32_t(request));
    return replied;
}

// --- P3: the guest's pool surfaces as CAPTURE buffers --------------------------------------------------------------------
void pixelBufferAttributes(Session *s);

// vt-direct=0: never (the pixel buffers as before P3 too, copied into); =2: P3's pixel buffers, copied into.
int directMode() {
    static int mode = -1;
    if (mode < 0) {
        int value = 1;
        PE_parse_boot_argn("vt-direct", &value, sizeof value);
        mode = value;
    }
    return mode;
}
bool directAllowed() { return directMode() == 1; }
bool directLayout() { return directMode() != 0; }

// Whether a pool surface of the stream's format lies as the device's CAPTURE layout does.
bool surfaceFits(const Session *s, const SurfaceView &v, uint64_t length) {
    const bool format = s->captureP010 ? v.format == cc("x420") || v.format == cc("xf20")
                                       : v.format == 875704438 || v.format == 875704422;   // 420v, 420f
    return format && v.planes == 2 &&
           deviceLayout({v.base, v.size, {v.plane[0].offset, v.plane[1].offset}, {v.plane[0].bytesPerRow, v.plane[1].bytesPerRow}},
                        s->captureStride, s->captureHeight, length);
}

// Dfub: the guest's pending pixel buffers `uuids` (taken with Dbuf, never handed over) back to its pool.
void forgetSurfaces(Session *s, const uint8_t (*uuids)[16], unsigned count) {
    if (!count) return;
    constexpr size_t kMsgSz = 64 + 16 * MaxCaptureBuffers;
    uint8_t *message = static_cast<uint8_t *>(IOMallocData(kMsgSz));
    if (!message) return;
    Writer w(message, kMsgSz);
    w.header(cc("Dfub"), FlagHostRequest, s->uuid, __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED));
    w.uuids(cc(",uu+"), uuids[0], count);
    sendToGuest(s->client, w, message);
    IOFreeData(message, kMsgSz);
}

bool keeping() { return keepsNow(vt_host_keep, __atomic_load_n(&memorystatus_vm_pressure_level, __ATOMIC_RELAXED)); }

// A surface made ready to be kept, in the table from the start; its place, or -1.
__attribute__((noinline)) int keepSurface(Session *s, uint32_t id, uint64_t address, uint64_t length) {
    ReadySurface ready;
    ready.task = s->client->task;
    ready.address = address;
    ready.memory = IOMemoryDescriptor::withAddressRange(address, length, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPersistent),
                                                        s->client->task);
    if (ready.memory && ready.memory->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(ready.memory);
    int place = -1;
    if (ready.memory) {
        int r = iris_media_map(s->device, ready.memory, length, &ready.map);
        if (r) {   // out of the device's addresses, or of memory for its tables
            s->kept.releaseIdle(vt_host_kept);
            r = iris_media_map(s->device, ready.memory, length, &ready.map);
        }
        if (!r && mapRegion(ready.task, address, ready.region) && ready.region.holds(address, length)) {
            vt_host_kept.objectOffset = ready.region.offsetAt(address);
            place = s->kept.put(vt_host_kept, id, address, length, ready);
        } else if (!r) {
            __atomic_fetch_add(&vt_host_kept.scattered, 1u, __ATOMIC_RELAXED);   // compareMemory could not tell it from another
        }
        if (place < 0) ready.release();
    }
    if (place < 0) __atomic_fetch_add(&vt_host_kept.refused, 1u, __ATOMIC_RELAXED);
    return place;
}

// The memory of the surface `view` for a slot, wired: one kept ready, or made ready now, to keep or for this picture alone (then the
// device maps it when it is queued, and takes the mapping away at the slot's next surface).
__attribute__((noinline)) IOMemoryDescriptor *surfaceMemory(Session *s, Mapped &m, const SurfaceView &view) {
    const uint64_t address = view.base + view.plane[0].offset;
    m.keep = -1;
    if (keeping()) {
        m.surfaceId = view.id;   // from before its memory is wired: sessionSurface, on the guest's thread, leaves it alone
        m.keep = s->kept.take(vt_host_kept, view.id, address, m.length);
        if (m.keep == SurfaceKeeper<ReadySurface>::Absent) m.keep = keepSurface(s, view.id, address, m.length);
        if (m.keep >= 0) return s->kept.at(m.keep).memory;
        m.keep = -1;
    } else if (s->kept.idleBytes()) {
        s->kept.releaseIdle(vt_host_kept, true);
    }
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, m.length, kIODirectionInOut, s->client->task);
    if (memory && memory->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(memory);
    if (!memory) m.surfaceId = 0;
    return memory;
}

void dropSurface(Session *s, Mapped &m);

__attribute__((noinline)) void logMisfit(const Session *s, const SurfaceView &view, uint64_t length) {
    static uint32_t told;
    if (told++ < 4)
        IOLog("vt %u surf %c%c%c%c %u %llu/%llu %llu/%llu %llu %#llx !fit %ux%u %u %llu\n", s->v4l2, char(view.format >> 24), char(view.format >> 16),
              char(view.format >> 8), char(view.format), view.planes, view.plane[0].offset, view.plane[1].offset,
              view.plane[0].bytesPerRow, view.plane[1].bytesPerRow, view.size, view.base, s->captureWidth, s->captureHeight,
              s->captureStride, length);
}

// A pool surface for CAPTURE slot `index` (its length already the device's): Dbuf, the layout checked, its pages wired and
// listed. False, the surface given back, when it does not fit or anything fails.
__attribute__((noinline)) bool takeSurface(Session *s, unsigned index) {
    Mapped &m = s->capture[index];
    uint8_t message[128];
    const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
    Writer w(message, sizeof message);
    w.header(cc("Dbuf"), FlagHostRequest, s->uuid, request);
    w.s64(cc(",frm"), 0);   // the guest answers from the pool whatever the frame (VTDecoderSessionCreatePixelBufferWithOptions)
    // At the session's end the slot stays without one: -1 no answer, 0 an answer without a surface that can be used (45 before it).
    if (!hostRequest(s, w, message, request)) {
        if (!s->stopping) failed(80, -1);
        return false;
    }
    if (s->replyError || !s->replyHasSurface) { failed(80, s->replyError); return false; }
    const SurfaceView view = s->replySurface;
    uint8_t uuid[16];
    memcpy(uuid, s->replyUuid, 16);
    if (!surfaceFits(s, view, m.length)) {
        logMisfit(s, view, m.length);
        forgetSurfaces(s, &uuid, 1);
        return false;
    }
    IOMemoryDescriptor *memory = surfaceMemory(s, m, view);
    if (!memory) {
        failed(81, 0);
        forgetSurfaces(s, &uuid, 1);
        return false;
    }
    m.memory = memory;
    if (!scatter(m, memory)) {
        dropSurface(s, m);
        forgetSurfaces(s, &uuid, 1);
        return false;
    }
    // The device writes the pages by DMA, past the guest's caches: whatever lines of them the guest holds dirty (the pool's own
    // clearing, an earlier frame's reader) go to memory now, before the device's frame would be overwritten by their eviction. Also
    // of a surface kept ready, which the player had meanwhile. Queued with its own mapping it gets no second pass from the device
    // (iris_media_qbuf does one with every mapping it makes): the slot is queued right after this, and until its frame is handed over
    // the pixel buffer is the guest's decoder's, which gives it to no one.
    memory->performOperation(kIOMemoryIncoherentIOFlush, 0, m.length);
    m.bytes = reinterpret_cast<uint8_t *>(uintptr_t(view.base + view.plane[0].offset));   // echoed by the device, never read here
    m.surfaceId = view.id;
    memcpy(m.uuid, uuid, 16);
    return true;
}

// Slot `index` without its surface (handed over, or going back): unwired; its list's memory and the device's length kept, a
// physically contiguous allocation per frame being what a fragmented guest fails first.
__attribute__((noinline)) void dropSurface(Session *s, Mapped &m) {
    if (m.keep >= 0) s->kept.idle(vt_host_kept, m.keep);
    else if (m.memory) { m.memory->complete(); m.memory->release(); }
    m.memory = nullptr;
    m.keep = -1;
    m.bytes = nullptr;
    m.surfaceId = 0;
}

// Increment IOSurface's shared seed via write lock/unlock (kIOSurfaceLockAvoidSync=2) so CoreAnimation,
// WindowServer, and NativeAdrenoMetal invalidate cached YCbCr textures when CVPixelBufferPool recycles a surface.
__attribute__((noinline)) void bumpSurfaceSeed(Session *s, uint32_t id) {
    if (!id || !s->surfaceLock) return;
    IOLockLock(s->surfaceLock);
    IOUserClient *client = s->surfaces;
    if (client) {
        if (!s->lockResultBuf) s->lockResultBuf = static_cast<uint8_t *>(IOMallocZero(LockResultBytes));
        if (s->lockResultBuf) {
            const uint32_t inData[3] = {id, 2u /* kIOSurfaceLockAvoidSync */, 0u};
            uint32_t seedOut = 0;
            const IOReturn lr = surfaceMethod(client, SurfaceLock, nullptr, 0, nullptr, 0,
                                              s->lockResultBuf, LockResultBytes, inData, sizeof inData);
            if (lr == kIOReturnSuccess) {
                const IOReturn ur = surfaceMethod(client, SurfaceUnlock, nullptr, 0, nullptr, 0,
                                                  &seedOut, sizeof seedOut, inData, sizeof inData);
                static uint32_t uErrs;
                if (ur != kIOReturnSuccess && uErrs++ < 4) IOLog("vt: unlockSeed id=%u rc=%#x\n", id, ur);
            } else {
                static uint32_t lErrs;
                if (lErrs++ < 4) IOLog("vt: lockSeed id=%u rc=%#x\n", id, lr);
            }
        }
    }
    IOLockUnlock(s->surfaceLock);
}

// Every surface the slots still hold, back to the guest's pool (the session's end).
void giveSurfacesBack(Session *s) {
    auto (*uuids)[16] = static_cast<uint8_t (*)[16]>(IOMallocData(MaxCaptureBuffers * 16));
    if (!uuids) return;
    unsigned count = 0;
    for (unsigned i = 0; i < s->captureCount; ++i)
        if (s->capture[i].memory) memcpy(uuids[count++], s->capture[i].uuid, 16);
    forgetSurfaces(s, uuids, count);
    IOFreeData(uuids, MaxCaptureBuffers * 16);
}

// The CAPTURE slots in direct mode: each with a pool surface, queued. Slot 0 decides: a surface that does not fit (or none)
// leaves the session copying into buffers of its own.
bool setUpDirect(Session *s) {
    // The device's P010 into a 10-bit stream's x420 surfaces, its NV12 into an 8-bit stream's 420v ones.
    if (s->captureP010 != s->tenBit || !directAllowed()) return false;
    const uint32_t extend = s->captureHeight > s->height ? s->captureHeight - s->height : 0;
    if (extend != s->extendBottom || s->colorChanged) {
        IOLog("vt %u pixel buffers again: bottom %u->%u color=%u/%u/%u/%u\n",
              s->v4l2, s->extendBottom, extend, s->colorSpace, s->colorYcbcr, s->colorXfer, s->colorQuant);
        s->extendBottom = extend;
        s->colorChanged = false;
        pixelBufferAttributes(s);
    }
    for (unsigned i = 0; i < s->captureCount; ++i) {
        V4l2Buffer b = {};
        b.index = i; b.type = TypeCaptureMplane; b.memory = MemoryUserPtr; b.length = 1;
        const int r = ioctl(s, IocQuerybuf, &b, sizeof b, sizeof b);
        if (r || !b.plane.length) { failed(10, r ? r : -1); return false; }
        Mapped &m = s->capture[i];
        m.length = b.plane.length;
        // A list for any surface of this length (every page apart), kept across sessions.
        if (!m.sg && m.length / 4096 + 2 <= SgListBytes / sizeof(SgEntry)) {
            m.sg = takeSgList();
            m.sharedSg = m.sg != nullptr;
            m.sgCapacity = m.sg ? SgListBytes : 0;
            if (!m.sg) failed(83, int32_t(i));
        }
        if (!takeSurface(s, i)) {
            if (i) giveSurfacesBack(s);
            for (unsigned j = 0; j < i; ++j) dropSurface(s, s->capture[j]);
            s->kept.releaseAll(vt_host_kept);   // none was queued yet, and a copying session takes none again
            return false;
        }
    }
    s->direct = true;
    IOLog("vt %u direct, %u surfaces\n", s->v4l2, s->captureCount);
    return true;
}

// --- The worker: the device's events ---------------------------------------------------------------------------------------
bool av1Session(const Session *s) { return s->codec == cc("av01"); }
// The guest's pixel buffers (Dpba) where the stream's own picture has another size than the one asked for last, or after a `change`
// inside the stream another bit depth. The rows below the picture and the colours alone are setUpDirect's.
__attribute__((noinline)) void followStream(Session *s, bool change) {
    uint32_t selection[16] = {TypeCapture, SelectionCompose};   // struct v4l2_selection; the picture's part of the buffer
    const int r = ioctl(s, IocGSelection, selection, sizeof selection, sizeof selection);
    if (r) failed(102, r);
    const uint32_t width = s->width, height = s->height;
    bool again = !r && takeStreamSize(selection[5], selection[6], change, s->width, s->height);
    if (change && s->tenBit != s->captureP010) { s->tenBit = s->captureP010; again = true; }
    if (!again) return;
    s->extendBottom = directLayout() && s->captureHeight > s->height ? s->captureHeight - s->height : 0;
    s->colorChanged = false;
    IOLog("vt %u size %ux%u->%ux%u\n", s->v4l2, width, height, s->width, s->height);
    pixelBufferAttributes(s);
}

__attribute__((noinline)) bool setUpCapture(Session *s, bool change = false) {
    V4l2Format f = {};
    f.type = TypeCaptureMplane;
    int r = ioctl(s, IocGFmt, &f, sizeof f, sizeof f);
    if (r) { failed(50, r); return false; }
    s->captureWidth = f.width;
    s->captureHeight = f.height;
    s->captureStride = f.planes[0].bytesperline ? f.planes[0].bytesperline : f.width;
    s->captureP010 = f.pixelformat == cc("010P");   // V4L2_PIX_FMT_P010
    if (f.colorspace || f.ycbcr || f.xfer || f.quantization) {
        const uint32_t nextCs = f.colorspace ? f.colorspace : s->colorSpace;
        const uint8_t  nextYc = f.ycbcr ? f.ycbcr : s->colorYcbcr;
        const uint8_t  nextXf = f.xfer ? f.xfer : s->colorXfer;
        const uint8_t  nextQn = f.quantization ? f.quantization : s->colorQuant;
        if (nextCs != s->colorSpace || nextYc != s->colorYcbcr || nextXf != s->colorXfer || nextQn != s->colorQuant) {
            s->colorSpace = nextCs;
            s->colorYcbcr = nextYc;
            s->colorXfer  = nextXf;
            s->colorQuant = nextQn;
            s->colorChanged = true;
        }
    }
    if (change || vt_host_size_change) followStream(s, change);   // a change begun is finished, the switch off meanwhile or not
    uint32_t control[2] = {CidMinBuffersForCapture, 0};
    unsigned count = ioctl(s, IocGCtrl, control, sizeof control, sizeof control) ? 8 : control[1] + 2;
    const unsigned inFlight = av1Session(s) && qcom_iris_av1_switches[QcomIrisAv1Capture] ? Av1CaptureInFlight : CaptureInFlight;
    if (inFlight > CaptureInFlight && count < inFlight) count = inFlight;
    if (count > MaxCaptureBuffers) count = MaxCaptureBuffers;
    uint32_t request[5] = {count, TypeCaptureMplane, MemoryUserPtr, 0, 0};
    r = ioctl(s, IocReqbufs, request, sizeof request, sizeof request);
    if (r || !request[0]) { failed(51, r); return false; }
    // Only CaptureInFlight of them used: the rest never queued, never given memory.
    s->captureCount = request[0] < inFlight ? request[0] : inFlight;
    const bool direct = setUpDirect(s);
    for (unsigned i = 0; i < s->captureCount; ++i) {
        if (!direct && !mapBuffer(s, TypeCaptureMplane, i, s->capture[i])) return false;
        V4l2Buffer b = {};
        b.index = i; b.type = TypeCaptureMplane;
        r = queueBuffer(s, b, s->capture[i]);
        if (r) { failed(52, r); return false; }
        s->capture[i].queued = true;
    }
    uint32_t type = TypeCaptureMplane;
    r = ioctl(s, IocStreamon, &type, 4, 0);
    if (r) { failed(53, r); return false; }
    s->captureStreaming = true;
    IOLog("vt: capture %ux%u stride %u, %u buffers%s\n", s->captureWidth, s->captureHeight, s->captureStride, s->captureCount,
          s->captureP010 ? ", P010" : "");
    return true;
}

void clearReplay(Session *s);
// The stream changed its settings inside it and every picture from before is out: CAPTURE stopped, its buffers given back, and set
// up again for what follows, which starts the device's input again too. The steps are V4L2's for a stateful decoder ("Dynamic
// Resolution Change": STREAMOFF, REQBUFS 0, the capture setup). VideoToolbox's session stays the same one and gets the new pixel
// buffer attributes. A device that does not take them loses its session, as after an error: a new one at the next sync sample, not
// from the frames kept, which hold the change. Its buffers are closeDevice's then: a STREAMOFF that failed gave none back.
__attribute__((noinline)) void changeCapture(Session *s) {
    uint32_t type = TypeCaptureMplane;
    int r = ioctl(s, IocStreamoff, &type, 4, 0);
    if (r) failed(103, r);
    uint32_t none[5] = {0, TypeCaptureMplane, MemoryUserPtr, 0, 0};
    if (!r && (r = ioctl(s, IocReqbufs, none, sizeof none, sizeof none))) failed(104, r);
    s->captureStreaming = false;
    if (!r) {
        if (s->direct) giveSurfacesBack(s);
        for (Mapped &m : s->capture) unmapBuffer(s, m);
        s->kept.releaseAll(vt_host_kept);   // the device has given every one back, and the pool to come has others
        s->direct = false;
        s->captureCount = 0;
        if (setUpCapture(s, true)) return;
    }
    failed(105, r);
    IOLockLock(s->lock);
    clearReplay(s);
    s->evict = true;
    IOLockUnlock(s->lock);
}

void copyFrame(Session *s, const Mapped &from, const SurfaceView &to) {
    // Wired and mapped for this frame only: the pool frees a surface it no longer needs, and one the kernel still wired (kept
    // from frame to frame) took the player down when it did.
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(to.base, to.size, kIODirectionInOut, s->client->task);
    if (!memory || memory->prepare() != kIOReturnSuccess) { OSSafeReleaseNULL(memory); failed(60, 0); return; }
    IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    uint8_t *surface = map ? reinterpret_cast<uint8_t *>(map->getVirtualAddress()) : nullptr;
    if (!surface) failed(61, 0);
    if (surface) {
        const uint32_t width = s->captureWidth < to.plane[0].width ? s->captureWidth : uint32_t(to.plane[0].width);
        const uint32_t height = s->captureHeight < to.plane[0].height ? s->captureHeight : uint32_t(to.plane[0].height);
        const uint8_t *luma = from.bytes, *chroma = from.bytes + uint64_t(s->captureStride) * s->captureHeight;
        // A 10-bit stream's player asks for x420/xf20 pixel buffers (16 bits a sample, the value in the top 10): the 8 bits the
        // device gives widened, not copied as they are -- 8-bit samples in the low byte of each word read as black.
        const bool wide = to.format == cc("x420") || to.format == cc("xf20");
        // P010 from the device is x420's layout already, row for row; into a 420v buffer its top bytes.
        const bool p010 = s->captureP010;
        auto row = [&](uint8_t *out, const uint8_t *in, uint32_t samples, uint64_t room) {
            if (p010 && wide) { memcpy(out, in, uint64_t(samples) * 2 < room ? samples * 2 : uint32_t(room)); return; }
            if (p010) {
                const uint16_t *words = reinterpret_cast<const uint16_t *>(in);
                const uint32_t n = samples < room ? samples : uint32_t(room);
                for (uint32_t x = 0; x < n; ++x) out[x] = uint8_t(words[x] >> 8);
                return;
            }
            if (!wide) { memcpy(out, in, samples < room ? samples : uint32_t(room)); return; }
            uint16_t *words = reinterpret_cast<uint16_t *>(out);
            const uint32_t n = samples < room / 2 ? samples : uint32_t(room / 2);
            for (uint32_t x = 0; x < n; ++x) words[x] = uint16_t(in[x] << 8);
        };
        const uint32_t chromaRows = (height + 1) / 2 < to.plane[1].height ? (height + 1) / 2 : uint32_t(to.plane[1].height);
        if (p010 && wide && to.plane[0].bytesPerRow == s->captureStride && to.plane[1].bytesPerRow == s->captureStride) {
            // The same rows the same distance apart: each plane one copy.
            memcpy(surface + to.plane[0].offset, luma, uint64_t(s->captureStride) * height);
            memcpy(surface + to.plane[1].offset, chroma, uint64_t(s->captureStride) * chromaRows);
        } else {
            for (uint32_t y = 0; y < height; ++y)
                row(surface + to.plane[0].offset + y * to.plane[0].bytesPerRow, luma + uint64_t(y) * s->captureStride, width,
                    to.plane[0].bytesPerRow);
            for (uint32_t y = 0; y < chromaRows; ++y)
                row(surface + to.plane[1].offset + y * to.plane[1].bytesPerRow, chroma + uint64_t(y) * s->captureStride, width,
                    to.plane[1].bytesPerRow);
        }
    }
    OSSafeReleaseNULL(map);
    memory->complete();
    memory->release();
}

void handOverDropped(Session *s, int64_t frame, bool wait = true, int32_t error = 0);
bool syncFrame(Session *s, int64_t frame);
bool sendDemt(Session *s, Writer &e, const uint8_t *message, uint64_t request, int64_t frame, bool sync, bool wait = true);

// Returns whether the slot's pool surface went with the frame (direct): the slot then needs another.
__attribute__((noinline)) bool emitFrame(Session *s, unsigned index, int64_t frame, uint32_t bytesused) {
    Mapped &buffer = s->capture[index];
    uint8_t message[256];
    const Session::FrameTime &time = s->frameTimes[uint64_t(frame) % FrameTimes];
    const int64_t pts = time.frame == frame ? time.ptsUs : -1;
    if (s->deliveryLimitFps && bytesused && pts >= 0) {
        const int64_t intervalUs = 1000000 / s->deliveryLimitFps;
        if (s->lastShownUs != INT64_MIN && pts >= s->lastShownUs && pts - s->lastShownUs < intervalUs) {
            handOverDropped(s, frame);
            return false;
        }
        s->lastShownUs = pts;
    }
    if (s->direct) {
        // Decoded in place: the surface goes as it is, once no line the guest's caches hold of it (prefetched while the device
        // wrote) can stand in for what the device put there.
        if (buffer.memory) buffer.memory->performOperation(kIOMemoryIncoherentIOFlush, 0, buffer.length);
        bumpSurfaceSeed(s, buffer.surfaceId);
        const bool sync = syncFrame(s, frame);
        const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
        Writer e(message, sizeof message);
        e.header(cc("Demt"), FlagHostRequest, s->uuid, request);
        e.s64(cc(",frm"), frame);
        e.s32(cc(",err"), 0);
        e.u32(cc(",inf"), sync ? 0 : 1);
        e.uuid(cc(",uui"), buffer.uuid);
        if (sendDemt(s, e, message, request, frame, sync)) vt_host_frames_out = vt_host_frames_out + 1;
        ++s->statOut;
        s->lastOutAt = mach_absolute_time();
        return true;
    }
    // Dbuf: a pixel buffer for the frame -- not while the guest is not answering (DbufPauseMs after one went unanswered: each
    // more would wait its two seconds behind the last in the guest's queue), the frame handed over dropped then.
    if (mach_absolute_time() < s->dbufPauseUntil) {
        handOverDropped(s, frame);
        return false;
    }
    const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
    Writer w(message, sizeof message);
    w.header(cc("Dbuf"), FlagHostRequest, s->uuid, request);
    w.s64(cc(",frm"), frame);
    const bool replied = hostRequest(s, w, message, request);
    if (!replied || s->replyError || !s->replyHasSurface) {
        failed(31, s->replyError);
        if (!replied) {
            uint64_t pause;
            nanoseconds_to_absolutetime(uint64_t(DbufPauseMs) * 1000000, &pause);
            s->dbufPauseUntil = mach_absolute_time() + pause;
        }
        handOverDropped(s, frame);   // VideoToolbox waits for every frame given: one never handed over, it waited for forever
        return false;
    }
    uint8_t pixelBuffer[16];
    memcpy(pixelBuffer, s->replyUuid, 16);
    const SurfaceView surface = s->replySurface;
    if (bytesused) {
        // The VPU wrote the picture past this CPU's caches: the lines an earlier frame's copy left over the buffer are dropped
        // before it is read.
        if (buffer.buffer) buffer.buffer->performOperation(kIOMemoryIncoherentIOFlush, 0, bytesused);
        copyFrame(s, buffer, surface);
        vt_host_frames_copied = vt_host_frames_copied + 1;
        bumpSurfaceSeed(s, surface.id);
    }
    // Demt: the frame, decoded into that pixel buffer.
    const bool sync = syncFrame(s, frame);
    const uint64_t emit = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
    Writer e(message, sizeof message);
    e.header(cc("Demt"), FlagHostRequest, s->uuid, emit);
    e.s64(cc(",frm"), frame);
    e.s32(cc(",err"), bytesused ? 0 : -12911);
    e.u32(cc(",inf"), sync ? 0 : 1);
    e.uuid(cc(",uui"), pixelBuffer);
    // An asynchronous frame's not waited for: the guest's answer to a Demt carries nothing this side uses (an answer no one
    // awaits is let go, see vt_host_message), and waiting for it was a round trip to the player's process for every
    // frame -- 40 ms a frame for the lock screen's (a background process), when it gave thousands of frames a second.
    if (sendDemt(s, e, message, emit, frame, sync)) vt_host_frames_out = vt_host_frames_out + 1;
    ++s->statOut;
    s->lastOutAt = mach_absolute_time();
    return false;
}

void forgetFrame(Session *s, int64_t frame) {
    IOLockLock(s->lock);
    for (unsigned i = 0; i < s->outstandingCount; ++i)
        if (s->outstanding[i] == frame) { s->outstanding[i] = s->outstanding[--s->outstandingCount]; break; }
    IOLockUnlock(s->lock);
}

// Whether VideoToolbox still waits for `frame`: a frame handed over already (failed at a dfin's deadline, dropped when the
// session fell behind or let its device session go) may still come out of the device, and must not be handed over twice.
bool isOutstanding(Session *s, int64_t frame) {
    IOLockLock(s->lock);
    bool found = false;
    for (unsigned i = 0; i < s->outstandingCount && !found; ++i) found = s->outstanding[i] == frame;
    IOLockUnlock(s->lock);
    return found;
}

// --- Synchronous dfrm --------------------------------------------------------------------------------------------------------
// Apple's host answers a dfrm without ,dfl's asynchronous bit only once the frame is handed over: Dbuf, its answer, Demt, its
// answer, then the dfrm's reply (,err 0, ,inf 0). The guest's VTDecompressionSessionDecodeFrame waits for that reply before it
// gives the next frame: the player's pace. Answered at once instead, the lock screen's player gave 4000-5000 frames a second,
// and every session-lifecycle problem of 11-03/04 followed from it.

// Frames out as an asynchronous player sees them (the lock held): not handed over, and handed over in a Demt not yet answered.
unsigned asyncOut(Session *s) {
    uint64_t limit;
    nanoseconds_to_absolutetime(uint64_t(AsyncDemtMs) * 1000000, &limit);
    const uint64_t now = mach_absolute_time();
    unsigned n = s->outstandingCount;
    for (unsigned i = 0; i < s->sentDemtCount;)
        if (now - s->sentDemts[i].at >= limit) s->sentDemts[i] = s->sentDemts[--s->sentDemtCount];
        else { ++n; ++i; }
    return n;
}

// A dfrm's reply: ,inf 0 synchronous, 1 asynchronous, as Apple's.
void answerRequest(Session *s, uint64_t request, int32_t error, bool async) {
    uint8_t buffer[128];
    Writer w(buffer, sizeof buffer);
    w.header(cc("dfrm"), FlagReply, s->uuid, request);
    w.s32(cc(",err"), error);
    w.u32(cc(",inf"), async ? 1 : 0);
    sendToGuest(s->client, w, buffer);
}

void releaseAsync(Session *s, int32_t error = 0, bool all = false);

// Whether `frame` is a synchronous dfrm's, still unanswered.
bool syncFrame(Session *s, int64_t frame) {
    IOLockLock(s->lock);
    const bool found = s->replies.waits(frame);
    IOLockUnlock(s->lock);
    return found;
}

// The dfrm's reply for `frame`, if it is a synchronous one still unanswered (,inf 0, as Apple's); with `demt`, the one whose
// Demt that is (its answer come).
void answerFrame(Session *s, int64_t frame, int32_t error, uint64_t demt = 0) {
    uint64_t request = 0;
    IOLockLock(s->lock);
    const bool found = demt ? s->replies.takeDemt(demt, request) : s->replies.takeFrame(frame, request);
    IOLockUnlock(s->lock);
    if (found) answerRequest(s, request, error, false);
}

// The asynchronous dfrms held (the oldest first) answered while fewer than AsyncInFlight frames are out; `all`: every one.
void releaseAsync(Session *s, int32_t error, bool all) {
    for (;;) {
        uint64_t request = 0;
        IOLockLock(s->lock);
        const bool found = (all || asyncOut(s) <= AsyncInFlight) && s->replies.takeOldestAsync(request);
        IOLockUnlock(s->lock);
        if (!found) return;
        answerRequest(s, request, error, true);
    }
}

// Every synchronous dfrm still unanswered, answered (the session's device session ends: nothing more will come of them).
void answerAllFrames(Session *s, int32_t error) {
    releaseAsync(s, error, true);
    for (;;) {
        IOLockLock(s->lock);
        const bool any = s->replies.count();
        const int64_t frame = s->replies.firstFrame();
        IOLockUnlock(s->lock);
        if (!any) return;
        answerFrame(s, frame, error);
    }
}

// An asynchronous frame's Demt answered (or never sent): out no more.
void forgetDemt(Session *s, uint64_t request) {
    IOLockLock(s->lock);
    for (unsigned i = 0; i < s->sentDemtCount; ++i)
        if (s->sentDemts[i].request == request) { s->sentDemts[i] = s->sentDemts[--s->sentDemtCount]; break; }
    IOLockUnlock(s->lock);
}

// The dinvs that wait, answered: with `all` at once, otherwise if every Demt is. How many.
unsigned answerCloses(Session *s, bool all) {
    uint64_t requests[4];
    unsigned count = 0;
    IOLockLock(s->lock);
    if (all || !s->openDemts) {
        count = s->closeCount;
        memcpy(requests, s->closeRequests, sizeof requests);
        s->closeCount = 0;
    }
    IOLockUnlock(s->lock);
    for (unsigned i = 0; i < count; ++i) {
        Header h;
        h.type = cc("dinv");
        h.request = requests[i];
        memcpy(h.uuid, s->uuid, 16);
        replyStatus(s->client, h, 0);
    }
    return count;
}

// CloseMs after the first of them (freeSession waits for its end).
void closeLimitOver(thread_call_param_t session, thread_call_param_t) {
    Session *s = static_cast<Session *>(session);
    if (answerCloses(s, true)) failed(110, int32_t(s->openDemts));
}

// A Demt answered, or one that did not go.
void demtDone(Session *s) {
    IOLockLock(s->lock);
    if (s->openDemts) --s->openDemts;
    IOLockUnlock(s->lock);
    answerCloses(s, false);
}

// A Demt: for a synchronous frame waited for (as Apple's host does: the dfrm's reply after the Demt's), then the dfrm answered;
// otherwise sent and not waited for (see emitFrame). Whether it went. `wait` false on the thread that takes the guest's
// messages (the dfrm's own): the Demt's answer comes on it, waiting there only ever times out -- sent, then the dfrm answered.
// Every Demt goes through here: a dinv waits till all are answered (closeLater).
bool sendDemt(Session *s, Writer &e, const uint8_t *message, uint64_t request, int64_t frame, bool sync, bool wait) {
    if (!sync) {
        IOLockLock(s->lock);
        if (s->decodeOrder && s->sentDemtCount < 32) s->sentDemts[s->sentDemtCount++] = {request, mach_absolute_time()};
        ++s->openDemts;
        IOLockUnlock(s->lock);
        const bool sent = sendToGuest(s->client, e, message);
        if (!sent) { forgetDemt(s, request); demtDone(s); }
        releaseAsync(s);   // one frame fewer out (or none, till its Demt is answered)
        return sent;
    }
    // Answered when the Demt's answer comes (vt_host_message) if not here: a wait cut short (evict, stopping) too.
    IOLockLock(s->lock);
    s->replies.sent(frame, request);
    ++s->openDemts;
    IOLockUnlock(s->lock);
    bool sent = false;
    const bool answered = wait && hostRequest(s, e, message, request, &sent);
    if (!wait) sent = sendToGuest(s->client, e, message);
    if (!sent) demtDone(s);
    if (answered || !sent) answerFrame(s, frame, 0);
    return sent;
}

// The answer to a dinv waits till the guest has answered every Demt. VideoToolbox waits for each picture that it gave, and takes none any
// more from the moment it has that answer: sent right behind the last pictures it overtook them, and VTDecompressionSessionInvalidate never
// came back (the tablet, 2026-12-26). Not waited for here, see sendDemt. False: nothing to wait for (or too many wait, or no closeLimit
// for want of memory: nothing would answer a guest that stops answering), the caller answers.
// Under the client's lock, as is all that frees the session.
bool closeLater(Session *s, uint64_t request) {
    if (!s->closeLimit) {
        IOLockLock(s->lock);
        const bool wanted = s->openDemts != 0;
        IOLockUnlock(s->lock);
        if (wanted) s->closeLimit = thread_call_allocate(closeLimitOver, s);
        if (!s->closeLimit) return false;
    }
    IOLockLock(s->lock);
    const bool later = s->openDemts && s->closeCount < sizeof s->closeRequests / sizeof s->closeRequests[0];
    if (later) s->closeRequests[s->closeCount++] = request;
    const bool first = later && s->closeCount == 1;
    IOLockUnlock(s->lock);
    if (first) {
        AbsoluteTime deadline;
        clock_interval_to_deadline(CloseMs, kMillisecondScale, &deadline);
        thread_call_enter_delayed(s->closeLimit, deadline);
    }
    return later;
}

// A frame handed over as dropped, no pixels (a frame the session skipped: a temporal layer above the kept ones, a frame of a
// stretch the session fell behind on); with `error`, as failed.
__attribute__((noinline)) void handOverDropped(Session *s, int64_t frame, bool wait, int32_t error) {
    ++s->statDropped;
    const bool sync = syncFrame(s, frame);
    uint8_t message[160];
    const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
    Writer e(message, sizeof message);
    e.header(cc("Demt"), FlagHostRequest, s->uuid, request);
    e.s64(cc(",frm"), frame);
    e.s32(cc(",err"), error);
    e.u32(cc(",inf"), (sync ? 0 : 1) | (error ? 0 : 2));   // kVTDecodeInfo_Asynchronous (an asynchronous frame's) | kVTDecodeInfo_FrameDropped
    if (sendDemt(s, e, message, request, frame, sync, wait)) vt_host_frames_dropped = vt_host_frames_dropped + 1;
}

// The frames that never came out (a codec that dropped them, a decoder too small for the stream, a device session let go): each
// handed over as dropped -- not failed: a failed frame kills the lock screen's player (11-04, an evicted session's). Not waited for, as emitFrame's Demt is not: each was a round trip to the player's process (40 ms for the lock screen's), and
// the guest's answers cannot come while its thread is in a send to this side (selector 3) waiting for the worker.
// `wait` as sendDemt's: false on the guest's own thread (a close), which gives up at the first that does not get across.
__attribute__((noinline)) void dropOutstanding(Session *s, bool wait = true) {
    for (;;) {
        IOLockLock(s->lock);
        if (!s->outstandingCount) { IOLockUnlock(s->lock); return; }
        const int64_t frame = s->outstanding[--s->outstandingCount];
        IOLockUnlock(s->lock);
        const bool sync = syncFrame(s, frame);
        uint8_t message[160];
        const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
        Writer e(message, sizeof message);
        e.header(cc("Demt"), FlagHostRequest, s->uuid, request);
        e.s64(cc(",frm"), frame);
        e.s32(cc(",err"), 0);
        e.u32(cc(",inf"), (sync ? 0 : 1) | 2);   // kVTDecodeInfo_Asynchronous | kVTDecodeInfo_FrameDropped
        const bool sent = sendDemt(s, e, message, request, frame, sync, wait);
        if (sent) vt_host_frames_dropped = vt_host_frames_dropped + 1;
        else if (!wait) return;
        ++s->statDropped;
    }
}

// The frames waiting for an OUTPUT buffer, freed (the lock held); their IDs stay outstanding, for dropOutstanding or the caller.
unsigned discardInputs(Session *s, int64_t *frames, unsigned room) {
    unsigned n = 0;
    while (s->inputTail != s->inputHead) {
        const Session::Input &input = s->inputs[s->inputTail++ % MaxInputs];
        if (frames && n < room) frames[n] = input.frame;
        ++n;
        IOFree(input.bytes, input.capacity);
        if (s->pendingFrames) --s->pendingFrames;
    }
    return n;
}

__attribute__((noinline)) void requeueCapture(Session *s, unsigned index) {
    V4l2Buffer b = {};
    b.index = index; b.type = TypeCaptureMplane;
    const int r = queueBuffer(s, b, s->capture[index]);
    if (r) failed(54, r);
    else s->capture[index].queued = true;
}

// Select temporal layers from the requested delivery limit and measured period.
bool hevcSession(const Session *s);
unsigned keptLayer(const Session *s) {
    if (!hevcSession(s) || s->temporalLayers < 2) return 7;
    unsigned kept = s->temporalLayers - 1;
    if (s->deliveryLimitFps && s->steps >= 16 && s->minStepUs > 0 && s->minStepUs != INT64_MAX) {
        const int64_t rate = 1000000 / s->minStepUs;
        unsigned drop = 0;
        while (drop + 1 < s->temporalLayers && (rate >> (drop + 1)) >= s->deliveryLimitFps) ++drop;
        kept = s->temporalLayers - 1 - drop;
    }
    return kept > s->shed ? kept - s->shed : 0;
}

// The oldest kept frame into a free OUTPUT buffer, if both exist (the lock held, and released while the buffer is filled).
__attribute__((noinline)) bool feedInput(Session *s) {
    if (s->inputHead == s->inputTail || s->draining) return false;   // after a drain's LAST (endDrain)
    // A frame to skip needs no OUTPUT buffer: one waiting for one would hold the 7 in 8 behind it that never go to the device.
    if (s->inputs[s->inputTail % MaxInputs].tid > keptLayer(s)) {
        const Session::Input input = s->inputs[s->inputTail++ % MaxInputs];
        // Z0: a frame of a temporal layer no kept frame refers to, handed over as dropped without the device seeing it -- if
        // VideoToolbox waits for it (not one replayed to start the session again, handed over long ago).
        bool given = false;
        for (unsigned i = 0; i < s->outstandingCount; ++i)
            if (s->outstanding[i] == input.frame) { s->outstanding[i] = s->outstanding[--s->outstandingCount]; given = true; break; }
        if (!given) {
            IOLockUnlock(s->lock);
            IOFree(input.bytes, input.capacity);
            IOLockLock(s->lock);
            return true;
        }
        if (s->pendingFrames) --s->pendingFrames;
        const bool first = !s->skipLogged;
        s->skipLogged = true;
        IOLockUnlock(s->lock);
        IOFree(input.bytes, input.capacity);
        if (first)
            IOLog("vt %u keeps layers 0-%u of %u (%lld us)\n", s->v4l2, keptLayer(s),
                  s->temporalLayers, s->minStepUs);
        handOverDropped(s, input.frame);
        vt_host_frames_skipped = vt_host_frames_skipped + 1;
        IOLockLock(s->lock);
        return true;
    }
    unsigned index = OutputBuffers;
    for (unsigned i = 0; i < OutputBuffers; ++i) if (!s->output[i].queued) { index = i; break; }
    if (index == OutputBuffers) return false;
    const Session::Input input = s->inputs[s->inputTail++ % MaxInputs];
    if (input.size > s->output[index].length) {
        // Not cut short to fit: a part of a frame is no frame. queueFrame refuses these, so none is expected here.
        bool given = false;
        for (unsigned i = 0; i < s->outstandingCount && !given; ++i)
            if (s->outstanding[i] == input.frame) { s->outstanding[i] = s->outstanding[--s->outstandingCount]; given = true; }
        if (given && s->pendingFrames) --s->pendingFrames;
        IOLockUnlock(s->lock);
        IOFree(input.bytes, input.capacity);
        failed(106, int32_t(input.size));
        if (given) handOverDropped(s, input.frame, true, FrameTooLarge);
        IOLockLock(s->lock);
        return true;
    }
    s->frameTimes[uint64_t(input.frame) % FrameTimes] = {input.frame, input.ptsUs, ++s->givenCount};
    s->output[index].queued = true;
    IOLockUnlock(s->lock);
    Mapped &out = s->output[index];
    memcpy(out.bytes, input.bytes, input.size);
    IOFree(input.bytes, input.capacity);
    V4l2Buffer b = {};
    b.index = index; b.type = TypeOutputMplane;
    b.sec = input.frame;
    b.plane.bytesused = input.size;
    const int r = queueBuffer(s, b, out);
    IOLockLock(s->lock);
    if (r) {
        failed(8, r);
        out.queued = false;
        if (s->pendingFrames) --s->pendingFrames;
    }
    return true;
}

// dfin's answer, once nothing given is still on its way (or at its deadline). The lock held.
int decoderCommand(Session *s, uint32_t command) {
    uint32_t cmd[18] = {command};
    return ioctl(s, IocDecoderCmd, cmd, sizeof cmd, sizeof cmd);
}

// The reply to the dfin that waits, if one does (the lock held, and released while it is answered).
__attribute__((noinline)) void replyFinish(Session *s) {
    if (!s->finishWanted) return;
    Header h;
    h.type = cc("dfin");
    memcpy(h.uuid, s->uuid, 16);
    h.request = s->finishRequest;
    s->finishWanted = false;
    IOLockUnlock(s->lock);
    replyStatus(s->client, h, 0);
    IOLockLock(s->lock);
}

// The dfins of a session whose frames are all handed over, one that comes while another is answered too.
void finishLetGo(Session *s) {
    while (s->finishWanted) replyFinish(s);
}

// When a dfin starts a drain in decode order.
uint64_t finishDrainAt(const Session *s) {
    uint64_t wait;
    nanoseconds_to_absolutetime(uint64_t(FinishDrainMs) * 1000000, &wait);
    return (s->backAt > s->lastInputAt ? s->backAt : s->lastInputAt) + wait;
}

__attribute__((noinline)) void answerFinish(Session *s) {
    if (!s->finishWanted) return;
    // Every given frame fed and some still inside the codec: drain it (once per dfin), in decode order only if they do not come by themselves.
    if (s->pendingFrames && !s->draining && s->inputHead == s->inputTail && mach_absolute_time() < s->finishDeadline &&
        (!s->decodeOrder || mach_absolute_time() >= finishDrainAt(s))) {
        s->draining = true;
        IOLockUnlock(s->lock);
        const int r = decoderCommand(s, DecCmdStop);
        IOLockLock(s->lock);
        if (r) { failed(55, r); s->draining = false; }
        return;
    }
    if (s->pendingFrames && mach_absolute_time() < s->finishDeadline) return;
    // The deadline is for a stuck device or guest, not a slow one: frames still coming out, another FinishMs. The player reads a
    // clip in at once and its dfin waits for the whole clip; the rest of it dropped at two seconds was the clip on screen cut.
    if (s->pendingFrames && s->pendingFrames < s->pendingAtDeadline) {
        s->pendingAtDeadline = s->pendingFrames;
        clock_interval_to_deadline(FinishMs, kMillisecondScale, &s->finishDeadline);
        return;
    }
    if (s->outstandingCount) {
        // Handed over failed, these frames are VideoToolbox's no more: those still waiting go too (isOutstanding keeps the
        // device's late ones from being handed over again).
        discardInputs(s, nullptr, 0);
        IOLockUnlock(s->lock);
        dropOutstanding(s);
        IOLockLock(s->lock);
        s->pendingFrames = 0;
    }
    s->finished = true;
    replyFinish(s);
}

// The first frame after a drain: the decoder takes frames again (the lock held, let go for the command). Not at the drain's end already:
// most often the session is let go then, or begins anew (beginsAnew).
__attribute__((noinline)) bool goOn(Session *s) {
    if (!s->drained || s->inputHead == s->inputTail) return false;
    s->drained = false;
    IOLockUnlock(s->lock);
    const int r = decoderCommand(s, DecCmdStart);
    if (r) failed(56, r);
    IOLockLock(s->lock);
    return true;
}

// A drain's end (its LAST buffer, or EOS): the decoder takes frames again (goOn).
__attribute__((noinline)) void endDrain(Session *s) {
    int64_t *gone = static_cast<int64_t *>(IOMallocData(64 * sizeof(int64_t)));
    IOLockLock(s->lock);
    const bool draining = s->draining;   // not a second time: EOS follows LAST
    s->draining = false;
    if (draining) s->drained = true;
    unsigned goneCount = 0;
    if (draining) {
        for (unsigned i = 0; i < s->outstandingCount;) {
            bool waiting = false;
            for (unsigned at = s->inputTail; at != s->inputHead && !waiting; ++at)
                waiting = s->inputs[at % MaxInputs].frame == s->outstanding[i];
            if (waiting || !gone || goneCount == 64) { ++i; continue; }
            gone[goneCount++] = s->outstanding[i];
            s->outstanding[i] = s->outstanding[--s->outstandingCount];
        }
        s->pendingFrames = s->inputHead - s->inputTail;
    }
    IOLockUnlock(s->lock);
    IOLockWakeup(s->lock, &s->drained, false);
    for (unsigned i = 0; i < goneCount; ++i) handOverDropped(s, gone[i]);
    if (gone) IOFreeData(gone, 64 * sizeof(int64_t));
}

// Whether the session has nothing to do: no frame waiting to be fed, no dfin, no event. Frames may still be inside the codec,
// which keeps the last few of a stream until it is drained.
bool sessionQuiet(const Session *s) {
    return s->inputHead == s->inputTail && !s->finishWanted && !s->draining && s->eventHead == s->eventTail;
}

void closeDevice(Session *s);
void forgetStartMessage(Session *s);
void clearReplay(Session *s);

// --- AV1's frames without an answer (QcomIrisAv1.h) ---
// The device's sequence number of `frame` (the lock held); false for one it was not given, or given FrameTimes frames ago.
bool av1Sequence(const Session *s, int64_t frame, uint32_t &sequence) {
    const Session::FrameTime &t = s->frameTimes[uint64_t(frame) % FrameTimes];
    sequence = t.sequence;
    return t.frame == frame && t.sequence;
}

// The `count` waiting frames VideoToolbox gave first, handed over as dropped.
__attribute__((noinline)) void av1DropFirst(Session *s, unsigned count) {
    for (; count; --count) {
        IOLockLock(s->lock);
        if (!s->outstandingCount) { IOLockUnlock(s->lock); return; }
        unsigned at = 0;
        for (unsigned i = 1; i < s->outstandingCount; ++i) if (s->outstanding[i] < s->outstanding[at]) at = i;
        const int64_t frame = s->outstanding[at];
        s->outstanding[at] = s->outstanding[--s->outstandingCount];
        if (s->pendingFrames) --s->pendingFrames;
        IOLockUnlock(s->lock);
        handOverDropped(s, frame);
    }
}

// The waiting frames given to the device before the `sequence`-th, handed over as dropped; how many.
__attribute__((noinline)) unsigned av1DropBefore(Session *s, uint32_t sequence) {
    for (unsigned n = 0;; ++n) {
        IOLockLock(s->lock);
        unsigned at = 0;
        for (uint32_t given; at < s->outstandingCount; ++at)
            if (av1Sequence(s, s->outstanding[at], given) && qcom_iris_av1_superseded(given, sequence)) break;
        if (at == s->outstandingCount) { IOLockUnlock(s->lock); return n; }
        const int64_t frame = s->outstanding[at];
        s->outstanding[at] = s->outstanding[--s->outstandingCount];
        if (s->pendingFrames) --s->pendingFrames;
        IOLockUnlock(s->lock);
        handOverDropped(s, frame);
    }
}

// A picture for `frame` came: the waiting frames given before it never will.
void av1Supersede(Session *s, int64_t frame) {
    IOLockLock(s->lock);
    uint32_t sequence = 0;
    const bool known = av1Sequence(s, frame, sequence);
    IOLockUnlock(s->lock);
    if (known) qcom_iris_av1_superseded_frames = qcom_iris_av1_superseded_frames + av1DropBefore(s, sequence);
}

// The frame a CAPTURE buffer with a picture or an error is for: the one its timestamp names, or with the switch "match" the one
// given longest ago of those waiting. Noted in the buffer's record.
__attribute__((noinline)) int64_t av1Match(Session *s, const Event &e) {
    int64_t frame = e.sec;
    uint8_t match = isOutstanding(s, frame) ? QcomIrisAv1Matched : QcomIrisAv1Unmatched;
    if (match == QcomIrisAv1Unmatched && e.bytesused && qcom_iris_av1_switches[QcomIrisAv1Match]) {
        uint32_t oldest = 0, sequence;
        IOLockLock(s->lock);
        for (unsigned i = 0; i < s->outstandingCount; ++i) {
            if (!av1Sequence(s, s->outstanding[i], sequence)) continue;
            if (match == QcomIrisAv1MatchedOldest && !qcom_iris_av1_superseded(sequence, oldest)) continue;
            match = QcomIrisAv1MatchedOldest;
            oldest = sequence;
            frame = s->outstanding[i];
        }
        IOLockUnlock(s->lock);
    }
    if (e.record && qcom_iris_av1_record_count - e.record < QCOM_IRIS_AV1_RECORDS)
        qcom_iris_av1_records[(e.record - 1) % QCOM_IRIS_AV1_RECORDS].match = match;
    return frame;
}

// The device answered a frame (`picture`: with one), or can from now on: the time without an answer starts again.
void av1Answered(Session *s, bool picture) {
    IOLockLock(s->lock);
    s->av1QuietSince = mach_absolute_time();
    if (picture && ++s->av1Pictures >= 8) s->av1Stalls = 0;   // fewer also come from a session that then stalls
    IOLockUnlock(s->lock);
}

// The slots the device does not hold given back to it, as after a capture event, which a stalled device never sends; in direct mode
// with a new surface each, up to the first the pool has none for. Whether one was.
__attribute__((noinline)) bool av1Refill(Session *s) {
    bool any = false;
    for (unsigned i = 0; i < s->captureCount; ++i) {
        if (s->capture[i].queued) continue;
        if (s->direct && !s->capture[i].memory && !takeSurface(s, i)) break;
        requeueCapture(s, i);
        any = any || s->capture[i].queued;
    }
    return any;
}

// Frames the device leaves without an answer handed over as dropped (the lock held, and released meanwhile): the player waits for
// each, in VTDecompressionSessionWaitForAsynchronousFrames with a lock its other sessions need. Whether anything changed; if not,
// `deadline` is brought forward to the next look.
__attribute__((noinline)) bool av1Unanswered(Session *s, AbsoluteTime &deadline) {
    if (!av1Session(s) || !qcom_iris_av1_switches[QcomIrisAv1Wait] || !s->outstandingCount || s->evict) return false;
    struct qcom_iris_av1_wait w = {};
    w.outstanding = s->outstandingCount;
    w.untaken = s->inputHead - s->inputTail;
    w.finishing = s->finishWanted;
    w.draining = s->draining;
    w.stalls = s->av1Stalls;
    if (s->captureStreaming)
        for (unsigned i = 0; i < s->captureCount; ++i) if (!s->capture[i].queued) ++w.missing;
    w.starved = s->captureStreaming && w.missing == s->captureCount;
    uint64_t ms, limit;
    nanoseconds_to_absolutetime(1000000, &ms);
    nanoseconds_to_absolutetime(uint64_t(qcom_iris_av1_wait_limit(&w)) * 1000000, &limit);
    const uint64_t quiet = mach_absolute_time() - s->av1QuietSince;
    const uint64_t quietMs = quiet >= limit ? qcom_iris_av1_wait_limit(&w) : quiet / ms;
    enum qcom_iris_av1_verdict verdict = qcom_iris_av1_judge(&w, quietMs);
    if (verdict == QcomIrisAv1Waiting) {
        if (!w.finishing && s->av1QuietSince + limit < deadline) deadline = s->av1QuietSince + limit;
        return false;
    }
    if (verdict == QcomIrisAv1Refill) {
        IOLockUnlock(s->lock);
        const bool any = av1Refill(s);
        IOLockLock(s->lock);
        if (any) s->av1QuietSince = mach_absolute_time();
        // Asking the guest for a surface may take seconds: what came meanwhile (a picture, a finish request, the end) first.
        if (any || s->stopping || s->evict || s->finishWanted || s->eventHead != s->eventTail) return true;
        w.missing = 0;
        verdict = qcom_iris_av1_judge(&w, quietMs);
    }
    ++s->av1Stalls;
    s->av1Pictures = 0;
    qcom_iris_av1_timed_out_frames = qcom_iris_av1_timed_out_frames + w.outstanding;
    if (verdict == QcomIrisAv1Restart) {
        // As when evicted, but not started again from the frames kept: the same ones would stall it the same way.
        qcom_iris_av1_restarts = qcom_iris_av1_restarts + 1;
        clearReplay(s);
        s->evict = true;
    } else {
        s->av1QuietSince = mach_absolute_time();
    }
    IOLockUnlock(s->lock);
    IOLog("vt %u av1: %u frames without an answer (%u not taken%s%s), %s\n", s->v4l2, w.outstanding, w.untaken,
          w.draining ? ", draining" : "", w.starved ? ", no buffer" : "", verdict == QcomIrisAv1Restart ? "session let go" : "dropped");
    if (verdict == QcomIrisAv1Drop) av1DropFirst(s, w.outstanding);   // those given meanwhile have their own time
    IOLockLock(s->lock);
    return true;
}

// The life log's line for a session's end (dinv, -dec, let go): what was still VideoToolbox's then.
void logEnd(Session *s, const char *why) {
    const uint64_t now = mach_absolute_time();
    uint64_t ms;
    nanoseconds_to_absolutetime(1000000, &ms);
    IOLockLock(s->lock);
    const unsigned outstanding = s->outstandingCount, pending = s->pendingFrames, waiting = s->inputHead - s->inputTail;
    const uint64_t sinceIn = s->lastInputAt ? (now - s->lastInputAt) / ms : 0, sinceOut = s->lastOutAt ? (now - s->lastOutAt) / ms : 0;
    IOLockUnlock(s->lock);
    IOLog("vt %u %s: in %u out %u drop %u, %u left (%u pend, %u wait), in %llu out %llu ms ago\n", s->v4l2, why, s->statIn, s->statOut, s->statDropped, outstanding, pending, waiting, sinceIn, sinceOut);
}

// Whether an evicted session lets its device session go now (the lock held): not while a drain started for it brings its last
// frames out, for EvictDrainMs at most. In decode order (decodeOrder) nothing is kept back: at once.
bool evictNow(Session *s) {
    if (!s->evict) return false;
    if (s->decodeOrder) return true;
    if (!s->pendingFrames || s->inputHead != s->inputTail || !s->captureStreaming) return true;
    if (!s->evictDrainUntil) {
        uint64_t wait;
        nanoseconds_to_absolutetime(uint64_t(EvictDrainMs) * 1000000, &wait);
        s->evictDrainUntil = mach_absolute_time() + wait;
        if (!s->draining) {
            s->draining = true;
            IOLockUnlock(s->lock);
            const int r = decoderCommand(s, DecCmdStop);
            IOLockLock(s->lock);
            if (r) { failed(57, r); s->draining = false; return true; }
        }
    }
    return mach_absolute_time() >= s->evictDrainUntil;
}

uint64_t millisecondsToAbsolute(uint32_t ms) {
    uint64_t t;
    nanoseconds_to_absolutetime(uint64_t(ms) * 1000000, &t);
    return t;
}

void workerMain(void *argument, wait_result_t) {
    Session *s = static_cast<Session *>(argument);
    bool idle = false;
    for (;;) {
        IOLockLock(s->lock);
        for (;;) {
            if (s->stopping || evictNow(s) || s->eventHead != s->eventTail) break;
            if (goOn(s) || feedInput(s)) continue;
            answerFinish(s);
            if (s->stopping || evictNow(s) || s->eventHead != s->eventTail) break;
            // From the last frame given or handed over: many given at once can take the device longer than that.
            const uint64_t keepUntil = (s->lastOutAt > s->lastInputAt ? s->lastOutAt : s->lastInputAt) + millisecondsToAbsolute(IdleCloseMs);
            if (s->kept.idleBytes() && (!keeping() || mach_absolute_time() >= keepUntil)) {   // paused: what the slots hold stays wired
                const bool tight = !keeping();
                IOLockUnlock(s->lock);
                s->kept.releaseIdle(vt_host_kept, tight);
                IOLockLock(s->lock);
                continue;
            }
            // The lock screen's player reads each clip to its end with a new session and lets the old one go only much later
            // (its -dec): each held its device session, some 300 MB of the host's memory and one of the reference decoder's eight, until
            // the host ran out (and the reference decoder refused the ninth). A session with every frame handed over after a dfin, or given
            // none for IdleCloseMs, let its device session go. Only the first now: the player opens the next clip's session ahead,
            // gives it its first frame (the clip's one sync sample) and nothing more for seconds -- closed then, it had nothing to
            // start again from (11-04). Sessions left open are makeRoom's.
            // In decode order not at the dfin already, but once nothing came for IdleCloseMs: the player may only have waited for its
            // pictures. One that does so all the time (waits) keeps it.
            if (sessionQuiet(s) && s->finished && !s->pendingFrames &&
                (!s->decodeOrder || (!s->waits && mach_absolute_time() - s->lastInputAt >= millisecondsToAbsolute(IdleCloseMs)))) {
                idle = true;
                break;
            }
            AbsoluteTime deadline;
            clock_interval_to_deadline(IdleCloseMs, kMillisecondScale, &deadline);
            // Up in time to release them, before the VPU's autosuspend (1.5 s after its last command).
            if (s->kept.idleBytes() && keepUntil < deadline) deadline = keepUntil;
            if (!s->decodeOrder && sessionQuiet(s) && s->pendingFrames && s->captureStreaming && !s->idleDrained) {
                uint64_t idleFor;
                nanoseconds_to_absolutetime(uint64_t(IdleDrainMs) * 1000000, &idleFor);
                if (mach_absolute_time() - s->lastInputAt >= idleFor) {
                    s->idleDrained = s->draining = true;
                    const unsigned pending = s->pendingFrames, outstanding = s->outstandingCount;
                    IOLockUnlock(s->lock);
                    IOLog("vt %u idle drain (%u pending, %u outstanding)\n", s->v4l2, pending, outstanding);
                    const int r = decoderCommand(s, DecCmdStop);
                    IOLockLock(s->lock);
                    if (r) { failed(58, r); s->draining = false; }
                    continue;
                }
                if (s->lastInputAt + idleFor < deadline) deadline = s->lastInputAt + idleFor;
            }
            if (s->finishWanted && s->finishDeadline < deadline) deadline = s->finishDeadline;
            if (s->finishWanted && s->decodeOrder && s->pendingFrames && !s->draining && s->inputHead == s->inputTail && finishDrainAt(s) < deadline)
                deadline = finishDrainAt(s);
            if (s->evictDrainUntil && s->evictDrainUntil < deadline) deadline = s->evictDrainUntil;
            if (av1Unanswered(s, deadline)) continue;
            IOLockSleepDeadline(s->lock, &s->events, deadline, THREAD_UNINT);
        }
        if (idle || (s->evict && !s->stopping && evictNow(s))) {
            // Let go: what still waits and what is inside the codec handed over (dropped), the device session closed. The next
            // frame that is a sync sample starts a new one (queueFrame); those before it are dropped.
            const bool evicted = !idle;
            // First, in the lock's hold the letting go was decided in: a frame given from here on is not queued (queueFrame), and
            // every one queued before is handed over below.
            s->idleClosed = true;
            s->resync = true;
            discardInputs(s, nullptr, 0);
            if (s->outstandingCount) {
                IOLockUnlock(s->lock);
                dropOutstanding(s);
                IOLockLock(s->lock);
            }
            s->pendingFrames = 0;
            s->drained = false;
            s->evict = false;
            s->evictDrainUntil = 0;
            s->draining = false;
            // A dfin still waiting: every frame is handed over now.
            finishLetGo(s);
            IOLockUnlock(s->lock);
            if (evicted) logEnd(s, "let go");
            closeDevice(s);
            IOLockLock(s->lock);
            finishLetGo(s);   // one that came meanwhile: no worker answers it later
            break;
        }
        if (s->stopping) break;
        const Event e = s->events[s->eventTail++ % 64];
        IOLockUnlock(s->lock);
        if (e.kind == MediaEvtEvent && e.type == EventSourceChange) {
            // While CAPTURE streams the pictures from before still come, into the buffers there are, up to one marked LAST.
            if (s->captureStreaming) s->streamChange = true;
            else setUpCapture(s);
            if (av1Session(s)) av1Answered(s, false);
        } else if (e.kind == MediaEvtDqbuf && e.type == TypeOutputMplane && e.index < OutputBuffers) {
            IOLockLock(s->lock);
            s->output[e.index].queued = false;
            IOLockUnlock(s->lock);
        } else if (e.kind == MediaEvtDqbuf && e.type == TypeCaptureMplane && e.index < s->captureCount) {
            s->capture[e.index].queued = false;
            s->backAt = mach_absolute_time();
            bool handedOver = false, answered = false;
            const bool av1 = av1Session(s);
            const int64_t frame = av1 ? av1Match(s, e) : e.sec;
            if (e.bytesused && !(e.flags & BufFlagError) && isOutstanding(s, frame)) {
                if (av1 && qcom_iris_av1_switches[QcomIrisAv1Wait]) av1Supersede(s, frame);
                handedOver = emitFrame(s, e.index, frame, e.bytesused);
                forgetFrame(s, frame);
                answered = true;
                IOLockLock(s->lock);
                if (s->pendingFrames) --s->pendingFrames;
                IOLockUnlock(s->lock);
            } else if ((e.flags & BufFlagError) && isOutstanding(s, frame)) {
                // The device could not decode it (after a drain: the references it let go): dropped, now.
                forgetFrame(s, frame);
                handOverDropped(s, frame);
                answered = true;
                IOLockLock(s->lock);
                if (s->pendingFrames) --s->pendingFrames;
                IOLockUnlock(s->lock);
            }
            const bool change = (e.flags & BufFlagLast) && changeAtLast(s->streamChange, vt_host_size_change);
            if ((e.flags & BufFlagLast) && !change) endDrain(s);
            if (handedOver) dropSurface(s, s->capture[e.index]);
            if (change) {
                changeCapture(s);
            } else if (!s->direct) {
                requeueCapture(s, e.index);
            } else {
                // Every slot without a surface (this one, or one an earlier Dbuf failed for) takes one and goes back.
                for (unsigned i = 0; i < s->captureCount; ++i) {
                    if (s->capture[i].queued) continue;
                    if (!s->capture[i].memory && !takeSurface(s, i)) {
                        if (!s->stopping) failed(82, int32_t(i));
                        continue;
                    }
                    requeueCapture(s, i);
                }
            }
            if (change && av1) av1Answered(s, false);
            if (av1 && answered) av1Answered(s, e.bytesused && !(e.flags & BufFlagError));   // after the surfaces, each of which may take seconds
        } else if (e.kind == MediaEvtEvent && e.type == EventEos) {
            // Inside a change: the LAST flag without a buffer.
            if (!changeAtLast(s->streamChange, vt_host_size_change)) {
                endDrain(s);
            } else {
                changeCapture(s);
                if (av1Session(s)) av1Answered(s, false);
            }
        } else if (e.kind == MediaEvtError) {
            // The device session is gone (the firmware failed it): let it go as when evicted, a new one at the next sync.
            failed(70, 0);
            IOLockLock(s->lock);
            s->evict = true;
            IOLockUnlock(s->lock);
        }
    }
    // A dfin that came after the worker's last look: no one answers it after this thread. Stopped by teardown, the pictures still inside are
    // handed over after this, so teardown answers it behind them.
    if (!s->stopping) finishLetGo(s);
    s->workerRunning = false;
    IOLockWakeup(s->lock, &s->workerRunning, false);   // before the lock is let go: after that the session may be freed
    IOLockUnlock(s->lock);
    thread_terminate(current_thread());
}

// --- The encoder ----------------------------------------------------------------------------------------------------------
// The exchange VideoToolbox's ParavirtualizedVideoEncoder has with a host (recorded by replaying a guest's messages through
// macOS's host session): +enc, esta (,vdi the size; the host sends Epba, the pixel buffers it takes), both inside
// VTCompressionSessionCreate, with the options given to it as eset before; then esup, eset/emul (the app's properties), epfr, efrm (,frm ,pts ,dur ,uui and the frame's IOSurface; answered at once, asynchronous), then for each coded
// frame Efds when the stream's parameter sets are new (,cod ,wdt ,hgt ,ext with the avcC/hvcC: the guest makes the description
// and answers with it) and Eemt (,frm ,err ,efl ,uui and ,sbf the sample buffer: atoms sbuf{opts stia sdat nsmp ssiz fdsc{mdia
// vdim codc extn{dict}} sary{aray{dict}}}, little endian inside, keys as strings or indices; a message to the guest is at most
// 16 KiB, so a larger one goes in pieces flagged 0x10, the last with the request), ecfr (answered once every frame given is
// handed over), einv, -enc. Over iris media's stateful encoder: OUTPUT tightly packed NV12, CAPTURE the bitstream (Annex B,
// the parameter sets alone in a buffer of their own or before a key frame), V4L2_ENC_CMD_STOP to drain.
void teardown(Session *s, bool ending = false);

enum : uint32_t { IocEncoderCmd = 77, EncCmdStart = 0, EncCmdStop = 1, BufFlagKeyframe = 0x8 };
constexpr uint32_t MaxGuestMessage = 16384;

__attribute__((noinline)) void plistLeaf(AtomOut &a, uint32_t type, char kind, const void *data, uint32_t n) {
    uint8_t *buffer = static_cast<uint8_t *>(IOMalloc(512));
    if (!buffer) { a.leaf(type, nullptr, 0); return; }
    const uint32_t size = tinyPlist(buffer, 512, kind, data, n);
    if (size) a.leaf(type, buffer, size);
    else a.leaf(type, nullptr, 0);
    IOFree(buffer, 512);
}

// A CMTime of a 'para' (value, timescale, flags, epoch; big endian) as CMTime's own memory (little endian).
void cmTimeLittle(const uint8_t *big, uint8_t *little) {
    const uint64_t value = be64(big), epoch = be64(big + 16);
    const uint32_t scale = be32(big + 8), flags = be32(big + 12);
    memcpy(little, &value, 8);
    memcpy(little + 8, &scale, 4);
    memcpy(little + 12, &flags, 4);
    memcpy(little + 16, &epoch, 8);
}

bool hevcSession(const Session *s) { return s->codec == cc("hvc1") || s->codec == cc("hev1"); }
bool rawBitstreamSession(const Session *s) { return av1Session(s) || s->codec == cc("vp09"); }
uint32_t v4l2Fourcc(uint32_t codec) {
    if (codec == cc("avc1")) return cc("462H");
    if (codec == cc("vp09")) return cc("09PV");   // 'VP90' LE = 0x30395056
    if (codec == cc("av01")) return cc("10VA");   // 'AV01' LE = 0x31305641
    return cc("CVEH");                            // 'HEVC' LE = 0x43564548
}

// The avcC or hvcC of the session's parameter sets.
uint32_t configurationRecord(const Session *s, uint8_t *out, uint32_t capacity) {
    if (!hevcSession(s)) {
        if (s->spsSize < 4 || !s->ppsSize || 11 + s->spsSize + s->ppsSize > capacity) return 0;
        uint32_t at = 0;
        out[at++] = 1; out[at++] = s->sps[1]; out[at++] = s->sps[2]; out[at++] = s->sps[3];
        out[at++] = 0xff;   // 4-byte NAL lengths
        out[at++] = 0xe1;   // one SPS
        out[at++] = uint8_t(s->spsSize >> 8); out[at++] = uint8_t(s->spsSize);
        memcpy(out + at, s->sps, s->spsSize); at += s->spsSize;
        out[at++] = 1;
        out[at++] = uint8_t(s->ppsSize >> 8); out[at++] = uint8_t(s->ppsSize);
        memcpy(out + at, s->pps, s->ppsSize); at += s->ppsSize;
        return at;
    }
    return hevcConfigurationRecord(s->vps, s->vpsSize, s->sps, s->spsSize, s->pps, s->ppsSize, out, capacity);
}

// The colours a coded stream's format description names besides its parameter sets: `colour`, a CidSignalColor.
constexpr uint32_t ColourFullRange = 1u << 25;
constexpr const char *ColourKeys[3] = {"CVImageBufferColorPrimaries", "CVImageBufferTransferFunction", "CVImageBufferYCbCrMatrix"};
const char *colourName(uint32_t colour, unsigned kind) {
    return qcom_iris_apple_color_name(uint8_t(colour >> (16 - 8 * kind)), qcom_iris_color_kind(kind));
}
bool fullRangeFormat(uint32_t pixelFormat) { return pixelFormat == qcom_iris_apple_pixel_format(false, true); }

// Efds: the guest makes the stream's format description (and answers with it, which this host does not need).
__attribute__((noinline)) bool describeToGuest(Session *s, uint32_t colour) {
    uint8_t *record = static_cast<uint8_t *>(IOMalloc(1024));
    if (!record) return false;
    const uint32_t recordSize = configurationRecord(s, record, 1024);
    if (!recordSize) { IOFree(record, 1024); failed(80, int32_t(s->spsSize)); return false; }
    Plist *p = new Plist();
    uint8_t *message = static_cast<uint8_t *>(IOMallocZero(4096));
    bool sent = false;
    if (p && message) {
        const int atomKeys[1] = {p->string(hevcSession(s) ? "hvcC" : "avcC")};
        const int atomValues[1] = {p->data(record, recordSize)};
        int keys[6] = {p->string("FormatName"), p->string("SampleDescriptionExtensionAtoms")};
        int values[6] = {p->string(hevcSession(s) ? "HEVC" : "H.264"), p->dict(atomKeys, atomValues, 1)};
        uint32_t count = 2;
        for (unsigned i = 0; i < 3; ++i)
            if (const char *name = colourName(colour, i)) { keys[count] = p->string(ColourKeys[i]); values[count++] = p->string(name); }
        if (colour & ColourFullRange) { keys[count] = p->string("FullRangeVideo"); values[count++] = p->boolean(true); }
        const int extensions = p->dict(keys, values, count);
        const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
        Writer w(message, 4096);
        w.header(cc("Efds"), FlagHostRequest, s->uuid, request);
        w.s32(cc(",cod"), int32_t(s->codec));
        w.s32(cc(",wdt"), int32_t(s->width));
        w.s32(cc(",hgt"), int32_t(s->height));
        w.plist(cc(",ext"), *p, extensions);
        sent = hostRequest(s, w, message, request) && !s->replyError;
        if (!sent) failed(81, s->replyError);
    }
    delete p;
    if (message) IOFree(message, 4096);
    IOFree(record, 1024);
    return sent;
}

// One entry of an atom dictionary: a string (a 'strk' as a key is; the guest refuses a 'strv'), a boolean or data.
void dictionaryLeaf(AtomOut &a, const char *key, uint32_t type, char kind, const void *data, uint32_t n) {
    const uint32_t entry = a.begin(cc("keyv"));
    stringKey(a, key);
    plistLeaf(a, type, kind, data, n);
    a.end(entry);
}

// Eemt: one coded frame (length-prefixed NAL units), or a frame dropped (data null).
__attribute__((noinline)) void emitEncoded(Session *s, const Session::Frame &f, const uint8_t *data, uint32_t size, bool key, int32_t error) {
    // DPBRequirements, AttachDPB or SetDPB mark VCPRealtimeEncoder's inner session: only it reads a DecodedPictureBuffer
    // attachment.
    const bool dpbSession = f.attachDpb || s->encDpbEnabled;
    uint32_t dpbEntries = 0;
    if (data && dpbSession) {
        IOLockLock(s->lock);
        const vtwire::DpbState *incoming = s->encHasPendingSetDpb ? &s->encPendingSetDpb : nullptr;
        vtwire::advanceDpb(s->encDpb, incoming, key, f.nonRefFrame,
                           int64_t(be64(f.pts)), int32_t(be32(f.pts + 8)));
        s->encHasPendingSetDpb = false;
        dpbEntries = s->encDpb.count;
        IOLockUnlock(s->lock);
    }
    const uint32_t capacity = size + 4096u + dpbEntries * 3072u;
    uint8_t *sbuf = static_cast<uint8_t *>(IOMalloc(capacity));
    uint8_t *message = static_cast<uint8_t *>(IOMalloc(MaxGuestMessage));
    if (!sbuf || !message) { if (sbuf) IOFree(sbuf, capacity); if (message) IOFree(message, MaxGuestMessage); return; }
    uint32_t sbufSize = 0;
    if (data) {
        AtomOut a(sbuf, capacity);
        const uint32_t top = a.begin(cc("sbuf"));
        uint8_t pts[24], duration[24], timing[72] = {};
        cmTimeLittle(f.pts, pts);
        cmTimeLittle(f.duration, duration);
        a.leaf(cc("opts"), pts, 24);
        memcpy(timing, duration, 24);
        memcpy(timing + 24, pts, 24);
        memcpy(timing + 48, pts, 24);   // DTS == PTS (no B-frames / no reordering)
        a.leaf(cc("stia"), timing, 72);
        a.leaf(cc("sdat"), data, size);
        const uint32_t one = 1;
        a.leaf(cc("nsmp"), &one, 4);
        a.leaf(cc("ssiz"), &size, 4);
        const uint32_t fdsc = a.begin(cc("fdsc"));
        const uint32_t media = cc("vide"), codec = s->codec;
        const int32_t dimensions[2] = {int32_t(s->width), int32_t(s->height)};
        a.leaf(cc("mdia"), &media, 4);   // little endian, as CoreMedia keeps a FourCC
        a.leaf(cc("vdim"), dimensions, 8);
        a.leaf(cc("codc"), &codec, 4);
        uint8_t *record = static_cast<uint8_t *>(IOMalloc(1024));
        const uint32_t recordSize = record ? configurationRecord(s, record, 1024) : 0;
        const uint32_t extn = a.begin(cc("extn"));
        const uint32_t dict = a.begin(cc("dict"));
        const uint32_t entry = a.begin(cc("keyv"));
        stringKey(a, "SampleDescriptionExtensionAtoms");
        const uint32_t atoms = a.begin(cc("dict"));
        const uint32_t atomEntry = a.begin(cc("keyv"));
        stringKey(a, hevcSession(s) ? "hvcC" : "avcC");
        plistLeaf(a, cc("datv"), 'd', record, recordSize);
        if (record) IOFree(record, 1024);
        a.end(atomEntry);
        a.end(atoms);
        a.end(entry);
        for (unsigned i = 0; i < 3; ++i)
            if (const char *name = colourName(f.colour, i)) dictionaryLeaf(a, ColourKeys[i], cc("strk"), 's', name, uint32_t(strlen(name)));
        if (f.colour & ColourFullRange) dictionaryLeaf(a, "FullRangeVideo", cc("bulv"), 'b', nullptr, 1);
        a.end(dict);
        a.end(extn);
        a.end(fdsc);
        const uint32_t sary = a.begin(cc("sary"));
        const uint32_t array = a.begin(cc("aray"));
        // A sync sample has no NotSync at all (WebRTC and others test for the key, not its value).
        const uint32_t attachments = a.begin(cc("dict"));
        if (!key) dictionaryLeaf(a, "NotSync", cc("bulv"), 'b', nullptr, 1);
        dictionaryLeaf(a, "DependsOnOthers", cc("bulv"), 'b', nullptr, key ? 0 : 1);
        if (dpbSession) appendDpbAttachment(a, s->encDpb, s->width, s->height);
        a.end(attachments);
        a.end(array);
        a.end(sary);
        a.end(top);
        if (!a.ok()) { failed(82, int32_t(size)); error = -12902; }
        else sbufSize = a.size();
    }
    // The head parameters, then the sample buffer in pieces of what fits a message.
    const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
    uint32_t sent = 0;
    bool first = true;
    for (;;) {
        Writer w(message, MaxGuestMessage);
        const uint32_t room = first ? MaxGuestMessage - 48 - 24 - 20 - 20 - 32 - 16 : MaxGuestMessage - 48 - 16;
        const uint32_t chunk = sbufSize - sent < room ? sbufSize - sent : room;
        const bool last = sent + chunk == sbufSize;
        w.header(cc("Eemt"), last ? FlagHostRequest : 0x10, s->uuid, last ? request : 0);
        if (first) {
            w.s64(cc(",frm"), f.frame);
            w.s32(cc(",err"), error);
            w.u32(cc(",efl"), error ? 3 : 1);   // kVTEncodeInfo_Asynchronous, | FrameDropped
            w.uuid(cc(",uui"), f.uuid);
        }
        if (chunk) {
            uint8_t prefix[16];
            put32(prefix, 16 + chunk);
            put32(prefix + 4, cc("para"));
            put32(prefix + 8, cc(",sbf"));
            put32(prefix + 12, cc("=sbf"));
            if (w.size() + 16 + chunk <= MaxGuestMessage) {
                memcpy(message + w.size(), prefix, 16);
                memcpy(message + w.size() + 16, sbuf + sent, chunk);
            }
        }
        const uint32_t length = w.size() + (chunk ? 16 + chunk : 0);
        sent += chunk;
        first = false;
        if (last) {
            // The final piece is the host's request: sent and waited for as one.
            IOLockLock(s->lock);
            s->awaitedRequest = request;
            s->replied = false;
            IOLockUnlock(s->lock);
            vt_host_replies = vt_host_replies + 1;
            const bool queued = s->client->send(s->client->transport, message, length);
            bool replied = false;
            IOLockLock(s->lock);
            if (queued) {
                AbsoluteTime deadline;
                clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
                while (!s->replied && !s->stopping)
                    if (IOLockSleepDeadline(s->lock, &s->replied, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
                replied = s->replied;
            }
            s->awaitedRequest = 0;
            IOLockUnlock(s->lock);
            if (replied && !error) vt_host_frames_out = vt_host_frames_out + 1;
            if (!replied) failed(83, int32_t(request));
            break;
        }
        vt_host_replies = vt_host_replies + 1;
        if (!s->client->send(s->client->transport, message, length)) {
            // Never stream trailing chunks after a dropped piece: abort cleanly instead of
            // stalling 2s for a corrupted frame reply.
            failed(83, int32_t(request));
            break;
        }
    }
    IOFree(sbuf, capacity);
    IOFree(message, MaxGuestMessage);
}

int setEncControl(Session *s, uint32_t cid, uint32_t value) {
    if (!s || !s->open) return -1;
    uint32_t control[2] = {cid, value};
    return ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
}

uint32_t effectiveEncoderBitrate(const Session *s) {
    if (!s) return 20000000u;
    if (s->encBitrate) return s->encBitrate;
    if (s->encDataRateBps) return s->encDataRateBps;
    return 20000000u;
}

void applyEncoderBitrate(Session *s) {
    if (!s || !s->open) return;
    const uint32_t target = s->encBitrate ? s->encBitrate : s->encDataRateBps;
    if (target) (void)setEncControl(s, CidBitrate, target);
    if (s->encPeakBitrate) (void)setEncControl(s, CidBitratePeak, s->encPeakBitrate);
}

void applyEncoderProfileLevel(Session *s) {
    if (!s || !s->open || s->outputStreaming) return;
    const bool hevc = hevcSession(s);
    if (s->encProfileSet) (void)setEncControl(s, hevc ? CidHevcProfile : CidH264Profile, s->encProfile);
    const uint32_t level = s->encLevel >= 0 ? uint32_t(s->encLevel)
                                            : (hevc ? autoHevcLevel(s->width, s->height, s->encFps)
                                                    : autoH264Level(s->width, s->height, s->encFps));
    (void)setEncControl(s, hevc ? CidHevcLevel : CidH264Level, level);
    if (!hevc && s->encEntropyMode >= 0) (void)setEncControl(s, CidH264Entropy, uint32_t(s->encEntropyMode));
}

// The GOP the device opens with (IrisSession.c, QcomIrisCapGopSize): what a session with no key frame interval of its own
// runs at, also after AllowTemporalCompression comes back on from all-intra.
constexpr uint32_t DeviceDefaultGop = 2 * 30 - 1;

void applyEncoderGop(Session *s) {
    if (!s || !s->open) return;
    if (!s->encAllowTemporal) {
        (void)setEncControl(s, CidGopSize, 0);
        return;
    }
    uint32_t interval = s->encGopFrames;
    if (s->encGopDurationMs) {
        const uint64_t rate = s->encProps > 1 && s->encToldRate ? s->encToldRate : encoderFrameRate(s->encExpectedRate, 0, false);
        const uint64_t fromDur = (((uint64_t(s->encGopDurationMs) * rate) >> 16) + 500ull) / 1000ull;
        const uint32_t durFrames = fromDur ? (fromDur > 0x7fffffffu ? 0x7fffffffu : uint32_t(fromDur)) : 1u;
        if (!interval || durFrames < interval) interval = durFrames;
    }
    const uint32_t gop = !interval ? DeviceDefaultGop : interval > 1 ? interval - 1 : 0;
    (void)setEncControl(s, CidGopSize, gop);
}

// The pictures a second the firmware shares the bit rate out over: told too few, it gives every picture too many bits. Before the
// start the app's ExpectedFrameRate; with encProps 2 the worker calls it for every frame, with the rate of the frames themselves.
void applyEncoderFrameRate(Session *s) {
    if (!s->open) return;
    const uint32_t rate = encoderFrameRate(s->encExpectedRate, s->encMeter.q16, s->encRealTime);
    if (!frameRateMoved(s->encToldRate, rate)) return;
    uint32_t parm[51] = {TypeCaptureMplane, 0, 0, 1u << 16, rate};   // struct v4l2_streamparm: one picture lasts 65536 / rate
    if (const int r = ioctl(s, IocSParm, parm, sizeof parm, sizeof parm)) {
        failed(100, r);
        s->encProps = 1;
        return;
    }
    s->encToldRate = rate;
    if (s->encGopDurationMs) applyEncoderGop(s);
}

// The colours the stream names (its VUI): the app's, and whether the frames given are full range.
uint32_t encoderColour(const Session *s, bool fullRange) {
    return uint32_t(s->encColour[0]) << 16 | uint32_t(s->encColour[1]) << 8 | s->encColour[2] | (fullRange ? ColourFullRange : 0);
}
// Whether the stream names other colours from now on.
bool applyEncoderColour(Session *s, uint32_t colour) {
    if (colour == s->encToldColour || (colour && colour == s->encRefusedColour)) return false;
    if (const int r = setEncControl(s, CidSignalColor, colour)) {
        failed(101, r);
        s->encRefusedColour = colour;
        return false;
    }
    s->encToldColour = colour;
    return true;
}

void applyEncoderProperty(Session *s, const char *key, const BplistView &bp, uint64_t valIdx) {
    if (!s || !key) return;
    constexpr int64_t kMinBps = 100000, kMaxBps = 160000000;
    if (!strcmp(key, "AverageBitRate")) {
        int64_t v = 0;
        if (bp.readInt64(valIdx, v) && v > 0) {
            if (v < kMinBps) v = kMinBps;
            if (v > kMaxBps) v = kMaxBps;
            s->encBitrate = uint32_t(v);
            s->encBitrateMode = 0;
            applyEncoderBitrate(s);
        }
    } else if (!strcmp(key, "ConstantBitRate")) {
        int64_t v = 0;
        if (bp.readInt64(valIdx, v) && v > 0) {
            if (v < kMinBps) v = kMinBps;
            if (v > kMaxBps) v = kMaxBps;
            s->encBitrate = uint32_t(v);
            s->encBitrateMode = 1;
            if (s->open) (void)setEncControl(s, CidBitrateMode, 1);
            applyEncoderBitrate(s);
        }
    } else if (!strcmp(key, "DataRateLimits")) {
        int64_t bytes = 0, millis = 0;
        if (bp.readRateLimitPair(valIdx, bytes, millis) && bytes > 0 && millis > 0) {
            int64_t bps = int64_t(((__int128)bytes * 8000) / millis);
            if (bps < kMinBps) bps = kMinBps;
            if (bps > kMaxBps) bps = kMaxBps;
            s->encDataRateBps = uint32_t(bps);
            applyEncoderBitrate(s);
        }
    } else if (!strcmp(key, "ExpectedFrameRate")) {
        int64_t v = 0;
        if (bp.readScaledNumber(valIdx, 65536, v) && v > 0) {
            if (v > 240 << 16) v = 240 << 16;
            if (v < 1 << 16) v = 1 << 16;
            s->encExpectedRate = uint32_t(v);
            s->encFps = uint32_t(v + 32768) >> 16;
            applyEncoderGop(s);
        }
    } else if (!strcmp(key, "MaxKeyFrameInterval")) {
        int64_t v = 0;
        if (bp.readInt64(valIdx, v) && v >= 0) {
            if (v > 0x7fffffff) v = 0x7fffffff;
            s->encGopFrames = uint32_t(v);
            applyEncoderGop(s);
        }
    } else if (!strcmp(key, "MaxKeyFrameIntervalDuration")) {
        int64_t ms = 0;
        if (bp.readScaledNumber(valIdx, 1000, ms) && ms >= 0) {
            if (ms > 3600000) ms = 3600000;
            s->encGopDurationMs = uint32_t(ms);
            applyEncoderGop(s);
        }
    } else if (!strcmp(key, "VBVMaxBitRate")) {
        int64_t v = 0;
        if (bp.readInt64(valIdx, v) && v > 0) {
            if (v < kMinBps) v = kMinBps;
            if (v > kMaxBps) v = kMaxBps;
            s->encPeakBitrate = uint32_t(v);
            if (s->open) (void)setEncControl(s, CidBitratePeak, s->encPeakBitrate);
        }
    } else if (!strcmp(key, "ProfileLevel")) {
        char val[64] = "";
        ProfileLevelSpec spec = {};
        if (bp.readString(valIdx, val, sizeof val) && parseProfileLevel(val, hevcSession(s), spec)) {
            s->encProfile = spec.profile;
            s->encLevel = spec.level;
            s->encProfileSet = true;
            s->encProfileLevelName = spec.canonical;
            applyEncoderProfileLevel(s);
        }
    } else if (!strcmp(key, "H264EntropyMode")) {
        char val[16] = "";
        if (!hevcSession(s) && bp.readString(valIdx, val, sizeof val)) {
            if (!strcmp(val, "CAVLC")) s->encEntropyMode = 0;
            else if (!strcmp(val, "CABAC")) s->encEntropyMode = 1;
            applyEncoderProfileLevel(s);
        }
    } else if (!strcmp(key, "ColorPrimaries") || !strcmp(key, "TransferFunction") || !strcmp(key, "YCbCrMatrix")) {
        const qcom_iris_color_kind kind = key[0] == 'C' ? QcomColorPrimaries : key[0] == 'T' ? QcomColorTransfer : QcomColorMatrix;
        char val[32] = "";
        s->encColour[kind] = bp.readString(valIdx, val, sizeof val) ? qcom_iris_apple_color_code(val, kind) : 0;
    } else if (!strcmp(key, "AllowFrameReordering")) {
        bool b = false;
        if (bp.readBool(valIdx, b)) s->encAllowReordering = b;
    } else if (!strcmp(key, "AllowTemporalCompression")) {
        bool b = true;
        if (bp.readBool(valIdx, b)) {
            s->encAllowTemporal = b;
            applyEncoderGop(s);
        }
    } else if (!strcmp(key, "AllowOpenGOP")) {
        bool b = false;
        if (bp.readBool(valIdx, b)) s->encAllowOpenGop = b;
    } else if (!strcmp(key, "PrioritizeEncodingSpeedOverQuality")) {
        bool b = false;
        if (bp.readBool(valIdx, b)) s->encPrioritizeSpeed = b;
    } else if (!strcmp(key, "RealTime")) {
        bool b = false;
        if (bp.readBool(valIdx, b)) s->encRealTime = b;
    } else if (!strcmp(key, "EnableLowLatencyRateControl")) {
        bool b = false;
        if (bp.readBool(valIdx, b)) s->encLowLatency = b;
    } else if (!strcmp(key, "Priority")) {
        int64_t v = 0;
        if (bp.readInt64(valIdx, v) && v >= 0) {
            if (v > 100) v = 100;
            s->encPriority = uint32_t(v);
        }
    } else if (!strcmp(key, "MinAllowedFrameQP")) {
        int64_t v = 0;
        if (bp.readInt64(valIdx, v) && v >= 0) {
            if (v > 51) v = 51;
            s->encMinQp = uint32_t(v);
        }
    } else if (!strcmp(key, "MaxAllowedFrameQP")) {
        int64_t v = 0;
        if (bp.readInt64(valIdx, v) && v >= 0) {
            if (v > 51) v = 51;
            s->encMaxQp = uint32_t(v);
        }
    } else if (!strcmp(key, "Quality")) {
        int64_t q = 0;
        if (bp.readScaledNumber(valIdx, 1000, q)) {
            if (q < 0) q = 0;
            if (q > 1000) q = 1000;
            s->encQualityMilli = int32_t(q);
        }
    } else if (!strcmp(key, "DPBRequirements")) {
        s->encDpbEnabled = true;
        bp.forEachDict(valIdx, [&](const char *dk, uint64_t dv) {
            int64_t nf = 0;
            if (!strcmp(dk, "NumberOfFrames") && bp.readInt64(dv, nf) && nf > 0) {
                if (nf > int64_t(vtwire::DpbState::MaxEntries)) nf = int64_t(vtwire::DpbState::MaxEntries);
                s->encDpb.maxEntries = uint32_t(nf);
            }
        });
    }
}

void retireFrame(Session *s, Session::Frame *f);

// The oldest frame not yet fed, into a free OUTPUT buffer as tightly packed NV12 (the lock held, released for the copy).
bool feedFrame(Session *s) {
    unsigned index = OutputBuffers;
    for (unsigned i = 0; i < OutputBuffers; ++i) if (!s->output[i].queued) { index = i; break; }
    if (index == OutputBuffers) return false;
    Session::Frame *f = nullptr;
    for (unsigned i = s->frameTail; i != s->frameHead; ++i)
        if (!s->frames[i % 64].fed) { f = &s->frames[i % 64]; break; }
    if (!f) return false;
    f->fed = true;
    bool forceKey = f->forceKeyFrame;
    f->forceKeyFrame = false;
    s->output[index].queued = true;
    const SurfaceView view = f->view;
    const int64_t frame = f->frame;
    int64_t us = 0;
    const bool timed = s->encProps > 1 && cmTimeUs(f->pts, us);
    IOLockUnlock(s->lock);
    if (timed) {
        s->encMeter.add(us);
        applyEncoderFrameRate(s);
    }
    if (s->encProps) {
        // The colours are in the sequence header, which only a key frame brings anew. With encProps 1 just the frames' range is
        // followed: it is what the bytes of this one mean.
        uint32_t colour = encoderColour(s, fullRangeFormat(view.format));
        if (s->encProps == 1) colour = (colour & ColourFullRange) | (s->encToldColour & ~ColourFullRange);
        if (applyEncoderColour(s, colour)) forceKey = true;
    }
    f->colour = s->encToldColour;
    Mapped &out = s->output[index];
    const uint32_t w = s->width, h = s->height;
    const uint32_t stride = s->encStride ? s->encStride : ((w + 127u) & ~127u);
    const uint32_t scanline = s->encScanline ? s->encScanline : ((h + 31u) & ~31u);
    const uint32_t uvScanlines = (((h + 1u) >> 1) + 15u) & ~15u;
    const uint32_t need = (stride * scanline + stride * uvScanlines + 4095u) & ~4095u;
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(view.base, view.size, kIODirectionInOut, s->client->task);
    IOMemoryMap *map = memory && memory->prepare() == kIOReturnSuccess ? memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere) : nullptr;
    const uint8_t *surface = map ? reinterpret_cast<const uint8_t *>(map->getVirtualAddress()) : nullptr;
    if (surface && need <= out.length) {
        for (uint32_t y = 0; y < h && y < view.plane[0].height; ++y)
            memcpy(out.bytes + uint64_t(y) * stride, surface + view.plane[0].offset + y * view.plane[0].bytesPerRow, w);
        for (uint32_t y = 0; y < h / 2 && y < view.plane[1].height; ++y)
            memcpy(out.bytes + uint64_t(stride) * scanline + uint64_t(y) * stride, surface + view.plane[1].offset + y * view.plane[1].bytesPerRow, w);
    } else {
        failed(84, int32_t(need));
    }
    OSSafeReleaseNULL(map);
    if (memory) { memory->complete(); memory->release(); }
    if (forceKey) (void)setEncControl(s, CidForceKeyFrame, 1);
    V4l2Buffer b = {};
    b.index = index; b.type = TypeOutputMplane;
    b.sec = frame;
    b.plane.bytesused = need;
    const int r = queueBuffer(s, b, out);
    IOLockLock(s->lock);
    if (r) {
        // The device did not take it, so no coded picture will come for it.
        failed(85, r);
        out.queued = false;
        IOLockUnlock(s->lock);
        emitEncoded(s, *f, nullptr, 0, false, -12911);
        retireFrame(s, f);
        IOLockLock(s->lock);
    }
    return true;
}

Session::Frame *findFrame(Session *s, int64_t frame) {
    for (unsigned i = s->frameTail; i != s->frameHead; ++i)
        if (s->frames[i % 64].frame == frame) return &s->frames[i % 64];
    return nullptr;
}

// A frame handed over: out of the ring (whose tail moves past every frame handed over).
void retireFrame(Session *s, Session::Frame *f) {
    IOLockLock(s->lock);
    f->frame = INT64_MIN;
    while (s->frameTail != s->frameHead && s->frames[s->frameTail % 64].frame == INT64_MIN) ++s->frameTail;
    IOLockUnlock(s->lock);
}

// A coded CAPTURE buffer: its parameter sets kept, its picture handed over.
__attribute__((noinline)) void handleCoded(Session *s, unsigned index, uint32_t bytesused, uint32_t flags, int64_t frame) {
    /* VPU writes coded bitstream via non-coherent DMA: invalidate CPU cache lines before reading! */
    if (s->capture[index].buffer && bytesused) {
        s->capture[index].buffer->performOperation(kIOMemoryIncoherentIOFlush, 0, bytesused);
    }
    const uint8_t *p = s->capture[index].bytes, *end = p + bytesused;
    const uint32_t avccCap = bytesused + 64u + vtwire::kFillerNalTotalBytes;
    uint8_t *avcc = static_cast<uint8_t *>(IOMalloc(avccCap));
    if (!avcc) return;
    uint32_t avccSize = 0;
    bool picture = false, key = flags & BufFlagKeyframe;
    const bool hevc = hevcSession(s);
    while (p < end) {
        // The next start code, then the NAL unit up to the one after it.
        const uint8_t *start = p;
        while (start + 3 <= end && !(start[0] == 0 && start[1] == 0 && start[2] == 1)) ++start;
        if (start + 3 > end) break;
        const uint8_t *nal = start + 3, *next = nal;
        while (next + 3 <= end && !(next[0] == 0 && next[1] == 0 && (next[2] == 1 || (next[2] == 0 && next + 3 < end && next[3] == 1)))) ++next;
        if (next + 3 > end) next = end;
        const uint32_t n = uint32_t(next - nal);
        p = next;
        if (!n) continue;
        const unsigned type = hevc ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f;
        uint8_t *set = nullptr;
        uint32_t *setSize = nullptr;
        if (hevc ? type == 32 : false) { set = s->vps; setSize = &s->vpsSize; }
        else if (hevc ? type == 33 : type == 7) { set = s->sps; setSize = &s->spsSize; }
        else if (hevc ? type == 34 : type == 8) { set = s->pps; setSize = &s->ppsSize; }
        if (set) {
            if (n <= 256 && (n != *setSize || memcmp(set, nal, n))) {
                memcpy(set, nal, n);
                *setSize = n;
                s->describedToGuest = false;
            }
            continue;
        }
        if (hevc ? (type == 35) : (type == 9)) continue;   // access unit delimiters
        const bool vcl = hevc ? type < 32 : (type >= 1 && type <= 5);
        if (vcl) { picture = true; if (hevc ? (type >= 16 && type <= 21) : type == 5) key = true; }
        if (avccSize + 4u + n > avccCap - vtwire::kFillerNalTotalBytes) break;
        const uint8_t length[4] = {uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n)};
        memcpy(avcc + avccSize, length, 4);
        memcpy(avcc + avccSize + 4, nal, n);
        avccSize += 4 + n;
    }
    IOLockLock(s->lock);
    Session::Frame *f = picture ? findFrame(s, frame) : nullptr;
    IOLockUnlock(s->lock);
    if (picture && !f) failed(86, int32_t(frame));
    if (f) {
        if (!s->describedToGuest || s->describedColour != f->colour) {
            s->describedToGuest = describeToGuest(s, f->colour);
            s->describedColour = f->colour;
        }
        // VCPRealtimeEncoder extends the coded frame in place; the filler NAL is the room it writes into. Other sessions get
        // the frame as coded.
        if (avccSize > 0u && (f->attachDpb || s->encDpbEnabled)) avccSize = vtwire::appendFillerNal(avcc, avccSize, avccCap, hevc);
        emitEncoded(s, *f, avcc, avccSize, key, 0);
        retireFrame(s, f);
    }
    IOFree(avcc, avccCap);
}

int encoderCommand(Session *s, uint32_t command) {
    uint32_t cmd[10] = {command};
    return ioctl(s, IocEncoderCmd, cmd, sizeof cmd, sizeof cmd);
}

void answerEncode(Client *c, const uint8_t *uuid, uint64_t request, int32_t error) {
    uint8_t buffer[128];
    Writer w(buffer, sizeof buffer);
    w.header(cc("efrm"), FlagReply, uuid, request);
    w.s32(cc(",err"), error);
    w.u32(cc(",inf"), 1);
    sendToGuest(c, w, buffer);
}

// The efrms held that the encoder now has room behind, answered. The lock held, released for each.
void releaseEncodes(Session *s) {
    vtwire::HeldEncode held;
    while (s->heldEncodes.release(s->frameHead - s->frameTail, held)) {
        IOLockUnlock(s->lock);
        answerEncode(s->client, s->uuid, held.request, 0);
        IOLockLock(s->lock);
    }
}

// Every efrm held, answered with `error`; one whose frame has been handed over already, with none. The guest hands over a
// frame whose efrm fails itself, so such a frame leaves the ring and gets no Eemt. The lock held, released for each.
void answerHeldEncodes(Session *s, int32_t error) {
    vtwire::HeldEncode held;
    for (unsigned n = s->heldEncodes.count(); n && s->heldEncodes.take(held); --n) {
        Session::Frame *f = error ? findFrame(s, held.frame) : nullptr;
        if (f) f->frame = INT64_MIN;
        IOLockUnlock(s->lock);
        answerEncode(s->client, s->uuid, held.request, f ? error : 0);
        IOLockLock(s->lock);
    }
}

// Every frame out at the call handed over with an error, in the order given; one given meanwhile is not. The lock held,
// released for each.
void handBackFrames(Session *s) {
    const unsigned end = s->frameHead;
    answerHeldEncodes(s, -12911);
    while (s->frameTail != end) {
        Session::Frame f = s->frames[s->frameTail % 64];
        ++s->frameTail;
        if (f.frame == INT64_MIN) continue;
        IOLockUnlock(s->lock);
        emitEncoded(s, f, nullptr, 0, false, -12911);
        IOLockLock(s->lock);
    }
}

// ecfr's answer, once every frame given is handed over: a codec that keeps frames back is drained; at the deadline the frames
// still out are handed over dropped. The lock held.
void answerEncodeFinish(Session *s) {
    if (!s->finishWanted) return;
    bool fedAll = true;
    for (unsigned i = s->frameTail; i != s->frameHead; ++i) if (!s->frames[i % 64].fed) fedAll = false;
    const bool pending = s->frameTail != s->frameHead;
    if (pending && fedAll && !s->draining && mach_absolute_time() < s->finishDeadline) {
        s->draining = true;
        IOLockUnlock(s->lock);
        const int r = encoderCommand(s, EncCmdStop);
        IOLockLock(s->lock);
        if (r) { failed(87, r); s->draining = false; }
        return;
    }
    if (pending && mach_absolute_time() < s->finishDeadline) return;
    handBackFrames(s);
    Header h;
    h.type = cc("ecfr");
    memcpy(h.uuid, s->uuid, 16);
    h.request = s->finishRequest;
    s->finishWanted = false;
    IOLockUnlock(s->lock);
    replyStatus(s->client, h, 0);
    IOLockLock(s->lock);
}

void endEncodeDrain(Session *s) {
    IOLockLock(s->lock);
    const bool draining = s->draining;
    s->draining = false;
    IOLockUnlock(s->lock);
    if (draining) {
        const int r = encoderCommand(s, EncCmdStart);
        if (r) failed(88, r);
    }
}

void encoderWorkerMain(void *argument, wait_result_t) {
    Session *s = static_cast<Session *>(argument);
    for (;;) {
        IOLockLock(s->lock);
        for (;;) {
            if (!s->stopping) releaseEncodes(s);
            if (s->stopping || s->eventHead != s->eventTail) break;
            if (feedFrame(s)) continue;
            answerEncodeFinish(s);
            if (s->stopping || s->eventHead != s->eventTail) break;
            if (s->heldEncodes.releasable(s->frameHead - s->frameTail)) continue;
            uint64_t until = s->finishWanted ? s->finishDeadline : UINT64_MAX;
            if (s->heldEncodes.count()) {
                uint64_t stall;
                clock_interval_to_absolutetime_interval(vtwire::EncodeStallMs, kMillisecondScale, &stall);
                stall += s->heldEncodes.since();
                if (mach_absolute_time() >= stall) {
                    failed(99, int32_t(s->frameHead - s->frameTail));
                    s->heldEncodes.stall();
                    answerHeldEncodes(s, 0);
                    continue;
                }
                if (stall < until) until = stall;
            }
            if (until != UINT64_MAX) IOLockSleepDeadline(s->lock, &s->events, until, THREAD_UNINT);
            else IOLockSleep(s->lock, &s->events, THREAD_UNINT);
        }
        if (s->stopping) break;
        const Event e = s->events[s->eventTail++ % 64];
        IOLockUnlock(s->lock);
        if (e.kind == MediaEvtDqbuf && e.type == TypeOutputMplane && e.index < OutputBuffers) {
            IOLockLock(s->lock);
            s->output[e.index].queued = false;
            IOLockUnlock(s->lock);
        } else if (e.kind == MediaEvtDqbuf && e.type == TypeCaptureMplane && e.index < s->captureCount) {
            s->capture[e.index].queued = false;
            if (e.bytesused && !(e.flags & BufFlagError)) handleCoded(s, e.index, e.bytesused, e.flags, e.sec);
            if (e.flags & BufFlagLast) endEncodeDrain(s);
            requeueCapture(s, e.index);
        } else if (e.kind == MediaEvtEvent && e.type == EventEos) {
            endEncodeDrain(s);
        } else if (e.kind == MediaEvtError) {
            failed(89, 0);
            // The app learns of it at once and can make a new session: nothing given to this one comes out any more.
            IOLockLock(s->lock);
            s->encFailed = true;
            s->draining = false;
            handBackFrames(s);
            IOLockUnlock(s->lock);
        }
    }
    s->workerRunning = false;
    IOLockWakeup(s->lock, &s->workerRunning, false);   // before the lock is let go: after that the session may be freed (-enc)
    IOLockUnlock(s->lock);
    thread_terminate(current_thread());
}

// Epba: the pixel buffers the encoder takes (of the session's size: 420v, and 420f if the stream can say so; VideoToolbox converts
// what is not listed). Sent, not waited for: this runs on the guest's thread.
__attribute__((noinline)) void encoderPixelBufferAttributes(Session *s) {
    Plist *p = new Plist();
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocZero(512));
    if (!p || !buffer) { delete p; if (buffer) IOFree(buffer, 512); return; }
    const int formats[2] = {p->integer(qcom_iris_apple_pixel_format(false, false)), p->integer(qcom_iris_apple_pixel_format(false, true))};
    const int keys[6] = {p->string("Width"), p->string("Height"), p->string("PixelFormatType"), p->string("BytesPerRowAlignment"),
                         p->string("PlaneAlignment"), p->string("IOSurfaceProperties")};
    const int values[6] = {p->integer(s->width), p->integer(s->height), p->array(formats, s->encProps ? 2 : 1), p->integer(64), p->integer(64),
                           p->dict(nullptr, nullptr, 0)};
    const int attributes = p->dict(keys, values, 6);
    Writer w(buffer, 512);
    w.header(cc("Epba"), FlagHostRequest, s->uuid, __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED));
    w.plist(cc(",pba"), *p, attributes);
    sendToGuest(s->client, w, buffer);
    delete p;
    IOFree(buffer, 512);
}

bool makeRoom(Session *self, Refusal refusal = Refusal::None);

// The device session of `s`. All places taken (makeRoom's count is no reservation, and an encoder does not ask it): with
// `force` one decoder session goes, the least recently fed, and the open is tried again -- for up to OpenRetryMs, as a session
// leaves gTable, which makeRoom looks at, a little before its place is free (closeDevice).
int openDevice(Session *s, bool force) {
    constexpr int Ebusy = 16;   // iris_media_open: no free place
    constexpr unsigned OpenRetryMs = 100;
    int r = iris_media_open(s->device, &s->v4l2);
    if (r != Ebusy || !force || !makeRoom(s, Refusal::Place)) return r;
    for (unsigned waited = 0; (r = iris_media_open(s->device, &s->v4l2)) == Ebusy && waited < OpenRetryMs; waited += 2) IOSleep(2);
    return r;
}

// What the device takes before it streams, as eset/emul left it.
void applyEncoderStart(Session *s, bool fullRange) {
    applyEncoderProfileLevel(s);
    if (s->encProps) (void)applyEncoderColour(s, encoderColour(s, fullRange));
    (void)setEncControl(s, CidBFrames, 0);
    (void)setEncControl(s, CidBitrateMode, s->encBitrateMode);
    applyEncoderBitrate(s);
    applyEncoderFrameRate(s);
    applyEncoderGop(s);
}

// Both queues streaming and the worker running.
int streamEncoder(Session *s) {
    uint32_t type = TypeOutputMplane;
    int r = ioctl(s, IocStreamon, &type, 4, 0);
    if (r) { failed(95, r); return -12911; }
    s->outputStreaming = true;
    type = TypeCaptureMplane;
    r = ioctl(s, IocStreamon, &type, 4, 0);
    if (r) { failed(96, r); return -12911; }
    s->captureStreaming = true;
    s->stopping = false;
    s->workerRunning = true;
    if (kernel_thread_start(encoderWorkerMain, s, &s->worker) != KERN_SUCCESS) { s->workerRunning = false; return -12904; }
    thread_deallocate(s->worker);
    return 0;
}

// esta: the encoder's iris media session, both queues set up; streaming, unless that waits for the first frame.
int startEncoder(Session *s, const uint8_t *m, uint32_t n) {
    if (!encoderOffered()) return -12906;
    Param size;
    if (!param(m, n, cc(",vdi"), size) || size.size < 8) return -12902;
    const uint32_t width = be32(size.value), height = be32(size.value + 4);
    if (!width || !height || (width & 1) || (height & 1)) return -12902;
    teardown(s);
    s->width = width;
    s->height = height;
    s->encStride = (width + 127u) & ~127u;
    s->encScanline = (height + 31u) & ~31u;
    s->spsSize = s->ppsSize = s->vpsSize = 0;
    s->describedToGuest = false;
    s->frameHead = s->frameTail = 0;
    s->encProps = vt_host_encoder_props;
    s->encToldRate = 0;
    s->encMeter = {};
    s->encToldColour = s->encRefusedColour = s->describedColour = 0;
    s->encHasPendingSetDpb = false;
    const uint32_t savedMaxDpb = s->encDpb.maxEntries;
    memset(&s->encDpb, 0, sizeof(s->encDpb));
    s->encDpb.maxEntries = savedMaxDpb ? savedMaxDpb : 4u;
    s->device = encoderDevice();
    if (s->device == ~0u) return -12908;
    int r = openDevice(s, true);
    if (r) { failed(90, r); return -12911; }
    s->open = true;
    registerSession(s);
    s->fast = true;
    uint32_t subscription[8] = {EventEos, 0, 0, 0, 0, 0, 0, 0};
    ioctl(s, IocSubscribeEvent, subscription, sizeof subscription, 0);
    V4l2Format f = {};
    f.type = TypeCaptureMplane;
    f.width = width;
    f.height = height;
    f.pixelformat = hevcSession(s) ? cc("CVEH") : cc("462H");
    f.num_planes = 1;
    f.planes[0].sizeimage = width * height / 2 + 65536;
    r = ioctl(s, IocSFmt, &f, sizeof f, sizeof f);
    if (r) { failed(91, r); return -12911; }
    f = {};
    f.type = TypeOutputMplane;
    f.width = width;
    f.height = height;
    f.pixelformat = cc("21VN");   // V4L2_PIX_FMT_NV12
    f.num_planes = 1;
    f.planes[0].bytesperline = s->encStride;
    f.planes[0].sizeimage = s->encStride * s->encScanline * 3 / 2;
    r = ioctl(s, IocSFmt, &f, sizeof f, sizeof f);
    if (r) { failed(92, r); return -12911; }
    if (f.planes[0].bytesperline >= width) s->encStride = f.planes[0].bytesperline;
    applyEncoderStart(s, false);
    uint32_t request[5] = {OutputBuffers, TypeOutputMplane, MemoryUserPtr, 0, 0};
    r = ioctl(s, IocReqbufs, request, sizeof request, sizeof request);
    if (r || request[0] < OutputBuffers) { failed(93, r ? r : int32_t(request[0])); return -12904; }
    for (unsigned i = 0; i < OutputBuffers; ++i)
        if (!mapBuffer(s, TypeOutputMplane, i, s->output[i])) return -12904;
    uint32_t captures[5] = {6, TypeCaptureMplane, MemoryUserPtr, 0, 0};
    r = ioctl(s, IocReqbufs, captures, sizeof captures, sizeof captures);
    if (r || !captures[0]) { failed(94, r); return -12904; }
    s->captureCount = captures[0] < MaxCaptureBuffers ? captures[0] : MaxCaptureBuffers;
    for (unsigned i = 0; i < s->captureCount; ++i) {
        if (!mapBuffer(s, TypeCaptureMplane, i, s->capture[i])) return -12904;
        requeueCapture(s, i);
    }
    s->encWaiting = s->encProps != 0;
    if (!s->encWaiting && (r = streamEncoder(s))) return r;
    encoderPixelBufferAttributes(s);
    trace("encoder session %u %ux%u %c%c%c%c bps=%u gop=%u prof=%s", s->v4l2, width, height, s->codec >> 24, s->codec >> 16,
          s->codec >> 8, s->codec, effectiveEncoderBitrate(s), s->encGopFrames,
          s->encProfileLevelName ? s->encProfileLevelName : "default");
    return 0;
}

// The surface `id` that came with a message of the guest's (on whose thread this is, surfaceLock held). `made`: the process may have
// made it itself, which the session's client can look up by ID; one another process made goes through the process's own client.
__attribute__((noinline)) bool sessionSurface(Session *s, uint32_t id, bool made, SurfaceView &view) {
    if (const SurfaceView *known = s->known.find(id)) { view = *known; return true; }
    if (!s->surfaces && !(s->surfaces = openSurfaceClient(s->client->task))) return false;
    const uint32_t old = s->known.victim([&](uint32_t other) {
        bool used = false;
        for (unsigned i = 0; i < s->captureCount && !used; ++i) used = s->capture[i].surfaceId == other;
        // Kept ready: wired, whoever has it. The player goes down when a surface goes that the kernel still has wired. The table lets
        // it go first, for its age or the room, and then it goes here.
        used = used || s->kept.holds(other);
        IOLockLock(s->lock);
        for (unsigned i = s->frameTail; i != s->frameHead && !used; ++i) {
            const Session::Frame &f = s->frames[i % 64];
            used = f.frame != INT64_MIN && f.view.id == other;
        }
        IOLockUnlock(s->lock);
        return used;
    });
    if (old) {
        // Out of the client's table, then its hold and its mapping, as IOSurfaceClientRelease does.
        const uint64_t input = old;
        IOReturn r = surfaceMethod(s->surfaces, SurfaceInvalidate, &input, 1, nullptr, 0, nullptr, 0);
        if (!r) r = surfaceMethod(s->surfaces, SurfaceRelease, &input, 1, nullptr, 0, nullptr, 0);
        if (r) failed(43, r);
        s->known.remove(old);
    }
    bool found = made && !s->holder && lookupSurface(s->surfaces, id, view);
    if (!found) {
        SurfaceHolders seen;
        if (!s->holder || !knowsSurface(s->holder, id)) {
            OSSafeReleaseNULL(s->holder);
            s->holder = surfaceHolder(s->client->pid, id, seen);
        }
        if (s->holder) {
            found = lookupSurface(s->surfaces, id, view, s->holder);
        } else {
            static uint32_t told;
            if (told++ < 16)
                IOLog("vt %u surface %u not pid %d's: clients %u knowing %u, elsewhere %u (%s), known %u\n", s->v4l2, id,
                      s->client->pid, seen.clients, seen.knowing, seen.elsewhere, seen.other, s->known.count);
            failed(42, int32_t(id));
        }
    }
    if (found && !s->known.add(id, view)) failed(44, int32_t(id));
    return found;
}

// efrm: the frame's IOSurface looked up on the guest's thread, the copy left to the worker. EncodeDeferred: the reply is held
// (heldEncodes). No wait here: the worker hands each frame over with a request the guest answers through this very call.
constexpr int EncodeDeferred = 1;
int queueEncodeFrame(Session *s, const uint8_t *m, uint32_t n, const uint32_t *surfaces, unsigned surfaceCount, uint64_t request) {
    if (!encoderOffered()) return -12903;
    int64_t frame = 0;
    Param pts, duration, uuid, fpr;
    if (!surfaceCount) failed(47, 0);
    if (!(s->outputStreaming || s->encWaiting) || !surfaceCount || !paramS64(m, n, cc(",frm"), frame) || !param(m, n, cc(",pts"), pts) || pts.size < 24 ||
        !param(m, n, cc(",uui"), uuid) || uuid.size < 16) return -12902;
    bool forceKeyFrame = false;
    bool attachDpb = false;
    bool nonRefFrame = false;
    bool hasSetDpb = false;
    if (param(m, n, cc(",fpr"), fpr)) {
        BplistView bp;
        if (bp.init(fpr.value, fpr.size)) {
            bp.forEachDict(bp.top, [&](const char *key, uint64_t valIdx) {
                if (!strcmp(key, "EncoderForceKeyframe") || !strcmp(key, "ForceKeyFrame")) {
                    bool b = false;
                    if (bp.readBool(valIdx, b) && b) forceKeyFrame = true;
                } else if (!strcmp(key, "UserFrameType")) {
                    int64_t uft = -1;
                    if (bp.readInt64(valIdx, uft) && (uft == 0 || uft == 3)) forceKeyFrame = true;
                } else if (!strcmp(key, "AttachDPB")) {
                    bool b = false;
                    if (bp.readBool(valIdx, b) && b) attachDpb = true;
                } else if (!strcmp(key, "RequestNonReferenceFrame")) {
                    bool b = false;
                    if (bp.readBool(valIdx, b) && b) nonRefFrame = true;
                } else if (!strcmp(key, "SetDPB")) {
                    // parseDpbDict writes the pending state as it goes: one it refuses leaves nothing pending.
                    IOLockLock(s->lock);
                    s->encHasPendingSetDpb = vtwire::parseDpbDict(bp, valIdx, s->encPendingSetDpb);
                    if (s->encHasPendingSetDpb) {
                        s->encDpbEnabled = true;
                        hasSetDpb = true;
                    }
                    IOLockUnlock(s->lock);
                }
            });
        }
    }
    if (attachDpb) {
        IOLockLock(s->lock);
        s->encDpbEnabled = true;
        IOLockUnlock(s->lock);
    }
    (void)hasSetDpb;
    SurfaceView view;
    IOLockLock(s->surfaceLock);
    const bool surface = sessionSurface(s, surfaces[0], false, view);
    IOLockUnlock(s->surfaceLock);
    if (!surface) { failed(97, int32_t(surfaces[0])); return -12902; }
    if (s->encWaiting) {
        s->encWaiting = false;
        applyEncoderStart(s, fullRangeFormat(view.format));
        if (const int r = streamEncoder(s)) { s->encFailed = true; return r; }
    }
    IOLockLock(s->lock);
    if (s->encFailed) { IOLockUnlock(s->lock); return -12911; }
    if (s->frameHead - s->frameTail >= 64) { IOLockUnlock(s->lock); failed(98, 0); return -12911; }
    Session::Frame &f = s->frames[s->frameHead++ % 64];
    f.frame = frame;
    memcpy(f.uuid, uuid.value, 16);
    memcpy(f.pts, pts.value, 24);
    if (param(m, n, cc(",dur"), duration) && duration.size >= 24) memcpy(f.duration, duration.value, 24);
    else memset(f.duration, 0, 24);
    f.view = view;
    f.fed = false;
    f.colour = 0;
    f.forceKeyFrame = forceKeyFrame;
    f.attachDpb = attachDpb;
    f.nonRefFrame = nonRefFrame;
    const bool held = s->workerRunning && s->heldEncodes.hold(request, frame, mach_absolute_time(), s->frameHead - s->frameTail);
    IOLockUnlock(s->lock);
    IOLockWakeup(s->lock, &s->events, false);
    vt_host_frames_in = vt_host_frames_in + 1;
    return held ? EncodeDeferred : 0;
}

// --- Requests from the guest -----------------------------------------------------------------------------------------------
Session *findSession(Client *c, const uint8_t *uuid) {
    for (Session *s = c->sessions; s; s = s->next)
        if (!memcmp(s->uuid, uuid, 16)) return s;
    return nullptr;
}

// The iris media session and everything of the device's the session holds (teardown, or its worker when the session idles).
__attribute__((noinline)) void closeDevice(Session *s) {
    if (s->open) {
        uint32_t type = TypeOutputMplane;
        if (s->outputStreaming) ioctl(s, IocStreamoff, &type, 4, 0);
        type = TypeCaptureMplane;
        if (s->captureStreaming) ioctl(s, IocStreamoff, &type, 4, 0);
        unregisterSession(s);
        iris_media_close(s->device, s->v4l2);
        // The device is done with every buffer only now: a STREAMOFF that failed gave none back.
        for (Mapped &m : s->output) unmapBuffer(s, m);
        if (s->direct) giveSurfacesBack(s);
        for (Mapped &m : s->capture) unmapBuffer(s, m);
        s->kept.releaseAll(vt_host_kept);
    }
    s->open = s->outputStreaming = s->captureStreaming = s->fast = s->direct = s->streamChange = false;
    s->captureCount = 0;
}

// The device session closed, the session as new. `ending`: VideoToolbox closes it (dinv). It waits for every picture it gave, so those it
// has not got back are handed over as dropped then.
void teardown(Session *s, bool ending) {
    if (s->workerRunning) {
        IOLockLock(s->lock);
        s->stopping = true;
        IOLockWakeup(s->lock, &s->events, false);
        IOLockWakeup(s->lock, &s->replied, false);
        while (s->workerRunning) IOLockSleep(s->lock, &s->workerRunning, THREAD_UNINT);
        answerHeldEncodes(s, -12903);
        IOLockUnlock(s->lock);
        s->stopping = false;
    }
    closeDevice(s);
    if (ending) dropOutstanding(s, false);
    IOLockLock(s->lock);
    finishLetGo(s);   // the dfin the stopped worker left: every picture is handed over (or never will be) now
    IOLockUnlock(s->lock);
    s->decodeOrder = false;
    s->sentDemtCount = 0;
    s->idleClosed = s->finished = s->evict = s->resync = false;
    s->lost.clear();
    s->evictDrainUntil = 0;
    s->idleDrained = false;
    s->statIn = s->statOut = s->statDropped = 0;
    s->lastOutAt = s->backAt = 0;
    s->givenCount = s->av1Stalls = s->av1Pictures = 0;
    s->av1QuietSince = 0;
    s->shed = 0;
    s->shedAfter = 0;
    while (s->inputTail != s->inputHead) {
        const Session::Input &input = s->inputs[s->inputTail++ % MaxInputs];
        IOFree(input.bytes, input.capacity);
    }
    s->pendingFrames = 0;
    s->outstandingCount = 0;
    s->lastShownUs = INT64_MIN;
    for (Session::FrameTime &t : s->frameTimes) t = {-1, -1};
    s->lastInputUs = INT64_MIN;
    s->minStepUs = INT64_MAX;
    s->waits = false;
    s->sinceFinish = 0;
    s->steps = 0;
    s->skipLogged = false;
    s->frameHead = s->frameTail = 0;
    s->finishWanted = s->draining = s->drained = s->encFailed = s->encWaiting = false;
    s->heldEncodes.reset();
    if (s->surfaces || s->lockResultBuf) {
        IOLockLock(s->surfaceLock);
        if (s->surfaces) {
            s->surfaces->clientClose();
            OSSafeReleaseNULL(s->surfaces);
        }
        if (s->lockResultBuf) {
            IOFree(s->lockResultBuf, LockResultBytes);
            s->lockResultBuf = nullptr;
        }
        s->known.count = 0;
        IOLockUnlock(s->surfaceLock);
    }
    OSSafeReleaseNULL(s->holder);
}

// dsup/esup: the properties the codec has, by name, each {PropertyType, ReadWriteStatus} (as macOS's host lists its
// hardware codecs'). VideoToolbox answers a property missing here itself (kVTPropertyNotSupportedErr) and sends no dcop/ecop
// or dset/eset for it.
void supportedProperties(Client *c, const Header &h, const Session *s) {
    Plist *p = new Plist();
    constexpr uint32_t kSupCap = 4096u;
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocZero(kSupCap));
    if (p && buffer) {
        int supported = -1;
        if (h.type == cc("dsup")) {
            const int kPropType = p->string("PropertyType");
            const int kRwStatus = p->string("ReadWriteStatus");
            const int roKeys[2] = {kPropType, kRwStatus};
            const int roBoolVals[2] = {p->string("Boolean"), p->string("ReadOnly")};
            const int roBool = p->dict(roKeys, roBoolVals, 2);
            const int names[1] = {p->string("UsingHardwareAcceleratedVideoDecoder")};
            const int values[1] = {roBool};
            supported = p->dict(names, values, 1);
        } else {
            supported = buildEncoderSupportedProperties(*p, s && hevcSession(s));
        }
        Writer w(buffer, kSupCap);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.plist(cc(",sup"), *p, supported);
        sendToGuest(c, w, buffer);
    }
    delete p;
    if (buffer) IOFree(buffer, kSupCap);
}

// dcop/ecop: the properties the session asks of the codec. Anything unsupported (e.g. MVHEVCVideoLayerIDs)
// answers kVTPropertyNotSupportedErr (-12900), as a hardware codec without it answers.
__attribute__((noinline)) void copyProperty(Client *c, const Header &h, const Session *s, const uint8_t *m, uint32_t n) {
    Param key;
    char name[96] = "";
    if (param(m, n, cc(",key"), key)) plistString(key.value, key.size, name, sizeof name);
    Plist *p = new Plist();
    int top = -1;
    if (p) {
        if (h.type == cc("dcop")) {
            if (!strcmp(name, "UsingHardwareAcceleratedVideoDecoder")) top = p->boolean(true);
        } else {
            const bool hevc = s && hevcSession(s);
            if (!strcmp(name, "UsingHardwareAcceleratedVideoEncoder")) top = p->boolean(true);
            else if (!strcmp(name, "ProfileLevel")) top = p->string(s && s->encProfileLevelName ? s->encProfileLevelName : (hevc ? "HEVC_Main_AutoLevel" : "H264_High_AutoLevel"));
            else if (!strcmp(name, "H264EntropyMode") && !hevc) top = p->string(s && s->encEntropyMode == 0 ? "CAVLC" : "CABAC");
            else if (!strcmp(name, "AverageBitRate")) top = p->integer(effectiveEncoderBitrate(s));
            else if (!strcmp(name, "ConstantBitRate") && s && s->encBitrateMode == 1) top = p->integer(effectiveEncoderBitrate(s));
            else if (!strcmp(name, "VBVMaxBitRate") && s && s->encPeakBitrate) top = p->integer(s->encPeakBitrate);
            else if (!strcmp(name, "ExpectedFrameRate")) top = p->integer(s ? s->encFps : 30u);
            else if (!strcmp(name, "MaxKeyFrameInterval")) top = p->integer(s ? s->encGopFrames : 0u);
            else if (!strcmp(name, "MaxKeyFrameIntervalDuration")) top = p->integer(s ? s->encGopDurationMs / 1000u : 0u);
            else if (!strcmp(name, "AllowFrameReordering")) top = p->boolean(s ? s->encAllowReordering : false);
            else if (!strcmp(name, "AllowTemporalCompression")) top = p->boolean(s ? s->encAllowTemporal : true);
            else if (!strcmp(name, "AllowOpenGOP")) top = p->boolean(s ? s->encAllowOpenGop : false);
            else if (!strcmp(name, "PrioritizeEncodingSpeedOverQuality")) top = p->boolean(s ? s->encPrioritizeSpeed : false);
            else if (!strcmp(name, "MinAllowedFrameQP")) top = p->integer(s && s->encMinQp ? s->encMinQp : 1u);
            else if (!strcmp(name, "MaxAllowedFrameQP")) top = p->integer(s && s->encMaxQp ? s->encMaxQp : 51u);
            else if (!strcmp(name, "MaxFrameDelayCount")) top = p->integer(0);
            else if (!strcmp(name, "FieldCount")) top = p->integer(1);
            else if (!strcmp(name, "OutputBitDepth")) top = p->integer(8);
            else if (!strcmp(name, "Priority")) top = p->integer(s ? s->encPriority : 0u);
            else if (!strcmp(name, "MaxEncoderPixelRate")) top = p->integer(500000000);
            else if (!strcmp(name, "NumberOfCores")) top = p->integer(1);
            else if (!strcmp(name, "EnableLowLatencyRateControl")) top = p->boolean(s ? s->encLowLatency : false);
            else if (!strcmp(name, "RealTime")) top = p->boolean(s ? s->encRealTime : false);
            else if (s && s->encProps && (!strcmp(name, "ColorPrimaries") || !strcmp(name, "TransferFunction") || !strcmp(name, "YCbCrMatrix"))) {
                const char *colour = colourName(encoderColour(s, false), name[0] == 'C' ? QcomColorPrimaries : name[0] == 'T' ? QcomColorTransfer : QcomColorMatrix);
                if (colour) top = p->string(colour);
            }
        }
    }
    if (p && top >= 0) {
        uint8_t buffer[256];
        Writer w(buffer, sizeof buffer);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.plist(cc(",val"), *p, top);
        sendToGuest(c, w, buffer);
    } else {
        replyStatus(c, h, -12900);
    }
    delete p;
}

bool hevcOffered() {
    static int offered = -1;
    if (offered < 0) {
        int value = 1;
        PE_parse_boot_argn("vt-hevc", &value, sizeof value);
        offered = value != 0;
    }
    return offered != 0;
}

void decoderList(Client *c, const Header &h) {
    Plist *p = new Plist();
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocZero(4096));
    if (p && buffer) {
        // H.264, HEVC, VP9, AV1: all 4 Iris 4 hardware decode codecs exposed to VideoToolbox.
        static const char *const codecs[4][3] = {
            {"avc1", "com.unixnu.videodecoder.iris.avc",  "UniXNU Video Decoder - AVC (iris)"},
            {"hvc1", "com.unixnu.videodecoder.iris.hevc", "UniXNU Video Decoder - HEVC (iris)"},
            {"vp09", "com.unixnu.videodecoder.iris.vp9",  "UniXNU Video Decoder - VP9 (iris)"},
            {"av01", "com.unixnu.videodecoder.iris.av1",  "UniXNU Video Decoder - AV1 (iris)"},
        };
        const bool enabled[4] = { true, hevcOffered(), vp9Offered(), av1Offered() };
        int entries[4] = {};
        int count = 0;
        if (decoderDevice() != ~0u) {
            for (int i = 0; i < 4; ++i) {
                if (!enabled[i]) continue;
                const int type = p->string(codecs[i][0]);
                const int keys[5] = {p->string("VTCodecType"), p->string("CMClassImplementationName"), p->string("IsPreferredInternalPlugin"),
                                     p->string("VTRating"), p->string("CMClassImplementationID")};
                const int values[5] = {p->array(&type, 1), p->string(codecs[i][2]), p->boolean(false), p->integer(400), p->string(codecs[i][1])};
                entries[count++] = p->dict(keys, values, 5);
            }
        }
        const int list = p->array(entries, uint32_t(count));
        Writer w(buffer, 4096);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.plist(cc(",dec"), *p, list);
        w.u32(cc(",ver"), 6);
        sendToGuest(c, w, buffer);
    }
    delete p;
    if (buffer) IOFree(buffer, 4096);
}

// dcap: decoder capabilities dictionary for a codec (,cod -> ,dca + ,ver=6)
__attribute__((noinline)) void decoderCapabilities(Client *c, const Header &h, const uint8_t *m, uint32_t n) {
    int32_t codec = 0;
    paramS32(m, n, cc(",cod"), codec);
    Plist *p = new Plist();
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocZero(4096));
    if (p && buffer) {
        int caps = -1;
        if ((codec == int32_t(cc("hvc1")) || codec == int32_t(cc("hev1"))) &&
            decoderDevice() != ~0u && hevcOffered()) {
            const int yes = p->boolean(true);
            const int maxLvl = p->integer(180);   // Level 6.0 (4K/8K Iris 4)
            const int profKeys[3] = {
                p->string("VTIsHardwareAccelerated"),
                p->string("VTMaxDecodeLevel"),
                p->string("VTMaxPlaybackLevel"),
            };
            const int profVals[3] = {yes, maxLvl, maxLvl};
            const int profDict = p->dict(profKeys, profVals, 3);
            const int perKeys[3] = {p->string("1"), p->string("2"), p->string("3")};
            const int perVals[3] = {profDict, profDict, profDict};
            const int perSupport = p->dict(perKeys, perVals, 3);
            const int profList[3] = {p->integer(1), p->integer(2), p->integer(3)};
            const int supported = p->array(profList, 3);
            const int topKeys[3] = {
                p->string("VTSupportedProfiles"),
                p->string("VTPerProfileSupport"),
                p->string("VTIsHDRAllowedOnDevice"),
            };
            const int topVals[3] = {supported, perSupport, yes};
            caps = p->dict(topKeys, topVals, 3);
        } else if (codec == int32_t(cc("av01")) && decoderDevice() != ~0u && av1Offered()) {
            const int yes = p->boolean(true);
            const int maxLvl = p->integer(16);    // AV1 Level 6.0 (Iris 4 alor)
            const int profKeys[3] = {
                p->string("VTIsHardwareAccelerated"),
                p->string("VTMaxDecodeLevel"),
                p->string("VTMaxPlaybackLevel"),
            };
            const int profVals[3] = {yes, maxLvl, maxLvl};
            const int profDict = p->dict(profKeys, profVals, 3);
            const int perKeys[1] = {p->string("0")};
            const int perVals[1] = {profDict};
            const int perSupport = p->dict(perKeys, perVals, 1);
            const int profList[1] = {p->integer(0)}; // Main profile (8/10-bit 4:2:0)
            const int supported = p->array(profList, 1);
            const int topKeys[3] = {
                p->string("VTSupportedProfiles"),
                p->string("VTPerProfileSupport"),
                p->string("VTIsHDRAllowedOnDevice"),
            };
            const int topVals[3] = {supported, perSupport, yes};
            caps = p->dict(topKeys, topVals, 3);
        } else if (codec == int32_t(cc("vp09")) && decoderDevice() != ~0u && vp9Offered()) {
            const int yes = p->boolean(true);
            const int maxLvl = p->integer(52);    // VP9 Level 5.2 (4K60 Iris 4)
            const int profKeys[3] = {
                p->string("VTIsHardwareAccelerated"),
                p->string("VTMaxDecodeLevel"),
                p->string("VTMaxPlaybackLevel"),
            };
            const int profVals[3] = {yes, maxLvl, maxLvl};
            const int profDict = p->dict(profKeys, profVals, 3);
            const int perKeys[2] = {p->string("0"), p->string("2")};
            const int perVals[2] = {profDict, profDict};
            const int perSupport = p->dict(perKeys, perVals, 2);
            const int profList[2] = {p->integer(0), p->integer(2)};
            const int supported = p->array(profList, 2);
            const int topKeys[3] = {
                p->string("VTSupportedProfiles"),
                p->string("VTPerProfileSupport"),
                p->string("VTIsHDRAllowedOnDevice"),
            };
            const int topVals[3] = {supported, perSupport, yes};
            caps = p->dict(topKeys, topVals, 3);
        } else {
            caps = p->dict(nullptr, nullptr, 0);
        }
        Writer w(buffer, 4096);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.plist(cc(",dca"), *p, caps);
        w.u32(cc(",ver"), 6);
        sendToGuest(c, w, buffer);
    }
    delete p;
    if (buffer) IOFree(buffer, 4096);
}

// encs: H.264 and HEVC encoders over the iris media encoder (VTCodecType a number here, as the Mac's host answers).
void encoderList(Client *c, const Header &h) {
    Plist *p = new Plist();
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocZero(4096));
    if (p && buffer) {
        static const struct { uint32_t type; const char *name, *id, *description; } codecs[2] = {
            {cc("avc1"), "H.264", kAvcEncoderId, "UniXNU Video Encoder - AVC (iris)"},
            {cc("hvc1"), "HEVC", kHevcEncoderId, "UniXNU Video Encoder - HEVC (iris)"},
        };
        const bool encOk = encoderOffered() && encoderDevice() != ~0u;
        int entries[2] = {};
        for (int i = 0; encOk && i < 2; ++i) {
            const int profs = buildProfileLevelArray(*p, i == 1);
            const int keys[6] = {p->string("VTCodecType"), p->string("VTCodecName"), p->string("CMClassImplementationName"),
                                 p->string("VTRating"), p->string("CMClassImplementationID"), p->string("VTSupportedProfileArray")};
            const int values[6] = {p->integer(codecs[i].type), p->string(codecs[i].name), p->string(codecs[i].description),
                                   p->integer(400), p->string(codecs[i].id), profs};
            entries[i] = p->dict(keys, values, 6);
        }
        const int list = p->array(entries, encOk ? 2 : 0);
        Writer w(buffer, 4096);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.plist(cc(",enc"), *p, list);
        w.u32(cc(",ver"), 6);
        sendToGuest(c, w, buffer);
    }
    delete p;
    if (buffer) IOFree(buffer, 4096);
}

void createDecoder(Client *c, const Header &h, const uint8_t *m, uint32_t n) {
    int32_t codec = 0;
    paramS32(m, n, cc(",cod"), codec);
    Session *s = findSession(c, h.uuid);
    if (!s) {
        s = new Session();
        if (!s || !(s->lock = IOLockAlloc()) || !(s->surfaceLock = IOLockAlloc())) {
            if (s && s->lock) IOLockFree(s->lock);
            delete s;
            replyStatus(c, h, -12904);
            return;
        }
        s->client = c;
        PE_parse_boot_argn("vt-max-fps", &s->deliveryLimitFps, sizeof s->deliveryLimitFps);
        if (s->deliveryLimitFps > 1000) s->deliveryLimitFps = 0;
        memcpy(s->uuid, h.uuid, 16);
        IOLockLock(c->listLock);
        s->next = c->sessions;
        c->sessions = s;
        IOLockUnlock(c->listLock);
        vt_host_sessions = vt_host_sessions + 1;
    }
    s->codec = uint32_t(codec);
    s->encoder = h.type == cc("+enc");
    Plist *p = new Plist();
    uint8_t buffer[256];
    if (p) {
        const int keys[1] = {p->string("VTHostBuildVersion")};
        const int values[1] = {p->string("UniXNU iris")};
        const int info = p->dict(keys, values, 1);
        Writer w(buffer, sizeof buffer);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.u32(cc(",ver"), 6);
        w.plist(cc(",hin"), *p, info);
        sendToGuest(c, w, buffer);
    }
    delete p;
}

// Dpba: the pixel buffers the guest should make for this session's frames.
void pixelBufferAttributes(Session *s) {
    Plist *p = new Plist();
    constexpr uint32_t kDpbaCap = 1024u;
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocData(kDpbaCap));
    if (!p || !buffer) { if (p) delete p; if (buffer) IOFreeData(buffer, kDpbaCap); return; }
    const struct qcom_iris_apple_color ac = qcom_iris_v4l2_to_apple_color(
        s->colorSpace, s->colorYcbcr, s->colorXfer, s->colorQuant);
    // '420v'/'420f' for 8-bit, 'x420'/'xf20' for 10-bit (HDR/full-range).
    const int attributes = surfaceAttributes(*p, {s->width, s->height, s->extendBottom, qcom_iris_apple_pixel_format(s->tenBit, ac.full_range),
                                                  s->tenBit, directLayout(), ac.ycbcr_matrix, ac.color_primaries, ac.transfer_function});
    Writer w(buffer, kDpbaCap);
    w.header(cc("Dpba"), 0, s->uuid, 0);
    w.plist(cc(",pba"), *p, attributes);
    sendToGuest(s->client, w, buffer);
    IOFreeData(buffer, kDpbaCap);
    delete p;
}

// What the decoder is not given, so that VideoToolbox decodes it in software instead: a picture outside the coded sizes
// the device reports (ENUM_FRAMESIZES; Qualcomm's start at 96x96), or a stream that is not 4:2:0, since the CAPTURE queue is
// NV12 alone (H.264 High 10, 4:2:2 and 4:4:4 profiles, which the codec fails frame by frame; HEVC by the hvcC's chroma format
// and bit depths: Main 10 comes out as 8-bit NV12, which the 420v pixel buffers VideoToolbox is given want anyway).
bool decodableFormat(const ImageDescription &d) {
    Atom record;
    if (find(d.extensions, d.extensionsSize, cc("avcC"), record)) {
        if (record.size < 4) return false;
        const uint8_t profile = record.body[1];
        // IrisSession.c takes progressive streams only and finds out after the session has started (settings_change): the player
        // then waits for ever. Refused here, VideoToolbox takes its software decoder.
        if (avcInterlaced(record.body, record.size)) return false;
        return profile == 66 || profile == 77 || profile == 100;   // Baseline, Main, High
    }
    if (find(d.extensions, d.extensionsSize, cc("hvcC"), record)) {
        if (record.size < 23) return false;
        const uint8_t chroma = record.body[16] & 3, lumaDepth = (record.body[17] & 7) + 8, chromaDepth = (record.body[18] & 7) + 8;
        return chroma == 1 && lumaDepth <= 10 && chromaDepth <= 10;
    }
    if (find(d.extensions, d.extensionsSize, cc("av1C"), record)) {
        if (record.size < 4) return false;
        const uint8_t profile = (record.body[1] >> 5) & 7u;
        const bool twelveBit = (record.body[2] & 0x20u) != 0u;
        return profile == 0 && !twelveBit; // AV1 Main profile (8/10-bit 4:2:0)
    }
    if (find(d.extensions, d.extensionsSize, cc("vpcC"), record)) {
        if (record.size < 8) return false;
        const uint8_t profile = record.body[4];
        const uint8_t bitDepth = record.body[6] >> 4;
        return (profile == 0 || profile == 2) && (bitDepth == 8 || bitDepth == 10);
    }
    if (d.codec == cc("av01") || d.codec == cc("vp09")) return true;
    return false;
}

bool decodableSize(Session *s, uint32_t pixelformat) {
    uint32_t sizes[11] = {0, pixelformat};   // struct v4l2_frmsizeenum: index, pixel_format, type, stepwise, reserved
    const int r = ioctl(s, IocEnumFramesizes, sizes, sizeof sizes, sizeof sizes);
    if (r) return true;   // a device that does not say lets the codec decide
    const uint32_t minWidth = sizes[3], maxWidth = sizes[4], minHeight = sizes[6], maxHeight = sizes[7];
    const bool fits = s->width >= minWidth && s->width <= maxWidth && s->height >= minHeight && s->height <= maxHeight;
    if (!fits) trace("%ux%u outside %u..%u x %u..%u", s->width, s->height, minWidth, maxWidth, minHeight, maxHeight);
    return fits;
}

void clearReplay(Session *s) {
    for (unsigned i = 0; i < s->replayCount; ++i) IOFree(s->replay[i].bytes, s->replay[i].size);
    s->replayCount = 0;
    s->replaySize = 0;
    s->replayable = false;
}

// The bytes of an AV1 sample for the device, at `to`: a temporal unit, with av1C's OBUs if none were sent and it has none.
uint32_t av1Input(const Session *s, uint8_t *to, const uint8_t *sample, uint32_t size) {
    return qcom_iris_av1_build(to, sample, size, s->parameterSets, s->parametersSent ? 0 : s->parameterSetsSize,
                               qcom_iris_av1_switches[QcomIrisAv1Td] != 0);
}

// The saved frames given to the device again ahead of the next (the lock held, the device session just started again): decoded
// for the frames after them to refer to, none handed over (not outstanding, emitFrame and feedInput pass them by).
void replayInputs(Session *s) {
    for (unsigned i = 0; i < s->replayCount; ++i) {
        const Session::Saved &saved = s->replay[i];
        const uint32_t prefix = s->parametersSent ? 0 : s->parameterSetsSize;
        const uint32_t capacity = prefix + saved.size + (av1Session(s) ? QCOM_IRIS_AV1_DELIMITER_BYTES : 0);
        uint8_t *bytes = static_cast<uint8_t *>(IOMalloc(capacity));
        if (!bytes) return;
        uint32_t size = prefix + saved.size;
        if (av1Session(s)) {
            size = av1Input(s, bytes, saved.bytes, saved.size);
        } else {
            memcpy(bytes, s->parameterSets, prefix);
            memcpy(bytes + prefix, saved.bytes, saved.size);
        }
        s->parametersSent = true;
        s->inputs[s->inputHead++ % MaxInputs] = {saved.frame, bytes, size, capacity, saved.ptsUs, saved.tid};
    }
}

void forgetStartMessage(Session *s) {
    clearReplay(s);
    if (s->startMessage) IOFree(s->startMessage, s->startSize);
    s->startMessage = nullptr;
    s->startSize = 0;
}

void keepStartMessage(Session *s, const uint8_t *m, uint32_t n) {
    if (s->startMessage == m) return;
    forgetStartMessage(s);
    if (!(s->startMessage = static_cast<uint8_t *>(IOMalloc(n)))) return;
    memcpy(s->startMessage, m, n);
    s->startSize = n;
}

// A session that no message finds any more. Its closeLimit goes first: if it runs just now, its end is waited for (it takes no lock of the
// client's). The kernel does not wait when it cancelled one that was still to come (a second dinv's, thread_call.c), so it is asked till
// there is none. A dinv that still waits is answered.
void freeSession(Session *s) {
    if (s->closeLimit) {
        while (thread_call_cancel_wait(s->closeLimit)) {}
        thread_call_free(s->closeLimit);
    }
    answerCloses(s, true);
    IOLockFree(s->lock);
    IOLockFree(s->surfaceLock);
    forgetStartMessage(s);
    delete s;
}

int startSession(Session *s, const uint8_t *m, uint32_t n, bool fresh = true);

// A frame for a session whose device session went idle (workerMain): a new one, started as the last dsta did. A stream goes on
// from a sync sample after a dfin (a seek, a loop); a frame before one decodes wrong until the next.
void resumeSession(Session *s) {
    if (!s->startMessage) return;
    // The same stream: the layers kept stay as they were (frames above them were never given, and nothing can refer to them).
    const int64_t minStepUs = s->minStepUs, lastInputUs = s->lastInputUs;
    const unsigned steps = s->steps;
    // And an AV1 stream that stalled the device is let go at the first stall again, till pictures come steadily.
    const unsigned av1Stalls = s->av1Stalls;
    // And a player that waits for its pictures still does.
    const bool waits = s->waits;
    const unsigned sinceFinish = s->sinceFinish;
    const int error = startSession(s, s->startMessage, s->startSize, false);
    if (error) failed(90, error);
    IOLockLock(s->lock);   // the new worker reads them
    s->av1Stalls = av1Stalls;
    s->waits = waits;
    s->sinceFinish = sinceFinish;
    IOLockUnlock(s->lock);
    s->minStepUs = minStepUs;
    s->lastInputUs = lastInputUs;
    s->steps = steps;
}

// Room for `self`'s device session (deviceRoom): the least recently fed other sessions told to let
// theirs go (never an encoder), and waited for -- briefly, and by looking in gTable only: the session may be another process's, gone at any time
// outside gTableLock. Its worker lets go at its next turn and waits on nothing of this thread's. `refusal`: the device refused
// `self`, the least recently fed other session goes whatever the counts, and only that one for a place. Whether any went.
bool makeRoom(Session *self, Refusal refusal) {
    bool any = false;
    uint64_t idleTicks;
    nanoseconds_to_absolutetime(uint64_t(EvictIdleMs) * 1000000, &idleTicks);
    for (;;) {
        const uint64_t now = mach_absolute_time();
        IOLockLock(gTableLock);
        RoomSurvey<Session> others;
        for (Session *s : gTable) {
            if (!s || s == self || !s->open || !s->workerRunning || s->evict) continue;
            others.add(s, {pictureBlocks(s->width, s->height), s->lastInputAt, s->encoder, now - s->lastInputAt >= idleTicks,
                           s->outstandingCount <= EvictFrames && s->inputHead == s->inputTail, s->finished && !s->waits});
        }
        // Never one with more than EvictFrames still to hand over, but for a device refusal: the player shows a clip seconds
        // after reading it in, and a clip on screen whose frames all came back without pixels killed it (11-04 on the reference device, v3:
        // dropped or failed alike). With no room at all, the least recently fed of those, idle or not (it starts again).
        Session *victim = others.victim(pictureBlocks(self->width, self->height), refusal, any);
        if (victim) {
            IOLockLock(victim->lock);
            victim->evict = true;
            IOLockUnlock(victim->lock);
            IOLockWakeup(victim->lock, &victim->events, false);
            IOLockWakeup(victim->lock, &victim->replied, false);
            IOLog("vt %u let go (%u open, last %llu ms)\n", victim->v4l2, others.open,
                  (now - victim->lastInputAt) * EvictIdleMs / idleTicks);
        }
        IOLockUnlock(gTableLock);
        if (!victim) return any;
        any = true;
        for (unsigned waited = 0; waited < 500 + EvictDrainMs; waited += 2) {
            bool registered = false;
            IOLockLock(gTableLock);
            for (Session *s : gTable) registered = registered || s == victim;
            IOLockUnlock(gTableLock);
            if (!registered) break;
            IOSleep(2);
        }
    }
}

__attribute__((noinline)) int setInputFormat(Session *s, uint32_t pixfmt) {
    V4l2Format f = {};
    f.type = TypeOutputMplane;
    f.width = s->width;
    f.height = s->height;
    f.pixelformat = pixfmt;
    f.num_planes = 1;
    f.planes[0].sizeimage = OutputBytes;
    return ioctl(s, IocSFmt, &f, sizeof f, sizeof f);
}

// `fresh`: a dsta's (a device refusal then makes room by force, once); not a session started again after it was let go, which
// would take the device from another as often as both get a sync sample.
int startSession(Session *s, const uint8_t *m, uint32_t n, bool fresh) {
    Param fds;
    ImageDescription d;
    if (!param(m, n, cc(",fds"), fds) || !imageDescription(fds.value, fds.size, d)) return -12902;
    if (d.codec != cc("avc1") && d.codec != cc("hvc1") && d.codec != cc("hev1") &&
        d.codec != cc("vp09") && d.codec != cc("av01")) return -12906;
    if ((d.codec == cc("hvc1") || d.codec == cc("hev1")) && !hevcOffered()) return -12906;
    if (d.codec == cc("vp09") && !vp9Offered()) return -12906;
    if (d.codec == cc("av01") && !av1Offered()) return -12906;
    if (!decodableFormat(d)) return -12910;   // kVTVideoDecoderUnsupportedDataFormatErr
    s->codec = d.codec;
    if (!parameterSets(s, d)) {
        trace("vt configuration refused: codec %08x extensions %u copied %u capacity %u",
              d.codec, d.extensionsSize, s->parameterSetsSize, s->parameterSetsCapacity);
        return -12909;
    }
    trace("vt configuration: codec %08x NAL bytes %u length %u temporal layers %u delivery limit %u",
          d.codec, s->parameterSetsSize, s->nalLength, s->temporalLayers, s->deliveryLimitFps);
    teardown(s);
    s->lastInputAt = mach_absolute_time();
    s->width = d.width;
    s->height = d.height;
    s->parametersSent = false;
    s->pendingFrames = 0;
    s->device = decoderDevice();
    if (s->device == ~0u) return -12906;
    makeRoom(s);
    int r = openDevice(s, fresh);
    if (r) { failed(1, r); return -12911; }
    s->open = true;
    // A session that does not start lets its device session go at once (VideoToolbox decodes in software then; held, it was a
    // device session no one would close until the dinv).
    auto refuse = [s](int error) { closeDevice(s); return error; };
    registerSession(s);
    s->fast = true;
    const uint32_t pixfmt = v4l2Fourcc(d.codec);
    if (!decodableSize(s, pixfmt)) { teardown(s); return -12910; }
    uint32_t subscription[8] = {EventSourceChange, 0, 0, 0, 0, 0, 0, 0};
    r = ioctl(s, IocSubscribeEvent, subscription, sizeof subscription, 0);
    if (r) failed(2, r);
    subscription[0] = EventEos;
    ioctl(s, IocSubscribeEvent, subscription, sizeof subscription, 0);
    r = setInputFormat(s, pixfmt);
    if (r) { failed(3, r); return refuse(-12911); }
    // Decode order (display delay 0): every frame out as soon as decoded, as Apple's host gives them (a device without it says
    // EINVAL: display order, every dfrm answered at once as before).
    // vt-order=0 keeps the device's display order (pictures held back until later ones arrive, the tail out at a drain).
    int order = 1;
    PE_parse_boot_argn("vt-order", &order, sizeof order);
    if (av1Session(s) && !qcom_iris_av1_switches[QcomIrisAv1Order]) order = 0;
    uint32_t control[2] = {CidDecDisplayDelayEnable, 1};
    s->decodeOrder = order && !ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
    control[0] = CidDecDisplayDelay;
    control[1] = 0;
    if (s->decodeOrder) s->decodeOrder = !ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
    uint32_t request[5] = {OutputBuffers, TypeOutputMplane, MemoryUserPtr, 0, 0};
    r = ioctl(s, IocReqbufs, request, sizeof request, sizeof request);
    if (r || request[0] < OutputBuffers) { failed(4, r ? r : int32_t(request[0])); return refuse(-12904); }
    for (unsigned i = 0; i < OutputBuffers; ++i)
        if (!mapBuffer(s, TypeOutputMplane, i, s->output[i])) return refuse(-12904);
    uint32_t type = TypeOutputMplane;
    r = ioctl(s, IocStreamon, &type, 4, 0);
    if (r) {
        failed(5, r);
        refuse(0);
        if (fresh && makeRoom(s, Refusal::Start)) return startSession(s, m, n, false);
        return -12911;
    }
    s->outputStreaming = true;
    s->stopping = false;
    s->workerRunning = true;
    if (kernel_thread_start(workerMain, s, &s->worker) != KERN_SUCCESS) { s->workerRunning = false; return refuse(-12904); }
    thread_deallocate(s->worker);
    s->extendBottom = directLayout() ? ((s->height + 31) & ~31u) - s->height : 0;
    pixelBufferAttributes(s);
    IOLog("vt: session %u %ux%u %c%c%c%c\n", s->v4l2, s->width, s->height, d.codec >> 24, d.codec >> 16, d.codec >> 8, d.codec);
    return 0;
}

// The presentation time of a sample buffer's first sample, in microseconds, from its stia (CMSampleTimingInfo: duration,
// presentation and decode CMTime, each value int64, timescale int32, flags uint32, epoch int64, little endian); -1 if none.
int64_t presentationUs(const Atom &sbuf) {
    Atom stia;
    if (!find(sbuf.body, sbuf.size, cc("stia"), stia) || stia.size < 48) return -1;
    int64_t value;
    int32_t timescale;
    uint32_t flags;
    memcpy(&value, stia.body + 24, 8);
    memcpy(&timescale, stia.body + 32, 4);
    memcpy(&flags, stia.body + 36, 4);
    if (!(flags & 1) || timescale <= 0 || value < 0) return -1;   // kCMTimeFlags_Valid
    return value / timescale * 1000000 + value % timescale * 1000000 / timescale;
}

// Whether a sample is a sync sample: HEVC IRAP (16-23), H.264 IDR (5), VP9 KEY_FRAME, or AV1 OBU_SEQUENCE_HEADER.
// `cut`: only its front is there (syncNalUnits).
bool syncSample(const Session *s, const uint8_t *p, const uint8_t *end, bool cut = false) {
    if (s->codec == cc("vp09")) {
        if (end <= p) return false;
        const uint8_t b0 = p[0];
        if ((b0 & 0xc0u) != 0x80u) return false;
        const bool showExisting = (b0 & 0x08u) != 0u;
        const bool interFrame = (b0 & 0x04u) != 0u;
        return !showExisting && !interFrame;
    }
    if (s->codec == cc("av01")) {
        if (s->statIn == 0 && !s->lost.waiting()) return true;
        return qcom_iris_av1_has_sequence_header(p, uint32_t(end - p));
    }
    return syncNalUnits(p, end, s->nalLength, hevcSession(s), cut);
}

// Whether a sync sample comes after a drain, into a device session still open: it gets a new one, like every jump that comes after the
// worker has let the old one go (workerMain; that takes it a few milliseconds, and most players are slower). Told to go on instead
// (DEC_CMD_START), the firmware keeps the motion vector buffers of the pictures that were references when the drain ended. It has 7 of them
// for 1080p HEVC: with two gone the sixth picture waited for one for ever, and the film stood still ("No colmv buffer available" in its
// log). A drain under way is waited for first, no longer than an evicted session's, and not while the worker waits for the guest: its answer
// comes on this thread. One that does not end by then may never end (the firmware says nothing any more), and no frame is fed till it does:
// the worker lets the device session go at once then, as an evicted one's, with what is still inside handed over as dropped. Without its
// start message a session cannot begin anew (keepStartMessage had no memory).
// `jump`: it comes after a dfin and does not go on with the stream (goesOn): the same without a drain, as the device session is not closed at
// the dfin in decode order. Pictures that belong before the sync sample would be decoded with those of the old place.
__attribute__((noinline)) bool beginsAnew(Session *s, bool jump) {
    if (!vt_host_anew && !jump) return false;
    AbsoluteTime deadline;
    clock_interval_to_deadline(EvictDrainMs, kMillisecondScale, &deadline);
    IOLockLock(s->lock);
    while (s->draining && s->workerRunning && !s->stopping && (!s->awaitedRequest || s->replied) && mach_absolute_time() < deadline) {
        AbsoluteTime soon;   // who else ends a drain wakes nobody
        clock_interval_to_deadline(20, kMillisecondScale, &soon);
        IOLockSleepDeadline(s->lock, &s->drained, soon < deadline ? soon : deadline, THREAD_UNINT);
    }
    if (s->draining && s->workerRunning && !s->stopping) {
        s->evict = true;
        s->evictDrainUntil = mach_absolute_time();   // it had its time to drain (evictNow)
        IOLockWakeup(s->lock, &s->events, false);
        IOLockWakeup(s->lock, &s->replied, false);
        while (s->workerRunning) IOLockSleep(s->lock, &s->workerRunning, THREAD_UNINT);
        IOLockUnlock(s->lock);
        return true;
    }
    const bool anew = s->startMessage && (s->drained || jump) && !s->idleClosed && s->inputHead == s->inputTail && !s->outstandingCount &&
                      s->lastInputAt >= s->resumeAfter;
    if (anew) s->idleClosed = s->resync = true;
    IOLockUnlock(s->lock);
    return anew;
}

// Whether a sync sample after a dfin goes on with the stream. It is shown after everything given before it, and at most 16 pictures are shown
// between two that follow each other in decode order. A step of less than a second counts as going on whatever the period: a jump that short
// leaves out pictures the player does not show either. Without times (ffmpeg, which leaves out by itself what a jump makes undecodable) nobody
// can tell: then it goes on if the player waits every few frames, and a whole clip before the dfin was read to its end.
bool goesOn(const Session *s, const Atom &sbuf) {
    const int64_t at = presentationUs(sbuf);
    if (at < 0 || s->lastInputUs == INT64_MIN) return s->sinceFinish <= MaxReplay;
    const int64_t step = at - s->lastInputUs;
    return step > 0 && (step < 1000000 || (s->steps && step / 17 <= s->minStepUs));
}

// dfrm: the frame's NAL units as Annex B, kept for the worker (selector 3 never waits for an OUTPUT buffer).
int queueFrame(Session *s, const uint8_t *m, uint32_t n, bool &sync);   // sync: whether the frame is a sync sample

// Not to be answered by the caller: held (FrameReplies).
constexpr int Deferred = 1;
// queueFrame's when the worker let the device session go while the frame was being copied: given again, it starts a new one or is
// dropped, as any frame after that.
constexpr int LetGo = 2;
constexpr unsigned LetGoTries = 3;

// A frame never queued: handed over failed, and then the dfrm answered (what the caller is to answer it with, or Deferred: a
// synchronous one waits for the Demt's answer, in either order). The answer alone ends nothing: VTDecompressionSession only logs
// the error of it and counts the frame as being decoded until a Demt names it (VTDecompressionSessionWaitForAsynchronousFrames
// would not return). `key`: the frame is a sync sample. The device never sees it: see vt_host_lost_frame.
int answerFailed(Session *s, int64_t frame, uint64_t request, bool sync, bool key, int32_t error) {
    IOLockLock(s->lock);
    if (vt_host_lost_frame) {
        clearReplay(s);
        if (s->outputStreaming) s->lost.refused(rawBitstreamSession(s), key);
    }
    const bool deferred = sync && s->replies.holdFailed(frame, request);
    IOLockUnlock(s->lock);
    handOverDropped(s, frame, false, error);
    return deferred ? Deferred : error;
}

// A dfrm: a synchronous one, in decode order, answered after its frame's Demt (answerFrame: Deferred), and in display order
// too when the frame failed; otherwise answered by the caller with what queueFrame says, at once.
int queueFrameAnswered(Session *s, const uint8_t *m, uint32_t n, uint64_t request, bool sync) {
    int64_t frame = 0;
    if (!paramS64(m, n, cc(",frm"), frame)) return -12902;   // no frame to hand back
    IOLockLock(s->lock);
    const bool deferred = sync && s->decodeOrder && s->replies.hold(frame, request, false);
    IOLockUnlock(s->lock);
    bool key = false;
    int error = queueFrame(s, m, n, key);
    for (unsigned tries = 1; error == LetGo && tries < LetGoTries; ++tries) error = queueFrame(s, m, n, key);
    if (error == LetGo) {
        // Dropped, and with it the frames kept to start again from, which it is missing from.
        IOLockLock(s->lock);
        clearReplay(s);
        IOLockUnlock(s->lock);
        handOverDropped(s, frame, false);
        vt_host_frames_in = vt_host_frames_in + 1;
        error = 0;
    }
    if (error) return answerFailed(s, frame, request, sync, key, error);
    if (!deferred && !sync) {
        // Asynchronous: answered once fewer than AsyncInFlight of the session's frames are out.
        IOLockLock(s->lock);
        const bool held = s->decodeOrder && asyncOut(s) > AsyncInFlight && s->replies.hold(frame, request, true);
        IOLockUnlock(s->lock);
        if (!held) return 0;
        releaseAsync(s);   // a frame handed over meanwhile
        return Deferred;
    }
    return deferred ? Deferred : 0;
}

// How much of a dfrm coming in pieces the session may keep: a decoder session that has started, beside what the client's others
// keep. Client::lock.
uint32_t pieceRoom(const Client *c, const Session *s) {
    if (s->encoder || (!s->outputStreaming && !s->startMessage)) return 0;
    uint64_t others = 0;
    for (const Session *o = c->sessions; o; o = o->next) if (o != s) others += o->pieces.held();
    return roomForPieces(others);
}

int queueFrame(Session *s, const uint8_t *m, uint32_t n, bool &sync) {
    IOLockLock(s->lock);   // the worker's idle close reads them
    s->lastInputAt = mach_absolute_time();
    const bool afterFinish = s->finished;
    s->finished = false;
    s->idleDrained = false;
    IOLockUnlock(s->lock);
    int64_t frame = 0;
    paramS64(m, n, cc(",frm"), frame);
    Param sbf;
    Atom sbuf, sdat;
    if (!param(m, n, cc(",sbf"), sbf) || !find(sbf.value, sbf.size, cc("sbuf"), sbuf) || !find(sbuf.body, sbuf.size, cc("sdat"), sdat))
        return -12902;
    if (!vt_host_lost_frame) s->lost.clear();   // switched off meanwhile: no frame waits for a sync sample, nor when it is on again
    sync = syncSample(s, sdat.body, sdat.body + sdat.size);
    const bool on = !sync || goesOn(s, sbuf);
    IOLockLock(s->lock);   // the worker's idle close and makeRoom read them
    if (afterFinish) {
        s->waits = on;
        s->sinceFinish = 0;
    }
    if (++s->sinceFinish > MaxReplay) s->waits = false;
    IOLockUnlock(s->lock);
    if (s->lost.drops(sync)) {
        handOverDropped(s, frame, false);
        vt_host_frames_in = vt_host_frames_in + 1;
        return 0;
    }
    if (sync) beginsAnew(s, afterFinish && !on);
    // Its device session let go, or behind: nothing till a sync sample, which (re)starts the device session as the dsta did.
    // A session let go with every frame since its last sync sample kept starts again at any frame, from those.
    if (s->resync) {
        if (!sync && !(s->idleClosed && s->replayable && s->replayCount)) {
            handOverDropped(s, frame, false);
            vt_host_frames_in = vt_host_frames_in + 1;
            return 0;
        }
        if (s->idleClosed) {
            if (s->lastInputAt >= s->resumeAfter) resumeSession(s);
            if (!s->outputStreaming) {   // the device would not: a sync sample a second later tries again
                s->idleClosed = s->resync = true;
                if (s->lastInputAt >= s->resumeAfter) {
                    uint64_t second;
                    nanoseconds_to_absolutetime(1000000000ULL, &second);
                    s->resumeAfter = s->lastInputAt + second;
                }
                handOverDropped(s, frame, false);
                vt_host_frames_in = vt_host_frames_in + 1;
                return 0;
            }
            if (!sync) {
                IOLockLock(s->lock);
                if (!s->resync) replayInputs(s);
                IOLockUnlock(s->lock);
            }
            IOLog("vt %u again at %lld (%u replayed)\n", s->v4l2, frame,
                  sync ? 0 : s->replayCount);
        }
        // resync is off again since startSession; the new worker may have set it once more by now.
    }
    if (!s->outputStreaming) return s->resync ? LetGo : -12902;
    const uint32_t capacity = sdat.size + (s->nalLength < 4 ? sdat.size : 0) + (s->parametersSent ? 0 : s->parameterSetsSize) + 64;
    uint8_t *bytes = static_cast<uint8_t *>(IOMalloc(capacity));
    if (!bytes) return -12904;
    uint32_t at = 0;
    const uint8_t start[4] = {0, 0, 0, 1};
    const bool parametersSent = s->parametersSent;
    if (!s->parametersSent && !av1Session(s)) {
        if (s->parameterSetsSize) {
            memcpy(bytes, s->parameterSets, s->parameterSetsSize);
            at = s->parameterSetsSize;
        }
        s->parametersSent = true;
    }
    const uint32_t prefix = at;
    const uint8_t *p = sdat.body, *end = sdat.body + sdat.size;
    // The temporal layer of the frame's first VCL NAL unit (HEVC types 0-31; nuh_temporal_id_plus1 the low 3 bits of byte 2).
    uint8_t tid = 0;
    if (av1Session(s)) {
        at = av1Input(s, bytes, sdat.body, sdat.size);   // within capacity: its 64 spare bytes hold the delimiter
        s->parametersSent = true;
    } else if (rawBitstreamSession(s)) {
        /* VP9 (uncompressed/compressed frame) is passed verbatim without Annex B start codes! */
        if (at + sdat.size <= capacity) {
            memcpy(bytes + at, sdat.body, sdat.size);
            at += sdat.size;
        } else {
            failed(7, int32_t(sdat.size));
        }
    } else {
        bool vcl = !hevcSession(s);
        while (uint32_t(end - p) > s->nalLength) {
            uint32_t length = 0;
            for (uint32_t i = 0; i < s->nalLength; ++i) length = length << 8 | p[i];
            p += s->nalLength;
            if (length > uint32_t(end - p) || at + 4 + length > capacity) { failed(7, int32_t(length)); break; }
            if (!vcl && length >= 2 && ((p[0] >> 1) & 0x3f) < 32) { vcl = true; tid = (p[1] & 7) ? uint8_t((p[1] & 7) - 1) : 0; }
            memcpy(bytes + at, start, 4);
            memcpy(bytes + at + 4, p, length);
            at += 4 + length;
            p += length;
        }
    }
    IOLockLock(s->lock);
    if (s->resync || !s->workerRunning) {
        // Queued now, no worker would hand it over and VideoToolbox would wait for it for ever.
        IOLockUnlock(s->lock);
        IOFree(bytes, capacity);
        return LetGo;
    }
    const int64_t ptsUs = presentationUs(sbuf);
    if (ptsUs >= 0 && s->lastInputUs != INT64_MIN) {
        const int64_t step = ptsUs > s->lastInputUs ? ptsUs - s->lastInputUs : s->lastInputUs - ptsUs;
        if (step > 0 && step < 1000000) { if (step < s->minStepUs) s->minStepUs = step; ++s->steps; }
    }
    if (ptsUs >= 0) s->lastInputUs = ptsUs;
    if (tid > keptLayer(s)) {
        // Z0 here and now: handed over as dropped on the player's own thread, which is held back by it -- queued, the 7 in 8
        // the device never sees outran the worker and filled MaxInputs (-12911) at the player's 4000-5000 frames a second.
        // VideoToolbox takes frames back in any order (decode order is not output order).
        IOLockUnlock(s->lock);
        IOFree(bytes, capacity);
        handOverDropped(s, frame, false);
        vt_host_frames_skipped = vt_host_frames_skipped + 1;
        vt_host_frames_in = vt_host_frames_in + 1;
        return 0;
    }
    if (!s->decodeOrder && s->inputHead - s->inputTail >= MaxBacklog && hevcSession(s) && s->temporalLayers >= 2 && keptLayer(s) > 0 &&
        s->lastInputAt >= s->shedAfter) {
        // Behind: one temporal layer more given up; feedInput hands over the frames of it already waiting, as dropped.
        ++s->shed;
        uint64_t wait;
        nanoseconds_to_absolutetime(uint64_t(ShedMs) * 1000000, &wait);
        s->shedAfter = s->lastInputAt + wait;
        const unsigned kept = keptLayer(s), waiting = s->inputHead - s->inputTail;
        IOLockUnlock(s->lock);
        IOLog("vt %u behind (%u): keeps layers 0-%u\n", s->v4l2, waiting, kept);
        IOLockLock(s->lock);
    }
    if (s->inputHead - s->inputTail >= MaxInputs) {
        IOLockUnlock(s->lock);
        IOFree(bytes, capacity);
        failed(6, 0);
        return -12911;
    }
    const uint64_t room = s->output[0].length;   // the device's OUTPUT buffers, all of one size
    if (at > room) {
        // The frames after it cannot start a session again without it, and the parameter sets it had go with the next.
        clearReplay(s);
        s->parametersSent = parametersSent;
        IOLockUnlock(s->lock);
        IOFree(bytes, capacity);
        failed(106, int32_t(at));
        return FrameTooLarge;
    }
    // Kept for a start again: from a sync sample on, while all fit.
    if (sync) { clearReplay(s); s->replayable = true; }
    if (s->replayable) {
        uint8_t *copy = nullptr;
        const uint8_t *from = av1Session(s) ? sdat.body : bytes + prefix;
        const uint32_t size = av1Session(s) ? sdat.size : at - prefix;
        // With the parameter sets (and AV1's delimiter) a replay may put before it, it has to fit the device's buffer too.
        if (s->replayCount < MaxReplay && s->replaySize + size <= MaxReplayBytes &&
            uint64_t(size) + s->parameterSetsSize + QCOM_IRIS_AV1_DELIMITER_BYTES <= room &&
            (copy = static_cast<uint8_t *>(IOMalloc(size)))) {
            memcpy(copy, from, size);
            s->replay[s->replayCount++] = {frame, copy, size, ptsUs, tid};
            s->replaySize += size;
        } else {
            clearReplay(s);
        }
    }
    s->inputs[s->inputHead++ % MaxInputs] = {frame, bytes, at, capacity, ptsUs, tid};
    s->lost.queued(sync);
    ++s->pendingFrames;
    ++s->statIn;
    if (!s->outstandingCount) s->av1QuietSince = mach_absolute_time();
    if (s->outstandingCount < MaxInputs) s->outstanding[s->outstandingCount++] = frame;
    IOLockUnlock(s->lock);
    IOLockWakeup(s->lock, &s->events, false);
    vt_host_frames_in = vt_host_frames_in + 1;
    return 0;
}

}  // namespace

extern "C" {

// Whether the board has a media decoder or encoder: the transport publishes Apple's driver only then.
bool vt_host_available(void) { return decoderDevice() != ~0u || encoderDevice() != ~0u; }

void *vt_host_client_open(void *transport, bool (*send)(void *, const uint8_t *, uint32_t), task_t task, int pid) {
    if (!gTableLock) {
        IOLock *lock = IOLockAlloc();
        if (!OSCompareAndSwapPtr(nullptr, lock, &gTableLock)) IOLockFree(lock);
    }
    if (!gSgLock) {
        IOLock *lock = IOLockAlloc();
        if (!OSCompareAndSwapPtr(nullptr, lock, &gSgLock)) IOLockFree(lock);
    }
    Client *c = new Client();
    if (!c) return nullptr;
    c->transport = transport;
    c->send = send;
    c->task = task;
    c->pid = pid;
    c->lock = IOLockAlloc();
    c->listLock = IOLockAlloc();
    c->sessions = nullptr;
    return c;
}

void vt_host_client_close(void *host) {
    Client *c = static_cast<Client *>(host);
    if (!c) return;
    for (;;) {
        IOLockLock(c->listLock);
        Session *s = c->sessions;
        if (s) c->sessions = s->next;
        IOLockUnlock(c->listLock);
        if (!s) break;
        teardown(s);
        answerAllFrames(s, -12903);
        freeSession(s);
    }
    if (c->lock) IOLockFree(c->lock);
    if (c->listLock) IOLockFree(c->listLock);
    delete c;
}

__attribute__((noinline)) void replyEncoderAvailable(Client *c, const Header &h, const Session *s) {
    Plist *p = new Plist();
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocZero(512));
    if (p && buffer) {
        const int keys[4] = {p->string("AverageBitRate"), p->string("ExpectedFrameRate"),
                             p->string("MaxKeyFrameInterval"), p->string("MaxKeyFrameIntervalDuration")};
        const int vals[4] = {p->integer(effectiveEncoderBitrate(s)), p->integer(s ? s->encFps : 30u),
                             p->integer(s ? s->encGopFrames : 0u), p->integer(s ? s->encGopDurationMs / 1000u : 0u)};
        const int pro = p->dict(keys, vals, 4);
        Writer w(buffer, 512);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.plist(cc(",pro"), *p, pro);
        sendToGuest(c, w, buffer);
    } else {
        replyStatus(c, h, -12904);
    }
    delete p;
    if (buffer) IOFree(buffer, 512);
}

// One message from the guest, on the guest's thread, with the IDs of the IOSurfaces that came with it.
int vt_host_message(void *host, const uint8_t *m, uint32_t n, const uint32_t *surfaces, unsigned surfaceCount) {
    Client *c = static_cast<Client *>(host);
    Header h;
    if (!c || !header(m, n, h)) return -1;
    // The guest's replies to the host's requests (Dbuf, Demt).
    if (h.flags & FlagGuestReply) {
        IOLockLock(c->listLock);
        Session *s = findSession(c, h.uuid);
        if (!s) { IOLockUnlock(c->listLock); return 0; }
        int32_t error = 0;
        paramS32(m, n, cc(",err"), error);
        Param uuid;
        SurfaceView view;
        bool surface = false;
        if (h.type == cc("Dbuf") && !error && surfaceCount && param(m, n, cc(",uui"), uuid) && uuid.size >= 16) {
            IOLockLock(s->surfaceLock);
            // Made by the process, or (WebKit's pool: the task may not look it up by ID, kIOReturnNotPermitted) by another.
            surface = sessionSurface(s, surfaces[0], true, view);
            IOLockUnlock(s->surfaceLock);
            if (!surface) failed(45, int32_t(surfaces[0]));
        }
        IOLockLock(s->lock);
        if (s->awaitedRequest == h.request) {
            s->replyError = error;
            s->replyHasSurface = surface;
            if (surface) { s->replySurface = view; memcpy(s->replyUuid, uuid.value, 16); }
            s->replied = true;
        }
        IOLockUnlock(s->lock);
        IOLockWakeup(s->lock, &s->replied, false);
        if (h.type == cc("Demt")) {
            answerFrame(s, 0, 0, h.request);   // a dropped frame's sent from here (sendDemt)
            forgetDemt(s, h.request);
            releaseAsync(s);
            demtDone(s);
        }
        IOLockUnlock(c->listLock);
        return 0;
    }
    IOLockLock(c->lock);
    Session *s = findSession(c, h.uuid);
    switch (h.type) {
    case cc("decs"): decoderList(c, h); break;
    case cc("dcap"): decoderCapabilities(c, h, m, n); break;
    case cc("encs"): encoderList(c, h); break;
    case cc("+enc"): createDecoder(c, h, m, n); break;
    case cc("eset"): {
        if (s) {
            Param key, val;
            char name[96] = "";
            if (param(m, n, cc(",key"), key) && plistString(key.value, key.size, name, sizeof name) &&
                param(m, n, cc(",val"), val)) {
                BplistView bp;
                if (bp.init(val.value, val.size)) applyEncoderProperty(s, name, bp, bp.top);
            }
        }
        replyStatus(c, h, 0);
        break;
    }
    case cc("emul"): {
        if (s) {
            Param pro;
            if (param(m, n, cc(",pro"), pro)) {
                BplistView bp;
                if (bp.init(pro.value, pro.size)) {
                    bp.forEachDict(bp.top, [&](const char *key, uint64_t valIdx) {
                        applyEncoderProperty(s, key, bp, valIdx);
                    });
                }
            }
        }
        replyStatus(c, h, 0);
        break;
    }
    case cc("epfr"):
        replyStatus(c, h, 0);
        break;
    case cc("esav"):
        replyEncoderAvailable(c, h, s);
        break;
    case cc("esta"): replyStatus(c, h, s ? startEncoder(s, m, n) : -12903); break;
    case cc("efrm"): {
        const int error = s ? queueEncodeFrame(s, m, n, surfaces, surfaceCount, h.request) : -12903;
        if (error != EncodeDeferred) answerEncode(c, h.uuid, h.request, error);
        break;
    }
    case cc("ecfr"):
        if (s && s->workerRunning) {
            IOLockLock(s->lock);
            s->finishWanted = true;
            s->finishRequest = h.request;
            clock_interval_to_deadline(2000, kMillisecondScale, &s->finishDeadline);
            IOLockUnlock(s->lock);
            IOLockWakeup(s->lock, &s->events, false);
        } else {
            replyStatus(c, h, 0);
        }
        break;
    case cc("einv"):
        if (s) teardown(s);
        replyStatus(c, h, 0);
        break;
    case cc("-enc"):
        if (s) {
            teardown(s);
            IOLockLock(c->listLock);
            for (Session **at = &c->sessions; *at; at = &(*at)->next)
                if (*at == s) { *at = s->next; break; }
            IOLockUnlock(c->listLock);
            freeSession(s);
        }
        break;
    case cc("+dec"): createDecoder(c, h, m, n); break;
    case cc("dset"): replyStatus(c, h, 0); break;
    case cc("dmul"): replyStatus(c, h, 0); break;
    case cc("dsta"): {
        const int error = s ? startSession(s, m, n) : -12903;
        if (!error) keepStartMessage(s, m, n);
        replyStatus(c, h, error);
        break;
    }
    case cc("dsup"): case cc("esup"):
        supportedProperties(c, h, s);
        break;
    case cc("dcop"): case cc("ecop"): copyProperty(c, h, s, m, n); break;
    case cc("dfrm"): {
        using Pieces = decltype(Session::pieces);
        if (!s && (h.flags & FlagPiece)) break;
        const Pieces::Result taken = s ? s->pieces.take(m, n, h, [&] { return pieceRoom(c, s); }) : Pieces::Result::Whole;
        if (taken == Pieces::Result::Held) {
            int64_t first;
            const uint8_t *data, *end;
            if (paramS64(m, n, cc(",frm"), first))
                s->pieceSync = vt_host_lost_frame && frontOfSample(m, n, data, end) && syncSample(s, data, end, true);
            break;
        }
        if (taken == Pieces::Result::Joined) {
            m = s->pieces.bytes();
            n = s->pieces.size();
            vt_host_frames_joined = vt_host_frames_joined + 1;
        }
        // ,dfl: kVTDecodeFrame_EnableAsynchronousDecompression the low bit; absent, 0 (synchronous).
        int32_t flags = 0;
        if (taken == Pieces::Result::Failed) flags = s->pieces.decodeFlags();
        else paramS32(m, n, cc(",dfl"), flags);
        const bool sync = !(flags & 1);
        if (s && !s->dflLogged) {
            s->dflLogged = true;
            IOLog("vt %u first dfrm ,dfl %d (%s, %s order)\n", s->v4l2, flags, sync ? "sync" : "async",
                  s->decodeOrder ? "decode" : "display");
        }
        int error = -12903;
        if (taken == Pieces::Result::Failed) {
            error = s->pieces.error();
            failed(107, error);
            error = answerFailed(s, s->pieces.frame(), h.request, sync, s->pieceSync, error);
        } else if (s) {
            error = queueFrameAnswered(s, m, n, h.request, sync);
        }
        if (s) s->pieces.clear();
        if (error == Deferred) break;
        uint8_t buffer[128];
        Writer w(buffer, sizeof buffer);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), error);
        w.u32(cc(",inf"), sync ? 0 : 1);
        sendToGuest(c, w, buffer);
        break;
    }
    case cc("dfin"): {
        bool taken = false;   // by the worker, which looks for one a last time in the lock's hold it ends in
        if (s) {
            IOLockLock(s->lock);
            taken = s->workerRunning;
            if (taken) {
                s->finishWanted = true;
                s->finishRequest = h.request;
                clock_interval_to_deadline(FinishMs, kMillisecondScale, &s->finishDeadline);
                s->pendingAtDeadline = s->pendingFrames;
            }
            IOLockUnlock(s->lock);
        }
        if (taken) IOLockWakeup(s->lock, &s->events, false);
        else replyStatus(c, h, 0);
        break;
    }
    case cc("dinv"):
        if (s) logEnd(s, "dinv");
        if (s) teardown(s, true);
        if (s) s->pieces.clear();
        if (s) answerAllFrames(s, -12903);   // kVTInvalidSessionErr: never coming (not at startSession's teardown: a resume's)
        if (!s || !closeLater(s, h.request)) replyStatus(c, h, 0);
        break;
    case cc("-dec"):
        if (s) {
            logEnd(s, "-dec");
            teardown(s);
            answerAllFrames(s, -12903);
            IOLockLock(c->listLock);
            for (Session **at = &c->sessions; *at; at = &(*at)->next)
                if (*at == s) { *at = s->next; break; }
            IOLockUnlock(c->listLock);
            freeSession(s);
        }
        break;
    default:
        vt_host_unknown = vt_host_unknown + 1;
        vt_host_last_unknown = h.type;
        if (h.flags & FlagRequest) replyStatus(c, h, -12900);
        break;
    }
    IOLockUnlock(c->lock);
    return 0;
}

}  // extern "C"
