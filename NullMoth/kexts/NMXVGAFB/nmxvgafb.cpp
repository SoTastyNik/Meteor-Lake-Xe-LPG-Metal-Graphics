// NMXVGAFB: the display of a VM whose GPU is a headless SR-IOV virtual function (an Intel Panther Lake VF driven by
// NMXGPU). The VM's own display device (QEMU virtio-vga / std VGA) keeps the linear framebuffer the firmware lit; this
// framebuffer takes that mode over, unchanged, and offers it to NMXAccel as head 0. WindowServer then composites on
// the VF and NMXAccel's display pipe copies each finished frame into this framebuffer (the CPU-only scan-out path
// NMIntelFB uses for an Intel panel under the NVIDIA accelerator). Without NMXAccel it is a plain framebuffer.
//
// The IOFramebuffer plumbing (VBL timer, power and connection answers) follows NMIntelFB, which follows NVRMFB.

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IONVRAM.h>
#include <kern/thread_call.h>
#include <kern/sched_prim.h>
#include <mach/thread_policy.h>
#include <pexpert/pexpert.h>
#include "../NMIntelFB/nvrm_vram_abi.h"
#include "nmx_virtio_gpu.h"
#include "nmx_scanout_abi.h"
#include <mach/mach_time.h>
#ifdef LATITUDE_MTL_PANEL
#include "latitude_scanout.h"
#include "latitude_gpu_identity.h"
#include "latitude_backlight.inc"
#include "latitude_panel_edid.h"
#include "../NVRM/latitude_gamma.h"
#include <IOKit/ndrvsupport/IOMacOSVideo.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#endif
#include <sys/sysctl.h>
#include <sys/proc.h>

// IOLog and kprintf both: a hang during start leaves only the serial console
#define VFBLOG(fmt, ...) do { IOLog("NMXVGAFB: " fmt "\n", ##__VA_ARGS__); kprintf("NMXVGAFB: " fmt "\n", ##__VA_ARGS__); } while (0)

#include <mach/kmod.h>
extern "C" kern_return_t _start(kmod_info_t *ki, void *d); extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
#ifdef LATITUDE_MTL_PANEL
extern "C" { KMOD_EXPLICIT_DECL(com.nullmoth.LatitudeMTLFB, "0.2.8", _start, _stop) }
#else
extern "C" { KMOD_EXPLICIT_DECL(com.nullmoth.NMXVGAFB, "0.1", _start, _stop) }
#endif
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }


class NMXVGAFB : public IOFramebuffer {
    OSDeclareDefaultStructors(NMXVGAFB)
#ifdef LATITUDE_MTL_PANEL
    LatitudeBacklightHandler *fBacklight=nullptr;
    IOLock *fGammaLock=nullptr;LatitudeGamma fGamma={};
    IOReturn latitudeSetGamma(UInt32 channels,UInt32 count,UInt32 width,void *data){
        LatitudeGamma next={};if(!latitudeGammaBuild(channels,count,width,data,&next))return kIOReturnBadArgument;
        if(!fGammaLock)return kIOReturnNotReady;
        IOLockLock(fGammaLock);bool changed=memcmp(next.rgb,fGamma.rgb,sizeof next.rgb)!=0;
        next.generation=fGamma.generation+(changed?1:0);fGamma=next;const bool hw=latitudeGammaToHw(fGamma);IOLockUnlock(fGammaLock);
        setProperty("LatitudeGammaActive",next.active?kOSBooleanTrue:kOSBooleanFalse);setProperty("LatitudeGammaGeneration",next.generation,64);
        setProperty("LatitudeGammaHardware",hw?kOSBooleanTrue:kOSBooleanFalse);
        setProperty("LatitudeGammaChannels",channels,32);setProperty("LatitudeGammaCount",count,32);setProperty("LatitudeGammaWidth",width,32);
        return kIOReturnSuccess;
    }
    /* v71: the table in the pipe's 8-bit gamma LUT (latitudeGammaToHw); fGammaLock covers these */
    bool fGammaHw=false,fGammaModeKnown=false;uint32_t fGammaModeFw=0;
public:
    bool latitudeGammaToHw(const LatitudeGamma &g);
    void latitudeGammaReload(){if(!fGammaLock)return;IOLockLock(fGammaLock);const bool hw=latitudeGammaToHw(fGamma);IOLockUnlock(fGammaLock);
        setProperty("LatitudeGammaHardware",hw?kOSBooleanTrue:kOSBooleanFalse);}
private:
    bool fPanelTiming = false;
    bool fPanelMemoryValidated = false;
    bool adoptLatitudePanel(IOPCIDevice *pci);
    // Plane flips (debug.nmxfb_flip): a presented surface's pages are mapped into the GGTT window NMXGPU reserved
    // and the panel's plane is pointed at them, instead of NMXAccel copying the frame into the firmware plane. The
    // firmware plane (fGopSurf) stays home: NMXAccel copies there whenever a flip is off or refused.
    uint32_t fPlaneStep = 0;              // the panel pipe's register step (pipe * 0x1000)
    IOMemoryMap *fRegsMap = nullptr;      // BAR0: plane registers
    IOMemoryMap *fPteMap = nullptr;       // the window's GGTT entries (GTTADR, BAR0 + 8 MB)
    uint64_t fWin = 0, fSlotBytes = 0;
    uint32_t fGopSurf = 0, fGopStride = 0, fGopCtl = 0, fGopWm0 = 0, fGopWmSagv = 0;
    bool fTileWm = false;                 // v42: the plane's watermarks raised for Tile4 (kept from then on)
    void latitudeTileWatermarks();
    void latitudeTileCheck(int slot, uint32_t surfaceId);
    struct FlipSlot { IOMemoryDescriptor *md; IOMemoryMap *map; uint32_t surfaceId, pitch; uint64_t lastUse; bool tile4;
                      IOBufferMemoryDescriptor *dpt; uint32_t dptGgtt; };   // v44: a Tile4 surface's display page table
    void latitudeDropSlot(FlipSlot &s);
    IOBufferMemoryDescriptor *latitudeDpt(IOMemoryDescriptor *md, uint64_t bytes, uint32_t pitch, int slot, uint32_t *ggtt);
    static constexpr unsigned kFlipSlots = 4;
    FlipSlot fFlip[kFlipSlots] = {};
    int fFlipCur = -1;                    // the slot on the panel, -1 the firmware plane
    uint32_t fFlipPendSurf = 0;           // v92: an early flip's PLANE_SURF not latched yet (0: none)
    int fFlipPrevSlot = -1;               // v92: the slot still scanned out until that flip latches
    IOLock *fFlipLock = nullptr;
    void latitudeFlipInit(IOPCIDevice *pci);
    void latitudeVblSync();
    void latitudeFlipFini();
    bool latitudePlaneTo(uint32_t surf, uint32_t stride, bool tile4 = false, bool early = false);
    bool latitudeWaitLatch(uint32_t surf, uint64_t t0, bool quick = false);
    IOReturn latitudeFlip(NMXScanoutSurface *r);
    IOReturn latitudeHome();
    // The hardware cursor (debug.nmxfb_hwcursor), a 256x256 ARGB plane on the panel's pipe. Without one WindowServer
    // draws the pointer into each frame, and the rectangles it repaired under the pointer showed older pixels: a trail
    // along its path while selecting text, as wide as the pointer. Two buffers, so an image is replaced at a vblank.
    static constexpr uint32_t kLcDim = 256, kLcBytes = kLcDim * kLcDim * 4, kLcBlocks = 32;
    IOBufferMemoryDescriptor *fLcBuf = nullptr;
    uint32_t fLcGgtt = 0, fLcIdx = 0, fLcHotX = 0, fLcHotY = 0;
    bool fLcAvailable = false, fLcArmed = false, fLcLoaded = false, fLcVisible = false;
    SInt32 fLcX = 0, fLcY = 0;
    void latitudeCursorInit();
    void latitudeCursorFini();
    void latitudeCursorWrite(bool visible);
    IOReturn latitudeCursorImage(void *cursorImage);
    IOReturn latitudeCursorState(SInt32 x, SInt32 y, bool visible);
public:
    int latitudeCursorArm();
    int latitudeTileTest(int mode);
private:
#endif
    IOMemoryMap *fSurfMap = nullptr;   // write-combined CPU view of the scan-out (NMXAccel's frames land here)
    struct Irq { IOFBInterruptProc proc = nullptr; OSObject *target = nullptr; void *ref = nullptr; };
    Irq fVbl, fConnect;
    // The VBL timer: a kernel thread of its own (time-constraint policy) that sleeps until fVblNext. A thread call, or an IOTimerEventSource even with zero leeway, fired 0-3 ms late: the
    // kernel coalesces non-critical timers. Re-arming (callers hold fVblLock and have set fVblNext) wakes the thread,
    // which then waits for the new deadline.
    thread_t fVblThread = nullptr;
    bool fVblTimer = false;               // the thread runs
    volatile bool fVblThreadDone = false;
    void vblArm(uint64_t) { thread_wakeup((event_t)&fVblNext); }
    static void vblThreadMain(void *p0, wait_result_t);
    static constexpr uint64_t kVblNearNs = 20000;   // the VBL wait's last step: at most this far out (see vblThreadMain)
    uint64_t fVblNext = 0;
    // VBL phase: while frames flow, the host's answer to a flip's fenced flush is the vblank (QEMU releases the guest
    // at a fixed phase of its panel's refresh); the timer runs on from the last one. fVblLock orders the two callers.
    IOLock *fVblLock = nullptr;
    uint64_t fLastVbl = 0, fPeriodAbs = 0;
    uint64_t fLatch = 0;                  // a host latch point (mach time), 0 until the first answer
    void vblTick(uint64_t at);
    void hostLatch(uint64_t at);
    // a host that answers fenced flushes at once (no QEMU 0007) gives no vblank: its answers count only once
    // kPacedSeen of them took more than kPacedNs (with 0007 the answer for a frame comes about a refresh later)
    static constexpr unsigned kPacedSeen = 8;
    static constexpr uint64_t kPacedNs = 1000000;
    unsigned fDeferredSeen = 0;
    volatile bool fStopping = false;
    IOPhysicalAddress fBase = 0;
    uint32_t fWidth = 0, fHeight = 0, fRowBytes = 0;
    // virtio-gpu (virtio-vga with blob=true): the scan-out is a guest-RAM blob the host shows without a copy, flushed
    // every VBL; without it (or when it fails) the scan-out stays the VGA BAR the firmware lit
    NMXVirtioGPU fVirtio;
    IOBufferMemoryDescriptor *fScanBuf = nullptr;
    // The own buffer's blob (surfaces' blobs start at 16). It is allocated once, at start while physical memory is
    // still unfragmented, large enough for any mode taken later (kScanCapPx or the start mode): a 20 MB contiguous
    // allocation after login held the free-page lock until every CPU spun on it (the VM hung on a mode switch).
    static constexpr uint32_t fScanRes = 1;
    static constexpr uint64_t kScanCapPx = 3840ull * 2400;
    uint64_t fScanCap = 0;                // bytes
    bool fVirtioOn = false;
    bool startVirtio(IOPCIDevice *pci, IOPhysicalAddress vgaBase);
    // Hardware cursor over virtio-gpu's cursor queue: QEMU's GTK display makes the image the host pointer's shape, so
    // pointer motion needs no composite and moves at the host's input rate. Two 64x64 ARGB32 blobs: the image, and a
    // transparent one that stands for "hidden" (GTK ignores a hide with an absolute pointer).
    static constexpr uint32_t kCursorRes = 2, kCursorHiddenRes = 3, kCursorDim = 64;
    IOBufferMemoryDescriptor *fCursorBuf = nullptr;   // the image, then the transparent one
    bool fCursorOn = false, fCursorShown = false, fCursorHaveImage = false;
    uint32_t fCursorHotX = 0, fCursorHotY = 0;
    SInt32 fCursorX = 0, fCursorY = 0;
    uint64_t fCursorImages = 0, fCursorMoves = 0;
    void startCursor();
    void cursorShow(bool visible, SInt32 x, SInt32 y);
    // Zero-copy: NMXAccel hands over each presented surface and the scan-out is switched to a blob over the surface's
    // own pages. WindowServer cycles through a few surfaces, so each keeps its blob (its memory prepared) while cached.
    struct SurfBlob { IOMemoryDescriptor *md; uint32_t surfaceId, res, w, h, pitch; uint64_t lastUse; };
    static constexpr unsigned kSurfBlobs = 8;
    SurfBlob fSurf[kSurfBlobs] = {};
    uint32_t fNextRes = 16;
    volatile uint32_t fCurRes = 0;        // the resource on scanout 0 (fScanRes or a surface's)
    uint32_t fCurW = 0, fCurH = 0;
    bool fCurFinal = false;               // the surface on scanout 0 came with NMX_SCANOUT_FINAL: no VBL re-flush
    uint64_t fLastPresent = 0;            // mach time of the last scanoutSurface (a present)
public:
    // present pacing, read through debug.nmxfb_vtiming: intervals between presents (ms buckets), time in scanoutSurface
    static constexpr unsigned kHist = 8;
    static constexpr uint32_t kHistMs[kHist - 1] = { 12, 20, 28, 37, 45, 60, 100 };
    uint64_t fPresentHist[kHist] = {};
    uint64_t fSwitchN = 0, fSwitchNs = 0, fSwitchMaxNs = 0;
    // VBLs, host answers taken as latch points, answers that moved the latch grid earlier
    uint64_t fVblTimerN = 0, fLatchAnswers = 0, fLatchEarlier = 0;
    // debug.nmxfb_vtrace: the last kTrace display events, times in us of the mach clock (ns on x86)
    // V vbl (arg: us after its deadline), L latch grid after a host answer (arg its phase in the period, us), S flip of a surface (arg id),
    // A host answer to its flush (arg round trip, us)
    static constexpr unsigned kTrace = 512;
    struct TraceEv { uint64_t us; uint32_t arg; char kind; };
    TraceEv fTrace[kTrace] = {};
    volatile uint32_t fTraceN = 0;
    void trace(char kind, uint64_t at, uint32_t arg) {
        const uint32_t i = (uint32_t)OSIncrementAtomic((volatile SInt32 *)&fTraceN) % kTrace;
        fTrace[i] = { at / 1000, arg, kind };
    }
    NMXVirtioGPU &virtio() { return fVirtio; }
    // a copy of what scanout 0 shows now (the host reads the same pages): header + rows of B G R X, for debug.nmxfb_shot
    IOReturn snapshot(void *dst, size_t cap, size_t *len);
private:
    bool fFlushing = true;
    unsigned fIdleLogs = 0;
    static constexpr uint64_t kSurfFlushNs = 1000000000ull;
    IOLock *fScanLock = nullptr;
    unsigned fSwitchLogs = 0;
    IOReturn scanoutSurface(NMXScanoutSurface *r);
    IOReturn scanoutHome();
    void dropSurfBlob(SurfBlob &b);
    // The one mode: with virtio-gpu the host's scanout 0 size (the QEMU window), else the firmware's. Its timing is the
    // EDID's first detailed timing when that is the mode's (QEMU 0002: reduced blanking at the host's 120 Hz), else
    // a reduced-blanking one at fHz (120, the host panel's), and boot-arg nmxvgafb_hz=<30..240> forces the latter.
    // WindowServer needs a timing to see a rate (0.00 Hz without); the VBL timer runs at it.
    uint32_t fHz = 120;
    bool fHzForced = false;
    uint64_t fFrameNs = 8333333ull;
    uint32_t fRefreshMHz = 120000;
    uint32_t fHT = 0, fVT = 0, fHSO = 48, fHSW = 32, fVSO = 3, fVSW = 5;
    uint64_t fPclk = 0;
    struct Timing { uint32_t ht, vt, hso, hsw, vso, vsw, mhz; uint64_t pclk, frameNs; };
    // a mode's timing: the EDID's first detailed timing when it describes w x h, else reduced blanking at fHz
    Timing timingFor(uint32_t w, uint32_t h) const;
    static uint32_t pitchFor(uint32_t w) { return (w * 4 + 63) & ~63u; }
    void setTiming();                     // the active mode's (fWidth x fHeight) into the fields above
    void publishTiming();                 // NVRMTiming, the record NMXAGDC's link-config answers read
    IODisplayModeID fActID = 1, fAdvID = 1, fNextID = 2;
    // v94: the MateBook panel's second mode, the same size at half the refresh: the panel keeps scanning at 120 Hz,
    // WindowServer's VBL comes every second vblank (each frame shown twice), so it composites a steady 60 frames/s
    static constexpr IODisplayModeID kHalfID = 0x60;
    bool fHalf = false;
    bool halfModes() const;
    uint32_t fAdvW = 0, fAdvH = 0;
    thread_call_t fHotplug = nullptr;
    static void displayEvent(void *p0);   // from the virtio interrupt: the host resized its window
    static void hotplugFire(thread_call_param_t p0, thread_call_param_t);
    bool switchMode();
    // WindowServer's active state for this head (the 'wsrv' attribute, kIOWSAA_*). CoreDisplay starts a display with
    // To_Accelerated and completes it (Accelerated) on a present only once setFramebufferActiveOnUpdate is set, which
    // Framebuffer::InitializeMPPriv leaves false here (measured: the IODisplay is attached by then) and a reconfiguring
    // connect change sets. Left in To_Accelerated, it rebuilt its colour pipe on every present (BuildTransactions ->
    // AddEOTF -> 256 CombineLUTs on 8 threads, contending on CurrentHeadroom): ~30% of WindowServer during a drag.
    static constexpr uint32_t kWsaaStateMask = 0xF, kWsaaToAccelerated = 3;
    volatile UInt32 fWsaa = 0, fWsaaKicked = 0, fWsaaKicks = 0;
    static constexpr uint32_t kWsaaKickMax = 5;
    thread_call_t fWsaaKick = nullptr;
    static void wsaaKickFire(thread_call_param_t p0, thread_call_param_t);
    bool hasIODisplay();
    // the host's EDID for scanout 0, handed to IOGraphics (the display shows up as what QEMU describes)
    uint8_t fEdid[256] = {};
    uint32_t fEdidLen = 0;
    // the display hold: the registry stays busy from start() until the accelerator has armed this head (phase 1), so
    // WindowServer, which waits for a quiet registry before it looks for displays, finds it ready to composite on
    volatile UInt32 fHolding = 0;
    thread_call_t fHoldCap = nullptr;
    IOService *fAccel = nullptr;          // the accelerator that armed this head (retained)
    volatile UInt32 fOpenedOnce = 0;
    static constexpr uint32_t kHoldCapSec = 45;
    void releaseHold(const char *why) {
        if (!OSCompareAndSwap(1, 0, &fHolding)) return;
        adjustBusy(-1);
        VFBLOG("display hold released: %s", why);
    }
    static void holdCapFire(thread_call_param_t p0, thread_call_param_t) {
        NMXVGAFB *me = (NMXVGAFB *)p0;
        if (me->fHolding)
            VFBLOG("no accelerator armed this display within %u s - WindowServer goes on and composites on the CPU",
                   kHoldCapSec);
        me->releaseHold("cap");
    }

    static void vblFire(void *p0) {
        NMXVGAFB *me = (NMXVGAFB *)p0;
        if (me->fStopping) return;
        // under the scan-out lock: QEMU refuses to flush a blob that is not on a scanout, which the one just
        // replaced is; only a lost device (a command timed out) ends the virtio scan-out. The own buffer is flushed
        // every VBL (its CPU writers give no notice); a presented surface only for kSurfFlushNs after its present,
        // which covers the plugin's copy-out into it after the GPU signals - an idle desktop costs no flushes
        // A flip holds the scan-out lock while the host shows its frame (up to a refresh) and needs no VBL flush:
        // the timer doesn't wait for it.
        uint64_t now = mach_absolute_time();
        if (me->fVirtioOn && me->fScanLock && IOLockTryLock(me->fScanLock)) {
            uint64_t sinceNs = 0;
            if (me->fCurRes != fScanRes) absolutetime_to_nanoseconds(now - me->fLastPresent, &sinceNs);
            const bool flush = sinceNs < kSurfFlushNs && !(me->fCurRes != fScanRes && me->fCurFinal);
            if (flush) me->fVirtio.flush(me->fCurRes, 0, 0, me->fCurW, me->fCurH);
            if (!flush && me->fFlushing && me->fIdleLogs < 3) {
                me->fIdleLogs++;
                VFBLOG("virtio-gpu: no present for 1 s - VBL flushes pause until the next one");
            }
            me->fFlushing = flush;
            IOLockUnlock(me->fScanLock);
            if (!me->fVirtio.ready()) {
                me->fVirtioOn = false;
                VFBLOG("virtio-gpu stopped answering: the host keeps the last frame (%llu commands, %llu failed)",
                       me->fVirtio.commands(), me->fVirtio.failures());
            }
        }
        me->vblTick(mach_absolute_time());
    }

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
#ifdef LATITUDE_MTL_PANEL
    IOReturn setProperties(OSObject *properties) override;
#endif
#ifdef LATITUDE_MTL_PANEL
    void free() override {
        if(fBacklight){fBacklight->disable();if(fBacklight->getProvider()==this)fBacklight->detach(this);OSSafeReleaseNULL(fBacklight);}
        if(fGammaLock){IOLockFree(fGammaLock);fGammaLock=nullptr;}
        latitudeFlipFini();
        IOFramebuffer::free();
    }
    IOReturn getAppleSense(IOIndex idx,UInt32 *sense,UInt32 *primary,UInt32 *extended,UInt32 *type) override {
        if(idx || !fBacklight)return kIOReturnUnsupported;
        if(sense)*sense=0;if(primary)*primary=0;if(extended)*extended=0;if(type)*type=kGenericLCD;return kIOReturnSuccess;
    }
#endif
    void stop(IOService *provider) override;

