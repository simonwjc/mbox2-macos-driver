/*
 * mbox2probe — test tool for the Digidesign Mbox 2 / Mbox 2 Mini on macOS.
 *
 * Talks to the box directly over USB (no Avid or Ploytec driver), using the
 * sequence the Linux kernel uses (sound/usb/quirks.c, snd_usb_mbox2_boot_quirk):
 *   1. dump the USB descriptors
 *   2. send the "boot" vendor request until the box answers READY (0x02)
 *   3. select capture interface 4, alt setting 2, endpoint 0x85
 *   4. set the sample rate to 48 kHz
 *   5. record N seconds of stereo 24-bit big-endian audio, print levels,
 *      and save it as a normal WAV file
 *
 * Build (needs Xcode Command Line Tools: xcode-select --install):
 *   clang -O2 -Wall -o mbox2probe mbox2probe.c -framework IOKit -framework CoreFoundation
 *
 * Run:
 *   ./mbox2probe            (5 seconds -> mbox_test.wav)
 *   ./mbox2probe 10 take.wav
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <math.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>

#define VID 0x0dba
#define PID 0x3000

#define CAP_IFACE   4
#define CAP_ALT     2
#define CAP_EP      0x85
#define PLAY_EP     0x03

#define RATE        48000
#define CHANNELS    2
#define BYTES_PER_SAMPLE 3
#define FRAME_BYTES (CHANNELS * BYTES_PER_SAMPLE)

#define NUM_XFERS        8
#define FRAMES_PER_XFER  8   /* USB frames (1 ms each) per transfer */

typedef IOUSBDeviceInterface320    **DevIf;
typedef IOUSBInterfaceInterface300 **IntfIf;

/* ------------------------------------------------------------------ */

static void hexdump(const UInt8 *p, int n)
{
    for (int i = 0; i < n; i++) {
        printf("%02x%s", p[i], ((i + 1) % 16 == 0 || i == n - 1) ? "\n" : " ");
    }
}

static const char *ret_str(IOReturn r)
{
    static char buf[32];
    switch (r) {
    case kIOReturnSuccess:         return "OK";
    case kIOReturnExclusiveAccess: return "exclusive access (another driver owns it)";
    case kIOReturnNotOpen:         return "not open";
    case kIOReturnNoDevice:        return "no device";
    case kIOReturnNotResponding:   return "not responding";
    case kIOUSBPipeStalled:        return "pipe stalled (request refused)";
    case kIOReturnUnderrun:        return "underrun (short packet)";
    case kIOReturnOverrun:         return "overrun";
    case kIOUSBNotSent2Err:        return "not sent (too late)";
    case kIOUSBNotSent1Err:        return "not sent";
    default: snprintf(buf, sizeof buf, "0x%08x", r); return buf;
    }
}

static void parse_config(const UInt8 *d, int len)
{
    int i = 0, iface = -1, alt = -1;
    while (i + 2 <= len) {
        int bl = d[i], type = d[i + 1];
        if (bl < 2 || i + bl > len) break;
        if (type == 4 && bl >= 9) {
            iface = d[i + 2]; alt = d[i + 3];
            printf("  Interface %d alt %d: %d endpoints, class %02x sub %02x proto %02x\n",
                   iface, alt, d[i + 4], d[i + 5], d[i + 6], d[i + 7]);
        } else if (type == 5 && bl >= 7) {
            int addr = d[i + 2], attr = d[i + 3];
            int mps = d[i + 4] | (d[i + 5] << 8);
            const char *tt[] = { "control", "isoc", "bulk", "interrupt" };
            printf("     endpoint 0x%02x %s %s maxpacket %d interval %d\n",
                   addr, (addr & 0x80) ? "IN " : "OUT", tt[attr & 3], mps, d[i + 6]);
        } else if (type == 0x24 || type == 0x25) {
            printf("     class-specific (type %02x, %d bytes):", type, bl);
            for (int k = 2; k < bl; k++) printf(" %02x", d[i + k]);
            printf("\n");
        }
        i += bl;
    }
    (void)iface; (void)alt;
}

/* ------------------------------------------------------------------ */

