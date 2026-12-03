/*
 * MboxDIY — a Core Audio (AudioServerPlugIn) driver for the Digidesign
 * Mbox 2 / Mbox 2 Mini on macOS, written from the protocol the Linux kernel
 * uses (sound/usb/quirks.c). Input only (the two mic/line inputs); monitor
 * through the Mbox's own headphone output with the Mix knob.
 *
 * It runs inside coreaudiod. A background thread finds the box, boots it,
 * sets 48 kHz and streams interface 4 / endpoint 0x85 (24-bit big-endian
 * stereo) into a ring buffer that the HAL reads from.
 *
 * Logs: log stream --predicate 'eventMessage CONTAINS "MboxDIY"'
 */

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <os/log.h>
#include <mach/thread_policy.h>
#include <mach/thread_act.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <stdint.h>
#include <unistd.h>

#define LOG(fmt, ...) os_log(OS_LOG_DEFAULT, "MboxDIY: " fmt, ##__VA_ARGS__)
#ifndef MBOX_DIAG
#define MBOX_DIAG 0
#endif
#define LOGD(fmt, ...) do { if (MBOX_DIAG) LOG(fmt, ##__VA_ARGS__); } while (0)

/* ------------------------------------------------------------------ */
/* Constants */

#define kFactoryUUID "2A97D79E-EC03-43E1-B801-59C75EEC032E"

enum {
    kObjectID_PlugIn = kAudioObjectPlugInObject,
    kObjectID_Device = 2,
    kObjectID_Stream = 3,
    kObjectID_OutStream = 4,
};

#define kDeviceName      "Mbox 2 (DIY)"
#define kManufacturer    "Digidesign (DIY driver)"
#define kDeviceUID       "MboxDIY_Device_UID"
#define kModelUID        "MboxDIY_Model_UID"

#define VID 0x0dba
#define PID 0x3000
#define CAP_IFACE 4
#define CAP_ALT   2
#define PLAY_IFACE 2
#define PLAY_ALT   2
#define PLAY_EP    0x03
#define kNumOutXfers 4                     /* 16 ms queued ahead for playback */
#define CAP_EP    0x85

#define kSampleRate      48000.0
#define kChannels        2
#define kUSBFrameBytes   (kChannels * 3)
#define kRingFrames      16384             /* power of two */
#define kZeroTSPeriod    16384
#define kSafetyOffset    1152              /* frames (24 ms) */
#define kNumXfers        32                /* 128 ms queued ahead */
#define kFramesPerXfer   4                 /* 1 ms USB frames per transfer */
#define kSamplesPerUSBFrame 48              /* capture endpoint is locked to the USB 1 ms tick */

/* ------------------------------------------------------------------ */
/* Driver globals */

static AudioServerPlugInHostRef gHost = NULL;
static UInt32 gRefCount = 0;
static UInt32 gIORunning = 0;
static Boolean gStreamActive = true;
static pthread_mutex_t gStateMutex = PTHREAD_MUTEX_INITIALIZER;

/* clock: line through (anchorF, anchorH) with slope gTicksPerFrame */
static os_unfair_lock gClockLock = OS_UNFAIR_LOCK_INIT;
static double  gNominalTicksPerFrame;
static double  gTicksPerFrame;
static double  gAnchorF;     /* sample time */
static double  gAnchorH;     /* host time */
static UInt64  gSeed = 1;

/* ring buffer of float frames, indexed by absolute sample time */
static float gRing[kRingFrames * kChannels];
static float gOutRing[kRingFrames * kChannels];   /* playback, indexed by sample time */
static _Atomic SInt64 gWritten = 0;        /* one past last written sample time */
static _Atomic int gDeviceConnected = 0;

/* ------------------------------------------------------------------ */
/* Clock helpers */

static double clock_now_sample_locked(UInt64 now)
{
    return gAnchorF + ((double)now - gAnchorH) / gTicksPerFrame;
}

static void clock_init(void)
{
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    gNominalTicksPerFrame = (1.0e9 / kSampleRate) * (double)tb.denom / (double)tb.numer;
    gTicksPerFrame = gNominalTicksPerFrame;
    gAnchorF = 0;
    gAnchorH = (double)mach_absolute_time();
}

/* Called from the USB thread each time a transfer completes. */
static void clock_update(SInt64 writtenEnd, UInt64 hostNow, int resync)
{
    os_unfair_lock_lock(&gClockLock);
    if (resync) {
        gAnchorF = (double)writtenEnd;
        gAnchorH = (double)hostNow;
    } else {
        double pred = gAnchorH + ((double)writtenEnd - gAnchorF) * gTicksPerFrame;
        double err = (double)hostNow - pred;              /* + means device is slower */
        gAnchorH = pred + err * 0.01;
        gAnchorF = (double)writtenEnd;
        gTicksPerFrame += err * 2.0e-8;
        static int n; static double maxErr;
        if (fabs(err) > maxErr) maxErr = fabs(err);
        if (++n >= 250) {
            LOGD("usb: device rate %.2f Hz, max timing jitter %.2f ms",
                kSampleRate * gNominalTicksPerFrame / gTicksPerFrame, maxErr * 1e-6 / (gNominalTicksPerFrame / (1.0e9 / kSampleRate)));
            n = 0; maxErr = 0;
        }
        double lo = gNominalTicksPerFrame * 0.995, hi = gNominalTicksPerFrame * 1.005;
        if (gTicksPerFrame < lo) gTicksPerFrame = lo;
        if (gTicksPerFrame > hi) gTicksPerFrame = hi;
    }
    os_unfair_lock_unlock(&gClockLock);
}

/* ------------------------------------------------------------------ */
/* USB side */

typedef IOUSBDeviceInterface320    **DevIf;
typedef IOUSBInterfaceInterface300 **IntfIf;

static DevIf   uDev;
static IntfIf  uIntf;
static UInt8   uPipe;
static UInt16  uMaxPacket;
static UInt64  uNextFrame;
static int     uInFlight, uDead;
static UInt64  uBaseFrame;        /* USB bus frame that maps to sample time uBaseSample */
static SInt64  uBaseSample;
static UInt64  uFilledFrame;      /* next bus frame whose audio has not been written yet */
static UInt64  uStartFrame[kNumXfers];
static UInt8  *uBuf[kNumXfers];
static IOUSBIsocFrame uFrames[kNumXfers][kFramesPerXfer];
static CFRunLoopSourceRef uSource;

static IOReturn ctl(UInt8 type, UInt8 req, UInt16 val, UInt16 idx, void *data, UInt16 len)
{
    IOUSBDevRequest r = { type, req, val, idx, len, data, 0 };
    return (*uDev)->DeviceRequest(uDev, &r);
}