    IOReturn enableController() override { return kIOReturnSuccess; }
    // WindowServer opens the framebuffer (its own thread, once the registry is quiet). Only an opened framebuffer can be
    // registered with the accelerator's display machine (the mode change reads state open() sets up), so the
    // accelerator registers it here, before open returns: WindowServer then finds this head's display pipe.
    IOReturn open() override {
        IOReturn r = IOFramebuffer::open();
        if (r != kIOReturnSuccess || !opened || !OSCompareAndSwap(0, 1, &fOpenedOnce)) return r;
        setProperty("NMXVGAFBOpen", kOSBooleanTrue);
        if (IOService *a = fAccel) {
            const OSSymbol *fn = OSSymbol::withCStringNoCopy("nmxHeadOpened");
            IOReturn ar = fn ? a->callPlatformFunction(fn, true, this, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
            OSSafeReleaseNULL(fn);
            VFBLOG("opened; the accelerator registered this head (0x%x)", ar);
        } else {
            VFBLOG("opened before an accelerator armed this head: it registers the head when it does");
        }
        return r;
    }
    // Not the kernel console: with true, IOGraphics moved the text console onto this framebuffer during boot and the
    // machine stopped (console and serial output both, right after "IOG flags"). WindowServer does not need it.
    bool isConsoleDevice() override { return false; }
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override {
        if (aperture != kIOFBSystemAperture) return nullptr;
        return IODeviceMemory::withRange(fBase, (IOPhysicalLength)fRowBytes * fHeight);
    }
    IODeviceMemory *getVRAMRange() override { return getApertureRange(kIOFBSystemAperture); }
    const char *getPixelFormats() override { return IO32BitDirectPixels "\0"; }
    // Modes: the active one (fActID, fWidth x fHeight) and the advertised one (fAdvID, the host's latest size). They
    // differ between a host resize (displayEvent) and WindowServer's switch to the new mode (setDisplayMode).
    IOItemCount getDisplayModeCount() override { return halfModes() ? 2 : 1; }
    IOReturn getDisplayModes(IODisplayModeID *modes) override {
        modes[0] = fAdvID;
        if (halfModes()) modes[1] = kHalfID;
        return kIOReturnSuccess;
    }
    bool modeSize(IODisplayModeID mode, uint32_t *w, uint32_t *h) const {
        if (mode == kHalfID && halfModes()) { *w = fWidth; *h = fHeight; return true; }
        if (mode == fAdvID) { *w = fAdvW; *h = fAdvH; return true; }
        if (mode == fActID) { *w = fWidth; *h = fHeight; return true; }
        return false;
    }
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override {
        uint32_t w, h;
        if (!info || !modeSize(mode, &w, &h)) return kIOReturnBadArgument;
        const Timing t = timingFor(w, h);
        bzero(info, sizeof(*info));
        info->maxDepthIndex = 0; info->nominalWidth = w; info->nominalHeight = h;
#ifdef LATITUDE_MTL_PANEL
        uint32_t mmW=0,mmH=0;
        if(latitudeEDIDGeometry(fEdid,fEdidLen,w,h,&mmW,&mmH)){info->imageWidth=mmW;info->imageHeight=mmH;}
#endif
        info->refreshRate = (IOFixed1616)(((uint64_t)(mode == kHalfID ? t.mhz / 2 : t.mhz) << 16) / 1000);
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | (mode == fAdvID ? kDisplayModeDefaultFlag : 0);
        return kIOReturnSuccess;
    }
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi) override {
        uint32_t w, h;
        if (!modeSize(mode, &w, &h) || depth != 0 || aperture != kIOFBSystemAperture || !pi) return kIOReturnUnsupportedMode;
        bzero(pi, sizeof(*pi));
        pi->bytesPerRow = (mode == fActID || mode == kHalfID) ? fRowBytes : pitchFor(w); pi->bitsPerPixel = 32; pi->pixelType = kIORGBDirectPixels;
        pi->componentCount = 3; pi->bitsPerComponent = 8;
        pi->componentMasks[0] = 0x00FF0000; pi->componentMasks[1] = 0x0000FF00; pi->componentMasks[2] = 0x000000FF;
        strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof(pi->pixelFormat));
        pi->activeWidth = w; pi->activeHeight = h;
        return kIOReturnSuccess;
    }
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override {
        *mode = fHalf && halfModes() ? kHalfID : fActID; *depth = 0; return kIOReturnSuccess; }
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override { return getCurrentDisplayMode(mode, depth); }
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override {
        uint32_t w, h;
        if (!info || !modeSize(mode, &w, &h)) return kIOReturnUnsupportedMode;
        const Timing t = timingFor(w, h);
        bzero(info, sizeof(*info));
        info->appleTimingID = kIOTimingIDInvalid;
        IODetailedTimingInformationV2 &d = info->detailedInfo.v2;
        d.pixelClock = d.minPixelClock = d.maxPixelClock = mode == kHalfID ? t.pclk / 2 : t.pclk;   // v94: 60 Hz
        d.horizontalActive = w; d.horizontalBlanking = t.ht - w;
        d.horizontalSyncOffset = t.hso; d.horizontalSyncPulseWidth = t.hsw;
        d.verticalActive = h; d.verticalBlanking = t.vt - h;
        d.verticalSyncOffset = t.vso; d.verticalSyncPulseWidth = t.vsw;
        info->flags = kIODetailedTimingValid;
        return kIOReturnSuccess;
    }
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override;
    IOItemCount getConnectionCount() override { return 1; }
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override;
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **iref) override {
        if (type == kIOFBVBLInterruptType) { fVbl = { proc, target, ref }; if (iref) *iref = &fVbl; return kIOReturnSuccess; }
        if (type == kIOFBConnectInterruptType) { fConnect = { proc, target, ref }; if (iref) *iref = &fConnect; return kIOReturnSuccess; }
        return kIOReturnUnsupported;
    }
    IOReturn unregisterInterrupt(void *) override { return kIOReturnSuccess; }
    IOReturn setInterruptState(void *, UInt32) override { return kIOReturnSuccess; }
#ifdef LATITUDE_MTL_PANEL
    IOReturn setGammaTable(UInt32 c,UInt32 n,UInt32 b,void *d) override {return latitudeSetGamma(c,n,b,d);}
    IOReturn setGammaTable(UInt32 c,UInt32 n,UInt32 b,void *d,bool) override {return latitudeSetGamma(c,n,b,d);}
#else
    IOReturn setGammaTable(UInt32,UInt32,UInt32,void *) override {return kIOReturnSuccess;}
    IOReturn setGammaTable(UInt32,UInt32,UInt32,void *,bool) override {return kIOReturnSuccess;}
#endif
    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    // acknowledged at once, as NMIntelFB/NVRMFB do: left to IOFramebuffer, a power change waits on the controller
    // thread and froze the displays on the first WindowServer restart
    IOReturn setPowerState(unsigned long ordinal, IOService *) override {
        handleEvent(ordinal ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff);
        return kIOPMAckImplied;
    }
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override {
        if (attribute == kIOWindowServerActiveAttribute) {
            const UInt32 was = fWsaa;
            fWsaa = (UInt32)value;
            if ((value & kWsaaStateMask) == kWsaaToAccelerated) { fWsaaKicked = 0; fWsaaKicks = 0; }
            if (was != (UInt32)value)
                VFBLOG("WindowServer active state 0x%x -> 0x%x (IODisplay %s)", was, (UInt32)value,
                       hasIODisplay() ? "attached" : "not attached");
            return kIOReturnSuccess;
        }
        if (attribute == kIOPowerAttribute) {
            if (value) { IOReturn r = IOFramebuffer::setAttribute(attribute, value); handleEvent(kIOFBNotifyDidPowerOn);
                         return r == kIOReturnUnsupported ? kIOReturnSuccess : r; }
            handleEvent(kIOFBNotifyWillPowerOff);
            IOReturn r = IOFramebuffer::setAttribute(attribute, value);
            return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
        }
        return IOFramebuffer::setAttribute(attribute, value);
    }
    IOReturn setCursorImage(void *cursorImage) override;
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override;
    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override {
        if (attribute == kIOWindowServerActiveAttribute) { if (value) *value = 1; return kIOReturnSuccess; }
#ifdef LATITUDE_MTL_PANEL
        // read once, at open: with debug.nmxfb_hwcursor off setCursorImage refuses and IOGraphics draws in software
        if (attribute == kIOHardwareCursorAttribute) { if (value) *value = fCursorOn || fLcAvailable; return kIOReturnSuccess; }
#else
        if (attribute == kIOHardwareCursorAttribute) { if (value) *value = fCursorOn; return kIOReturnSuccess; }
#endif
        return IOFramebuffer::getAttribute(attribute, value);
    }
    IOReturn setAttributeForConnection(IOIndex idx, IOSelect attribute, uintptr_t value) override {
        switch (attribute) {
        case kConnectionPower: case kConnectionColorModesSupported: case kConnectionColorDepthsSupported:
        case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported: case kConnectionColorMode:
        case kConnectionDisplayFlags: case kConnectionFlags:
            return kIOReturnSuccess;
        default: return IOFramebuffer::setAttributeForConnection(idx, attribute, value);
        }
    }
    IOReturn getAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t *value) override {
        // a capability question, asked without a value pointer: the EDID is there to read
        if (idx == 0 && attr == kConnectionSupportsHLDDCSense) return fEdidLen >= 128 ? kIOReturnSuccess : kIOReturnUnsupported;
        if (idx != 0 || !value) return kIOReturnBadArgument;
        switch (attr) {
        case kConnectionEnable: case kConnectionCheckEnable: *value = 1; return kIOReturnSuccess;
        case kConnectionFlags: *value = kIOConnectionBuiltIn; return kIOReturnSuccess;
        case kConnectionColorModesSupported: case kConnectionColorMode: *value = 0x00000001; return kIOReturnSuccess;
        case kConnectionColorDepthsSupported: case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported:
            *value = 0x00000002; return kIOReturnSuccess;
        default: return IOFramebuffer::getAttributeForConnection(idx, attr, value);
        }
    }
    bool hasDDCConnect(IOIndex) override { return fEdidLen >= 128; }
    IOReturn getDDCBlock(IOIndex, UInt32 blockNumber, IOSelect blockType, IOOptionBits, UInt8 *data, IOByteCount *length) override {
        if (blockType != kIODDCBlockTypeEDID || blockNumber == 0 || blockNumber * 128 > fEdidLen) return kIOReturnUnsupported;
        if (!data || !length || *length < 128) return kIOReturnBadArgument;
        memcpy(data, fEdid + (blockNumber - 1) * 128, 128); *length = 128;
        return kIOReturnSuccess;
    }
    IOReturn connectFlags(IOIndex, IODisplayModeID mode, IOOptionBits *flags) override {
        if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | (mode == fAdvID ? kDisplayModeDefaultFlag : 0);
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(NMXVGAFB, IOFramebuffer)

/*
 * VBL phase. With QEMU 0007 the host answers a flip's fenced flush at the latch point of the refresh the frame made
 * (its vblank plus a fixed phase), or when the frame is drawn if that is later - so the latch grid is the lower
 * envelope of the answers. An answer before the predicted latch moves the grid to it at once; a later one moves it by
 * at most kCreepNs (the guest's and the host's clocks drift apart slowly). The VBL is the timer's alone, on the latch
 * points as on a real display: a flip after it goes to the next refresh (WindowServer composites to flip just before
 * its next VBL). debug.nmxfb_vbl_lead_us moves it earlier; with a lead, a flip submitted just after a VBL could still
 * make the latch that follows it, a refresh early (measured: 16% of 60 fps frames uneven with 1.5 ms).
 */
static uint32_t gVblLeadUs = 0;
/* v94: WindowServer's VBL every second vblank without the 60 Hz mode (the panel stays at 120 Hz), for a test */
static int gVblHalf = 0;
SYSCTL_INT(_debug, OID_AUTO, nmxfb_vbl_half, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblHalf, 0,
           "NMXVGAFB: 1 = WindowServer's VBL every second vblank (a steady half rate), as the 60 Hz mode does; 0 = every vblank");
SYSCTL_UINT(_debug, OID_AUTO, nmxfb_vbl_lead_us, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblLeadUs, 0,
            "NMXVGAFB: VBL this long (us) before the host's latch point (QEMU 0007 fenced flush answers); 0: on it, as on a real display");

static uint32_t gVblStepped = 1;
SYSCTL_UINT(_debug, OID_AUTO, nmxfb_vbl_stepped, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblStepped, 0,
            "NMXVGAFB: wait for the VBL in steps that timer coalescing cannot carry past it; 0: one wait (up to 1 ms late)");

void NMXVGAFB::hostLatch(uint64_t at)
{
    if (!fVblLock || !fVblTimer) return;
    static constexpr uint64_t kCreepNs = 2000;
    IOLockLock(fVblLock);
    const uint64_t p = fPeriodAbs;
    if (!fLatch) fLatch = at;
    else {
        // the latch nearest to the answer, and how far the answer is from it
        const int64_t d = (int64_t)(at - fLatch);
        const int64_t k = (d >= 0 ? d + (int64_t)p / 2 : d - (int64_t)p / 2) / (int64_t)p;
        const uint64_t pred = fLatch + (uint64_t)(k * (int64_t)p);
        const int64_t e = (int64_t)(at - pred);
        uint64_t creep; nanoseconds_to_absolutetime(kCreepNs, &creep);
        fLatch = e < 0 ? at : pred + ((uint64_t)e < creep ? (uint64_t)e : creep);
        if (e < 0) fLatchEarlier++;
    }
    fLatchAnswers++;
    // the first VBL on the grid that no VBL served yet (one less than half a period after the last did): it can be
    // due already when the answer beat the timer to this latch, and then the timer fires at once
    uint64_t lead; nanoseconds_to_absolutetime((uint64_t)gVblLeadUs * 1000, &lead);
    if (lead >= p) lead = p / 2;
    const uint64_t served = fLastVbl ? fLastVbl + p / 2 : mach_absolute_time() - p / 2;
    uint64_t next = fLatch - lead;
    if (next <= served) next += ((served - next) / p + 1) * p;
    else next -= ((next - served - 1) / p) * p;
    if (next != fVblNext) { fVblNext = next; if (!fStopping) vblArm(next); }
    trace('L', fLatch, (uint32_t)((fLatch % p) / 1000));
    IOLockUnlock(fVblLock);
}

// the VBL timer: one VBL per refresh on the phase hostLatch set (or the one it had), skipping ticks it missed
void NMXVGAFB::vblThreadMain(void *p0, wait_result_t)
{
    NMXVGAFB *me = (NMXVGAFB *)p0;
    IOLockLock(me->fVblLock);
    while (!me->fStopping) {
        /*
         * A kernel thread's timer is coalesced like any kernel_task timer, time-constraint policy or not: up to 1/8 of
         * the distance to it, at most 1 ms (kern.timer_coalesce_kt_scale / _kt_ns_max). Armed a refresh ahead, the VBL
         * fired 0.95 ms late at p50 (bimodal: on time or ~1 ms late), so WindowServer's frame clock jumped by a ms and
         * it composited late and dropped refreshes. (assert_wait_deadline_with_leeway with critical urgency isn't
         * exported to kexts.) So the wait goes in steps of 8/9 of what is left, which even the full leeway cannot
         * carry past the VBL; the last steps are microseconds away and get next to none (p50 ~40 us late).
         */
        const uint64_t due = me->fVblNext, now = mach_absolute_time();
        uint64_t near; nanoseconds_to_absolutetime(kVblNearNs, &near);
        const uint64_t wake = gVblStepped && due > now + near ? now + (due - now) / 9 * 8 : due;
        assert_wait_deadline((event_t)&me->fVblNext, THREAD_UNINT, wake);
        IOLockUnlock(me->fVblLock);
        const wait_result_t w = thread_block(THREAD_CONTINUE_NULL);
        if (w == THREAD_TIMED_OUT && !me->fStopping && wake == due) {
            vblFire(me);
#ifdef LATITUDE_MTL_PANEL
            me->latitudeVblSync();
#endif
        }
        IOLockLock(me->fVblLock);
    }
    me->fVblThreadDone = true;
    IOLockWakeup(me->fVblLock, (void *)&me->fVblThreadDone, false);
    IOLockUnlock(me->fVblLock);
    thread_terminate(current_thread());
}

void NMXVGAFB::vblTick(uint64_t at)
{
    if (!fVblLock || !fVblTimer) return;
    IOLockLock(fVblLock);
    const uint64_t p = fPeriodAbs;
    if (fVblNext && at + p / 4 < fVblNext) {
        // a host answer moved the VBL since this tick was armed
        vblArm(fVblNext);
        IOLockUnlock(fVblLock);
        return;
    }
    fVblTimerN++;
    const uint64_t due = fVblNext;
    uint64_t next = fVblNext ? fVblNext + p : at + p;
    if (next <= at) next += ((at - next) / p + 1) * p;
    fLastVbl = at;
    // v94: at half rate WindowServer hears every second vblank
    const bool half = fHalf || gVblHalf;
    if (fVbl.proc && (!half || !(fVblTimerN & 1))) fVbl.proc(fVbl.target, fVbl.ref);
    uint64_t lateNs = 0; if (due && at > due) absolutetime_to_nanoseconds(at - due, &lateNs);
    trace('V', at, (uint32_t)(lateNs / 1000));       // arg: how late the timer fired, us
    fVblNext = next;
    if (!fStopping) vblArm(next);
    IOLockUnlock(fVblLock);
}

// debug.nmxfb_vtiming: present pacing and virtio-gpu round trips (see fPresentHist and NMXVirtioGPU::timing)
static NMXVGAFB *volatile gVtInst;
static int nmxVtimingSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char buf[896];
    NMXVGAFB *f = gVtInst;
    if (!f) { snprintf(buf, sizeof buf, "no virtio display"); return SYSCTL_OUT(req, buf, strlen(buf) + 1); }
    const uint64_t *h = f->fPresentHist;
    int n = snprintf(buf, sizeof buf, "present gaps ms <12:%llu <20:%llu <28:%llu <37:%llu <45:%llu <60:%llu <100:%llu >=100:%llu"
                     " | switch n %llu avg %llu us max %llu us",
                     h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], f->fSwitchN,
                     f->fSwitchN ? f->fSwitchNs / f->fSwitchN / 1000 : 0, f->fSwitchMaxNs / 1000);
    static const char *const kName[NMXVirtioGPU::kTimings] = { "flush", "set_scanout", "other", "shown" };
    for (unsigned k = 0; k < NMXVirtioGPU::kTimings && n > 0 && n < (int)sizeof buf; k++) {
        NMXVirtioGPU::Timing t = f->virtio().timing(k);
        n += snprintf(buf + n, sizeof buf - (size_t)n, " | %s n %llu avg %llu us max %llu us", kName[k], t.n,
                      t.n ? t.totalNs / t.n / 1000 : 0, t.maxNs / 1000);
    }
    if (n > 0 && n < (int)sizeof buf)
        snprintf(buf + n, sizeof buf - (size_t)n, " | vbl %llu, latch answers %llu (moved earlier %llu) | irqs %llu (%s)",
                 f->fVblTimerN, f->fLatchAnswers, f->fLatchEarlier, f->virtio().irqs(),
                 f->virtio().interrupts() ? "MSI-X" : "polled");
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
static int nmxVtraceSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    NMXVGAFB *f = gVtInst;
    if (!f) return ENODEV;
    const size_t cap = NMXVGAFB::kTrace * 32 + 1;
    char *buf = (char *)IOMalloc(cap);
    if (!buf) return ENOMEM;
    const uint32_t end = f->fTraceN, n = end < NMXVGAFB::kTrace ? end : NMXVGAFB::kTrace;
    size_t len = 0;
    for (uint32_t k = end - n; k != end && len < cap - 32; k++) {
        const NMXVGAFB::TraceEv &e = f->fTrace[k % NMXVGAFB::kTrace];
        len += (size_t)snprintf(buf + len, cap - len, "%llu %c %u\n", (unsigned long long)e.us, e.kind ? e.kind : '?', e.arg);
    }
    buf[len] = 0;
    int r = SYSCTL_OUT(req, buf, len + 1);
    IOFree(buf, cap);
    return r;
}
SYSCTL_PROC(_debug, OID_AUTO, nmxfb_vtrace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, nmxVtraceSysctl, "A",
            "NMXVGAFB: the last display events (us, V/L/S/A, argument)");