static DevIf open_device(void)
{
    CFMutableDictionaryRef match = IOServiceMatching("IOUSBHostDevice");
    if (!match) match = IOServiceMatching(kIOUSBDeviceClassName);
    SInt32 v = VID, p = PID;
    CFNumberRef nv = CFNumberCreate(NULL, kCFNumberSInt32Type, &v);
    CFNumberRef np = CFNumberCreate(NULL, kCFNumberSInt32Type, &p);
    CFDictionarySetValue(match, CFSTR(kUSBVendorID), nv);
    CFDictionarySetValue(match, CFSTR(kUSBProductID), np);
    CFRelease(nv); CFRelease(np);

    io_service_t svc = IOServiceGetMatchingService(kIOMasterPortDefault, match);
    if (!svc) { printf("!! No Mbox 2 (0dba:3000) found. Is it plugged in?\n"); return NULL; }

    IOCFPlugInInterface **plug = NULL; SInt32 score;
    IOReturn r = IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID,
                                                   kIOCFPlugInInterfaceID, &plug, &score);
    IOObjectRelease(svc);
    if (r || !plug) { printf("!! Could not create device plug-in: %s\n", ret_str(r)); return NULL; }

    DevIf dev = NULL;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID320), (LPVOID *)&dev);
    (*plug)->Release(plug);
    if (!dev) { printf("!! QueryInterface for device failed\n"); return NULL; }
    return dev;
}

static IntfIf find_interface(DevIf dev, int want)
{
    IOUSBFindInterfaceRequest req = {
        kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
        kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
    io_iterator_t it;
    if ((*dev)->CreateInterfaceIterator(dev, &req, &it)) return NULL;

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
                if (n == want && !found) found = intf;
                else (*intf)->Release(intf);
            }
        }
        IOObjectRelease(s);
    }
    IOObjectRelease(it);
    return found;
}

static IOReturn ctl(DevIf dev, UInt8 type, UInt8 req, UInt16 val, UInt16 idx, void *data, UInt16 len, UInt32 *got)
{
    IOUSBDevRequest r;
    r.bmRequestType = type; r.bRequest = req; r.wValue = val; r.wIndex = idx;
    r.wLength = len; r.pData = data; r.wLenDone = 0;
    IOReturn e = (*dev)->DeviceRequest(dev, &r);
    if (got) *got = r.wLenDone;
    return e;
}

/* ------------------------------------------------------------------ */
/* Capture state */

static IntfIf   gIntf;
static UInt8    gPipe;
static UInt16   gMaxPacket;
static UInt64   gNextFrame;
static int      gStopping, gInFlight;
static UInt8   *gBuf[NUM_XFERS];
static IOUSBIsocFrame gFrames[NUM_XFERS][FRAMES_PER_XFER];

static UInt8   *gAudio;          /* captured audio, big-endian 24-bit */
static size_t   gAudioLen, gAudioCap;
static long     gPackets, gShort, gErrors, gEmpty;
static int      gDumped;
static int32_t  gPeak[CHANNELS];
static size_t   gLastReport;

static void submit(int i);

static void append(const UInt8 *p, size_t n)
{
    if (gAudioLen + n > gAudioCap) return;
    memcpy(gAudio + gAudioLen, p, n);
    for (size_t k = 0; k + FRAME_BYTES <= n; k += FRAME_BYTES) {
        for (int c = 0; c < CHANNELS; c++) {
            const UInt8 *s = p + k + c * 3;
            int32_t v = (int32_t)(((uint32_t)s[0] << 24) | ((uint32_t)s[1] << 16) | ((uint32_t)s[2] << 8)) >> 8;
            if (v < 0) v = -v;
            if (v > gPeak[c]) gPeak[c] = v;
        }
    }
    gAudioLen += n;

    if (gAudioLen - gLastReport >= (size_t)RATE * FRAME_BYTES) {
        gLastReport = gAudioLen;
        printf("   level  L %6.1f dBFS   R %6.1f dBFS\n",
               gPeak[0] ? 20 * log10(gPeak[0] / 8388608.0) : -144.0,
               gPeak[1] ? 20 * log10(gPeak[1] / 8388608.0) : -144.0);
        gPeak[0] = gPeak[1] = 0;
    }
}

static void done_cb(void *refcon, IOReturn result, void *arg0)
{
    int i = (int)(intptr_t)refcon;
    gInFlight--;
    if (result != kIOReturnSuccess && result != kIOReturnUnderrun && result != kIOReturnAborted)
        printf("   transfer %d finished with %s\n", i, ret_str(result));

    UInt8 *p = gBuf[i];
    for (int f = 0; f < FRAMES_PER_XFER; f++) {
        IOUSBIsocFrame *fr = &gFrames[i][f];
        gPackets++;
        if (fr->frStatus != kIOReturnSuccess && fr->frStatus != kIOReturnUnderrun) gErrors++;
        if (fr->frActCount == 0) gEmpty++;
        else if (fr->frActCount < gMaxPacket) gShort++;
        if (fr->frActCount && !gDumped) {
            printf("   first audio packet (%u bytes):\n", fr->frActCount);
            hexdump(p, fr->frActCount > 48 ? 48 : fr->frActCount);
            gDumped = 1;
        }
        append(p, fr->frActCount);
        p += fr->frReqCount;
    }
    if (!gStopping && result != kIOReturnAborted) submit(i);
}