static DevIf find_device(void)
{
    CFMutableDictionaryRef match = IOServiceMatching("IOUSBHostDevice");
    if (!match) return NULL;
    SInt32 v = VID, p = PID;
    CFNumberRef nv = CFNumberCreate(NULL, kCFNumberSInt32Type, &v);
    CFNumberRef np = CFNumberCreate(NULL, kCFNumberSInt32Type, &p);
    CFDictionarySetValue(match, CFSTR(kUSBVendorID), nv);
    CFDictionarySetValue(match, CFSTR(kUSBProductID), np);
    CFRelease(nv); CFRelease(np);
    io_service_t svc = IOServiceGetMatchingService(kIOMasterPortDefault, match);
    if (!svc) return NULL;

    IOCFPlugInInterface **plug = NULL; SInt32 score;
    IOReturn r = IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID,
                                                   kIOCFPlugInInterfaceID, &plug, &score);
    IOObjectRelease(svc);
    if (r || !plug) { LOG("device plug-in failed 0x%x (sandbox?)", r); return NULL; }
    DevIf dev = NULL;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID320), (LPVOID *)&dev);
    (*plug)->Release(plug);
    return dev;
}

static IntfIf find_interface(int want)
{
    IOUSBFindInterfaceRequest req = {
        kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
        kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
    io_iterator_t it;
    if ((*uDev)->CreateInterfaceIterator(uDev, &req, &it)) return NULL;
    io_service_t s; IntfIf found = NULL;
    while ((s = IOIteratorNext(it))) {
        IOCFPlugInInterface **plug = NULL; SInt32 score;
        if (IOCreatePlugInInterfaceForService(s, kIOUSBInterfaceUserClientTypeID,
                                              kIOCFPlugInInterfaceID, &plug, &score) == 0 && plug) {
            IntfIf intf = NULL;
            (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300), (LPVOID *)&intf);
            (*plug)->Release(plug);
            if (intf) {
                UInt8 n = 0; (*intf)->GetInterfaceNumber(intf, &n);
                if (n == want && !found) found = intf; else (*intf)->Release(intf);
            }
        }
        IOObjectRelease(s);
    }
    IOObjectRelease(it);
    return found;
}

static void usb_submit(int i);
static IntfIf find_interface(int want);


/* Is interface `num` currently held by usbaudiod? 1 = yes, 0 = free, -1 = not found.
   Looks at the registry only (no open attempt), so it is cheap and silent. */