SYSCTL_PROC(_debug, OID_AUTO, nmxfb_vtiming, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, nmxVtimingSysctl, "A",
            "NMXVGAFB: present gaps, scan-out switch and virtio-gpu command times");

// debug.nmxfb_shot (root): the scan-out's pixels as the host sees them - a 16-byte header ('NMXS', width, height, pitch)
// and the rows. A screenshot that needs neither a GUI session nor the host window (both fail on a blob scan-out).
static int nmxShotSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    NMXVGAFB *f = gVtInst;
    if (!f) return ENODEV;
    if (proc_suser(req->p)) return EPERM;
    const size_t cap = 16 + (size_t)4096 * 4 * 2304;
    if (!req->oldptr) return SYSCTL_OUT(req, nullptr, 16 + (size_t)1920 * 4 * 1080 * 2);   // a size hint
    void *buf = IOMallocData(cap);
    if (!buf) return ENOMEM;
    size_t len = 0;
    IOReturn r = f->snapshot(buf, cap, &len);
    int err = r == kIOReturnSuccess ? SYSCTL_OUT(req, buf, len) : EIO;
    IOFreeData(buf, cap);
    return err;
}
SYSCTL_PROC(_debug, OID_AUTO, nmxfb_shot, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, nmxShotSysctl, "S",
            "NMXVGAFB: the scan-out's current pixels (header NMXS w h pitch, then rows)");

// Opt-in, as NMXGPU is: boot-arg nmxvgafb=1, or the one-shot NVRAM variable nullmoth-vgafb-once (consumed here, so a
// start that hangs is followed by one with the firmware framebuffer). Declining leaves the display to IONDRVFramebuffer.
static int g_opted = -1;      /* the decision, made once: the NVRAM variable is consumed by the first ask */
static bool opted_in_once();
static bool opted_in()
{
    if (g_opted < 0)
        g_opted = opted_in_once() ? 1 : 0;
    return g_opted == 1;
}
static bool opted_in_once()
{
    int v = 0;
    if (PE_parse_boot_argn("-nmxvgafboff", &v, sizeof(v))) return false;
#ifndef LATITUDE_MTL_PANEL
    if (PE_parse_boot_argn("nmxvgafb", &v, sizeof(v)) && v != 0) return true;
#endif
    bool once = false;
    if (IORegistryEntry *e = IORegistryEntry::fromPath("/options", gIODTPlane)) {
        if (IODTNVRAM *n = OSDynamicCast(IODTNVRAM, e)) {
            if (OSObject *o = n->copyProperty("nullmoth-panel-once")) {
                o->release();
                once = true;
                if (const OSSymbol *k = OSSymbol::withCString("nullmoth-panel-once")) { n->removeProperty(k); k->release(); }
                n->sync();
            }
        }
        e->release();
    }
    return once;
}

IOService *NMXVGAFB::probe(IOService *provider, SInt32 *score)
{
#ifdef LATITUDE_MTL_PANEL
    if (provider->getProperty("LatitudePanelOptedIn") != kOSBooleanTrue) return nullptr;
    IOPCIDevice *matchedPCI = OSDynamicCast(IOPCIDevice, provider->getProvider());
    g_opted = 1;
#else
    IOPCIDevice *matchedPCI = OSDynamicCast(IOPCIDevice, provider);
#endif
    if (!matchedPCI) return nullptr;
#ifdef LATITUDE_MTL_PANEL
    if (matchedPCI->configRead16(kIOPCIConfigVendorID) != 0x8086 ||
        matchedPCI->configRead16(kIOPCIConfigDeviceID) != 0x7d55 ||
        matchedPCI->configRead16(kIOPCIConfigSubSystemVendorID) != 0x19e5 ||
        matchedPCI->configRead16(kIOPCIConfigSubSystemID) != 0x3e71) return nullptr;
#endif
    if (!opted_in()) { VFBLOG("not opted in (nmxvgafb=1 or NVRAM nullmoth-vgafb-once) - the firmware framebuffer keeps the display"); return nullptr; }
    VFBLOG("probe: opted in");
    return IOFramebuffer::probe(provider, score);
}

static void nmxVramReserve(unsigned long long slotBytes);

#ifdef LATITUDE_MTL_PANEL
bool NMXVGAFB::adoptLatitudePanel(IOPCIDevice *pci)
{
    IOMemoryMap *mmio = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    IODeviceMemory *ap = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
    if (!mmio || !ap || mmio->getLength() < 0x138918) {
        OSSafeReleaseNULL(mmio); VFBLOG("Latitude: BAR0/BAR2 unavailable; declining"); return false;
    }
    const volatile uint8_t *regs = (const volatile uint8_t *)mmio->getVirtualAddress();
    auto rd = [regs](uint32_t off) { return *(const volatile uint32_t *)(regs + off); };
    auto rd64 = [&rd](uint32_t off) { return (uint64_t)rd(off) | ((uint64_t)rd(off+4)<<32); };
    uint32_t permission=rd(0x138914),ggc=rd(0x108040);
    uint64_t gsm=rd64(0x108100)&~((1ull<<20)-1),dsm=rd64(0x1080c0)&~((1ull<<20)-1);
    unsigned ggms=(pci->configRead16(0x50)>>6)&3,gms=(ggc>>8)&255;
    uint64_t tableBytes=ggms?((1ull<<ggms)<<20):0;
    uint64_t dsmBytes=gms<=4?(uint64_t)gms*32*1024*1024:(gms>=0xf0&&gms<=0xfe?(uint64_t)(gms-0xf0+1)*4*1024*1024:0);
    VFBLOG("Latitude memory: GOP=0x%llx BAR2=0x%llx size=0x%llx permission=0x%x GSM=0x%llx DSM=0x%llx GGC=0x%x GGTTBytes=0x%llx DSMBytes=0x%llx",
           fBase,ap->getPhysicalAddress(),ap->getLength(),permission,gsm,dsm,ggc,tableBytes,dsmBytes);
    if(permission!=1||!gsm||gsm>UINT64_MAX-(8ull<<20)||dsm!=gsm+(8ull<<20)||!tableBytes||!dsmBytes) {
        VFBLOG("Latitude: direct stolen-memory permission or geometry invalid; declining");mmio->release();return false;
    }
    bool found = false;
    for (unsigned pipe = 0; pipe < 4; pipe++) {
        uint32_t step = pipe * 0x1000, ctl = rd(0x70180 + step), conf = rd(0x70008 + step);
        VFBLOG("Latitude pipe %c: conf=0x%x ctl=0x%x size=0x%x stride=0x%x surf=0x%x", 'A'+pipe,
               conf, ctl, rd(0x70190+step), rd(0x70188+step), rd(0x7019c+step));
        if (!(ctl & (1u<<31)) || !(conf & (1u<<31))) continue;
        uint32_t size = rd(0x70190+step), pitch = (rd(0x70188+step)&0x7ff)*64;
        uint64_t surf = rd(0x7019c+step)&~0xfffull;
        if (((ctl>>23)&31) != 8 || ((ctl>>10)&7) != 0 ||
            (size&0xffff)+1 != fWidth || (size>>16)+1 != fHeight || pitch != fRowBytes) continue;
        LatitudeScanout mapping={fBase,gsm,dsm,dsmBytes,ap->getPhysicalAddress(),ap->getLength(),surf,(uint64_t)pitch*fHeight,tableBytes};
        uint64_t pages=(mapping.bytes+4095)/4096,firstPTE=(surf/4096)*8;
        if(!mapping.bytes||mapping.bytes>(128ull<<20)||firstPTE>tableBytes||pages>(tableBytes-firstPTE)/8) {
            VFBLOG("Latitude: scanout PTE span outside GGTT; declining pipe");continue;
        }
        uint64_t tableOffset=firstPTE&~4095ull,inPage=firstPTE-tableOffset;
        uint64_t mapBytes=(inPage+pages*8+4095)&~4095ull;
        IODeviceMemory *ptMemory=IODeviceMemory::withRange(gsm+tableOffset,mapBytes);
        IOMemoryMap *ptMap=ptMemory?ptMemory->map(kIOMapInhibitCache):nullptr;
        OSSafeReleaseNULL(ptMemory);
        if(!ptMap){VFBLOG("Latitude: direct GSM page table mapping failed");continue;}
        const volatile uint64_t *pt=(const volatile uint64_t *)(ptMap->getVirtualAddress()+inPage);
        uint64_t cpu=0;LatitudeMapResult translated=latitudeTranslate(mapping,pt,(size_t)pages,&cpu);
        VFBLOG("Latitude translation: surf=0x%llx firstPTE=0x%llx lastPTE=0x%llx pages=%llu result=%u cpu=0x%llx",
               surf,pt[0],pt[pages-1],pages,(unsigned)translated,cpu);
        ptMap->release();
        if(translated!=LatitudeMapOK)continue;
        uint32_t ht = rd(0x60000+step), vt = rd(0x6000c+step);
        uint32_t hs = rd(0x60008+step), vs = rd(0x60014+step);
        uint32_t htotal=(ht>>16)+1, vtotal=(vt>>16)+1;
        uint32_t hstart=(hs&0xffff)+1, hend=(hs>>16)+1;
        uint32_t vstart=(vs&0xffff)+1, vend=(vs>>16)+1;
        if ((ht&0xffff)+1 != fWidth || (vt&0xffff)+1 != fHeight ||
            htotal<=fWidth || vtotal<=fHeight || hstart<fWidth || hend<=hstart || hend>htotal ||
            vstart<fHeight || vend<=vstart || vend>vtotal) continue;
        /*
         * v95: the rate is timed between two steps of the frame counter. Read at arbitrary points around a 250 ms sleep
         * (whose wake-up runs late by up to a ms) it came out 119.47..119.99 Hz from one boot to the next, and macOS
         * listed the mode as 119 Hz. The advertised rate is the nominal one (the nearest whole Hz within 1%); the VBL
         * timer keeps the measured period (and VBL sync follows the pipe anyway).
         */
        auto edge=[&](uint32_t *frame)->uint64_t{
            const uint32_t f=rd(0x70040+step); uint64_t dl; nanoseconds_to_absolutetime(25000000ull,&dl); dl+=mach_absolute_time();
            uint32_t g; while((g=rd(0x70040+step))==f && mach_absolute_time()<dl) {}
            *frame=g; return g!=f?mach_absolute_time():0; };
        uint32_t frame0=0,frame1=0; const uint64_t t0=edge(&frame0); IOSleep(250); const uint64_t t1=edge(&frame1);
        uint32_t frames=frame1-frame0; uint64_t ns=0;
        if (t0 && t1>t0) absolutetime_to_nanoseconds(t1-t0,&ns);
        if (!ns || frames<5 || frames>100) { VFBLOG("Latitude: panel frame counter did not advance plausibly"); continue; }
        uint64_t mhz=(uint64_t)frames*1000000000000ull/ns;
        if (mhz<30000 || mhz>240000) continue;
        const uint64_t nominal=(mhz+500)/1000*1000, measured=mhz;
        if (mhz+nominal/100>=nominal && mhz<=nominal+nominal/100) mhz=nominal;
        fHT=htotal; fVT=vtotal; fHSO=hstart-fWidth; fHSW=hend-hstart;
        fVSO=vstart-fHeight; fVSW=vend-vstart; fRefreshMHz=(uint32_t)mhz;
        fHz=(uint32_t)((mhz+500)/1000); fFrameNs=ns/frames;
        fPclk=(uint64_t)htotal*vtotal*mhz/1000; fPanelTiming=true;
        VFBLOG("Latitude: panel refresh measured %llu.%03llu Hz over %u frames, advertised %u.%03u Hz",
               measured/1000,measured%1000,frames,fRefreshMHz/1000,fRefreshMHz%1000);
        fBase=cpu;fPanelMemoryValidated=true;fPlaneStep=step;
        setProperty("LatitudePanelPipe",pipe,32); setProperty("LatitudePanelValidated",kOSBooleanTrue);
        setProperty("LatitudePanelScanout",fBase,64); setProperty("LatitudePanelRefreshMilliHz",measured,64);
        VFBLOG("Latitude: validated firmware panel %ux%u pitch %u pipe %c at %u.%03u Hz",fWidth,fHeight,fRowBytes,
               'A'+pipe,fRefreshMHz/1000,fRefreshMHz%1000);
        uint32_t mmW=0,mmH=0;
        if(latitudeEDIDGeometry(latitudePanelEDID,sizeof latitudePanelEDID,fWidth,fHeight,&mmW,&mmH)){
            memcpy(fEdid,latitudePanelEDID,sizeof latitudePanelEDID);fEdidLen=sizeof latitudePanelEDID;
            setProperty("LatitudePanelWidthMM",mmW,32);setProperty("LatitudePanelHeightMM",mmH,32);
            setProperty("LatitudePanelEDIDSource","HUAWEI FLMH-XX EDO142 Linux capture 20261015 eDP-1");
        }
        fBacklight=LatitudeBacklightHandler::create(mmio,pipe);
        found=true; break;
    }
    mmio->release();
    if (!found) VFBLOG("Latitude: no linear firmware plane matches GOP; declining");
    return found;
}

static int gLatFlip = 1;
static SInt64 gLatFlips, gLatFlipFills, gLatFlipRefused, gLatFlipTimeouts, gLatFlipWaitUs;
/*
 * The display engine reads memory without snooping the CPU caches. With the first plane flips (v18) the panel showed
 * only fragments of each frame, black elsewhere: the frame's newest lines were still in the caches, which NMXAccel's
 * copy reads coherently. Each presented surface's lines are written back (CLFLUSHOPT) before it goes on the panel.
 * v69: not each time for WindowServer's Tile4 surfaces, which only the GPU draws (zero copy, v41): once when a surface
 * takes a flip slot (lines the CPU left when it was made), and every time for a linear one (a CPU copy may have filled
 * it). Writing back a 22 MB surface cost 1.3 ms of each frame's way to the panel; the v68 run with
 * debug.nmxfb_flip_flush=0 showed 1.4 ms less from GPU ready to on the panel.
 */
static int gLatFlipFlush = 2;
static SInt64 gLatFlipFlushUs;
/*
 * v92: early flips. v90's frame trace: in 828 back-to-back Launchpad frames WindowServer's next frame reached the GPU
 * only after the previous one was on the panel (next transaction 0.36 ms after the flip, median), while the GPU sat idle
 * from a frame's "ready" to its vblank (~4 ms): CPU, GPU and the display took turns. A flip completed its transaction
 * only once PLANE_SURFLIVE had taken the new surface. WindowServer rotates three surfaces (0x1, 0x3, 0x4), so with
 * debug.nmxfb_flip_early=1 the plane is armed and the transaction completes at once; the next flip first waits for
 * this one to latch (every frame reaches the panel, none is replaced while armed), and the slot still scanned out is
 * kept from new surfaces until then. 0 (default) waits for the latch as before.
 */
static int gLatFlipEarly = 0;
static SInt64 gLatFlipEarlyCount;
SYSCTL_INT(_debug, OID_AUTO, nmxfb_flip_early, CTLFLAG_RW | CTLFLAG_LOCKED, &gLatFlipEarly, 0,
           "MateBook panel: 1 = a surface flip completes when armed, the next one waits for its latch (v92); 0 = each flip waits for its own latch");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_flip_early_count, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatFlipEarlyCount,
            "MateBook panel: flips completed when armed (debug.nmxfb_flip_early=1)");
SYSCTL_INT(_debug, OID_AUTO, nmxfb_flip_flush, CTLFLAG_RW | CTLFLAG_LOCKED, &gLatFlipFlush, 0,
           "MateBook panel: write a flipped surface's cache lines back before the plane reads it: 1 = every flip, "
           "2 = a Tile4 surface when it takes a slot, a linear one every flip (default), 0 = never");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_flip_flush_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatFlipFlushUs,
            "MateBook panel: total time spent writing flipped surfaces' cache lines back, us");
static void latitudeFlushLines(const volatile uint8_t *p, uint64_t bytes)
{
    __asm__ volatile("mfence" ::: "memory");
    for (uint64_t o = 0; o < bytes; o += 64)
        __asm__ volatile(".byte 0x66; clflush %0" : "+m"(*(volatile uint8_t *)(p + o)));   // CLFLUSHOPT
    __asm__ volatile("mfence" ::: "memory");
}
SYSCTL_INT(_debug, OID_AUTO, nmxfb_flip, CTLFLAG_RW | CTLFLAG_LOCKED, &gLatFlip, 0,
           "MateBook panel: 1 = scan presented surfaces out of their own pages (plane flip, no copy), 0 = copy them");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_flip_count, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatFlips, "MateBook panel: plane flips latched");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_flip_fills, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatFlipFills,
            "MateBook panel: surfaces mapped into the flip window (GGTT entries written)");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_flip_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatFlipRefused,
            "MateBook panel: surfaces not flipped (geometry, gamma, pages) - copied instead");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_flip_timeouts, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatFlipTimeouts,
            "MateBook panel: flips the plane did not latch within 50 ms (flips then turn off)");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_flip_wait_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatFlipWaitUs,
            "MateBook panel: total time flips waited for the plane to latch, us");

void NMXVGAFB::latitudeFlipInit(IOPCIDevice *pci)
{
    OSNumber *b = OSDynamicCast(OSNumber, pci->getProperty("latitude-flip-ggtt"));
    OSNumber *n = OSDynamicCast(OSNumber, pci->getProperty("latitude-flip-ggtt-size"));
    const uint64_t win = b ? b->unsigned64BitValue() : 0, bytes = n ? n->unsigned64BitValue() : 0;
    const uint64_t slot = (bytes / kFlipSlots) & ~0x3ffffull, frame = (uint64_t)fRowBytes * fHeight;
    IODeviceMemory *bar = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!win || (win & 0x3ffff) || slot < frame + (2ull << 20) || win + bytes > (4ull << 30) || !bar || bar->getLength() < (16ull << 20)) {
        VFBLOG("Latitude: no plane flips (GGTT window 0x%llx + 0x%llx, BAR0 %llu MB) - frames are copied", win, bytes,
               bar ? (unsigned long long)(bar->getLength() >> 20) : 0ull);
        return;
    }
    // GTTADR: the upper half of BAR0 is the GGTT, 8 bytes per 4 KB page, as i915 writes it (gen8_set_pte)
    IODeviceMemory *pt = IODeviceMemory::withRange(bar->getPhysicalAddress() + (8ull << 20) + (win >> 12) * 8,
                                                   (IOPhysicalLength)((kFlipSlots * slot) >> 12) * 8);
    fPteMap = pt ? pt->map(kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(pt);
    fRegsMap = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    fFlipLock = IOLockAlloc();
    if (!fPteMap || !fRegsMap || !fFlipLock) {
        VFBLOG("Latitude: plane flip setup failed - frames are copied");
        latitudeFlipFini();
        return;
    }
    const volatile uint8_t *regs = (const volatile uint8_t *)fRegsMap->getVirtualAddress();
    fGopSurf = *(const volatile uint32_t *)(regs + 0x7019c + fPlaneStep);
    fGopStride = *(const volatile uint32_t *)(regs + 0x70188 + fPlaneStep);
    fGopCtl = *(const volatile uint32_t *)(regs + 0x70180 + fPlaneStep);
    fGopWm0 = *(const volatile uint32_t *)(regs + 0x70240 + fPlaneStep);
    fGopWmSagv = *(const volatile uint32_t *)(regs + 0x70258 + fPlaneStep);
    VFBLOG("Latitude: firmware plane CTL 0x%x (tiling %u) stride 0x%x", fGopCtl, (fGopCtl >> 10) & 7u, fGopStride);
    fWin = win; fSlotBytes = slot;
    setProperty("LatitudeScanoutFlip", kOSBooleanTrue);
    setProperty("LatitudeFlipWindow", win, 64);
    VFBLOG("Latitude: plane flips over GGTT 0x%llx (%u slots of %llu MB; firmware plane at 0x%x) - debug.nmxfb_flip=%d",
           win, kFlipSlots, slot >> 20, fGopSurf, gLatFlip);
    latitudeCursorInit();
}