static void submit(int i)
{
    for (int f = 0; f < FRAMES_PER_XFER; f++) {
        gFrames[i][f].frReqCount = gMaxPacket;
        gFrames[i][f].frActCount = 0;
        gFrames[i][f].frStatus = 0;
    }
    IOReturn r = (*gIntf)->ReadIsochPipeAsync(gIntf, gPipe, gBuf[i], gNextFrame,
                                              FRAMES_PER_XFER, gFrames[i], done_cb, (void *)(intptr_t)i);
    if (r) {
        printf("   ReadIsochPipeAsync failed: %s (frame %llu)\n", ret_str(r), gNextFrame);
        /* resync to the bus clock and try once more */
        UInt64 now; AbsoluteTime t;
        (*gIntf)->GetBusFrameNumber(gIntf, &now, &t);
        gNextFrame = now + 10;
        r = (*gIntf)->ReadIsochPipeAsync(gIntf, gPipe, gBuf[i], gNextFrame,
                                         FRAMES_PER_XFER, gFrames[i], done_cb, (void *)(intptr_t)i);
        if (r) { printf("   retry failed too: %s\n", ret_str(r)); return; }
    }
    gNextFrame += FRAMES_PER_XFER;
    gInFlight++;
}

static void write_wav(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    UInt32 dataLen = (UInt32)gAudioLen;
    UInt32 riff = 36 + dataLen, fmtLen = 16, rate = RATE, byteRate = RATE * FRAME_BYTES;
    UInt16 pcm = 1, ch = CHANNELS, align = FRAME_BYTES, bits = 24;
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    fwrite(&fmtLen, 4, 1, f); fwrite(&pcm, 2, 1, f); fwrite(&ch, 2, 1, f);
    fwrite(&rate, 4, 1, f); fwrite(&byteRate, 4, 1, f); fwrite(&align, 2, 1, f);
    fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&dataLen, 4, 1, f);
    /* big-endian 24-bit -> little-endian 24-bit */
    for (size_t k = 0; k + 3 <= gAudioLen; k += 3) {
        UInt8 le[3] = { gAudio[k + 2], gAudio[k + 1], gAudio[k] };
        fwrite(le, 1, 3, f);
    }
    fclose(f);
    printf("Saved %.2f seconds to %s\n", (double)gAudioLen / (RATE * FRAME_BYTES), path);
}

