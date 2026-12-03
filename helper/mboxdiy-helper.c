/*
 * mboxdiy-helper — tiny root helper for the Mbox 2 (DIY) driver on macOS 14+.
 *
 * macOS's usbaudiod grabs the Mbox's USB audio interfaces even though it cannot
 * use them, which blocks the driver. launchd starts this helper when an Mbox 2 is
 * plugged in (and at boot). If usbaudiod is holding the Mbox, the helper stops
 * usbaudiod once; launchd restarts it straight away, and in that moment the
 * driver (which is watching) takes the interfaces. Then the helper exits.
 *
 * It only ever acts when usbaudiod is holding an Mbox 2 (USB 0dba:3000).
 */
#include <xpc/xpc.h>
#include <dispatch/dispatch.h>
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <libproc.h>
#include <signal.h>
#include <string.h>
#include <stdlib.h>
#include <os/log.h>

#define LOG(fmt, ...) os_log(OS_LOG_DEFAULT, "MboxDIY-helper: " fmt, ##__VA_ARGS__)
#define VID 0x0dba
#define PID 0x3000

static int gChecksLeft, gKills, gGeneration;

/* 1 = usbaudiod holds the Mbox, 0 = Mbox present and free, -1 = no Mbox */
static int mbox_held(void)
{
    CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
    SInt32 v = VID, p = PID;
    CFNumberRef nv = CFNumberCreate(NULL, kCFNumberSInt32Type, &v);
    CFNumberRef np = CFNumberCreate(NULL, kCFNumberSInt32Type, &p);
    CFDictionarySetValue(m, CFSTR("idVendor"), nv);
    CFDictionarySetValue(m, CFSTR("idProduct"), np);
    CFRelease(nv); CFRelease(np);
    io_service_t dev = IOServiceGetMatchingService(kIOMasterPortDefault, m);
    if (!dev) return -1;
    int held = 0;
    io_iterator_t it;
    if (IORegistryEntryCreateIterator(dev, kIOServicePlane, kIORegistryIterateRecursively, &it) == 0) {
        io_registry_entry_t e;
        while ((e = IOIteratorNext(it))) {
            io_name_t name;
            if (IORegistryEntryGetName(e, name) == 0 && strncmp(name, "usbaudiod", 9) == 0) held = 1;
            IOObjectRelease(e);
        }
        IOObjectRelease(it);
    }
    IOObjectRelease(dev);
    return held;
}

static void stop_usbaudiod(void)
{
    int n = proc_listallpids(NULL, 0);
    if (n <= 0) return;
    pid_t *pids = calloc((size_t)n + 32, sizeof(pid_t));
    n = proc_listallpids(pids, (int)(((size_t)n + 32) * sizeof(pid_t)));
    for (int i = 0; i < n; i++) {
        char name[64] = { 0 };
        if (proc_name(pids[i], name, sizeof name) > 0 && strcmp(name, "usbaudiod") == 0) {
            LOG("usbaudiod (pid %d) is holding the Mbox; restarting it so the driver can take over", pids[i]);
            kill(pids[i], SIGTERM);
        }
    }
    free(pids);
}

static void schedule_exit(void)
{
    int gen = gGeneration;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (gen == gGeneration && gChecksLeft <= 0) exit(0);
    });
}

static void check(void)
{
    int h = mbox_held();
    if (h == 1 && gKills < 3) { stop_usbaudiod(); gKills++; }
    if (--gChecksLeft > 0)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ check(); });
    else
        schedule_exit();
}

static void start_checks(void)
{
    gGeneration++;
    int running = gChecksLeft > 0;
    gChecksLeft = 6;       /* look for ~12 s: gives the driver time to find and boot the box */
    gKills = 0;
    if (!running)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ check(); });
}

int main(void)
{
    /* Consume launchd's IOKit matching events (otherwise launchd keeps relaunching us). */
    xpc_set_event_stream_handler("com.apple.iokit.matching", dispatch_get_main_queue(), ^(xpc_object_t ev) {
        (void)ev;
        start_checks();
    });
    start_checks();        /* also check at load / boot */
    dispatch_main();
}