void NMXVGAFB::latitudeFlipFini()
{
    latitudeCursorFini();
    if (fFlipLock && fRegsMap) latitudeHome();
    for (auto &s : fFlip) latitudeDropSlot(s);
    OSSafeReleaseNULL(fPteMap);
    OSSafeReleaseNULL(fRegsMap);
    if (fFlipLock) { IOLockFree(fFlipLock); fFlipLock = nullptr; }
}

// PLANE_SURF arms the plane's double-buffered registers (stride too); the switch happens at the next vblank, when
// PLANE_SURFLIVE takes the address. Waits for that (the surface left behind is free for WindowServer only then).
bool NMXVGAFB::latitudePlaneTo(uint32_t surf, uint32_t stride, bool tile4, bool early)
{
    volatile uint8_t *regs = (volatile uint8_t *)fRegsMap->getVirtualAddress();
    // v92: an early flip still armed must reach the panel before the double-buffered registers are written again
    if (fFlipPendSurf) {
        (void)latitudeWaitLatch(fFlipPendSurf, mach_absolute_time(), true);
        fFlipPendSurf = 0; fFlipPrevSlot = -1;
    }
    // v41: PLANE_CTL's tiling field (bits 12:10), armed with the rest by the PLANE_SURF write: linear as the firmware
    // left it, or 5 = Tile4 for the plugin's zero-copy surfaces
    *(volatile uint32_t *)(regs + 0x70180 + fPlaneStep) = (fGopCtl & ~(7u << 10)) | (tile4 ? (5u << 10) : 0u);
    *(volatile uint32_t *)(regs + 0x70188 + fPlaneStep) = stride;
    *(volatile uint32_t *)(regs + 0x7019c + fPlaneStep) = surf;
    if (early) {
        fFlipPendSurf = surf;
        OSAddAtomic64(1, &gLatFlipEarlyCount);
        return true;
    }
    return latitudeWaitLatch(surf, mach_absolute_time());
}

// the plane takes the armed PLANE_SURF at the next vblank (PLANE_SURFLIVE): true once it has, false after 50 ms;
// quick (v92, an early flip armed a while ago): no sleep to the vblank when it has latched already
bool NMXVGAFB::latitudeWaitLatch(uint32_t surf, uint64_t t0, bool quick)
{
    volatile uint8_t *regs = (volatile uint8_t *)fRegsMap->getVirtualAddress();
    if (quick && ((*(const volatile uint32_t *)(regs + 0x701ac + fPlaneStep)) & ~0xfffu) == (surf & ~0xfffu)) return true;
    /*
     * v69: the switch happens at the start of the next vblank, which the scanline (PIPEDSL) dates: sleep until just
     * after it, then look in short steps. Checks a millisecond apart took 1.15 ms each and saw the latch ~0.6 ms late
     * on average, and the transaction completes - WindowServer goes on to its next frame - only then.
     */
    uint64_t limit; nanoseconds_to_absolutetime(50000000ull, &limit);
    if (fPanelTiming && fVT > fHeight && fFrameNs && !fVirtioOn) {
        const uint32_t dsl = *(const volatile uint32_t *)(regs + 0x70000 + fPlaneStep) & 0xfffffu;   // PIPEDSL
        if (dsl < fVT) {
            // lines to the end of the active area; inside the vblank already, the next one
            const uint64_t lines = dsl < fHeight ? fHeight - dsl : fVT - dsl + fHeight;
            IODelay((unsigned)(lines * fFrameNs / fVT / 1000 + 20));   // the thread sleeps (as IOSleep does)
        }
    }
    for (;;) {
        if (((*(const volatile uint32_t *)(regs + 0x701ac + fPlaneStep)) & ~0xfffu) == (surf & ~0xfffu)) {
            uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
            OSAddAtomic64((SInt64)(ns / 1000), &gLatFlipWaitUs);
            return true;
        }
        if (mach_absolute_time() - t0 > limit) return false;
        IODelay(100);   // >= 10 us: the thread sleeps
    }
}

static NMXVGAFB *volatile gLatInst;
/*
 * v71: Night Shift (and a calibration's table) in the panel pipe's gamma LUT. The table came as a 3x256 gamma table
 * (setGammaTable, or a display transaction's) and NMXAccel applied it in a CPU copy of every frame, plane flips refused
 * while it was not the identity. Now it goes into LGC_PALETTE with GAMMA_MODE in 8-bit mode and post-CSC gamma on, as
 * i915 loads a legacy LUT on ICL and later (display 14 included); the plane keeps scanning WindowServer's surface and
 * the pipe colours it, the cursor plane too. The firmware's GAMMA_MODE comes back when the table is the identity again.
 * A firmware LUT in another mode (10 bit, 12 bit multi-segment) is left alone and the copy path stays.
 * debug.nmxfb_hw_gamma=0 goes back to the copy.
 */
static int gLatHwGamma = 1;
static SInt64 gLatHwGammaLoads;
bool NMXVGAFB::latitudeGammaToHw(const LatitudeGamma &g)
{
    if (!fRegsMap || fVirtioOn || !fPanelMemoryValidated) return false;
    volatile uint8_t *regs = (volatile uint8_t *)fRegsMap->getVirtualAddress();
    const uint32_t pipe = fPlaneStep / 0x1000u, lut = 0x4a000u + pipe * 0x800u, mode = 0x4a480u + pipe * 0x800u;
    volatile uint32_t *gammaMode = (volatile uint32_t *)(regs + mode);
    if (!fGammaModeKnown) {
        fGammaModeFw = *gammaMode; fGammaModeKnown = true;
        VFBLOG("Latitude: pipe %u GAMMA_MODE 0x%x as the firmware left it", pipe, fGammaModeFw);
    }
    const bool fwOtherLut = (fGammaModeFw & (1u << 30)) && (fGammaModeFw & 3u);
    if (fwOtherLut || !gLatHwGamma || !g.active) {
        if (fGammaHw) {
            for (uint32_t i = 0; i < 256; i++) *(volatile uint32_t *)(regs + lut + i * 4) = (i << 16) | (i << 8) | i;
            *gammaMode = fGammaModeFw;
            (void)*gammaMode;
            fGammaHw = false;
        }
        return false;
    }
    for (uint32_t i = 0; i < 256; i++)
        *(volatile uint32_t *)(regs + lut + i * 4) = ((uint32_t)g.rgb[0][i] << 16) | ((uint32_t)g.rgb[1][i] << 8) | g.rgb[2][i];
    *gammaMode = (fGammaModeFw & ~3u) | (1u << 30);
    (void)*gammaMode;
    if (!fGammaHw && OSIncrementAtomic64(&gLatHwGammaLoads) < 4)
        VFBLOG("Latitude: gamma table in pipe %u's LUT, GAMMA_MODE 0x%x -> 0x%x; flips stay on", pipe, fGammaModeFw, *gammaMode);
    fGammaHw = true;
    return true;
}
static int nmxHwGammaSysctl SYSCTL_HANDLER_ARGS
{
    int v = gLatHwGamma;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    gLatHwGamma = v ? 1 : 0;
    if (NMXVGAFB *f = gLatInst) f->latitudeGammaReload();
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nmxfb_hw_gamma, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, nmxHwGammaSysctl, "I",
            "MateBook panel: 1 = a gamma table (Night Shift) in the pipe's LUT, flips stay on; 0 = applied in NMXAccel's copy");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_hw_gamma_loads, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatHwGammaLoads,
            "MateBook panel: times a non-identity gamma table went into the pipe's LUT"); 
/*
 * v54: the VBL on the panel's own vblank. The VBL thread kept the phase it started with: WindowServer's frame clock was a
 * free-running 120 Hz grid at an arbitrary offset from the panel's refresh, while a flip only lands at a real vblank, so
 * a frame that was in time for WindowServer's tick could miss the vblank it was meant for and land a refresh later (v53
 * bench: 20% of panel intervals 13-17 ms with 3.5 ms of GPU work and 8 ms commit to done per frame; neither a faster GPU
 * nor a higher clock moved them). After each VBL the pipe's scanline (PIPEDSL) gives how long ago the vblank started, and
 * hostLatch() puts the grid there (at once when it is early, 2 us per tick when it is late). debug.nmxfb_vbl_lead_us
 * moves the VBL that much before the vblank (more time for a frame to make it); debug.nmxfb_vbl_sync=0 stops the sync.
 */
static int gLatVblSync = 1;
static SInt64 gLatVblSyncs, gLatVblAgoUs;
SYSCTL_INT(_debug, OID_AUTO, nmxfb_vbl_sync, CTLFLAG_RW | CTLFLAG_LOCKED, &gLatVblSync, 0,
           "MateBook panel: 1 = the VBL follows the pipe's real vblank (PIPEDSL after each tick), 0 = free-running (v53)");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_vbl_syncs, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatVblSyncs,
            "MateBook panel: VBL ticks measured against the panel's scanline");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_vbl_ago_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatVblAgoUs,
            "MateBook panel: at the last VBL tick, how long ago the panel's vblank started, us (lead moves it negative modulo a refresh)");
void NMXVGAFB::latitudeVblSync()
{
    if (!gLatVblSync || !fRegsMap || !fPanelTiming || fVT <= fHeight || fVirtioOn) return;
    const volatile uint8_t *regs = (const volatile uint8_t *)fRegsMap->getVirtualAddress();
    const uint32_t dsl = *(const volatile uint32_t *)(regs + 0x70000 + fPlaneStep) & 0xfffffu;   // PIPEDSL
    const uint64_t now = mach_absolute_time();
    if (dsl >= fVT) return;
    // the vblank starts after the last active line; lines since then, as time
    const uint64_t lines = (uint64_t)((dsl + fVT - fHeight) % fVT);
    const uint64_t agoNs = lines * fFrameNs / fVT;
    uint64_t ago; nanoseconds_to_absolutetime(agoNs, &ago);
    gLatVblAgoUs = (SInt64)(agoNs / 1000);
    OSIncrementAtomic64(&gLatVblSyncs);
    hostLatch(now - ago);
}
static int gLatHwCursor = 1;
static SInt64 gLatCursorImages, gLatCursorRefused;
static int nmxHwCursorSysctl SYSCTL_HANDLER_ARGS
{
    int v = gLatHwCursor;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    NMXVGAFB *f = gLatInst;
    if (v && (!f || (err = f->latitudeCursorArm()) != 0)) return err ? err : ENXIO;
    gLatHwCursor = v ? 1 : 0;
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nmxfb_hwcursor, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, nmxHwCursorSysctl, "I",
            "MateBook panel: 1 = the pointer on a hardware cursor plane from its next image change, 0 = drawn by WindowServer");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_hwcursor_images, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatCursorImages,
            "MateBook panel: pointer images loaded into the cursor plane");
SYSCTL_QUAD(_debug, OID_AUTO, nmxfb_hwcursor_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gLatCursorRefused,
            "MateBook panel: pointer images left to WindowServer (larger than the plane, or the plane off)");

void NMXVGAFB::latitudeCursorInit()
{
    const volatile uint8_t *regs = (const volatile uint8_t *)fRegsMap->getVirtualAddress();
    auto rd = [&](uint32_t off) { return *(const volatile uint32_t *)(regs + off + fPlaneStep); };
    VFBLOG("Latitude: cursor CTL 0x%x BASE 0x%x BUF 0x%x WM0 0x%x | plane BUF 0x%x WM0-3 0x%x 0x%x 0x%x 0x%x TRANS 0x%x SAGV 0x%x",
           rd(0x70080), rd(0x70084), rd(0x7017c), rd(0x70140), rd(0x7027c), rd(0x70240), rd(0x70244), rd(0x70248), rd(0x7024c),
           rd(0x70268), rd(0x70258));
    fLcBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared |
        kIOMemoryPhysicallyContiguous | kIOMemoryHostPhysicallyContiguous | kIOMemoryMapperNone, 2 * kLcBytes, 0x000000FFFFFFF000ull);
    if (!fLcBuf) { VFBLOG("Latitude: no memory for the cursor plane"); return; }
    bzero(fLcBuf->getBytesNoCopy(), 2 * kLcBytes);
    latitudeFlushLines((const volatile uint8_t *)fLcBuf->getBytesNoCopy(), 2 * kLcBytes);
    const uint64_t pa = fLcBuf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    // the top of the flip window, above the last slot's frame
    const uint64_t off = kFlipSlots * fSlotBytes - (1ull << 20);
    volatile uint64_t *pte = (volatile uint64_t *)fPteMap->getVirtualAddress() + (off >> 12);
    for (uint32_t i = 0; i < (2 * kLcBytes) >> 12; i++) pte[i] = (pa + ((uint64_t)i << 12)) | 1ull | (1ull << 53);
    (void)pte[0];
    fLcGgtt = (uint32_t)(fWin + off);
    fLcAvailable = true;
}

void NMXVGAFB::latitudeCursorFini()
{
    if (fLcArmed && fRegsMap) { fLcVisible = false; latitudeCursorWrite(false); }
    fLcArmed = fLcAvailable = fLcLoaded = false;
    OSSafeReleaseNULL(fLcBuf);
}

/*
 * Gives the cursor plane what the firmware left it without: display buffer blocks (the last ones of the primary
 * plane's, 32 as i915 gives a single pipe's cursor) and watermarks, the primary plane's scaled by width. All of it
 * double-buffered: the plane's new allocation is armed by a PLANE_SURF write and has to be live before the blocks go
 * to the cursor. Refused when the primary plane could not spare them.
 */
int NMXVGAFB::latitudeCursorArm()
{
    if (fLcArmed) return 0;
    if (!fLcAvailable || !fFlipLock) return ENXIO;
    IOLockLock(fFlipLock);
    volatile uint8_t *regs = (volatile uint8_t *)fRegsMap->getVirtualAddress();
    auto rd = [&](uint32_t off) { return *(const volatile uint32_t *)(regs + off + fPlaneStep); };
    auto wr = [&](uint32_t off, uint32_t v) { *(volatile uint32_t *)(regs + off + fPlaneStep) = v; };
    const uint32_t cfg = rd(0x7027c), start = cfg & 0xfff, end = (cfg >> 16) & 0xfff;      // both inclusive
    int err = 0;
    if (!(rd(0x7017c) >> 16)) {
        const uint32_t size = end >= start ? end - start + 1 : 0;
        bool fits = size > 2 * kLcBlocks;
        for (uint32_t i = 0; fits && i < 8; i++) {
            const uint32_t wm = rd(0x70240 + i * 4);
            if ((wm >> 31) && (wm & 0xfff) >= size - kLcBlocks) fits = false;
        }
        if (!fits) err = ENOSPC;
        else {
            wr(0x7027c, ((end - kLcBlocks) << 16) | start);
            wr(0x7019c, rd(0x7019c));
            const uint32_t f0 = rd(0x70040);
            for (unsigned ms = 0; ms < 50 && rd(0x70040) - f0 < 2; ms++) IOSleep(1);
            if (rd(0x70040) - f0 < 2) err = ETIMEDOUT;
            else wr(0x7017c, (end << 16) | (end - kLcBlocks + 1));
        }
    }
    if (!err) {
        auto scaled = [&](uint32_t wm) {
            const uint32_t blocks = ((wm & 0xfff) * kLcDim + fWidth - 1) / fWidth + 1;
            return (wm >> 31) && blocks < kLcBlocks ? (wm & 0xffffc000u) | blocks : 0u;
        };
        // a level the cursor cannot meet stays off, and with it the levels above
        bool on = true;
        for (uint32_t i = 0; i < 8; i++) {
            const uint32_t wm = on ? scaled(rd(0x70240 + i * 4)) : 0;
            on = wm != 0;
            wr(0x70140 + i * 4, wm);
        }
        wr(0x70168, scaled(rd(0x70268))); wr(0x70158, scaled(rd(0x70258))); wr(0x7015c, scaled(rd(0x7025c)));
        fLcArmed = true;
    }
    VFBLOG("Latitude: cursor plane armed: %d (plane BUF 0x%x -> 0x%x, cursor BUF 0x%x WM0 0x%x)", err, cfg, rd(0x7027c), rd(0x7017c), rd(0x70140));
    IOLockUnlock(fFlipLock);
    return err;
}

// CUR_BASE arms everything, and any cursor register write cancels an armed update: always the three, in this order
void NMXVGAFB::latitudeCursorWrite(bool visible)
{
    volatile uint8_t *regs = (volatile uint8_t *)fRegsMap->getVirtualAddress() + fPlaneStep;
    SInt32 x = fLcX, y = fLcY;
    uint32_t pos = 0;
    if (x < 0) { pos |= 1u << 15; x = -x; }
    if (y < 0) { pos |= 1u << 31; y = -y; }
    pos |= ((uint32_t)x & 0x7fff) | (((uint32_t)y & 0x7fff) << 16);
    *(volatile uint32_t *)(regs + 0x70080) = visible ? 0x23u : 0u;     // MCURSOR_MODE_256_ARGB_AX
    *(volatile uint32_t *)(regs + 0x70088) = pos;
    *(volatile uint32_t *)(regs + 0x70084) = visible ? fLcGgtt + fLcIdx * kLcBytes : 0u;
}

IOReturn NMXVGAFB::latitudeCursorImage(void *cursorImage)
{
    if (!fLcAvailable) return kIOReturnUnsupported;
    const bool on = gLatHwCursor && fLcArmed;
    UInt32 *staging = on ? (UInt32 *)IOMalloc(kLcBytes) : nullptr;
    bool converted = false;
    IOHardwareCursorInfo ci; bzero(&ci, sizeof ci);
    if (staging) {
        bzero(staging, kLcBytes);
        IOHardwareCursorDescriptor d; bzero(&d, sizeof d);
        d.majorVersion = kHardwareCursorDescriptorMajorVersion;
        d.minorVersion = kHardwareCursorDescriptorMinorVersion;
        d.width = kLcDim; d.height = kLcDim;
        d.bitDepth = 32;
        d.supportedSpecialEncodings = kTransparentEncodedPixel;
        ci.majorVersion = kHardwareCursorInfoMajorVersion;
        ci.minorVersion = kHardwareCursorInfoMinorVersion;
        ci.hardwareCursorData = (UInt8 *)staging;
        converted = convertCursorImage(cursorImage, &d, &ci) && ci.cursorWidth && ci.cursorWidth <= kLcDim &&
                    ci.cursorHeight && ci.cursorHeight <= kLcDim;
    }
    if (!converted) {
        // the plane off, or an image larger than it: IOGraphics draws this one in software
        if (staging) IOFree(staging, kLcBytes);
        if (fLcVisible) { fLcVisible = false; latitudeCursorWrite(false); }
        fLcLoaded = false;
        OSAddAtomic64(1, &gLatCursorRefused);
        return kIOReturnUnsupported;
    }
    // the free buffer: straight alpha from convertCursorImage, premultiplied for the plane
    const uint32_t next = fLcIdx ^ 1;
    UInt32 *px = (UInt32 *)fLcBuf->getBytesNoCopy() + (size_t)next * kLcDim * kLcDim;
    for (uint32_t y = 0; y < kLcDim; y++)
        for (uint32_t x = 0; x < kLcDim; x++) {
            uint32_t v = (y < ci.cursorHeight && x < ci.cursorWidth) ? staging[y * ci.cursorWidth + x] : 0;
            const uint32_t a = v >> 24;
            if (a != 255) v = (a << 24) | ((((v >> 16) & 255) * a / 255) << 16) | ((((v >> 8) & 255) * a / 255) << 8) | ((v & 255) * a / 255);
            px[y * kLcDim + x] = v;
        }
    IOFree(staging, kLcBytes);
    latitudeFlushLines((const volatile uint8_t *)px, kLcBytes);
    fLcIdx = next; fLcHotX = ci.cursorHotSpotX; fLcHotY = ci.cursorHotSpotY; fLcLoaded = true;
    if (OSAddAtomic64(1, &gLatCursorImages) < 4)
        VFBLOG("Latitude: cursor image %ux%u hot %u,%u", (unsigned)ci.cursorWidth, (unsigned)ci.cursorHeight, fLcHotX, fLcHotY);
    if (fLcVisible) latitudeCursorWrite(true);
    return kIOReturnSuccess;
}

