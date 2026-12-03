/*
 * halrec — record from "Mbox 2 (DIY)" at the Core Audio (HAL) level, losslessly,
 * and report the timestamp of every buffer so gaps/jumps can be seen.
 *
 *   clang -O2 -o halrec halrec.c -framework CoreAudio -framework CoreFoundation
 *   ./halrec 5            (records 5 s to hal_test.wav, prints timing report)
 */
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <math.h>
#include <mach/mach_time.h>

#define MAXCB 4000
static float *gData; static size_t gCap, gLen;
static double gSampleTime[MAXCB]; static UInt64 gHostTime[MAXCB]; static UInt32 gFrames[MAXCB]; static UInt32 gChans;
static volatile int gCb;

static OSStatus ioproc(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in,
                       const AudioTimeStamp *inTime, AudioBufferList *out, const AudioTimeStamp *outTime, void *ref)
{
    (void)dev; (void)now; (void)out; (void)outTime; (void)ref;
    if (!in || in->mNumberBuffers == 0) return 0;
    const AudioBuffer *b = &in->mBuffers[0];
    UInt32 ch = b->mNumberChannels ? b->mNumberChannels : 1;
    UInt32 frames = b->mDataByteSize / (sizeof(float) * ch);
    int i = gCb;
    if (i < MAXCB) {
        gSampleTime[i] = inTime->mSampleTime; gHostTime[i] = inTime->mHostTime; gFrames[i] = frames; gChans = ch;
        gCb = i + 1;
    }
    size_t n = (size_t)frames * ch;
    if (gLen + n <= gCap) { memcpy(gData + gLen, b->mData, n * sizeof(float)); gLen += n; }
    return 0;
}

int main(int argc, char **argv)
{
    double secs = argc > 1 ? atof(argv[1]) : 5;
    AudioObjectID dev = kAudioObjectUnknown;
    CFStringRef uid = CFSTR("MboxDIY_Device_UID");
    AudioValueTranslation t = { &uid, sizeof uid, &dev, sizeof dev };
    AudioObjectPropertyAddress a = { kAudioHardwarePropertyDeviceForUID, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMaster };
    UInt32 sz = sizeof t;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, &t) || dev == kAudioObjectUnknown) {
        printf("Mbox 2 (DIY) not found\n"); return 1;
    }
    UInt32 bufsize = 0; sz = sizeof bufsize;
    AudioObjectPropertyAddress bs = { kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMaster };
    AudioObjectGetPropertyData(dev, &bs, 0, NULL, &sz, &bufsize);
    printf("device %u, IO buffer %u frames\n", dev, bufsize);

    gCap = (size_t)((secs + 1) * 48000 * 2); gData = calloc(gCap, sizeof(float));
    AudioDeviceIOProcID pid;
    if (AudioDeviceCreateIOProcID(dev, ioproc, NULL, &pid)) { printf("CreateIOProcID failed\n"); return 1; }
    printf("recording %.1f s - talk now...\n", secs);
    AudioDeviceStart(dev, pid);
    usleep((useconds_t)(secs * 1e6));
    AudioDeviceStop(dev, pid);
    AudioDeviceDestroyIOProcID(dev, pid);

    int n = gCb, jumps = 0;
    printf("\n%d callbacks, channels %u\n", n, gChans);
    for (int i = 1; i < n; i++) {
        double expect = gSampleTime[i - 1] + gFrames[i - 1];
        double d = gSampleTime[i] - expect;
        if (fabs(d) > 0.5) {
            if (jumps < 25) printf("  cb %4d: sampleTime %.0f expected %.0f  JUMP %+.0f frames (buffer %u)\n",
                                   i, gSampleTime[i], expect, d, gFrames[i]);
            jumps++;
        }
    }
    printf("timestamp jumps: %d\n", jumps);
    if (n > 10) {
        double dt = (double)(gHostTime[n - 1] - gHostTime[1]);
        double ds = gSampleTime[n - 1] - gSampleTime[1];
        mach_timebase_info_data_t tb; mach_timebase_info(&tb);
        printf("rate seen by HAL: %.2f Hz\n", ds / (dt * tb.numer / tb.denom / 1e9));
    }
    /* zero runs in channel 1 */
    size_t frames = gLen / (gChans ? gChans : 1); int runs = 0, run = 0; long zeroed = 0;
    for (size_t i = 0; i < frames; i++) {
        if (fabsf(gData[i * gChans]) < 1e-7f) run++;
        else { if (run >= 8) { runs++; zeroed += run; } run = 0; }
    }
    printf("silent runs (>=8 samples) in channel 1: %d, %.1f%% of audio\n", runs, 100.0 * zeroed / (frames ? frames : 1));

    FILE *f = fopen("hal_test.wav", "wb");
    UInt32 dlen = (UInt32)(gLen * 4), riff = 36 + dlen, fl = 16, rate = 48000, br = 48000 * 4 * gChans;
    UInt16 fmt = 3, ch = gChans, al = 4 * gChans, bits = 32;
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); fwrite(&fl, 4, 1, f);
    fwrite(&fmt, 2, 1, f); fwrite(&ch, 2, 1, f); fwrite(&rate, 4, 1, f); fwrite(&br, 4, 1, f);
    fwrite(&al, 2, 1, f); fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&dlen, 4, 1, f);
    fwrite(gData, 4, gLen, f); fclose(f);
    printf("saved hal_test.wav\n");
    return 0;
}