static int iface_held_by_usbaudiod(int num)
{
    IOUSBFindInterfaceRequest req = {
        kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
        kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
    io_iterator_t it;
    if ((*uDev)->CreateInterfaceIterator(uDev, &req, &it)) return -1;
    int result = -1;
    io_service_t svc;
    while ((svc = IOIteratorNext(it))) {
        CFNumberRef n = IORegistryEntryCreateCFProperty(svc, CFSTR("bInterfaceNumber"), NULL, 0);
        int v = -1;
        if (n) { CFNumberGetValue(n, kCFNumberIntType, &v); CFRelease(n); }
        if (v == num && result < 0) {
            result = 0;
            io_iterator_t kids;
            if (IORegistryEntryGetChildIterator(svc, kIOServicePlane, &kids) == 0) {
                io_registry_entry_t k;
                while ((k = IOIteratorNext(kids))) {
                    io_name_t name;
                    if (IORegistryEntryGetName(k, name) == 0 && strncmp(name, "usbaudiod", 9) == 0) result = 1;
                    IOObjectRelease(k);
                }
                IOObjectRelease(kids);
            }
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(it);
    return result;
}

/* Try once to find and open interface `num`; returns an open handle or NULL. */
static IntfIf try_open_iface(int num, IOReturn *err)
{
    IntfIf intf = find_interface(num);
    if (!intf) { if (err) *err = kIOReturnNotFound; return NULL; }
    IOReturn r = (*intf)->USBInterfaceOpen(intf);
    if (r) { (*intf)->Release(intf); if (err) *err = r; return NULL; }
    if (err) *err = 0;
    return intf;
}

static inline SInt64 frame_to_sample(UInt64 f)
{
    return uBaseSample + (SInt64)(f - uBaseFrame) * kSamplesPerUSBFrame;
}

static void ring_zero(UInt64 fromFrame, UInt64 toFrame)
{
    for (UInt64 f = fromFrame; f < toFrame; f++) {
        SInt64 s0 = frame_to_sample(f);
        for (int k = 0; k < kSamplesPerUSBFrame; k++) {
            float *dst = &gRing[((s0 + k) & (kRingFrames - 1)) * kChannels];
            dst[0] = dst[1] = 0;
        }
    }
}

/* Write one USB frame's worth of audio at the sample position of that bus frame */
static void ring_store_frame(UInt64 f, const UInt8 *p, UInt32 bytes)
{
    SInt64 s0 = frame_to_sample(f);
    UInt32 n = bytes / kUSBFrameBytes;
    for (UInt32 k = 0; k < kSamplesPerUSBFrame; k++) {
        float *dst = &gRing[((s0 + k) & (kRingFrames - 1)) * kChannels];
        if (k < n) {
            for (int c = 0; c < kChannels; c++) {
                const UInt8 *q = p + k * kUSBFrameBytes + c * 3;
                int32_t v = (int32_t)(((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8)) >> 8;
                dst[c] = (float)v * (1.0f / 8388608.0f);
            }
        } else {
            dst[0] = dst[1] = 0;
        }
    }
}

static void usb_update_clock(void)
{
    UInt64 fnow; AbsoluteTime at; UInt64 h;
    if ((*uIntf)->GetBusFrameNumber(uIntf, &fnow, &at)) return;
    memcpy(&h, &at, sizeof h);
    clock_update(frame_to_sample(fnow), h, 0);
}

static void usb_submit(int i);

static void usb_done(void *refcon, IOReturn result, void *arg0)
{
    (void)arg0;
    int i = (int)(intptr_t)refcon;
    uInFlight--;
    if (result == kIOReturnAborted || result == kIOReturnNoDevice || result == kIOReturnNotResponding) {
        uDead = 1;
        return;
    }
    UInt64 start = uStartFrame[i];
    if (start > uFilledFrame) ring_zero(uFilledFrame, start);   /* frames we never got: silence */
    UInt8 *p = uBuf[i];
    for (int f = 0; f < kFramesPerXfer; f++) {
        IOUSBIsocFrame *fr = &uFrames[i][f];
        UInt32 n = (fr->frStatus == kIOReturnSuccess || fr->frStatus == kIOReturnUnderrun) ? fr->frActCount : 0;
        ring_store_frame(start + f, p, n);
        p += fr->frReqCount;
    }
    if (start + kFramesPerXfer > uFilledFrame) {
        uFilledFrame = start + kFramesPerXfer;
        atomic_store_explicit(&gWritten, frame_to_sample(uFilledFrame), memory_order_release);
    }
    usb_update_clock();
    if (!uDead) usb_submit(i);
}

static void usb_submit(int i)
{
    for (int f = 0; f < kFramesPerXfer; f++) {
        uFrames[i][f].frReqCount = uMaxPacket;
        uFrames[i][f].frActCount = 0;
        uFrames[i][f].frStatus = 0;
    }
    UInt64 now; AbsoluteTime t;
    (*uIntf)->GetBusFrameNumber(uIntf, &now, &t);
    if (uNextFrame < now + 2) {           /* we fell behind: skip ahead, the gap becomes silence */
        static int warned;
        if (warned++ < 50) LOG("usb: fell behind by %lld ms, skipping ahead", (long long)(now + 2 - uNextFrame));
        uNextFrame = now + 4;
    }
    IOReturn r = (*uIntf)->ReadIsochPipeAsync(uIntf, uPipe, uBuf[i], uNextFrame, kFramesPerXfer,
                                              uFrames[i], usb_done, (void *)(intptr_t)i);
    if (r) {
        (*uIntf)->GetBusFrameNumber(uIntf, &now, &t);
        uNextFrame = now + 8;
        r = (*uIntf)->ReadIsochPipeAsync(uIntf, uPipe, uBuf[i], uNextFrame, kFramesPerXfer,
                                         uFrames[i], usb_done, (void *)(intptr_t)i);
        if (r) { LOG("ReadIsochPipeAsync failed 0x%x", r); uDead = 1; return; }
    }
    uStartFrame[i] = uNextFrame;
    uNextFrame += kFramesPerXfer;
    uInFlight++;
}

/* ---------------- playback ---------------- */
static IntfIf  oIntf;
static UInt8   oPipe;
static UInt64  oNextFrame;
static int     oInFlight;
static UInt8   oBuf[kNumOutXfers][kFramesPerXfer * kSamplesPerUSBFrame * kUSBFrameBytes];
static IOUSBIsocFrame oFrames[kNumOutXfers][kFramesPerXfer];
static CFRunLoopSourceRef oSource;

static void out_submit(int i);

static void out_compose(int i, UInt64 startFrame)
{
    UInt8 *p = oBuf[i];
    for (int f = 0; f < kFramesPerXfer; f++) {
        SInt64 s0 = frame_to_sample(startFrame + f);
        for (int k = 0; k < kSamplesPerUSBFrame; k++) {
            float *src = &gOutRing[((s0 + k) & (kRingFrames - 1)) * kChannels];
            for (int c = 0; c < kChannels; c++) {
                float x = src[c];
                src[c] = 0;                               /* consume, so stale audio never repeats */
                if (x > 1.0f) x = 1.0f; else if (x < -1.0f) x = -1.0f;
                int32_t v = (int32_t)lrintf(x * 8388607.0f);
                *p++ = (UInt8)(v >> 16); *p++ = (UInt8)(v >> 8); *p++ = (UInt8)v;
            }
        }
        oFrames[i][f].frReqCount = kSamplesPerUSBFrame * kUSBFrameBytes;
        oFrames[i][f].frActCount = 0;
        oFrames[i][f].frStatus = 0;
    }
}

static void out_done(void *refcon, IOReturn result, void *arg0)
{
    (void)arg0;
    int i = (int)(intptr_t)refcon;
    oInFlight--;
    if (result == kIOReturnAborted || result == kIOReturnNoDevice || result == kIOReturnNotResponding) {
        uDead = 1;
        return;
    }
    if (!uDead) out_submit(i);
}

static void out_submit(int i)
{
    UInt64 now; AbsoluteTime t;
    (*oIntf)->GetBusFrameNumber(oIntf, &now, &t);
    if (oNextFrame < now + 2) {
        static int warned;
        if (warned++ < 50) LOG("play: fell behind by %lld ms, skipping ahead", (long long)(now + 2 - oNextFrame));
        oNextFrame = now + 3;
    }
    out_compose(i, oNextFrame);
    IOReturn r = (*oIntf)->WriteIsochPipeAsync(oIntf, oPipe, oBuf[i], oNextFrame, kFramesPerXfer,
                                               oFrames[i], out_done, (void *)(intptr_t)i);
    if (r) {
        (*oIntf)->GetBusFrameNumber(oIntf, &now, &t);
        oNextFrame = now + 4;
        out_compose(i, oNextFrame);
        r = (*oIntf)->WriteIsochPipeAsync(oIntf, oPipe, oBuf[i], oNextFrame, kFramesPerXfer,
                                          oFrames[i], out_done, (void *)(intptr_t)i);
        if (r) { LOG("WriteIsochPipeAsync failed 0x%x, playback off", r); return; }
    }
    oNextFrame += kFramesPerXfer;
    oInFlight++;
}

static int play_open(void)
{
    if (!oIntf) { LOG("play: interface 2 unavailable"); return 0; }
    IOReturn r = (*oIntf)->SetAlternateInterface(oIntf, PLAY_ALT);
    if (r) { LOG("play: SetAlternateInterface 0x%x", r); return 0; }
    UInt8 nEp = 0; (*oIntf)->GetNumEndpoints(oIntf, &nEp);
    for (UInt8 i = 1; i <= nEp; i++) {
        UInt8 dir, num, tt, interval; UInt16 mps;
        if ((*oIntf)->GetPipeProperties(oIntf, i, &dir, &num, &tt, &mps, &interval)) continue;
        if (dir == kUSBOut && num == PLAY_EP && tt == kUSBIsoc) oPipe = i;
    }
    if (!oPipe) { LOG("play: endpoint 0x03 not found"); return 0; }
    r = (*oIntf)->CreateInterfaceAsyncEventSource(oIntf, &oSource);
    if (r) { LOG("play: async source 0x%x", r); return 0; }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), oSource, kCFRunLoopDefaultMode);
    return 1;
}

static void play_close(void)
{
    if (!oIntf) return;
    if (oPipe) (*oIntf)->AbortPipe(oIntf, oPipe);
    for (int k = 0; k < 40 && oInFlight > 0; k++) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
    if (oSource) { CFRunLoopRemoveSource(CFRunLoopGetCurrent(), oSource, kCFRunLoopDefaultMode); oSource = NULL; }
    (*oIntf)->SetAlternateInterface(oIntf, 0);
    (*oIntf)->USBInterfaceClose(oIntf);
    (*oIntf)->Release(oIntf);
    oIntf = NULL; oPipe = 0; oInFlight = 0;
}

static void usb_teardown(void)
{
    play_close();
    if (uIntf) {
        if (uPipe) (*uIntf)->AbortPipe(uIntf, uPipe);
        for (int k = 0; k < 40 && uInFlight > 0; k++) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
        if (uSource) { CFRunLoopRemoveSource(CFRunLoopGetCurrent(), uSource, kCFRunLoopDefaultMode); uSource = NULL; }
        (*uIntf)->SetAlternateInterface(uIntf, 0);
        (*uIntf)->USBInterfaceClose(uIntf);
        (*uIntf)->Release(uIntf);
        uIntf = NULL;
    }
    if (uDev) {
        (*uDev)->USBDeviceClose(uDev);
        (*uDev)->Release(uDev);
        uDev = NULL;
    }
    uPipe = 0; uInFlight = 0;
    atomic_store(&gDeviceConnected, 0);
}

static int usb_start(void)
{
    uDev = find_device();
    if (!uDev) return 0;
    LOG("found Mbox 2");

    IOReturn r = (*uDev)->USBDeviceOpen(uDev);
    int devOpen = (r == kIOReturnSuccess);
    if (!devOpen) LOG("USBDeviceOpen 0x%x", r);

    UInt8 resp[0x12];
    int ready = 0;
    for (int n = 0; n < 12 && !ready; n++) {
        memset(resp, 0, sizeof resp);
        r = ctl(0xC0, 0x85, 0x0001, 0x0000, resp, sizeof resp);
        if (resp[0] == 0x02) ready = 1; else usleep(500000);
    }
    LOG("boot %{public}s", ready ? "READY" : "no READY reply, continuing");
    /* macOS 14+ runs usbaudiod, which grabs the Mbox's audio-class interfaces even
       though it cannot use them. Reset the configuration so the interfaces are
       re-created, then open ours the instant they reappear, before usbaudiod does. */
    IOReturn e4 = 0, e2 = 0;
    r = devOpen ? (*uDev)->SetConfiguration(uDev, 1) : kIOReturnNotOpen;
    for (int t = 0; t < 200 && (!uIntf || !oIntf); t++) {     /* normal case: free within ~0.5 s */
        if (!uIntf) uIntf = try_open_iface(CAP_IFACE, &e4);
        if (!oIntf) oIntf = try_open_iface(PLAY_IFACE, &e2);
        if (e4 == kIOReturnExclusiveAccess && !uIntf) break;
        if (!uIntf || !oIntf) usleep(2500);
    }
    if (!uIntf && e4 == kIOReturnExclusiveAccess) {
        /* macOS 14+: usbaudiod grabs the Mbox's audio-class interfaces. Watch (without
           opening) until it lets go - e.g. after "sudo killall usbaudiod" - then take them. */
        LOG("usbaudiod is holding the Mbox; waiting for it to let go");
        UInt64 gotCaptureAt = 0;
        for (;;) {
            int h4 = iface_held_by_usbaudiod(CAP_IFACE);
            int h2 = iface_held_by_usbaudiod(PLAY_IFACE);
            if (h4 < 0) { LOG("Mbox gone while waiting"); return 0; }
            if (!uIntf && h4 == 0) uIntf = try_open_iface(CAP_IFACE, &e4);
            if (!oIntf && h2 == 0) oIntf = try_open_iface(PLAY_IFACE, &e2);
            if (uIntf && !gotCaptureAt) gotCaptureAt = mach_absolute_time();
            if (uIntf && oIntf) break;
            if (gotCaptureAt && (mach_absolute_time() - gotCaptureAt) > 2000000000ULL * gNominalTicksPerFrame / (1.0e9 / kSampleRate)) break;
            usleep(1000);
        }
        LOG("took the Mbox from usbaudiod: capture %{public}s, playback %{public}s",
            uIntf ? "yes" : "no", oIntf ? "yes" : "no");
    } else {
        LOG("interfaces: capture %{public}s (0x%x), playback %{public}s (0x%x)",
            uIntf ? "open" : "failed", e4, oIntf ? "open" : "failed", e2);
    }
    if (!uIntf) { LOG("capture interface unavailable 0x%x", e4); return 0; }

    r = (*uIntf)->SetAlternateInterface(uIntf, CAP_ALT);
    if (r) { LOG("SetAlternateInterface 0x%x", r); return 0; }

    UInt8 nEp = 0; (*uIntf)->GetNumEndpoints(uIntf, &nEp);
    for (UInt8 i = 1; i <= nEp; i++) {
        UInt8 dir, num, tt, interval; UInt16 mps;
        if ((*uIntf)->GetPipeProperties(uIntf, i, &dir, &num, &tt, &mps, &interval)) continue;
        if (dir == kUSBIn && (num | 0x80) == CAP_EP && tt == kUSBIsoc) { uPipe = i; uMaxPacket = mps; }
    }
    if (!uPipe) { LOG("endpoint 0x85 not found"); return 0; }

    UInt8 eps[] = { CAP_EP, 0x86, 0x03 };
    for (int k = 0; k < 3; k++) {
        UInt8 sr[3] = { 0x80, 0xbb, 0x00 };
        ctl(0x22, 0x01, 0x0100, eps[k], sr, 3);
    }

    for (int i = 0; i < kNumXfers; i++)
        if (!uBuf[i]) uBuf[i] = malloc((size_t)uMaxPacket * kFramesPerXfer);

    r = (*uIntf)->CreateInterfaceAsyncEventSource(uIntf, &uSource);
    if (r) { LOG("async source 0x%x", r); return 0; }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), uSource, kCFRunLoopDefaultMode);

    int playOK = play_open();

    /* Map USB bus frames onto the sample-time line, continuing from the free-running clock */
    {
        UInt64 f0, h0; AbsoluteTime at;
        (*uIntf)->GetBusFrameNumber(uIntf, &f0, &at);
        memcpy(&h0, &at, sizeof h0);
        os_unfair_lock_lock(&gClockLock);
        uBaseSample = (SInt64)clock_now_sample_locked(h0);
        os_unfair_lock_unlock(&gClockLock);
        uBaseFrame = f0;
        uNextFrame = f0 + 8;
        uFilledFrame = uNextFrame;
        memset(gRing, 0, sizeof gRing);
        atomic_store(&gWritten, frame_to_sample(uFilledFrame));
        clock_update(uBaseSample, h0, 1);
    }
    uDead = 0;

    for (int i = 0; i < kNumXfers; i++) usb_submit(i);
    if (playOK) {
        memset(gOutRing, 0, sizeof gOutRing);
        oNextFrame = uBaseFrame + 8;
        for (int i = 0; i < kNumOutXfers; i++) out_submit(i);
    }

    atomic_store(&gDeviceConnected, 1);
    LOG("streaming (playback %{public}s)", playOK ? "on" : "off");
    return 1;
}