IOReturn NMXVGAFB::latitudeCursorState(SInt32 x, SInt32 y, bool visible)
{
    if (!fLcAvailable) return kIOReturnUnsupported;
    if (!fLcLoaded) return kIOReturnSuccess;
    fLcX = x; fLcY = y;
    if (visible != fLcVisible || visible) { fLcVisible = visible; latitudeCursorWrite(visible); }
    return kIOReturnSuccess;
}

IOReturn NMXVGAFB::latitudeHome()
{
    if (!fFlipLock || !fRegsMap) return kIOReturnNotReady;
    IOLockLock(fFlipLock);
    IOReturn ret = kIOReturnSuccess;
    if (fFlipCur >= 0) {
        if (latitudePlaneTo(fGopSurf, fGopStride)) { fFlipCur = -1; VFBLOG("Latitude: plane back on the firmware buffer"); }
        else { ret = kIOReturnTimeout; VFBLOG("Latitude: the plane did not return to the firmware buffer within 50 ms"); }
    }
    IOLockUnlock(fFlipLock);
    return ret;
}

/*
 * v42: the plane's watermarks for Tile4. The firmware programmed them for its linear plane (level 0: 2 lines, 49 blocks
 * on the MateBook), and a Tile4 plane fetches whole 4-row tile lines: with those, v41's Tile4 surfaces latched and the
 * panel stayed black but for the cursor. As i915's skl_compute_plane_wm does for a Y/4-tiled plane: 4 minimum
 * scanlines, (pitch * 4 / 512 + 1) blocks per 4 lines (y_tile_minimum), level 0 and SAGV at least that + 1 block and
 * 4 lines. Raised once and kept for linear frames too (more than they need, never less).
 */
void NMXVGAFB::latitudeDropSlot(FlipSlot &s)
{
    if (s.md) { OSSafeReleaseNULL(s.map); s.md->complete(); s.md->release(); }
    if (s.dpt) { s.dpt->complete(); s.dpt->release(); }
    s = {};
}

/*
 * v44: display page tables. From display 13 (ADL-P, and so Meteor Lake) a tiled plane does not read its surface through
 * the GGTT: PLANE_SURF holds the GGTT address of a DPT, a page of gen8 PTEs per 512 surface pages that the plane walks
 * (i915: intel_dpt.c, skl_surf_address's offset >> 9; enable_dpt=0 is an unsafe parameter and a tiled firmware FB is
 * not taken over without one). v41-v43's Tile4 planes were pointed at the surface itself, so the plane took pixels for
 * page table entries: black, while the same picture linear showed. The DPT is mapped at the top of the slot's GGTT
 * range, above the frame (2 MB there are free; the cursor uses the last slot's top 1 MB), its entries PAT 2 as the
 * GGTT's.
 *
 * v45: display 14 walks a DPT with a power-of-two stride (i915 intel_fb_needs_pot_stride_remap and
 * plane_view_dst_stride_tiles: the remapped view; PLANE_STRIDE stays the surface's own tile count): tile row r of the
 * surface starts at DPT entry r * roundup_pow_of_two(tiles per row), here 128 for 90, and the rest of each row's entries
 * are padding. v44 listed the pages in order, and every tile row showed 38 tiles further on (the user's photo). A Tile4
 * tile is 4 KB, one page, so a tile row of the surface is that many consecutive pages of it.
 */
IOBufferMemoryDescriptor *NMXVGAFB::latitudeDpt(IOMemoryDescriptor *md, uint64_t bytes, uint32_t pitch, int slot, uint32_t *ggtt)
{
    const uint32_t tiles = pitch / 128;
    if (!md || slot < 0 || !tiles || pitch % 128) return nullptr;
    uint32_t pot = 8;
    while (pot < tiles) pot <<= 1;
    const uint64_t tileRows = bytes / ((uint64_t)tiles * PAGE_SIZE);
    const uint64_t dptBytes = ((tileRows * pot + 16) * 8 + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (!tileRows || dptBytes > (1ull << 20)) return nullptr;
    IOBufferMemoryDescriptor *dpt = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut, dptBytes,
                                                                                     0x0000003FFFFFF000ull);
    if (!dpt) return nullptr;
    if (dpt->prepare() != kIOReturnSuccess) { dpt->release(); return nullptr; }
    volatile uint64_t *e = (volatile uint64_t *)dpt->getBytesNoCopy();
    uint64_t last = 0;
    for (uint64_t r = 0; r < tileRows; r++)
        for (uint32_t c = 0; c < pot; c++) {
            if (c < tiles) {
                IOByteCount len = 0;
                const addr64_t pa = md->getPhysicalSegment((r * tiles + c) * PAGE_SIZE, &len, kIOMemoryMapperNone);
                if (!pa || (pa & 0xfff) || len < PAGE_SIZE || pa >= (1ull << 46)) { dpt->complete(); dpt->release(); return nullptr; }
                last = pa | 1ull | (1ull << 53);
            }
            e[r * pot + c] = last;                       // padding: the row's last tile again
        }
    for (uint64_t n = tileRows * pot; n < dptBytes / 8; n++) e[n] = last;   // the plane may fetch a little past the end
    const uint64_t pages = tileRows * tiles;
    latitudeFlushLines((const volatile uint8_t *)e, dptBytes);
    const uint64_t at = (uint64_t)slot * fSlotBytes + fSlotBytes - (2ull << 20);
    volatile uint64_t *pte = (volatile uint64_t *)fPteMap->getVirtualAddress() + (at >> 12);
    for (uint64_t off = 0, k = 0; off < dptBytes; ) {
        IOByteCount len = 0;
        const addr64_t pa = dpt->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
        if (!pa || (pa & 0xfff) || len < PAGE_SIZE) { dpt->complete(); dpt->release(); return nullptr; }
        for (IOByteCount o = 0; o + PAGE_SIZE <= len && off < dptBytes; o += PAGE_SIZE, off += PAGE_SIZE)
            pte[k++] = (pa + o) | 1ull | (1ull << 53);
    }
    (void)pte[0];
    *ggtt = (uint32_t)(fWin + at);
    static SInt32 logs;
    if (logs < 4) { logs++; VFBLOG("Latitude: DPT for slot %d: %llu surface pages in %llu bytes at GGTT 0x%x", slot,
                                   (unsigned long long)pages, (unsigned long long)dptBytes, *ggtt); }
    return dpt;
}

void NMXVGAFB::latitudeTileWatermarks()
{
    volatile uint8_t *regs = (volatile uint8_t *)fRegsMap->getVirtualAddress();
    const uint32_t yTileMin = (fRowBytes * 4 + 511) / 512 + 1, minBlocks = yTileMin + 1, minLines = 4;
    const uint32_t buf = *(const volatile uint32_t *)(regs + 0x7027c + fPlaneStep);
    const uint32_t ddb = ((buf >> 16) & 0xfffu) - (buf & 0xfffu) + 1;
    uint32_t v[2] = { fGopWm0, fGopWmSagv };
    const uint32_t off[2] = { 0x70240, 0x70258 };
    for (int i = 0; i < 2; i++) {
        if (!(v[i] & (1u << 31))) continue;                       // a level the firmware left off stays off
        uint32_t lines = (v[i] >> 14) & 0x1fffu, blocks = v[i] & 0xfffu;
        if (lines < minLines) lines = minLines;
        if (blocks < minBlocks) blocks = minBlocks;
        if (blocks >= ddb) blocks = ddb - 1;
        v[i] = (v[i] & ~((0x1fffu << 14) | 0xfffu)) | (lines << 14) | blocks;
        *(volatile uint32_t *)(regs + off[i] + fPlaneStep) = v[i];
    }
    fTileWm = true;
    VFBLOG("Latitude: Tile4 watermarks: level 0 0x%x -> 0x%x, SAGV 0x%x -> 0x%x (y-tile minimum %u blocks, plane DDB %u blocks)",
           fGopWm0, v[0], fGopWmSagv, v[1], yTileMin, ddb);
}

// v42: what the panel shows after a Tile4 flip: the pipe's FIFO underrun bit (DE_PIPE ISR/IIR bit 31) and whether the
// surface's pages hold a picture at all (64 samples), two frames later. The first three Tile4 flips only.
void NMXVGAFB::latitudeTileCheck(int slot, uint32_t surfaceId)
{
    volatile uint8_t *regs = (volatile uint8_t *)fRegsMap->getVirtualAddress();
    const uint32_t pipeOff = 0x10u * (fPlaneStep / 0x1000u);
    const uint32_t isr0 = *(const volatile uint32_t *)(regs + 0x44400 + pipeOff), iir0 = *(const volatile uint32_t *)(regs + 0x44408 + pipeOff);
    IOSleep(40);
    const uint32_t isr1 = *(const volatile uint32_t *)(regs + 0x44400 + pipeOff), iir1 = *(const volatile uint32_t *)(regs + 0x44408 + pipeOff);
    unsigned nonzero = 0, distinct = 0; uint32_t first = 0, mid = 0, last = 0;
    if (slot >= 0 && fFlip[slot].map) {
        const volatile uint32_t *p = (const volatile uint32_t *)fFlip[slot].map->getVirtualAddress();
        const uint64_t words = fFlip[slot].map->getLength() / 4;
        for (unsigned i = 0; i < 64; i++) {
            const uint32_t w = p[(words * (2 * i + 1)) / 128];
            if (!i) first = w;
            if (i == 32) mid = w;
            last = w;
            if (w) nonzero++;
            if (w != first) distinct++;
        }
    }
    VFBLOG("Latitude: Tile4 check surface 0x%x: pipe ISR 0x%x -> 0x%x, IIR 0x%x -> 0x%x (bit 31 = FIFO underrun); pages: %u of 64 samples non-zero, %u differ (0x%x 0x%x 0x%x); CTL 0x%x STRIDE 0x%x WM0 0x%x SURFLIVE 0x%x",
           surfaceId, isr0, isr1, iir0, iir1, nonzero, distinct, first, mid, last, *(const volatile uint32_t *)(regs + 0x70180 + fPlaneStep),
           *(const volatile uint32_t *)(regs + 0x70188 + fPlaneStep), *(const volatile uint32_t *)(regs + 0x70240 + fPlaneStep),
           *(const volatile uint32_t *)(regs + 0x701ac + fPlaneStep));
}

/*
 * v43: debug.nmxfb_tile4_test=1 puts 5 s of colour bars over a grey ramp, with a black grid every 64 pixels, on the
 * panel: written by the CPU in Tile4 (the layout the plugin's zero copy has the GPU write) and scanned out tiled; 2 shows
 * the same picture linear, for comparison. Straight bars and an unbroken grid mean the plane reads Tile4 as the GPU
 * writes it. The plane then goes back to what it showed; WindowServer's frames wait meanwhile.
 */
int NMXVGAFB::latitudeTileTest(int mode)
{
    if (!fFlipLock || !fRegsMap || !fPteMap || fStopping) return ENXIO;
    const bool tile4 = mode == 1;
    const uint32_t w = fWidth, h = fHeight, pitch = fRowBytes, unit = tile4 ? 128u : 64u;
    if (pitch % unit || pitch < 4 * w) return EINVAL;
    const uint64_t rows = tile4 ? ((h + 31u) & ~31u) : h;
    const uint64_t bytes = ((uint64_t)pitch * rows + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (bytes > fSlotBytes - (2ull << 20)) return EFBIG;
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut, bytes,
                                                                                     0x0000003FFFFFF000ull);
    if (!buf) return ENOMEM;
    if (buf->prepare() != kIOReturnSuccess) { buf->release(); return ENOMEM; }
    uint8_t *p = (uint8_t *)buf->getBytesNoCopy();
    static const uint32_t bars[8] = { 0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x808080 };
    const uint32_t tilesPerRow = pitch / 128;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint32_t c = bars[(x * 8) / w];
            if (y >= h / 2) { const uint32_t g = (x * 255) / w; c = (g << 16) | (g << 8) | g; }
            if (!(x & 63) || !(y & 63)) c = 0;
            size_t off = (size_t)y * pitch + (size_t)x * 4;
            if (tile4) {
                const uint32_t xb = x * 4, tx = xb & 127, ty = y & 31;
                off = ((size_t)(y >> 5) * tilesPerRow + (xb >> 7)) * 4096 +
                      (((ty >> 3) << 10) | ((tx >> 6) << 9) | (((ty >> 2) & 1) << 8) | (((tx >> 4) & 3) << 6) | ((ty & 3) << 4) | (tx & 15));
            }
            *(uint32_t *)(p + off) = c;
        }
    latitudeFlushLines(p, bytes);
    IOLockLock(fFlipLock);
    const int prev = fFlipCur;
    const int slot = prev < 0 ? 0 : (prev + 1) % (int)kFlipSlots;   // never the one on the panel
    FlipSlot &s = fFlip[slot];
    latitudeDropSlot(s);
    volatile uint64_t *pte = (volatile uint64_t *)fPteMap->getVirtualAddress() + (uint64_t)slot * (fSlotBytes >> 12);
    int err = 0;
    for (uint64_t off = 0; !err && off < bytes; ) {
        IOByteCount len = 0;
        const addr64_t pa = buf->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
        if (!pa || (pa & 0xfff) || len < PAGE_SIZE || pa >= (1ull << 46)) { err = EFAULT; break; }
        for (IOByteCount o = 0; o + PAGE_SIZE <= len && off < bytes; o += PAGE_SIZE, off += PAGE_SIZE)
            pte[off >> 12] = (pa + o) | 1ull | (1ull << 53);
    }
    uint32_t isr = 0, ctl = 0, live = 0, dptGgtt = 0;
    IOBufferMemoryDescriptor *dpt = (!err && tile4) ? latitudeDpt(buf, bytes, pitch, slot, &dptGgtt) : nullptr;
    if (tile4 && !dpt && !err) err = ENOMEM;
    if (!err) {
        (void)pte[(bytes >> 12) - 1];
        if (tile4 && !fTileWm) latitudeTileWatermarks();
        const uint32_t surf = tile4 ? dptGgtt : (uint32_t)(fWin + (uint64_t)slot * fSlotBytes);
        if (latitudePlaneTo((fGopSurf & 0xfffu) | surf, (fGopStride & ~0x7ffu) | (pitch / unit), tile4)) {
            IOSleep(5000);
            volatile uint8_t *regs = (volatile uint8_t *)fRegsMap->getVirtualAddress();
            isr = *(const volatile uint32_t *)(regs + 0x44400 + 0x10u * (fPlaneStep / 0x1000u));
            ctl = *(const volatile uint32_t *)(regs + 0x70180 + fPlaneStep);
            live = *(const volatile uint32_t *)(regs + 0x701ac + fPlaneStep);
        } else err = ETIMEDOUT;
        // back to what the panel showed
        bool back;
        if (prev >= 0) {
            const bool t4 = fFlip[prev].tile4;
            back = latitudePlaneTo((fGopSurf & 0xfffu) | (t4 && fFlip[prev].dpt ? fFlip[prev].dptGgtt : (uint32_t)(fWin + (uint64_t)prev * fSlotBytes)),
                                   (fGopStride & ~0x7ffu) | (fFlip[prev].pitch / (t4 ? 128u : 64u)), t4);
        } else back = latitudePlaneTo(fGopSurf, fGopStride);
        if (!back) VFBLOG("Latitude: Tile4 test: the plane did not go back to %d", prev);
    }
    IOLockUnlock(fFlipLock);
    if (dpt) { dpt->complete(); dpt->release(); }
    buf->complete();
    buf->release();
    VFBLOG("Latitude: %s test pattern (%ux%u pitch %u) on the panel for 5 s: %d; pipe ISR 0x%x CTL 0x%x SURFLIVE 0x%x",
           tile4 ? "Tile4" : "linear", w, h, pitch, err, isr, ctl, live);
    return err;
}
static int nmxTile4TestSysctl SYSCTL_HANDLER_ARGS
{
    int v = 0;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v != 1 && v != 2) return EINVAL;
    NMXVGAFB *f = gLatInst;
    return f ? f->latitudeTileTest(v) : ENXIO;
}
SYSCTL_PROC(_debug, OID_AUTO, nmxfb_tile4_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, nmxTile4TestSysctl, "I",
            "MateBook panel: 1 = 5 s of a Tile4 test picture (colour bars, grey ramp, 64-pixel grid), 2 = the same linear");

IOReturn NMXVGAFB::latitudeFlip(NMXScanoutSurface *r)
{
    if (!gLatFlip || !fFlipLock || fStopping) return kIOReturnNotReady;
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, (OSObject *)r->md);
    // v41: a Tile4 surface spans whole 32-row tiles, and its stride is counted in 128-byte tiles
    const bool tile4 = (r->flags & NMX_SCANOUT_TILE4) != 0;
    const uint32_t unit = tile4 ? 128u : 64u, rows = tile4 ? ((r->height + 31u) & ~31u) : r->height;
    const uint64_t bytes = ((uint64_t)r->pitch * rows + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    // linear planes take a stride in 64-byte units; Night Shift and calibration LUTs exist only in NMXAccel's copy
    bool gamma = false;
    if (fGammaLock) { IOLockLock(fGammaLock); gamma = fGamma.active && !fGammaHw; IOLockUnlock(fGammaLock); }
    if (!md || r->format != 0x42475241u || r->width != fWidth || r->height != fHeight || r->pitch < 4 * r->width ||
        (r->pitch % unit) || r->pitch / unit > 0x7ff || bytes > fSlotBytes - (2ull << 20) || md->getLength() < bytes || gamma) {
        OSAddAtomic64(1, &gLatFlipRefused);
        return kIOReturnUnsupported;
    }
    const uint64_t t0 = mach_absolute_time();
    IOLockLock(fFlipLock);
    int hit = -1, victim = -1;
    for (int i = 0; i < (int)kFlipSlots; i++) {
        const FlipSlot &s = fFlip[i];
        if (s.md == md && s.surfaceId == r->surfaceId && s.pitch == r->pitch) { hit = i; break; }
        if (i == fFlipCur || i == fFlipPrevSlot) continue;    // never the one on the panel (v92: or still on it)
        if (victim < 0 || !s.md || (fFlip[victim].md && s.lastUse < fFlip[victim].lastUse)) victim = i;
    }
    IOReturn ret = kIOReturnSuccess;
    bool filled = false;
    if (hit < 0 && victim >= 0) {
        FlipSlot &s = fFlip[victim];
        latitudeDropSlot(s);
        // the surface's pages, wired while it holds the slot, become the slot's GGTT entries (uncached, PAT 2,
        // as i915 maps display buffers)
        bool ok = md->prepare() == kIOReturnSuccess;
        const bool prepared = ok;
        volatile uint64_t *pte = (volatile uint64_t *)fPteMap->getVirtualAddress() + (uint64_t)victim * (fSlotBytes >> 12);
        for (uint64_t off = 0; ok && off < bytes; ) {
            IOByteCount len = 0;
            const addr64_t pa = md->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
            if (!pa || (pa & 0xfff) || len < PAGE_SIZE || pa >= (1ull << 46)) { ok = false; break; }
            for (IOByteCount o = 0; o + PAGE_SIZE <= len && off < bytes; o += PAGE_SIZE, off += PAGE_SIZE)
                pte[off >> 12] = (pa + o) | 1ull | (1ull << 53);
        }
        IOMemoryMap *map = ok ? md->map(kIOMapReadOnly) : nullptr;   // for the cache write-back before each flip
        if (ok && !map) ok = false;
        if (ok) {
            (void)pte[(bytes >> 12) - 1];                       // the writes are posted: read one back
            md->retain();
            s = { md, map, r->surfaceId, r->pitch, 0, false };
            hit = victim; filled = true;
            OSAddAtomic64(1, &gLatFlipFills);
        } else {
            if (prepared) md->complete();
            OSAddAtomic64(1, &gLatFlipRefused);
            ret = kIOReturnUnsupported;
        }
    } else if (hit < 0) ret = kIOReturnNoResources;
    // also for the surface already on the panel: WindowServer drew this frame into it in place
    if (hit >= 0 && fFlip[hit].map && (gLatFlipFlush == 1 || (gLatFlipFlush == 2 && (filled || !tile4)))) {
        const uint64_t f0 = mach_absolute_time();
        latitudeFlushLines((const volatile uint8_t *)fFlip[hit].map->getVirtualAddress(), bytes);
        uint64_t fns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - f0, &fns);
        OSAddAtomic64((SInt64)(fns / 1000), &gLatFlipFlushUs);
    }
    if (hit >= 0 && tile4 && !fFlip[hit].dpt) {
        fFlip[hit].dpt = latitudeDpt(fFlip[hit].md, bytes, r->pitch, hit, &fFlip[hit].dptGgtt);
        if (!fFlip[hit].dpt) { OSAddAtomic64(1, &gLatFlipRefused); IOLockUnlock(fFlipLock); return kIOReturnUnsupported; }
    }
    if (hit >= 0 && tile4 && !fTileWm) latitudeTileWatermarks();
    if (hit >= 0 && (hit != fFlipCur || fFlip[hit].tile4 != tile4)) {
        // a tiled plane reads its surface through a DPT: PLANE_SURF is the DPT's GGTT address (v44)
        const uint32_t surf = tile4 ? fFlip[hit].dptGgtt : (uint32_t)(fWin + (uint64_t)hit * fSlotBytes);
        const int was = fFlipCur;
        const bool early = gLatFlipEarly == 1;
        if (latitudePlaneTo((fGopSurf & 0xfffu) | surf, (fGopStride & ~0x7ffu) | (r->pitch / unit), tile4, early)) {
            if (early && was != hit) fFlipPrevSlot = was;     // scanned out until this flip latches
            fFlipCur = hit; fFlip[hit].tile4 = tile4;
            static SInt32 tileLogs;
            if (tile4 && tileLogs < 4) { tileLogs++; VFBLOG("Latitude: surface 0x%x on the panel in Tile4 (stride %u tiles)", r->surfaceId, r->pitch / 128); }
            static SInt64 tileFlips;
            if (tile4) { const SInt64 k = ++tileFlips;
                if (k <= 3 || k == 30 || k == 300 || k == 3000 || k == 30000) latitudeTileCheck(hit, r->surfaceId); }
            OSAddAtomic64(1, &gLatFlips);
        } else {
            // a plane that does not latch: back to the firmware buffer, and copies from now on
            gLatFlip = 0;
            OSAddAtomic64(1, &gLatFlipTimeouts);
            const bool home = latitudePlaneTo(fGopSurf, fGopStride);
            if (home) fFlipCur = -1;
            VFBLOG("Latitude: plane flip to GGTT 0x%x did not latch in 50 ms (live 0x%x); flips off, firmware plane %s",
                   surf, *(const volatile uint32_t *)((volatile uint8_t *)fRegsMap->getVirtualAddress() + 0x701ac + fPlaneStep),
                   home ? "restored" : "NOT restored");
            ret = kIOReturnTimeout;
        }
    }
    if (hit >= 0) fFlip[hit].lastUse = t0;
    IOLockUnlock(fFlipLock);
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    r->ns = ns;
    if (ret == kIOReturnSuccess && gLatFlips <= 3 && fSwitchLogs < 8) {
        fSwitchLogs++;
        VFBLOG("Latitude: surface 0x%x %ux%u pitch %u on the panel by plane flip in %llu us", r->surfaceId, r->width,
               r->height, r->pitch, ns / 1000);
    }
    return ret;
}
#endif