/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    double seconds = argc > 1 ? atof(argv[1]) : 5.0;
    const char *out = argc > 2 ? argv[2] : "mbox_test.wav";
    if (seconds <= 0) seconds = 5;
    IOReturn r;

    printf("== Step 1: find the Mbox 2\n");
    DevIf dev = open_device();
    if (!dev) return 1;
    r = (*dev)->USBDeviceOpen(dev);
    printf("   USBDeviceOpen: %s\n", ret_str(r));
    int devOpen = (r == kIOReturnSuccess);

    UInt16 rel = 0; (*dev)->GetDeviceReleaseNumber(dev, &rel);
    printf("   firmware/bcdDevice: %x.%02x\n", rel >> 8, rel & 0xff);

    IOUSBConfigurationDescriptorPtr cfg = NULL;
    r = (*dev)->GetConfigurationDescriptorPtr(dev, 0, &cfg);
    int cfgLen = 0;
    if (r == 0 && cfg) {
        cfgLen = USBToHostWord(cfg->wTotalLength);
        printf("   configuration descriptor: %d bytes (Linux expects 646)\n", cfgLen);
        parse_config((const UInt8 *)cfg, cfgLen);
    } else {
        printf("   could not read configuration descriptor: %s\n", ret_str(r));
    }

    printf("\n== Step 2: boot sequence\n");
    UInt8 resp[0x12] = { 0x01 };
    int ready = 0;
    for (int n = 0; n < 10 && !ready; n++) {
        usleep(500000);
        UInt32 got = 0;
        memset(resp, 0, sizeof resp);
        r = ctl(dev, 0xC0, 0x85, 0x0001, 0x0000, resp, sizeof resp, &got);
        printf("   try %d: %s, %u bytes, response[0] = 0x%02x\n", n + 1, ret_str(r), got, resp[0]);
        if (resp[0] == 0x02) ready = 1;
    }
    if (!ready) printf("   !! box never said READY (0x02) — carrying on anyway\n");
    else        printf("   box is READY\n");

    if (devOpen) {
        r = (*dev)->SetConfiguration(dev, 1);
        printf("   SetConfiguration(1): %s\n", ret_str(r));
        usleep(500000);
    } else {
        printf("   (skipping SetConfiguration: device not opened)\n");
    }

    printf("\n== Step 3: open capture interface %d\n", CAP_IFACE);
    gIntf = find_interface(dev, CAP_IFACE);
    if (!gIntf) { printf("   !! interface %d not found\n", CAP_IFACE); return 1; }
    r = (*gIntf)->USBInterfaceOpen(gIntf);
    printf("   USBInterfaceOpen: %s\n", ret_str(r));
    if (r == kIOReturnExclusiveAccess) {
        r = (*gIntf)->USBInterfaceOpenSeize(gIntf);
        printf("   USBInterfaceOpenSeize: %s\n", ret_str(r));
    }
    if (r) return 1;

    r = (*gIntf)->SetAlternateInterface(gIntf, CAP_ALT);
    printf("   SetAlternateInterface(%d): %s\n", CAP_ALT, ret_str(r));
    if (r) return 1;

    UInt8 nEp = 0; (*gIntf)->GetNumEndpoints(gIntf, &nEp);
    for (UInt8 i = 1; i <= nEp; i++) {
        UInt8 dir, num, tt, interval; UInt16 mps;
        if ((*gIntf)->GetPipeProperties(gIntf, i, &dir, &num, &tt, &mps, &interval)) continue;
        printf("   pipe %d: ep 0x%02x type %d maxpacket %d\n", i, (dir ? 0x80 : 0) | num, tt, mps);
        if (dir == kUSBIn && (num | 0x80) == CAP_EP && tt == kUSBIsoc) { gPipe = i; gMaxPacket = mps; }
    }
    if (!gPipe) { printf("   !! capture endpoint 0x%02x not found\n", CAP_EP); return 1; }

    printf("\n== Step 4: set 48 kHz\n");
    UInt8 srate[3] = { 0x80, 0xbb, 0x00 };       /* 48000, little-endian 24-bit */
    UInt8 eps[] = { CAP_EP, 0x86, PLAY_EP };
    for (int k = 0; k < 3; k++) {
        UInt8 tmp[3] = { srate[0], srate[1], srate[2] };
        r = ctl(dev, 0x22, 0x01, 0x0100, eps[k], tmp, 3, NULL);          /* SET_CUR */
        UInt8 rd[3] = { 0 }; UInt32 got = 0;
        IOReturn r2 = ctl(dev, 0xA2, 0x81, 0x0100, eps[k], rd, 3, &got);  /* GET_CUR */
        printf("   ep 0x%02x: set %s, read back %s -> %d Hz\n", eps[k], ret_str(r), ret_str(r2),
               rd[0] | (rd[1] << 8) | (rd[2] << 16));
    }

    printf("\n== Step 5: record %.1f s (speak or play into the mic now)\n", seconds);
    gAudioCap = (size_t)((seconds + 1) * RATE * FRAME_BYTES);
    gAudio = malloc(gAudioCap);
    for (int i = 0; i < NUM_XFERS; i++) gBuf[i] = malloc(gMaxPacket * FRAMES_PER_XFER);

    CFRunLoopSourceRef src = NULL;
    r = (*gIntf)->CreateInterfaceAsyncEventSource(gIntf, &src);
    if (r) { printf("   !! async source: %s\n", ret_str(r)); return 1; }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), src, kCFRunLoopDefaultMode);

    AbsoluteTime t;
    (*gIntf)->GetBusFrameNumber(gIntf, &gNextFrame, &t);
    gNextFrame += 20;
    for (int i = 0; i < NUM_XFERS; i++) submit(i);

    CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + seconds;
    while (CFAbsoluteTimeGetCurrent() < end && gInFlight > 0)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
    gStopping = 1;
    (*gIntf)->AbortPipe(gIntf, gPipe);
    for (int k = 0; k < 20 && gInFlight > 0; k++) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);

    printf("\n== Results\n");
    printf("   packets %ld, empty %ld, short %ld, errors %ld\n", gPackets, gEmpty, gShort, gErrors);
    printf("   bytes captured %zu (expected about %.0f)\n", gAudioLen, seconds * RATE * FRAME_BYTES);
    if (gAudioLen) write_wav(out);
    else printf("   !! no audio arrived\n");

    (*gIntf)->SetAlternateInterface(gIntf, 0);
    (*gIntf)->USBInterfaceClose(gIntf);
    (*gIntf)->Release(gIntf);
    if (devOpen) (*dev)->USBDeviceClose(dev);
    (*dev)->Release(dev);
    return 0;
}