static void *usb_thread(void *arg)
{
    (void)arg;
    pthread_setname_np("MboxDIY USB");
    {
        mach_timebase_info_data_t tb; mach_timebase_info(&tb);
        double ticksPerMs = 1.0e6 * tb.denom / tb.numer;
        thread_time_constraint_policy_data_t pol;
        pol.period = (uint32_t)(4 * ticksPerMs);
        pol.computation = (uint32_t)(0.5 * ticksPerMs);
        pol.constraint = (uint32_t)(2 * ticksPerMs);
        pol.preemptible = 1;
        kern_return_t kr = thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
                                             (thread_policy_t)&pol, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        LOG("realtime priority %{public}s", kr == KERN_SUCCESS ? "on" : "refused");
    }
    for (;;) {
        if (usb_start()) {
            while (!uDead && uInFlight > 0)
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.5, false);
            LOG("stream stopped (unplugged?)");
        }
        usb_teardown();
        sleep(2);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Plug-in interface prototypes */

static HRESULT  Mbox_QueryInterface(void*, REFIID, LPVOID*);
static ULONG    Mbox_AddRef(void*);
static ULONG    Mbox_Release(void*);
static OSStatus Mbox_Initialize(AudioServerPlugInDriverRef, AudioServerPlugInHostRef);
static OSStatus Mbox_CreateDevice(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo*, AudioObjectID*);
static OSStatus Mbox_DestroyDevice(AudioServerPlugInDriverRef, AudioObjectID);
static OSStatus Mbox_AddDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo*);
static OSStatus Mbox_RemoveDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo*);
static OSStatus Mbox_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void*);
static OSStatus Mbox_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void*);
static Boolean  Mbox_HasProperty(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress*);
static OSStatus Mbox_IsPropertySettable(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress*, Boolean*);
static OSStatus Mbox_GetPropertyDataSize(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress*, UInt32, const void*, UInt32*);
static OSStatus Mbox_GetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress*, UInt32, const void*, UInt32, UInt32*, void*);
static OSStatus Mbox_SetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress*, UInt32, const void*, UInt32, const void*);
static OSStatus Mbox_StartIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus Mbox_StopIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus Mbox_GetZeroTimeStamp(AudioServerPlugInDriverRef, AudioObjectID, UInt32, Float64*, UInt64*, UInt64*);
static OSStatus Mbox_WillDoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, Boolean*, Boolean*);
static OSStatus Mbox_BeginIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo*);
static OSStatus Mbox_DoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo*, void*, void*);
static OSStatus Mbox_EndIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo*);

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    Mbox_QueryInterface, Mbox_AddRef, Mbox_Release,
    Mbox_Initialize, Mbox_CreateDevice, Mbox_DestroyDevice,
    Mbox_AddDeviceClient, Mbox_RemoveDeviceClient,
    Mbox_PerformDeviceConfigurationChange, Mbox_AbortDeviceConfigurationChange,
    Mbox_HasProperty, Mbox_IsPropertySettable, Mbox_GetPropertyDataSize,
    Mbox_GetPropertyData, Mbox_SetPropertyData,
    Mbox_StartIO, Mbox_StopIO, Mbox_GetZeroTimeStamp,
    Mbox_WillDoIOOperation, Mbox_BeginIOOperation, Mbox_DoIOOperation, Mbox_EndIOOperation
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriverRef = &gInterfacePtr;