#include "latitude_gpu_identity_kernel.inc"

bool NMXVGAFB::start(IOService *provider)
{
#ifdef LATITUDE_MTL_PANEL
    fGammaLock=IOLockAlloc();if(!fGammaLock)return false;latitudeGammaIdentity(&fGamma);
    setProperty("LatitudeGammaBackend","CPU scanout LUT; identity uses bulk copy");
    setProperty(kIOFBGammaWidthKey,16ull,32);setProperty(kIOFBGammaCountKey,256ull,32);
#endif
    // the mode the firmware lit (GOP): base, size and pitch of the linear framebuffer
    VFBLOG("start: reading the firmware framebuffer");
    PE_Video v;
    bzero(&v, sizeof(v));
    IOPlatformExpert *pe = getPlatform();
    if (!pe || pe->getConsoleInfo(&v) != kIOReturnSuccess || !v.v_baseAddr || v.v_depth != 32 ||
        v.v_width < 640 || v.v_height < 480 || v.v_rowBytes < v.v_width * 4) {
        VFBLOG("no usable firmware framebuffer (base 0x%lx %lux%lu depth %lu pitch %lu) - leaving the display to IONDRV",
               (unsigned long)v.v_baseAddr, (unsigned long)v.v_width, (unsigned long)v.v_height,
               (unsigned long)v.v_depth, (unsigned long)v.v_rowBytes);
        return false;
    }
#ifdef LATITUDE_MTL_PANEL
    if(v.v_baseAddr&0xfff){VFBLOG("Latitude: GOP base is not page aligned; declining");return false;}
#endif
    fBase = (IOPhysicalAddress)(v.v_baseAddr & ~0xFFFul);
    fWidth = (uint32_t)v.v_width; fHeight = (uint32_t)v.v_height; fRowBytes = (uint32_t)v.v_rowBytes;
    {
        uint32_t hz = 0;
        if (PE_parse_boot_argn("nmxvgafb_hz", &hz, sizeof hz) && hz >= 30 && hz <= 240) { fHz = hz; fHzForced = true; }
    }
    // the framebuffer must lie in one of the device's memory BARs, or it is not this device's
#ifdef LATITUDE_MTL_PANEL
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice,provider->getProvider());
    if (!pci) return false;
#else
    IOPCIDevice *pci = (IOPCIDevice *)provider;
#endif
#ifdef LATITUDE_MTL_PANEL
    for(unsigned attempt=0;attempt<500&&pci->getProperty("nmxgpu-claimed")!=kOSBooleanTrue;attempt++)IOSleep(10);
    if(pci->getProperty("nmxgpu-claimed")!=kOSBooleanTrue){VFBLOG("Latitude: render driver not ready after 5 seconds; declining");return false;}
    if (!adoptLatitudePanel(pci)) return false;
    latitudeFlipInit(pci);
#endif
#ifdef LATITUDE_MTL_PANEL
    bool inBar = fPanelMemoryValidated;
#else
    bool inBar = false;
#endif
    for (UInt32 i = 0; i < pci->getDeviceMemoryCount() && !inBar; i++) {
        IODeviceMemory *m = pci->getDeviceMemoryWithIndex(i);
        if (m && fBase >= m->getPhysicalAddress() &&
            fBase + (uint64_t)fRowBytes * fHeight <= m->getPhysicalAddress() + m->getLength()) inBar = true;
    }
    if (!inBar) { VFBLOG("firmware framebuffer 0x%llx is not in this device's BARs", (unsigned long long)fBase); return false; }
    // The firmware framebuffer (IONDRVFramebuffer, from the system kernel collection) must be gone before this one
    // starts: with both on one device the kernel froze (console and serial stopped at "IOG flags"), or panicked in a
    // power-change callout. Both are in the IOFramebuffer match category, which this driver now holds, so one that has
    // not attached by now never will: no waiting (the 10 s wait it once had held WindowServer's start for nothing).
    IOService *ndrv = nullptr;
    if (OSIterator *it = pci->getClientIterator()) {
        while (OSObject *o = it->getNextObject()) {
            IOService *c = OSDynamicCast(IOService, o);
            if (c && c != this && c->metaCast("IOFramebuffer") && !c->isInactive()) { ndrv = c; ndrv->retain(); break; }
        }
        it->release();
    }
    if (ndrv) {
#ifdef LATITUDE_MTL_PANEL
        VFBLOG("Latitude: existing framebuffer %s is active; declining takeover", ndrv->getName());
        ndrv->release(); return false;
#endif
        VFBLOG("start: terminating %s (%s) on this device", ndrv->getName(), ndrv->getMetaClass()->getClassName());
        bool ok = ndrv->terminate(kIOServiceRequired | kIOServiceSynchronous);
        VFBLOG("start: terminate %s", ok ? "done" : "FAILED - declining");
        ndrv->release();
        if (!ok) return false;
    }
    pci->setMemoryEnable(true);
    {
        int off = 0;
#ifdef LATITUDE_MTL_PANEL
        off = 1;
#endif
        if (off || PE_parse_boot_argn("-nmxvgafbnovirtio", &off, sizeof(off))) VFBLOG("start: virtio-gpu off (-nmxvgafbnovirtio)");
        else if (!startVirtio(pci, fBase)) VFBLOG("start: no virtio-gpu scan-out - the VGA BAR stays the scan-out");
    }
    setTiming();
    fAdvW = fWidth; fAdvH = fHeight;
    VFBLOG("start: %ux%u pitch %u at 0x%llx, %u.%03u Hz, calling IOFramebuffer::start", fWidth, fHeight, fRowBytes,
           (unsigned long long)fBase, fRefreshMHz / 1000, fRefreshMHz % 1000);
#ifdef LATITUDE_MTL_PANEL
    if(fBacklight){
        if(fBacklight->attach(this)){fBacklight->registerService(kIOServiceSynchronous);setProperty(kIODisplayHasBacklightKey,kOSBooleanTrue);}
        else {fBacklight->disable();OSSafeReleaseNULL(fBacklight);}
    }
#endif
    if (!IOFramebuffer::start(provider)) { VFBLOG("start: IOFramebuffer::start failed"); return false; }
    VFBLOG("start: IOFramebuffer::start returned");
    if (fVirtioOn) {
        fSurfMap = fScanBuf->map();         // ordinary cached RAM: the host reads it through the dmabuf
        // a display surface of the largest mode: its height padded (2880x1800 asks for 1808 rows), page-rounded
        nmxVramReserve((fScanCap + fScanCap / 64 + PAGE_SIZE - 1) & ~(unsigned long long)(PAGE_SIZE - 1));
    } else if (IODeviceMemory *sm = IODeviceMemory::withRange(fBase, (IOPhysicalLength)fRowBytes * fHeight)) {
        fSurfMap = sm->map(kIOMapWriteCombineCache); sm->release();
#ifdef LATITUDE_MTL_PANEL
        // The MateBook's display surfaces (2880x1920, 22.1 MB each) came from on-demand contiguous allocations: after
        // many windows the kernel had 5 GB wired and no 22 MB run left, retried the search several times a second
        // (vm_page_find_contiguous over all of RAM) and every display-pipe transaction failed - the picture froze.
        // Reserve the slots now, while memory is still unfragmented, as the virtio path does.
        const unsigned long long one = (unsigned long long)fRowBytes * fHeight;
        nmxVramReserve((one + one / 64 + PAGE_SIZE - 1) & ~(unsigned long long)(PAGE_SIZE - 1));
#endif
    }
    if (fSurfMap) {
        // head 0 of the GPU's accelerator (NMXAccel watches for this class)
        setProperty("IOFBDependentID", 0x4E4D58560000001ull, 64);
        setProperty("IOFBDependentIndex", 0ull, 32);
        // what WindowServer may place its flip surfaces in (NVRMFB reports its VRAM here); system memory backs them
#ifndef LATITUDE_MTL_PANEL
        setProperty("IOFBMemorySize", (unsigned long long)(1ull << 30), 64);
#endif
    } else VFBLOG("the framebuffer would not map write-combined: no accelerated frames for it");
    setProperty("built-in", kOSBooleanTrue);
    // the timing AGDC link-config answers read (NMXAGDC, from NVRMAGDC: NVRMFB publishes the same record); the same
    // numbers as getTimingInfoForDisplayMode: pixel clock in Hz, refresh in mHz, sync polarity positive
    publishTiming();
    if (fVirtioOn && (fHotplug = thread_call_allocate(hotplugFire, this)))
        fVirtio.setDisplayEventHandler(displayEvent, this);
    fWsaaKick = thread_call_allocate(wsaaKickFire, this);
    if (fVirtioOn && OSCompareAndSwapPtr(nullptr, this, (void * volatile *)&gVtInst)) {
        sysctl_register_oid(&sysctl__debug_nmxfb_vtiming);
        sysctl_register_oid(&sysctl__debug_nmxfb_vtrace);
        sysctl_register_oid(&sysctl__debug_nmxfb_vbl_lead_us);
        sysctl_register_oid(&sysctl__debug_nmxfb_vbl_stepped);
        sysctl_register_oid(&sysctl__debug_nmxfb_shot);
    }
    nanoseconds_to_absolutetime(fFrameNs, &fPeriodAbs);
    fVblLock = IOLockAlloc();
    if (fVblLock && kernel_thread_start(&NMXVGAFB::vblThreadMain, this, &fVblThread) == KERN_SUCCESS) {
        fVblTimer = true;
        // a display refresh: about 50 us of work each period, due within 1 ms
        uint64_t comp, cons; nanoseconds_to_absolutetime(50000, &comp); nanoseconds_to_absolutetime(1000000, &cons);
        thread_time_constraint_policy_data_t tc = { (uint32_t)fPeriodAbs, (uint32_t)comp, (uint32_t)cons, TRUE };
        kern_return_t pr = thread_policy_set(fVblThread, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&tc,
                                             THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        if (pr != KERN_SUCCESS) VFBLOG("VBL thread: time-constraint policy refused (0x%x)", pr);
        uint64_t d; clock_interval_to_deadline((uint32_t)(fFrameNs / 1000), kMicrosecondScale, &d);
        fVblNext = d; vblArm(d);
    }
    // No registerPowerDriver here (NMIntelFB has one): IOFramebuffer::start sets up power management with its own
    // power states, and a second registration with two states panicked in a power-change callout (read at 0x120).
    VFBLOG("%ux%u pitch %u at 0x%llx adopted from the firmware, %u Hz%s", fWidth, fHeight, fRowBytes,
           (unsigned long long)fBase, fHz, fVblTimer ? " (VBL thread, time-constraint, stepped wait)" : ", NO VBL TIMER");
    if (fSurfMap && (fHoldCap = thread_call_allocate(holdCapFire, this))) {
        fHolding = 1; adjustBusy(1);
        uint64_t d; clock_interval_to_deadline(kHoldCapSec, kSecondScale, &d);
        thread_call_enter_delayed(fHoldCap, d);
        VFBLOG("display hold: the registry stays busy until the accelerator arms this head (%u s at most)", kHoldCapSec);
        // IOFramebuffer::start registered this framebuffer, and NMXAccel arms on that publication: its nmxDisplayReady
        // can come before the hold above (measured: 13 ms earlier), and the hold then lasted the whole cap
        if (fAccel) releaseHold("the accelerator armed this head before the hold");
    }
#ifdef LATITUDE_MTL_PANEL
    if (const OSSymbol *fn=OSSymbol::withCStringNoCopy("latitudePanelFramebufferReady")) {
        provider->callPlatformFunction(fn,false,this,nullptr,nullptr,nullptr);fn->release();
    }
    // before WindowServer starts: IOGraphics may hold a spin lock around setCursorImage, this waits for vblanks
    if (gLatHwCursor && fLcAvailable && latitudeCursorArm()) gLatHwCursor = 0;
    sysctl_register_oid(&sysctl__debug_nmxfb_flip);         sysctl_register_oid(&sysctl__debug_nmxfb_flip_count);
    sysctl_register_oid(&sysctl__debug_nmxfb_flip_fills);   sysctl_register_oid(&sysctl__debug_nmxfb_flip_refused);
    sysctl_register_oid(&sysctl__debug_nmxfb_flip_timeouts); sysctl_register_oid(&sysctl__debug_nmxfb_flip_wait_us);
    sysctl_register_oid(&sysctl__debug_nmxfb_flip_flush);   sysctl_register_oid(&sysctl__debug_nmxfb_flip_flush_us);
    sysctl_register_oid(&sysctl__debug_nmxfb_flip_early);   sysctl_register_oid(&sysctl__debug_nmxfb_flip_early_count);
    sysctl_register_oid(&sysctl__debug_nmxfb_hw_gamma);     sysctl_register_oid(&sysctl__debug_nmxfb_hw_gamma_loads);
    gLatInst = this;
    sysctl_register_oid(&sysctl__debug_nmxfb_vbl_sync);     sysctl_register_oid(&sysctl__debug_nmxfb_vbl_syncs);
    sysctl_register_oid(&sysctl__debug_nmxfb_vbl_ago_us);
    if (!fVirtioOn) { sysctl_register_oid(&sysctl__debug_nmxfb_vbl_lead_us); sysctl_register_oid(&sysctl__debug_nmxfb_vbl_stepped);
                      sysctl_register_oid(&sysctl__debug_nmxfb_vbl_half); }
    sysctl_register_oid(&sysctl__debug_nmxfb_hwcursor);     sysctl_register_oid(&sysctl__debug_nmxfb_hwcursor_images);
    sysctl_register_oid(&sysctl__debug_nmxfb_hwcursor_refused);
    sysctl_register_oid(&sysctl__debug_nmxfb_tile4_test);
#endif
    return true;
}

void NMXVGAFB::stop(IOService *provider)
{
    fStopping = true;
#ifdef LATITUDE_MTL_PANEL
    if(fBacklight){fBacklight->disable();fBacklight->detach(this);OSSafeReleaseNULL(fBacklight);}
    sysctl_unregister_oid(&sysctl__debug_nmxfb_flip);         sysctl_unregister_oid(&sysctl__debug_nmxfb_flip_count);
    sysctl_unregister_oid(&sysctl__debug_nmxfb_flip_fills);   sysctl_unregister_oid(&sysctl__debug_nmxfb_flip_refused);
    sysctl_unregister_oid(&sysctl__debug_nmxfb_flip_timeouts); sysctl_unregister_oid(&sysctl__debug_nmxfb_flip_wait_us);
    sysctl_unregister_oid(&sysctl__debug_nmxfb_flip_flush);   sysctl_unregister_oid(&sysctl__debug_nmxfb_flip_flush_us);
    sysctl_unregister_oid(&sysctl__debug_nmxfb_flip_early);   sysctl_unregister_oid(&sysctl__debug_nmxfb_flip_early_count);
    sysctl_unregister_oid(&sysctl__debug_nmxfb_hw_gamma);     sysctl_unregister_oid(&sysctl__debug_nmxfb_hw_gamma_loads);
    sysctl_unregister_oid(&sysctl__debug_nmxfb_hwcursor);     sysctl_unregister_oid(&sysctl__debug_nmxfb_hwcursor_images);
    sysctl_unregister_oid(&sysctl__debug_nmxfb_hwcursor_refused);
    sysctl_unregister_oid(&sysctl__debug_nmxfb_tile4_test);
    sysctl_unregister_oid(&sysctl__debug_nmxfb_vbl_sync);   sysctl_unregister_oid(&sysctl__debug_nmxfb_vbl_syncs);
    sysctl_unregister_oid(&sysctl__debug_nmxfb_vbl_ago_us);
    if (!fVirtioOn) { sysctl_unregister_oid(&sysctl__debug_nmxfb_vbl_lead_us); sysctl_unregister_oid(&sysctl__debug_nmxfb_vbl_stepped);
                      sysctl_unregister_oid(&sysctl__debug_nmxfb_vbl_half); }
    gLatInst = nullptr;
    latitudeFlipFini();
#endif
    if (OSCompareAndSwapPtr(this, nullptr, (void * volatile *)&gVtInst)) {
        sysctl_unregister_oid(&sysctl__debug_nmxfb_vtiming);
        sysctl_unregister_oid(&sysctl__debug_nmxfb_vtrace);
        sysctl_unregister_oid(&sysctl__debug_nmxfb_vbl_lead_us);
        sysctl_unregister_oid(&sysctl__debug_nmxfb_vbl_stepped);
        sysctl_unregister_oid(&sysctl__debug_nmxfb_shot);
    }
    if (fHoldCap) { thread_call_cancel(fHoldCap); while (!thread_call_free(fHoldCap)) { thread_call_cancel(fHoldCap); IOSleep(5); } fHoldCap = nullptr; }
    fVirtio.setDisplayEventHandler(nullptr, nullptr);
    if (fHotplug) { thread_call_cancel(fHotplug); while (!thread_call_free(fHotplug)) { thread_call_cancel(fHotplug); IOSleep(5); } fHotplug = nullptr; }
    if (fWsaaKick) { thread_call_cancel(fWsaaKick); while (!thread_call_free(fWsaaKick)) { thread_call_cancel(fWsaaKick); IOSleep(5); } fWsaaKick = nullptr; }
    releaseHold("stopping");
    OSSafeReleaseNULL(fAccel);
    if (fVblThread) {
        IOLockLock(fVblLock);
        thread_wakeup((event_t)&fVblNext);
        while (!fVblThreadDone) IOLockSleep(fVblLock, (void *)&fVblThreadDone, THREAD_UNINT);
        IOLockUnlock(fVblLock);
        thread_deallocate(fVblThread);
        fVblThread = nullptr; fVblTimer = false;
    }
    if (fVblLock) { IOLockFree(fVblLock); fVblLock = nullptr; }
    OSSafeReleaseNULL(fSurfMap);
    // QEMU back in VGA mode (the firmware's framebuffer) before the blobs' memory goes
    fVirtioOn = false;
    if (fVirtio.ready()) fVirtio.reset();
    for (auto &b : fSurf) if (b.md) { b.md->complete(); b.md->release(); b = {}; }
    OSSafeReleaseNULL(fScanBuf);
    fCursorOn = false;
    OSSafeReleaseNULL(fCursorBuf);
    if (fScanLock) { IOLockFree(fScanLock); fScanLock = nullptr; }
    IOFramebuffer::stop(provider);
}

/*
 * The scan-out moves from the VGA BAR into guest RAM: a physically contiguous buffer the size of the firmware's mode
 * (the same pitch, so nothing else changes), given to the host as a blob resource and shown on scanout 0. The VGA
 * contents are copied over first, so the switch is invisible. fBase becomes the buffer's address: the aperture,
 * IOFBMemorySize users and NMXAccel's "live scanout" all see the RAM. Any failure resets the device (VGA mode again).
 */
bool NMXVGAFB::startVirtio(IOPCIDevice *pci, IOPhysicalAddress vgaBase)
{
    if (!fVirtio.init(pci)) return false;
    uint32_t hw = 0, hh = 0; bool en = false;
    if (fVirtio.displayInfo(&hw, &hh, &en))
        VFBLOG("virtio-gpu: host scanout 0 is %ux%u (%s)", hw, hh, en ? "enabled" : "disabled");
    if (!fVirtio.hasBlob()) {
        VFBLOG("virtio-gpu: the device offers no blob resources (QEMU: virtio-vga blob=true, memfd guest RAM)");
        fVirtio.reset();
        return false;
    }
    if (fVirtio.edid(fEdid, sizeof fEdid, &fEdidLen))
        VFBLOG("virtio-gpu: EDID %u bytes, '%c%c%c' product 0x%04x", fEdidLen, '@' + ((fEdid[8] >> 2) & 31),
               '@' + (((fEdid[8] & 3) << 3) | (fEdid[9] >> 5)), '@' + (fEdid[9] & 31), fEdid[10] | fEdid[11] << 8);
    else fEdidLen = 0;
    // the mode is the host window's size: QEMU then shows the scan-out 1:1 (the firmware's mode was stretched)
    const uint32_t vgaW = fWidth, vgaH = fHeight, vgaPitch = fRowBytes;
    if (en && hw >= 1024 && hh >= 600 && hw <= 7680 && hh <= 4320) {
        fWidth = hw; fHeight = hh; fRowBytes = (hw * 4 + 63) & ~63u;
    } else VFBLOG("virtio-gpu: keeping the firmware's %ux%u", fWidth, fHeight);
    uint64_t bytes = (uint64_t)fRowBytes * fHeight;
    if (bytes < kScanCapPx * 4) bytes = kScanCapPx * 4;
    bytes = (bytes + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    fScanCap = bytes;
    fScanBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0x000000FFFFFFF000ull);
    if (!fScanBuf) { VFBLOG("virtio-gpu: no %llu bytes of contiguous memory for the scan-out", bytes); fVirtio.reset(); return false; }
    const uint64_t phys = fScanBuf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    bzero(fScanBuf->getBytesNoCopy(), bytes);
    if (fWidth != vgaW || fHeight != vgaH || fRowBytes != vgaPitch) {
        // a different mode: the firmware's picture doesn't fit, the scan-out starts black
    } else if (IODeviceMemory *vm = IODeviceMemory::withRange(vgaBase, (IOPhysicalLength)fRowBytes * fHeight)) {
        if (IOMemoryMap *m = vm->map(kIOMapReadOnly)) {
            memcpy(fScanBuf->getBytesNoCopy(), (const void *)m->getVirtualAddress(), (size_t)fRowBytes * fHeight);
            m->release();
        }
        vm->release();
    }
    if (!fVirtio.createBlob(fScanRes, phys, bytes) ||
        !fVirtio.setScanoutBlob(fScanRes, fWidth, fHeight, fRowBytes) ||
        !fVirtio.flush(fScanRes, 0, 0, fWidth, fHeight)) {
        VFBLOG("virtio-gpu: the blob scan-out was refused - back to VGA");
        fVirtio.reset();
        OSSafeReleaseNULL(fScanBuf);
        return false;
    }
    fBase = (IOPhysicalAddress)phys;
    startCursor();
    fScanLock = IOLockAlloc();
    fCurRes = fScanRes; fCurW = fWidth; fCurH = fHeight;
    fVirtioOn = true;
    setProperty("NMXVirtioScanout", true);
    VFBLOG("virtio-gpu: scan-out is a %ux%u blob in guest RAM at 0x%llx (was VGA 0x%llx)", fWidth, fHeight,
           (unsigned long long)phys, (unsigned long long)vgaBase);
    return true;
}

/*
 * "VRAM" for NMXAccel's video resources (WindowServer's display surfaces): IOAcceleratorFamily2 wires each one into
 * video memory before a display-pipe transaction may present it, and NMXAccel asks the head's framebuffer for that
 * memory, as NVRMFB grants BAR1 VRAM. A VM display has no VRAM; physically contiguous system memory stands in (the
 * resource's aperture descriptor is a single physical range, and the pipe copies from the kernel address).
 * WindowServer reallocates its display surfaces on every mode change, and after an hour or two guest RAM no longer
 * has 20 MB contiguous runs (a fullscreen QEMU window then left the display black: every allocation refused, every
 * display-pipe transaction failed). So the framebuffer reserves slots for them at start, like a GPU's VRAM; only a
 * surface larger than a slot, or one more than the slots hold, is allocated on demand.
 */
static constexpr unsigned long long kVramBudget = 512ull << 20;
static volatile SInt64 gVramUsed = 0;
static volatile SInt64 gVramCookie = 0;
static unsigned gVramLogs = 0;
// WindowServer's three display surfaces, and the extra ones it asks for with many windows open: at five live surfaces
// the next on-demand 22 MB run was not there, every transaction failed to wire it and the picture froze (v18)
static constexpr unsigned kVramSlots = 8;
static IOBufferMemoryDescriptor *gVramSlot[kVramSlots];
static volatile UInt32 gVramSlotBusy = 0;            // bit per slot
static unsigned long long gVramSlotBytes = 0;
static IOLock *gVramLock = nullptr;

// These buffers are exported as raw physical spans, not IOMMU DMA addresses.
// PhysicallyContiguous alone permits scattered host pages with a mapper.
static const IOOptionBits kNmxRawPhysicalOptions = kIODirectionInOut |
    kIOMemoryKernelUserShared | kIOMemoryPhysicallyContiguous |
    kIOMemoryHostPhysicallyContiguous | kIOMemoryMapperNone;
static void nmxVramReleaseBuffer(IOBufferMemoryDescriptor *b)
{
    if (gVramLock) {
        IOLockLock(gVramLock);
        for (unsigned i=0;i<kVramSlots;i++)
            if (gVramSlot[i]==b) gVramSlotBusy &= ~(1u<<i);
        IOLockUnlock(gVramLock);
    }
    b->release();
}



static void nmxVramReserve(unsigned long long slotBytes)
{
    if (!gVramLock && !(gVramLock = IOLockAlloc())) return;
    IOLockLock(gVramLock);
    if (!gVramSlotBytes) {
        unsigned n = 0;
        for (; n < kVramSlots; n++)
            if (!(gVramSlot[n] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                      kNmxRawPhysicalOptions, slotBytes, 0x000000FFFFFFF000ull))) break;
        if (n) gVramSlotBytes = slotBytes;
        for (unsigned i = n; i < kVramSlots; i++) gVramSlotBusy |= 1u << i;
        VFBLOG("VRAM: %u of %u slots of %llu bytes reserved", n, kVramSlots, slotBytes);
    }
    IOLockUnlock(gVramLock);
}

static IOReturn nmxVramAlloc(NVRMVramRequest *r)
{
    if (!r->size || r->size > kVramBudget) return kIOReturnBadArgument;
    const unsigned long long want = (r->size + PAGE_SIZE - 1) & ~(unsigned long long)(PAGE_SIZE - 1);
    if (!want) return kIOReturnBadArgument;
    if ((unsigned long long)OSAddAtomic64((SInt64)want, &gVramUsed) + want > kVramBudget) {
        OSAddAtomic64(-(SInt64)want, &gVramUsed);
        VFBLOG("nvAllocVram(%llu): REFUSED, budget of %llu bytes spent", want, kVramBudget);
        return kIOReturnNoSpace;
    }
    IOBufferMemoryDescriptor *b = nullptr;
    if (gVramLock && want <= gVramSlotBytes) {
        IOLockLock(gVramLock);
        for (unsigned i = 0; i < kVramSlots && !b; i++)
            if (!(gVramSlotBusy & (1u << i))) { gVramSlotBusy |= 1u << i; b = gVramSlot[i]; b->retain(); }
        IOLockUnlock(gVramLock);
    }
    // A failed search for a contiguous run scans all of RAM (and garbage-collects zones); WindowServer retries at
    // once, several times a second. Refuse without searching for a second after a failure.
    static volatile uint64_t gVramNoRunUntil = 0;
    if (!b) {
        uint64_t now = mach_absolute_time();
        if (now < gVramNoRunUntil) {
            OSAddAtomic64(-(SInt64)want, &gVramUsed);
            return kIOReturnNoMemory;
        }
        b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kNmxRawPhysicalOptions, want, 0x000000FFFFFFF000ull);
        if (!b) {
            uint64_t second = 0;
            nanoseconds_to_absolutetime(1000000000ull, &second);
            gVramNoRunUntil = mach_absolute_time() + second;
        }
    }
    if (!b) {
        OSAddAtomic64(-(SInt64)want, &gVramUsed);
        VFBLOG("nvAllocVram(%llu): no contiguous system memory", want);
        return kIOReturnNoMemory;
    }
    IOByteCount span=0;
    const IOPhysicalAddress physical=b->getPhysicalSegment(0,&span,kIOMemoryMapperNone);
    if (!physical || span<want || b->getLength()<want || !b->getBytesNoCopy() ||
        physical>~(IOPhysicalAddress)0-(want-1)) {
        VFBLOG("nvAllocVram(%llu): refusing noncontiguous/invalid raw span phys 0x%llx length %llu",want,(uint64_t)physical,(uint64_t)span);
        nmxVramReleaseBuffer(b);
        OSAddAtomic64(-(SInt64)want,&gVramUsed);
        return kIOReturnNoMemory;
    }
    bzero(b->getBytesNoCopy(), want);
    r->handle = b; r->kva = b->getBytesNoCopy();
    r->phys = physical;
    r->actualSize = want;
    r->mappedTotal = (unsigned long long)gVramUsed;
    r->allocationCookie = (unsigned long long)OSAddAtomic64(1, &gVramCookie) + 1;
    if (gVramLogs < 16) { gVramLogs++;
        VFBLOG("nvAllocVram(%llu): verified host-physical phys 0x%llx span %llu kva %p [%llu of %llu]", want, r->phys, (unsigned long long)span, r->kva,
               r->mappedTotal, kVramBudget); }
    return kIOReturnSuccess;
}

static IOReturn nmxVramFree(NVRMVramRequest *r)
{
    IOBufferMemoryDescriptor *b = OSDynamicCast(IOBufferMemoryDescriptor, (OSObject *)r->handle);
    if (!b) return kIOReturnBadArgument;
    OSAddAtomic64(-(SInt64)(r->actualSize ? r->actualSize : b->getLength()), &gVramUsed);
    nmxVramReleaseBuffer(b);
    r->handle = nullptr; r->kva = nullptr; r->phys = 0; r->actualSize = 0; r->allocationCookie = 0;
    return kIOReturnSuccess;
}

// NMXAccel's display pipe asks its heads for their scan-out: a CPU mapping and no GPU address, so frames arrive by copy
IOReturn NMXVGAFB::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
#ifdef LATITUDE_MTL_PANEL
    if(fn && fn->isEqualTo("latitudeSetTransactionGamma")){
        auto gamma=(const LatitudeGamma *)p1;if(!gamma||gamma->version!=LATITUDE_GAMMA_VERSION||fStopping)return kIOReturnBadArgument;
        IOReturn result=latitudeSetGamma(3,256,8,(void *)gamma->rgb);
        if(result==kIOReturnSuccess)setProperty("LatitudeGammaSource","Display transaction");return result;
    }
    if(fn && fn->isEqualTo(LATITUDE_GAMMA_FUNCTION)){
        auto out=(LatitudeGamma *)p1;if(!out||out->version!=LATITUDE_GAMMA_VERSION||!fGammaLock||fStopping)return kIOReturnBadArgument;
        IOLockLock(fGammaLock);*out=fGamma;if(fGammaHw)out->active=0;IOLockUnlock(fGammaLock);return kIOReturnSuccess;
    }
#endif
    // NMXAccel armed this head (phase 1): remember it for open(), and let WindowServer go on
    if (fn && fn->isEqualTo("nmxDisplayReady")) {
        IOService *a = OSDynamicCast(IOService, (OSObject *)p1);
        if (!a) return kIOReturnBadArgument;
        if (!fAccel) { a->retain(); if (!OSCompareAndSwapPtr(nullptr, a, (void *volatile *)&fAccel)) a->release(); }
        releaseHold("the accelerator armed this head");
        return kIOReturnSuccess;
    }
    if (fn && (fn->isEqualTo(NVRM_VRAM_FN_ALLOC) || fn->isEqualTo(NVRM_VRAM_FN_FREE))) {
        NVRMVramRequest *r = (NVRMVramRequest *)p1;
        if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        return fn->isEqualTo(NVRM_VRAM_FN_ALLOC) ? nmxVramAlloc(r) : nmxVramFree(r);
    }
    if (fn && fn->isEqualTo(NMX_SCANOUT_FN_SURFACE)) {
        NMXScanoutSurface *r = (NMXScanoutSurface *)p1;
        if (!r || r->version != NMX_SCANOUT_ABI_VERSION) return kIOReturnBadArgument;
        return scanoutSurface(r);
    }
    if (fn && fn->isEqualTo(NMX_SCANOUT_FN_HOME)) return scanoutHome();
    if (fn && fn->isEqualTo(NVRM_VRAM_FN_SCANOUT)) {
        NVRMVramRequest *r = (NVRMVramRequest *)p1;
        if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        if (!fSurfMap) return kIOReturnNotReady;
        r->kva = (void *)fSurfMap->getVirtualAddress();
        // The address is real CPU-physical memory (the VM display's BAR), not another GPU's VRAM: reported, the
        // accelerator's display pipe gets a framebuffer resource over it (its "live scanout" path), which
        // WindowServer needs to set up page flipping. With phys 0 ("CPU-only, frames are copied") CoreDisplay
        // failed MPAccessSurfaceForDisplayDevice and WindowServer composited on the CPU.
        r->phys = fBase; r->actualSize = (unsigned long long)fRowBytes * fHeight;
        r->width = fWidth; r->height = fHeight; r->pitch = fRowBytes;
        return kIOReturnSuccess;
    }
    return IOFramebuffer::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

void NMXVGAFB::dropSurfBlob(SurfBlob &b)
{
    if (!b.md) return;
    fVirtio.unrefResource(b.res);
    b.md->complete(); b.md->release();
    b = {};
}

/*
 * The presented surface becomes the scan-out: its pages (prepared, so they stay put) as a blob, cached per surface.
 * The host reads the surface itself, so a later write into it (the Metal plugin copies a frame out after the GPU
 * signals) shows with the next VBL flush. Refused (and NMXAccel copies instead) without virtio, for a surface that
 * is not this mode's size and format, or when the host refuses the blob.
 */
IOReturn NMXVGAFB::scanoutSurface(NMXScanoutSurface *r)
{
#ifdef LATITUDE_MTL_PANEL
    if (!fVirtioOn) return latitudeFlip(r);
#endif
    if (!fVirtioOn || !fScanLock) return kIOReturnNotReady;
    if (r->flags & NMX_SCANOUT_TILE4) return kIOReturnUnsupported;
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, (OSObject *)r->md);
    if (!md || r->format != 0x42475241u || r->width != fWidth || r->height != fHeight || r->pitch < 4 * r->width)
        return kIOReturnUnsupported;
    const uint64_t bytes = ((uint64_t)r->pitch * r->height + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (md->getLength() < bytes) return kIOReturnUnsupported;
    const uint64_t t0 = mach_absolute_time();
    IOReturn ret = kIOReturnSuccess;
    uint64_t shownAt = 0;
    bool host = false;
    IOLockLock(fScanLock);
    SurfBlob *hit = nullptr, *victim = nullptr;
    for (auto &b : fSurf) {
        if (b.md == md && b.surfaceId == r->surfaceId && b.w == r->width && b.h == r->height && b.pitch == r->pitch) { hit = &b; break; }
        if (b.res == fCurRes && b.md) continue;                 // never the one on screen
        if (!victim || !b.md || (victim->md && b.lastUse < victim->lastUse)) victim = &b;
    }
    if (!hit && victim) {
        dropSurfBlob(*victim);
        NMXVirtioGPU::Range *rg = (NMXVirtioGPU::Range *)IOMalloc(sizeof(NMXVirtioGPU::Range) * NMXVirtioGPU::kMaxEntries);
        uint32_t n = 0; bool fits = rg != nullptr, prepared = false;
        if (fits) { prepared = md->prepare() == kIOReturnSuccess; fits = prepared; }
        for (uint64_t off = 0; fits && off < bytes; ) {
            IOByteCount len = 0;
            addr64_t pa = md->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
            if (!pa || !len) { fits = false; break; }
            if (len > bytes - off) len = (IOByteCount)(bytes - off);
            if (n && rg[n - 1].addr + rg[n - 1].len == pa && (uint64_t)rg[n - 1].len + len < 0x80000000ull) rg[n - 1].len += (uint32_t)len;
            else if (n < NMXVirtioGPU::kMaxEntries) rg[n++] = { pa, (uint32_t)len };
            else fits = false;
            off += len;
        }
        const uint32_t res = fNextRes++;
        if (fits && fVirtio.createBlobSG(res, rg, n, bytes)) {
            md->retain();
            *victim = { md, r->surfaceId, res, r->width, r->height, r->pitch, 0 };
            hit = victim;
            if (fSwitchLogs < 8) VFBLOG("virtio-gpu: surface 0x%x is blob %u (%u ranges, %llu bytes)", r->surfaceId, res, n, bytes);
        } else {
            if (prepared) md->complete();
            if (fSwitchLogs < 8) VFBLOG("virtio-gpu: surface 0x%x: no blob (%u ranges of at most %u%s)", r->surfaceId, n, NMXVirtioGPU::kMaxEntries,
                                     fits ? ", refused by the host" : ", not describable");
            ret = kIOReturnUnsupported;
        }
        if (rg) IOFree(rg, sizeof(NMXVirtioGPU::Range) * NMXVirtioGPU::kMaxEntries);
    } else if (!hit) ret = kIOReturnNoResources;
    if (hit) {
        hit->lastUse = t0;
        if (fLastPresent) {
            uint64_t gap = 0; absolutetime_to_nanoseconds(t0 - fLastPresent, &gap);
            unsigned k = 0; while (k < kHist - 1 && gap >= kHistMs[k] * 1000000ull) k++;
            fPresentHist[k]++;
        }
        fLastPresent = t0;
        const bool final = r->version >= 2 && (r->flags & NMX_SCANOUT_FINAL);
        if (final) {
            // A final frame's flush is fenced: the host answers once it has shown it, so the flip (and the
            // accelerator's transaction) completes then, and the answer is this display's vblank. Switching to
            // another blob sends SET_SCANOUT_BLOB with it, in one round trip.
            const uint64_t f0 = mach_absolute_time();
            trace('S', t0, r->surfaceId);
            const bool ok = hit->res != fCurRes ? fVirtio.flipShown(hit->res, hit->w, hit->h, hit->pitch, &shownAt)
                                                : fVirtio.flushShown(hit->res, hit->w, hit->h, &shownAt);
            if (!ok) ret = kIOReturnIOError;
            else {
                fCurRes = hit->res; fCurW = hit->w; fCurH = hit->h; fCurFinal = true;
                if (fVirtio.interrupts()) {
                    uint64_t rt = 0; absolutetime_to_nanoseconds(shownAt - f0, &rt);
                    trace('A', shownAt, (uint32_t)(rt / 1000));
                    if (fDeferredSeen < kPacedSeen && rt > kPacedNs && ++fDeferredSeen == kPacedSeen)
                        VFBLOG("virtio-gpu: the host answers fenced flushes when it has shown the frame - VBL follows its latch points");
                    host = fDeferredSeen >= kPacedSeen;
                }
            }
        } else if (hit->res != fCurRes && !fVirtio.setScanoutBlob(hit->res, hit->w, hit->h, hit->pitch)) ret = kIOReturnIOError;
        else {
            fCurRes = hit->res; fCurW = hit->w; fCurH = hit->h; fCurFinal = false;
            fVirtio.flush(fCurRes, 0, 0, fCurW, fCurH);
        }
    }
    IOLockUnlock(fScanLock);
    if (host) hostLatch(shownAt);
    // a frame was shown while WindowServer still has this head in To_Accelerated: its first update did not complete it
    if (ret == kIOReturnSuccess && fCurFinal && fWsaaKick && (fWsaa & kWsaaStateMask) == kWsaaToAccelerated &&
        OSCompareAndSwap(0, 1, &fWsaaKicked))
        thread_call_enter(fWsaaKick);
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    r->ns = ns;
    fSwitchN++; fSwitchNs += ns; if (ns > fSwitchMaxNs) fSwitchMaxNs = ns;
    if (fSwitchLogs < 8) { fSwitchLogs++; VFBLOG("virtio-gpu: scan-out -> surface 0x%x: 0x%x in %llu us", r->surfaceId, ret, ns / 1000); }
    return ret;
}