/* ------------------------------------------------------------------ */
/* Factory */

void *MboxDIY_Create(CFAllocatorRef alloc, CFUUIDRef requestedTypeUUID);
void *MboxDIY_Create(CFAllocatorRef alloc, CFUUIDRef requestedTypeUUID)
{
    (void)alloc;
    if (CFEqual(requestedTypeUUID, kAudioServerPlugInTypeUUID)) return gDriverRef;
    return NULL;
}

static HRESULT Mbox_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface)
{
    if (inDriver != gDriverRef || !outInterface) return kAudioHardwareBadObjectError;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    HRESULT res = E_NOINTERFACE;
    if (CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID)) {
        pthread_mutex_lock(&gStateMutex); ++gRefCount; pthread_mutex_unlock(&gStateMutex);
        *outInterface = gDriverRef;
        res = S_OK;
    }
    CFRelease(req);
    return res;
}

static ULONG Mbox_AddRef(void *inDriver)
{
    if (inDriver != gDriverRef) return 0;
    pthread_mutex_lock(&gStateMutex); ULONG r = ++gRefCount; pthread_mutex_unlock(&gStateMutex);
    return r;
}

static ULONG Mbox_Release(void *inDriver)
{
    if (inDriver != gDriverRef) return 0;
    pthread_mutex_lock(&gStateMutex); if (gRefCount) --gRefCount; ULONG r = gRefCount; pthread_mutex_unlock(&gStateMutex);
    return r;
}

static OSStatus Mbox_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost)
{
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    gHost = inHost;
    clock_init();
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, usb_thread, NULL);
    pthread_attr_destroy(&attr);
    LOG("initialised");
    return 0;
}

static OSStatus Mbox_CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *ci, AudioObjectID *out)
{ (void)d; (void)desc; (void)ci; (void)out; return kAudioHardwareUnsupportedOperationError; }
static OSStatus Mbox_DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID id)
{ (void)d; (void)id; return kAudioHardwareUnsupportedOperationError; }
static OSStatus Mbox_AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci)
{ (void)d; (void)id; (void)ci; return 0; }
static OSStatus Mbox_RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci)
{ (void)d; (void)id; (void)ci; return 0; }
static OSStatus Mbox_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *i)
{ (void)d; (void)id; (void)a; (void)i; return 0; }
static OSStatus Mbox_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *i)
{ (void)d; (void)id; (void)a; (void)i; return 0; }

/* ------------------------------------------------------------------ */
/* Properties */

static AudioStreamBasicDescription stream_format(void)
{
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof f);
    f.mSampleRate = kSampleRate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = 4 * kChannels;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = 4 * kChannels;
    f.mChannelsPerFrame = kChannels;
    f.mBitsPerChannel = 32;
    return f;
}

static _Atomic int gMissCount = 0;
static void log_miss(const char *what, const AudioObjectPropertyAddress *a)
{
    if (atomic_fetch_add(&gMissCount, 1) > 300) return;
    UInt32 v = a->mSelector, sc = a->mScope;
    char c[5] = { (char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v, 0 };
    char d[5] = { (char)(sc >> 24), (char)(sc >> 16), (char)(sc >> 8), (char)sc, 0 };
    LOGD("not supported: %{public}s '%{public}s' scope '%{public}s'", what, c, d);
}

/* Does an object of this class pass a class-ID qualifier list? */
static Boolean class_matches(AudioClassID cls, UInt32 qs, const void *qd)
{
    if (qs < sizeof(AudioClassID) || !qd) return true;
    const AudioClassID *q = qd;
    for (UInt32 i = 0; i < qs / sizeof(AudioClassID); i++)
        if (q[i] == cls || q[i] == kAudioObjectClassID) return true;
    return false;
}

static Boolean device_has_output_scope(AudioObjectPropertyScope s)
{
    return s == kAudioObjectPropertyScopeGlobal || s == kAudioObjectPropertyScopeOutput;
}

static Boolean device_has_input_scope(AudioObjectPropertyScope s)
{
    return s == kAudioObjectPropertyScopeGlobal || s == kAudioObjectPropertyScopeInput;
}

/* streams of the device for a scope, optionally filtered by class qualifier */
static UInt32 device_streams(AudioObjectPropertyScope sc, UInt32 qs, const void *qd, AudioObjectID *out, UInt32 max)
{
    UInt32 n = 0;
    if (!class_matches(kAudioStreamClassID, qs, qd)) return 0;
    if (device_has_input_scope(sc))  { if (out && n < max) out[n] = kObjectID_Stream; n++; }
    if (device_has_output_scope(sc)) { if (out && n < max) out[n] = kObjectID_OutStream; n++; }
    return n;
}

static Boolean Mbox_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a)
{
    (void)pid;
    if (inDriver != gDriverRef || !a) return false;
    switch (obj) {
    case kObjectID_PlugIn:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer: case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyBoxList: case kAudioPlugInPropertyTranslateUIDToBox:
        case kAudioPlugInPropertyDeviceList: case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
            return true;
        }
        log_miss("plugin", a);
        return false;
    case kObjectID_Device:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName: case kAudioObjectPropertyManufacturer: case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyDeviceUID: case kAudioDevicePropertyModelUID: case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices: case kAudioDevicePropertyClockDomain: case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning: case kAudioObjectPropertyControlList:
        case kAudioDevicePropertyNominalSampleRate: case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden: case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency: case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyPreferredChannelsForStereo:
            return true;
        }
        log_miss("device", a);
        return false;
    case kObjectID_Stream:
    case kObjectID_OutStream:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects: case kAudioObjectPropertyName:
        case kAudioStreamPropertyIsActive: case kAudioStreamPropertyDirection: case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel: case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        }
        log_miss("stream", a);
        return false;
    }
    log_miss("unknown object", a);
    return false;
}

static OSStatus Mbox_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *out)
{
    if (!Mbox_HasProperty(inDriver, obj, pid, a)) return kAudioHardwareUnknownPropertyError;
    if (!out) return kAudioHardwareIllegalOperationError;
    *out = false;
    if ((obj == kObjectID_Stream || obj == kObjectID_OutStream) && (a->mSelector == kAudioStreamPropertyIsActive ||
        a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat))
        *out = true;
    if (obj == kObjectID_Device && a->mSelector == kAudioDevicePropertyNominalSampleRate)
        *out = true;
    return 0;
}

static OSStatus Mbox_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qs, const void *qd, UInt32 *outSize)
{
    if (!Mbox_HasProperty(inDriver, obj, pid, a)) return kAudioHardwareUnknownPropertyError;
    if (!outSize) return kAudioHardwareIllegalOperationError;
    UInt32 s = 0;
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: s = sizeof(AudioClassID); break;
    case kAudioObjectPropertyOwner: s = sizeof(AudioObjectID); break;
    case kAudioObjectPropertyName: case kAudioObjectPropertyManufacturer:
    case kAudioDevicePropertyDeviceUID: case kAudioDevicePropertyModelUID:
    case kAudioPlugInPropertyResourceBundle: s = sizeof(CFStringRef); break;
    case kAudioObjectPropertyOwnedObjects:
        if (obj == kObjectID_PlugIn) s = class_matches(kAudioDeviceClassID, qs, qd) ? sizeof(AudioObjectID) : 0;
        else if (obj == kObjectID_Device) s = device_streams(a->mScope, qs, qd, NULL, 0) * sizeof(AudioObjectID);
        else s = 0;
        break;
    case kAudioPlugInPropertyBoxList: s = 0; break;
    case kAudioPlugInPropertyDeviceList: s = sizeof(AudioObjectID); break;
    case kAudioPlugInPropertyTranslateUIDToDevice: case kAudioPlugInPropertyTranslateUIDToBox: s = sizeof(AudioObjectID); break;
    case kAudioDevicePropertyRelatedDevices: s = sizeof(AudioObjectID); break;
    case kAudioDevicePropertyStreams: s = device_streams(a->mScope, 0, NULL, NULL, 0) * sizeof(AudioObjectID); break;
    case kAudioObjectPropertyControlList: s = 0; break;
    case kAudioDevicePropertyNominalSampleRate: s = sizeof(Float64); break;
    case kAudioDevicePropertyAvailableNominalSampleRates: s = sizeof(AudioValueRange); break;
    case kAudioDevicePropertyPreferredChannelsForStereo: s = 2 * sizeof(UInt32); break;
    case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat: s = sizeof(AudioStreamBasicDescription); break;
    case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats: s = sizeof(AudioStreamRangedDescription); break;
    default: s = sizeof(UInt32); break;   /* all remaining are UInt32 */
    }
    *outSize = s;
    return 0;
}

#define NEED(sz) do { if (inDataSize < (sz)) return kAudioHardwareBadPropertySizeError; *outDataSize = (sz); } while (0)