void NMXVGAFB::startCursor()
{
    if (!fVirtio.hasCursor()) return;
    const uint64_t one = (uint64_t)kCursorDim * kCursorDim * 4;
    fCursorBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, 2 * one, 0x000000FFFFFFF000ull);
    if (!fCursorBuf) return;
    bzero(fCursorBuf->getBytesNoCopy(), 2 * one);
    const uint64_t phys = fCursorBuf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (!fVirtio.createBlob(kCursorRes, phys, one) || !fVirtio.createBlob(kCursorHiddenRes, phys + one, one)) {
        VFBLOG("virtio-gpu: no cursor resources - the cursor stays in software");
        OSSafeReleaseNULL(fCursorBuf);
        return;
    }
    fCursorOn = true;
    VFBLOG("virtio-gpu: hardware cursor %ux%u ARGB32 on the cursor queue", kCursorDim, kCursorDim);
}

// the host shows the image (hot spot at x + hot x, y + hot y) or the transparent one
void NMXVGAFB::cursorShow(bool visible, SInt32 x, SInt32 y)
{
    const uint32_t hx = (uint32_t)(x + (SInt32)fCursorHotX), hy = (uint32_t)(y + (SInt32)fCursorHotY);
    fVirtio.cursorUpdate(visible ? kCursorRes : kCursorHiddenRes, fCursorHotX, fCursorHotY, hx, hy);
    fCursorShown = visible;
}

IOReturn NMXVGAFB::setCursorImage(void *cursorImage)
{
#ifdef LATITUDE_MTL_PANEL
    if (!fVirtioOn) return latitudeCursorImage(cursorImage);
#endif
    if (!fCursorOn) return kIOReturnUnsupported;
    UInt32 *px = (UInt32 *)fCursorBuf->getBytesNoCopy();
    IOHardwareCursorDescriptor d; bzero(&d, sizeof d);
    d.majorVersion = kHardwareCursorDescriptorMajorVersion;
    d.minorVersion = kHardwareCursorDescriptorMinorVersion;
    d.width = kCursorDim; d.height = kCursorDim;
    d.bitDepth = 32;
    d.supportedSpecialEncodings = kTransparentEncodedPixel;
    IOHardwareCursorInfo ci; bzero(&ci, sizeof ci);
    ci.majorVersion = kHardwareCursorInfoMajorVersion;
    ci.minorVersion = kHardwareCursorInfoMinorVersion;
    UInt32 *staging = (UInt32 *)IOMalloc(kCursorDim * kCursorDim * 4);
    if (!staging) return kIOReturnNoMemory;
    bzero(staging, kCursorDim * kCursorDim * 4);
    ci.hardwareCursorData = (UInt8 *)staging;
    if (!convertCursorImage(cursorImage, &d, &ci) || !ci.cursorWidth || ci.cursorWidth > kCursorDim ||
        !ci.cursorHeight || ci.cursorHeight > kCursorDim) {
        IOFree(staging, kCursorDim * kCursorDim * 4);
        // larger than the plane (an enlarged accessibility cursor): IOGraphics draws it in software
        if (fCursorHaveImage && fCursorShown) cursorShow(false, 0, 0);
        fCursorHaveImage = false;
        return kIOReturnUnsupported;
    }
    // QEMU's cursor is 64x64 ARGB32 (straight alpha), the image's rows padded out to it
    for (uint32_t y = 0; y < kCursorDim; y++)
        for (uint32_t x = 0; x < kCursorDim; x++)
            px[y * kCursorDim + x] = (y < ci.cursorHeight && x < ci.cursorWidth) ? staging[y * ci.cursorWidth + x] : 0;
    IOFree(staging, kCursorDim * kCursorDim * 4);
    __asm__ __volatile__("mfence" ::: "memory");
    fCursorHotX = ci.cursorHotSpotX; fCursorHotY = ci.cursorHotSpotY;
    fCursorHaveImage = true;
    if (++fCursorImages <= 4)
        VFBLOG("cursor image %llu: %ux%u hot %u,%u", fCursorImages, (unsigned)ci.cursorWidth,
               (unsigned)ci.cursorHeight, (unsigned)ci.cursorHotSpotX, (unsigned)ci.cursorHotSpotY);
    // the host copies the image when it takes the update: re-send it even when already shown
    if (fCursorShown) cursorShow(true, fCursorX, fCursorY);
    return kIOReturnSuccess;
}

IOReturn NMXVGAFB::setCursorState(SInt32 x, SInt32 y, bool visible)
{
#ifdef LATITUDE_MTL_PANEL
    if (!fVirtioOn) return latitudeCursorState(x, y, visible);
#endif
    if (!fCursorOn) return kIOReturnUnsupported;
    visible = visible && fCursorHaveImage;
    fCursorX = x; fCursorY = y;
    if (visible != fCursorShown) cursorShow(visible, x, y);
    else if (visible) { fCursorMoves++; fVirtio.cursorMove((uint32_t)(x + (SInt32)fCursorHotX), (uint32_t)(y + (SInt32)fCursorHotY)); }
    return kIOReturnSuccess;
}

NMXVGAFB::Timing NMXVGAFB::timingFor(uint32_t w, uint32_t h) const
{
#ifdef LATITUDE_MTL_PANEL
    if (fPanelTiming && w==fWidth && h==fHeight)
        return { fHT,fVT,fHSO,fHSW,fVSO,fVSW,fRefreshMHz,fPclk,fFrameNs };
#endif
    Timing t;
    auto d = [this](unsigned i) -> uint32_t { return fEdid[54 + i]; };     // the first detailed timing descriptor
    const uint64_t pclk = (uint64_t)(d(0) | d(1) << 8) * 10000;
    const uint32_t ha = d(2) | (d(4) & 0xf0) << 4, hb = d(3) | (d(4) & 0x0f) << 8;
    const uint32_t va = d(5) | (d(7) & 0xf0) << 4, vb = d(6) | (d(7) & 0x0f) << 8;
    if (!fHzForced && fEdidLen >= 128 && pclk && ha == w && va == h && hb && vb) {
        t.ht = ha + hb; t.vt = va + vb; t.pclk = pclk;
        t.hso = d(8) | (d(11) & 0xc0) << 2; t.hsw = d(9) | (d(11) & 0x30) << 4;
        t.vso = d(10) >> 4 | (d(11) & 0x0c) << 2; t.vsw = (d(10) & 0x0f) | (d(11) & 0x03) << 4;
    } else {
        t.ht = w + 160; t.vt = h + 35; t.pclk = (uint64_t)t.ht * t.vt * fHz;
        t.hso = 48; t.hsw = 32; t.vso = 3; t.vsw = 5;
    }
    const uint64_t frame = (uint64_t)t.ht * t.vt;
    t.frameNs = frame * 1000000000ull / t.pclk;
    t.mhz = (uint32_t)((t.pclk * 1000 + frame / 2) / frame);
    return t;
}

void NMXVGAFB::setTiming()
{
    const Timing t = timingFor(fWidth, fHeight);
    fHT = t.ht; fVT = t.vt; fHSO = t.hso; fHSW = t.hsw; fVSO = t.vso; fVSW = t.vsw; fPclk = t.pclk;
    fFrameNs = t.frameNs; fRefreshMHz = t.mhz;
    if (!fHzForced) fHz = (fRefreshMHz + 500) / 1000;
    if (fVblLock) { IOLockLock(fVblLock); nanoseconds_to_absolutetime(fFrameNs, &fPeriodAbs); IOLockUnlock(fVblLock); }
}

void NMXVGAFB::publishTiming()
{
    UInt32 k5[13] = { 0x4b350001u, (UInt32)fPclk, fWidth, fWidth + fHSO, fWidth + fHSO + fHSW, fHT, fHeight,
                      fHeight + fVSO, fHeight + fVSO + fVSW, fVT, fRefreshMHz, 1u, 1u };
    if (OSData *k5d = OSData::withBytes(k5, sizeof k5)) { setProperty("NVRMTiming", k5d); k5d->release(); }
}

void NMXVGAFB::displayEvent(void *p0)
{
    NMXVGAFB *me = (NMXVGAFB *)p0;
    if (me->fStopping || !me->fHotplug) return;
    // a window being dragged larger sends a stream of these: act once it has settled
    uint64_t d; clock_interval_to_deadline(300, kMillisecondScale, &d);
    thread_call_enter_delayed(me->fHotplug, d);
}

/*
 * The host's display changed (QEMU: the window was resized). The new size becomes the advertised mode - a new mode ID,
 * so IOGraphics and WindowServer see a different mode, not one that changed under them - and the connection-change
 * interrupt makes IOGraphics probe the modes (and the EDID, which QEMU regenerated for the size) again. WindowServer
 * then sets it as the default, and setDisplayMode switches the scan-out.
 */
void NMXVGAFB::hotplugFire(thread_call_param_t p0, thread_call_param_t)
{
    NMXVGAFB *me = (NMXVGAFB *)p0;
    if (me->fStopping || !me->fVirtioOn) return;
    uint32_t w = 0, h = 0; bool en = false;
    if (!me->fVirtio.displayInfo(&w, &h, &en)) return;
    if (!en || w < 1024 || h < 600 || w > 7680 || h > 4320) {
        VFBLOG("display event: host scanout 0 is %ux%u (%s) - not a mode, keeping %ux%u", w, h, en ? "enabled" : "disabled",
               me->fAdvW, me->fAdvH);
        return;
    }
    if (w == me->fAdvW && h == me->fAdvH) return;
    uint8_t e[sizeof me->fEdid]; uint32_t elen = 0;
    if (me->fVirtio.edid(e, sizeof e, &elen)) { memcpy(me->fEdid, e, elen); me->fEdidLen = elen; }
    if (w == me->fWidth && h == me->fHeight) me->fAdvID = me->fActID;
    else me->fAdvID = me->fNextID++;
    me->fAdvW = w; me->fAdvH = h;
    VFBLOG("display event: the host shows %ux%u - mode %d advertised (active %d, %ux%u)", w, h, (int)me->fAdvID,
           (int)me->fActID, me->fWidth, me->fHeight);
    if (me->fConnect.proc) me->fConnect.proc(me->fConnect.target, me->fConnect.ref);
}

// the head's IODisplay (AppleDisplay under its IODisplayConnect): IOFBConnect's "online" bit, which WindowServer reads
bool NMXVGAFB::hasIODisplay()
{
    bool found = false;
    OSIterator *it = getChildIterator(gIOServicePlane);
    if (!it) return false;
    while (OSObject *o = it->getNextObject()) {
        IOService *connect = OSDynamicCast(IOService, o);
        if (!connect || !connect->metaCast("IODisplayConnect")) continue;
        IORegistryEntry *disp = connect->getChildEntry(gIOServicePlane);
        if (disp && disp->metaCast("IODisplay")) { found = true; break; }
    }
    it->release();
    return found;
}

void NMXVGAFB::wsaaKickFire(thread_call_param_t p0, thread_call_param_t)
{
    NMXVGAFB *me = (NMXVGAFB *)p0;
    if (me->fStopping || (me->fWsaa & kWsaaStateMask) != kWsaaToAccelerated) return;
    if (!me->hasIODisplay()) { me->fWsaaKicked = 0; return; }   // the next shown frame asks again
    const UInt32 k = ++me->fWsaaKicks;
    // a connect change alone leaves it there; with a new mode (the current size under a new ID, as a host resize
    // advertises one) CoreDisplay reconfigures the display and completes on the next present
    me->fAdvW = me->fWidth; me->fAdvH = me->fHeight; me->fAdvID = me->fNextID++;
    VFBLOG("WindowServer left this head in To_Accelerated (0x%x) after a shown frame - mode %d advertised, connect change %u",
           me->fWsaa, (int)me->fAdvID, k);
    if (me->fConnect.proc) me->fConnect.proc(me->fConnect.target, me->fConnect.ref);
    // one that comes while WindowServer is still configuring the display changes nothing: look again, later each time
    if (k < kWsaaKickMax) {
        uint64_t d; clock_interval_to_deadline(1u << (k - 1), kSecondScale, &d);
        thread_call_enter_delayed(me->fWsaaKick, d);
    }
}

bool NMXVGAFB::halfModes() const
{
#ifdef LATITUDE_MTL_PANEL
    return fPanelTiming && !fVirtioOn && fAdvW == fWidth && fAdvH == fHeight;
#else
    return false;
#endif
}

IOReturn NMXVGAFB::setDisplayMode(IODisplayModeID mode, IOIndex depth)
{
    if (depth != 0) return kIOReturnUnsupported;
    if (halfModes() && (mode == kHalfID || mode == fActID || mode == fAdvID)) {
        const bool half = mode == kHalfID;
        if (half != fHalf) VFBLOG("Latitude: %s - the panel stays at %u.%03u Hz, WindowServer's VBL %s", half ? "60 Hz mode" : "120 Hz mode",
                                  fRefreshMHz / 1000, fRefreshMHz % 1000, half ? "every second vblank" : "every vblank");
        fHalf = half;
        setProperty("LatitudeHalfRefresh", half ? kOSBooleanTrue : kOSBooleanFalse);
        if (mode != fAdvID || mode == fActID || half) return kIOReturnSuccess;
    }
    if (mode == fActID) return kIOReturnSuccess;
    if (mode != fAdvID) return kIOReturnUnsupported;
    return switchMode() ? kIOReturnSuccess : kIOReturnNoMemory;
}

// the scan-out takes the advertised size within the same buffer and blob (a new SET_SCANOUT_BLOB geometry); surface
// blobs of the old size go
bool NMXVGAFB::switchMode()
{
    if (!fVirtioOn || !fScanLock) return false;
    const uint32_t w = fAdvW, h = fAdvH, pitch = pitchFor(w);
    if ((uint64_t)pitch * h > fScanCap) {
        VFBLOG("mode %d: %ux%u needs %llu bytes, the scan-out buffer has %llu", (int)fAdvID, w, h,
               (unsigned long long)pitch * h, (unsigned long long)fScanCap);
        return false;
    }
    IOLockLock(fScanLock);
    bzero(fScanBuf->getBytesNoCopy(), (size_t)pitch * h);
    const bool ok = fVirtio.setScanoutBlob(fScanRes, w, h, pitch) && fVirtio.flush(fScanRes, 0, 0, w, h);
    if (ok) {
        for (auto &b : fSurf) dropSurfBlob(b);
        fCurRes = fScanRes; fCurW = w; fCurH = h; fCurFinal = false;
        fWidth = w; fHeight = h; fRowBytes = pitch;
        fActID = fAdvID;
    }
    IOLockUnlock(fScanLock);
    if (!ok) { VFBLOG("mode %d: the host refused the %ux%u scan-out", (int)fAdvID, w, h); return false; }
    setTiming();
    publishTiming();
    VFBLOG("mode %d: scan-out %ux%u pitch %u, %u.%03u Hz", (int)fActID, w, h, pitch, fRefreshMHz / 1000, fRefreshMHz % 1000);
    return true;
}

IOReturn NMXVGAFB::snapshot(void *dst, size_t cap, size_t *len)
{
    if (!fVirtioOn || !fScanLock) return kIOReturnNotReady;
    IOLockLock(fScanLock);
    IOMemoryDescriptor *md = fScanBuf;
    uint32_t w = fWidth, h = fHeight, pitch = fRowBytes;
    for (auto &b : fSurf) if (b.md && b.res == fCurRes) { md = b.md; w = b.w; h = b.h; pitch = b.pitch; }
    const size_t bytes = (size_t)pitch * h;
    IOReturn r = kIOReturnNoSpace;
    if (md && 16 + bytes <= cap) {
        const uint32_t hdr[4] = { 0x53584d4eu, w, h, pitch };
        memcpy(dst, hdr, sizeof hdr);
        r = md->readBytes(0, (uint8_t *)dst + 16, bytes) == bytes ? kIOReturnSuccess : kIOReturnIOError;
        *len = 16 + bytes;
    }
    IOLockUnlock(fScanLock);
    return r;
}

// back to the framebuffer's own buffer (NMXAccel is about to copy a frame into it)
IOReturn NMXVGAFB::scanoutHome()
{
#ifdef LATITUDE_MTL_PANEL
    if (!fVirtioOn) return latitudeHome();
#endif
    if (!fVirtioOn || !fScanLock) return kIOReturnNotReady;
    IOLockLock(fScanLock);
    IOReturn ret = kIOReturnSuccess;
    if (fCurRes != fScanRes) {
        if (fVirtio.setScanoutBlob(fScanRes, fWidth, fHeight, fRowBytes)) { fCurRes = fScanRes; fCurW = fWidth; fCurH = fHeight; }
        else ret = kIOReturnIOError;
    }
    IOLockUnlock(fScanLock);
    return ret;
}

/*
 * CoreDisplay sorts every framebuffer into a GPU vendor by its class name ("Intel", "AMD", "AppleParavirt", "NVDA" -
 * NullMoth's NVIDIA framebuffer is NVRMNVDAFramebuffer for this reason) and uses IOPresentment, the display-pipe path
 * NMXAccel serves, only when every framebuffer's vendor allows it; any other name counts as unknown, which never
 * does. WindowServer then took the legacy page-flip path, failed it ("Failed to set up surface for page flip mode")
 * and composited on the CPU. The VM display is the Intel GPU's head, so its class says so.
 */
class NMXIntelVGAFB : public NMXVGAFB {
    OSDeclareDefaultStructors(NMXIntelVGAFB)
};
OSDefineMetaClassAndStructors(NMXIntelVGAFB, NMXVGAFB)

/*
 * The firmware framebuffer driver (IONDRVFramebuffer) also takes a display-class device with no outputs, an SR-IOV VF;
 * as an unknown-vendor framebuffer it keeps IOPresentment off (see above), and a framebuffer cannot be stopped once
 * started (IOFramebuffer::stop panicked). This service holds the IOFramebuffer match category on such an Intel device
 * instead, at a higher score, as NullMoth's NVRMFBClaim does on an NVIDIA card. Only with the VM display opted in,
 * and never on the device that holds the firmware's framebuffer (a real Intel display stays with its own driver).
 */
class NMXVFFramebufferClaim : public IOService {
    OSDeclareDefaultStructors(NMXVFFramebufferClaim)
public:
    IOService *probe(IOService *provider, SInt32 *score) override {
        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
        if (!pci || !opted_in()) return nullptr;
        PE_Video v; bzero(&v, sizeof(v));
        IOPlatformExpert *pe = getPlatform();
        if (pe && pe->getConsoleInfo(&v) == kIOReturnSuccess && v.v_baseAddr) {
            uint64_t base = v.v_baseAddr & ~0xFFFul;
            for (UInt32 i = 0; i < pci->getDeviceMemoryCount(); i++) {
                IODeviceMemory *m = pci->getDeviceMemoryWithIndex(i);
                if (m && base >= m->getPhysicalAddress() && base < m->getPhysicalAddress() + m->getLength()) return nullptr;
            }
        }
        return IOService::probe(provider, score);
    }
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        VFBLOG("holding the IOFramebuffer category on %s (an Intel display device without the firmware framebuffer)",
               provider->getName());
        return true;
    }
};
OSDefineMetaClassAndStructors(NMXVFFramebufferClaim, IOService)