static OSStatus Mbox_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
                                     UInt32 qs, const void *qd, UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
    if (!Mbox_HasProperty(inDriver, obj, pid, a)) return kAudioHardwareUnknownPropertyError;
    if (!outDataSize || (!outData && inDataSize)) return kAudioHardwareIllegalOperationError;
    *outDataSize = 0;

    if (obj == kObjectID_PlugIn) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: NEED(sizeof(AudioClassID)); *(AudioClassID *)outData = kAudioObjectClassID; return 0;
        case kAudioObjectPropertyClass: NEED(sizeof(AudioClassID)); *(AudioClassID *)outData = kAudioPlugInClassID; return 0;
        case kAudioObjectPropertyOwner: NEED(sizeof(AudioObjectID)); *(AudioObjectID *)outData = kAudioObjectUnknown; return 0;
        case kAudioObjectPropertyManufacturer: NEED(sizeof(CFStringRef)); *(CFStringRef *)outData = CFSTR(kManufacturer); return 0;
        case kAudioObjectPropertyOwnedObjects:
            if (!class_matches(kAudioDeviceClassID, qs, qd)) return 0;
            /* fall through */
        case kAudioPlugInPropertyDeviceList:
            if (inDataSize >= sizeof(AudioObjectID)) { *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); }
            return 0;
        case kAudioPlugInPropertyBoxList: return 0;
        case kAudioPlugInPropertyTranslateUIDToDevice:
            NEED(sizeof(AudioObjectID));
            *(AudioObjectID *)outData = kAudioObjectUnknown;
            if (qs == sizeof(CFStringRef) && qd && CFStringCompare(*(CFStringRef *)qd, CFSTR(kDeviceUID), 0) == kCFCompareEqualTo)
                *(AudioObjectID *)outData = kObjectID_Device;
            return 0;
        case kAudioPlugInPropertyTranslateUIDToBox:
            NEED(sizeof(AudioObjectID)); *(AudioObjectID *)outData = kAudioObjectUnknown; return 0;
        case kAudioPlugInPropertyResourceBundle: NEED(sizeof(CFStringRef)); *(CFStringRef *)outData = CFSTR(""); return 0;
        }
    }

    if (obj == kObjectID_Device) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: NEED(sizeof(AudioClassID)); *(AudioClassID *)outData = kAudioObjectClassID; return 0;
        case kAudioObjectPropertyClass: NEED(sizeof(AudioClassID)); *(AudioClassID *)outData = kAudioDeviceClassID; return 0;
        case kAudioObjectPropertyOwner: NEED(sizeof(AudioObjectID)); *(AudioObjectID *)outData = kObjectID_PlugIn; return 0;
        case kAudioObjectPropertyName: NEED(sizeof(CFStringRef)); *(CFStringRef *)outData = CFSTR(kDeviceName); return 0;
        case kAudioObjectPropertyManufacturer: NEED(sizeof(CFStringRef)); *(CFStringRef *)outData = CFSTR(kManufacturer); return 0;
        case kAudioDevicePropertyDeviceUID: NEED(sizeof(CFStringRef)); *(CFStringRef *)outData = CFSTR(kDeviceUID); return 0;
        case kAudioDevicePropertyModelUID: NEED(sizeof(CFStringRef)); *(CFStringRef *)outData = CFSTR(kModelUID); return 0;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams: {
            UInt32 n = device_streams(a->mScope, a->mSelector == kAudioObjectPropertyOwnedObjects ? qs : 0,
                                      qd, outData, inDataSize / sizeof(AudioObjectID));
            UInt32 max = inDataSize / sizeof(AudioObjectID);
            *outDataSize = (n < max ? n : max) * sizeof(AudioObjectID);
            return 0;
        }
        case kAudioObjectPropertyControlList: return 0;
        case kAudioDevicePropertyTransportType: NEED(sizeof(UInt32)); *(UInt32 *)outData = kAudioDeviceTransportTypeUSB; return 0;
        case kAudioDevicePropertyRelatedDevices: NEED(sizeof(AudioObjectID)); *(AudioObjectID *)outData = kObjectID_Device; return 0;
        case kAudioDevicePropertyClockDomain: NEED(sizeof(UInt32)); *(UInt32 *)outData = 0; return 0;
        case kAudioDevicePropertyDeviceIsAlive: NEED(sizeof(UInt32)); *(UInt32 *)outData = 1; return 0;
        case kAudioDevicePropertyDeviceIsRunning:
            NEED(sizeof(UInt32));
            pthread_mutex_lock(&gStateMutex); *(UInt32 *)outData = gIORunning > 0; pthread_mutex_unlock(&gStateMutex);
            return 0;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: NEED(sizeof(UInt32)); *(UInt32 *)outData = 1; return 0;
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: NEED(sizeof(UInt32)); *(UInt32 *)outData = 0; return 0;
        case kAudioDevicePropertyLatency: NEED(sizeof(UInt32)); *(UInt32 *)outData = 0; return 0;
        case kAudioDevicePropertySafetyOffset: NEED(sizeof(UInt32)); *(UInt32 *)outData = kSafetyOffset; return 0;
        case kAudioDevicePropertyNominalSampleRate: NEED(sizeof(Float64)); *(Float64 *)outData = kSampleRate; return 0;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            if (inDataSize >= sizeof(AudioValueRange)) {
                AudioValueRange *r = outData; r->mMinimum = r->mMaximum = kSampleRate;
                *outDataSize = sizeof(AudioValueRange);
            }
            return 0;
        }
        case kAudioDevicePropertyIsHidden: NEED(sizeof(UInt32)); *(UInt32 *)outData = 0; return 0;
        case kAudioDevicePropertyZeroTimeStampPeriod: NEED(sizeof(UInt32)); *(UInt32 *)outData = kZeroTSPeriod; return 0;
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            NEED(2 * sizeof(UInt32)); UInt32 *c = outData; c[0] = 1; c[1] = 2; return 0;
        }
        }
    }

    if (obj == kObjectID_Stream || obj == kObjectID_OutStream) {
        Boolean isOut = (obj == kObjectID_OutStream);
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: NEED(sizeof(AudioClassID)); *(AudioClassID *)outData = kAudioObjectClassID; return 0;
        case kAudioObjectPropertyClass: NEED(sizeof(AudioClassID)); *(AudioClassID *)outData = kAudioStreamClassID; return 0;
        case kAudioObjectPropertyOwner: NEED(sizeof(AudioObjectID)); *(AudioObjectID *)outData = kObjectID_Device; return 0;
        case kAudioObjectPropertyOwnedObjects: return 0;
        case kAudioObjectPropertyName: NEED(sizeof(CFStringRef)); *(CFStringRef *)outData = isOut ? CFSTR("Mbox 2 Outputs") : CFSTR("Mbox 2 Inputs"); return 0;
        case kAudioStreamPropertyIsActive:
            NEED(sizeof(UInt32));
            pthread_mutex_lock(&gStateMutex); *(UInt32 *)outData = gStreamActive; pthread_mutex_unlock(&gStateMutex);
            return 0;
        case kAudioStreamPropertyDirection: NEED(sizeof(UInt32)); *(UInt32 *)outData = isOut ? 0 : 1; return 0;   /* 1 = input */
        case kAudioStreamPropertyTerminalType: NEED(sizeof(UInt32)); *(UInt32 *)outData = isOut ? kAudioStreamTerminalTypeHeadphones : kAudioStreamTerminalTypeMicrophone; return 0;
        case kAudioStreamPropertyStartingChannel: NEED(sizeof(UInt32)); *(UInt32 *)outData = 1; return 0;
        case kAudioStreamPropertyLatency: NEED(sizeof(UInt32)); *(UInt32 *)outData = 0; return 0;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            NEED(sizeof(AudioStreamBasicDescription));
            *(AudioStreamBasicDescription *)outData = stream_format();
            return 0;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            if (inDataSize >= sizeof(AudioStreamRangedDescription)) {
                AudioStreamRangedDescription *r = outData;
                r->mFormat = stream_format();
                r->mSampleRateRange.mMinimum = r->mSampleRateRange.mMaximum = kSampleRate;
                *outDataSize = sizeof(AudioStreamRangedDescription);
            }
            return 0;
        }
    }
    log_miss("GetPropertyData fell through", a);
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus Mbox_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
                                     UInt32 qs, const void *qd, UInt32 inDataSize, const void *inData)
{
    (void)qs; (void)qd;
    if (!Mbox_HasProperty(inDriver, obj, pid, a)) return kAudioHardwareUnknownPropertyError;
    if ((obj == kObjectID_Stream || obj == kObjectID_OutStream) && a->mSelector == kAudioStreamPropertyIsActive) {
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        pthread_mutex_lock(&gStateMutex); gStreamActive = *(const UInt32 *)inData != 0; pthread_mutex_unlock(&gStateMutex);
        return 0;
    }
    if ((obj == kObjectID_Stream || obj == kObjectID_OutStream) && (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        if (inDataSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        const AudioStreamBasicDescription *f = inData;
        if (f->mSampleRate != kSampleRate || f->mChannelsPerFrame != kChannels || f->mFormatID != kAudioFormatLinearPCM)
            return kAudioDeviceUnsupportedFormatError;
        return 0;
    }
    if (obj == kObjectID_Device && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inDataSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        return (*(const Float64 *)inData == kSampleRate) ? 0 : kAudioHardwareIllegalOperationError;
    }
    return kAudioHardwareUnsupportedOperationError;
}

/* ------------------------------------------------------------------ */
/* IO */

static _Atomic int gDiagCycles = 0, gDiagZTS = 0;
static UInt64 gDiagLastHost = 0;

static OSStatus Mbox_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt32 client)
{
    (void)client;
    atomic_store(&gDiagCycles, 0); atomic_store(&gDiagZTS, 0); gDiagLastHost = 0;
    LOGD("StartIO");
    if (inDriver != gDriverRef || dev != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gStateMutex); gIORunning++; pthread_mutex_unlock(&gStateMutex);
    return 0;
}

static OSStatus Mbox_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt32 client)
{
    (void)client;
    if (inDriver != gDriverRef || dev != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gStateMutex); if (gIORunning) gIORunning--; pthread_mutex_unlock(&gStateMutex);
    return 0;
}

static OSStatus Mbox_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt32 client,
                                      Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed)
{
    (void)client;
    if (inDriver != gDriverRef || dev != kObjectID_Device) return kAudioHardwareBadObjectError;
    UInt64 now = mach_absolute_time();
    /* A zero time stamp, once given, must stay exactly the same until the next one:
       the HAL treats any change as a clock jump and re-plans its IO schedule. */
    static double lastZS = -1, lastZH = 0;
    os_unfair_lock_lock(&gClockLock);
    double s = clock_now_sample_locked(now);
    double zs = floor(s / kZeroTSPeriod) * kZeroTSPeriod;
    double zh;
    if (zs <= lastZS) {
        zs = lastZS; zh = lastZH;
    } else {
        zh = gAnchorH + (zs - gAnchorF) * gTicksPerFrame;
        if (lastZS >= 0 && zh <= lastZH) zh = lastZH + (zs - lastZS) * gNominalTicksPerFrame;
        lastZS = zs; lastZH = zh;
    }
    UInt64 seed = gSeed;
    os_unfair_lock_unlock(&gClockLock);
    *outSampleTime = zs;
    *outHostTime = (UInt64)zh;
    *outSeed = seed;
    if (atomic_fetch_add(&gDiagZTS, 1) < 20)
        LOGD("zts: now %llu  our sample %.0f  -> zero ts sample %.0f host %llu (host-now %.2f ms)",
            now, s, zs, (UInt64)zh, ((double)zh - (double)now) / 1e6);
    return 0;
}

static OSStatus Mbox_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, UInt32 client, UInt32 op,
                                       Boolean *outWillDo, Boolean *outInPlace)
{
    (void)client;
    if (inDriver != gDriverRef || dev != kObjectID_Device) return kAudioHardwareBadObjectError;
    if (outWillDo) *outWillDo = (op == kAudioServerPlugInIOOperationReadInput || op == kAudioServerPlugInIOOperationWriteMix);
    if (outInPlace) *outInPlace = true;
    return 0;
}

static OSStatus Mbox_BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 c, UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *ci)
{ (void)d; (void)dev; (void)c; (void)op; (void)n; (void)ci; return 0; }
static OSStatus Mbox_EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 c, UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *ci)
{ (void)d; (void)dev; (void)c; (void)op; (void)n; (void)ci; return 0; }

static OSStatus Mbox_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID dev, AudioObjectID stream, UInt32 client,
                                   UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *ci, void *mainBuf, void *secBuf)
{
    (void)client; (void)secBuf; (void)stream;
    if (inDriver != gDriverRef || dev != kObjectID_Device) return kAudioHardwareBadObjectError;
    if (!mainBuf) return 0;
    if (op == kAudioServerPlugInIOOperationWriteMix) {
        const float *in = mainBuf;
        SInt64 os = (SInt64)ci->mOutputTime.mSampleTime;
        for (UInt32 i = 0; i < frames; i++) {
            float *dst = &gOutRing[((os + i) & (kRingFrames - 1)) * kChannels];
            dst[0] = in[i * kChannels];
            dst[1] = in[i * kChannels + 1];
        }
        return 0;
    }
    if (op != kAudioServerPlugInIOOperationReadInput) return 0;

    if (atomic_fetch_add(&gDiagCycles, 1) < 40) {
        UInt64 nowh = mach_absolute_time();
        double ours;
        os_unfair_lock_lock(&gClockLock); ours = clock_now_sample_locked(nowh); os_unfair_lock_unlock(&gClockLock);
        LOGD("cycle %llu: wall +%.2f ms | HAL now %.0f in %.0f out %.0f | ticks/frame HAL %.1f | ours %.0f | frames %u nominal %u",
            ci->mIOCycleCounter, gDiagLastHost ? (nowh - gDiagLastHost) / 1e6 : 0.0,
            ci->mCurrentTime.mSampleTime, ci->mInputTime.mSampleTime, ci->mOutputTime.mSampleTime,
            ci->mDeviceHostTicksPerFrame, ours, frames, ci->mNominalIOBufferFrameSize);
        gDiagLastHost = nowh;
    }
    float *out = mainBuf;
    SInt64 start = (SInt64)ci->mInputTime.mSampleTime;
    SInt64 written = atomic_load_explicit(&gWritten, memory_order_acquire);
    int connected = atomic_load(&gDeviceConnected);

    /* Self-adjusting read delay: if the HAL asks for audio that has not arrived
       yet, move our read point back (and keep it there) so we never hand out gaps. */
    static SInt64 gReadDelay = 0;
    {
        SInt64 need = written - (start - gReadDelay + (SInt64)frames);
        if (connected && need < 96) {
            gReadDelay += (96 - need) + 96;
            if (gReadDelay > 8192) gReadDelay = 8192;
            LOG("io: read delay raised to %lld frames (%.1f ms)", gReadDelay, gReadDelay / 48.0);
        }
    }
    start -= gReadDelay;

    /* diagnostics: how far ahead of the HAL's read position is the USB data? */
    static SInt64 dReq, dZero, dMinLead = INT64_MAX, dMaxLead = INT64_MIN;
    SInt64 lead = written - (start + (SInt64)frames);
    if (lead < dMinLead) dMinLead = lead;
    if (lead > dMaxLead) dMaxLead = lead;
    dReq += frames;
    for (UInt32 i = 0; i < frames; i++) {
        SInt64 idx = start + i;
        if (connected && idx < written && idx >= written - (kRingFrames - 1024)) {
            const float *src = &gRing[(idx & (kRingFrames - 1)) * kChannels];
            out[i * kChannels] = src[0];
            out[i * kChannels + 1] = src[1];
        } else {
            out[i * kChannels] = 0;
            out[i * kChannels + 1] = 0;
            dZero++;
        }
    }
    if (dReq >= 96000) {
        LOGD("io: buffer %u frames, silent-filled %lld of %lld, data lead min %lld max %lld frames",
            frames, dZero, dReq, dMinLead, dMaxLead);
        dReq = dZero = 0; dMinLead = INT64_MAX; dMaxLead = INT64_MIN;
    }
    return 0;
}
