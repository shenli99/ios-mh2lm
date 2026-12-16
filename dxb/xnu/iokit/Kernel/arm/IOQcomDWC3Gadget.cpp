/*
 * Qualcomm SM8150 USB3 DWC3 CDC-ACM console gadget & bring-up (C++).
 *
 * Folded from bsd/dev/sweet_usb.c into the IOQcomDWC3 IOKit layer so all
 * gadget/IRQ/DMA/console-stream state lives inside SweetUsbGadget with
 * direct C++ calls into IOQcomDWC3 (zero sweet_dwc3_* C-compat shims).
 *
 * Only two extern "C" entrypoints remain for genuine C callers:
 *   - sweet_usb_irq(unsigned int intid)  (called by osfmk/arm64/sleh.c)
 *   - sweet_usb_log_notify(void)         (called by bsd/dev/sweet_ufs.c)
 */
#include <pexpert/arm64/sweet_dev.h>

#if defined(ARM64_BOARD_CONFIG_SWEET) && SWEET_DEV_USB

#include <IOKit/IOLib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

extern "C" {
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <pexpert/pexpert.h>
vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
uint32_t sweet_log_copy(uint64_t *pos, char *out, uint32_t max);
uint64_t sweet_log_position(void);
}

#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomDWC3.h"
#endif

namespace {

/*
 * Qualcomm wrapper registers ("QSCRATCH", core base + 0xf8800). The
 * controller only connects (pull-up on D+) while it sees a valid VBUS
 * session; Linux dwc3-qcom forces that in software when the charger
 * reports a cable (dwc3_qcom_vbus_override_enable).
 */
constexpr uint32_t kQscratchPa          = SWEET_DEV_USB_QSCRATCH_PA;
constexpr uint32_t kQscratchHsPhyCtrl   = 0x10u;
constexpr uint32_t kUtmiOtgVbusValid    = (1u << 20);
constexpr uint32_t kSwSessvldSel        = (1u << 28);
constexpr uint32_t kQscratchSsPhyCtrl   = 0x30u;
constexpr uint32_t kLane0PwrPresent     = (1u << 24);

constexpr uint32_t kGccPa               = SWEET_DEV_USB_GCC_PA;
constexpr uint32_t kGccSize             = 0x00090000u;
constexpr uint32_t kGccUsb30PrimGdscr   = SWEET_DEV_USB_GDSCR; /* bit 31: power on */
constexpr uint32_t kCbcrClkOff          = (1u << 31);

struct UsbCbcrDesc {
	const char *name;
	uint32_t    off;
};

constexpr UsbCbcrDesc kUsbCbcr[] = {
	{ "master",                   SWEET_DEV_USB_CBCR_MASTER },
	{ "sleep",                    SWEET_DEV_USB_CBCR_SLEEP },
	{ "utmi",                     SWEET_DEV_USB_CBCR_UTMI },
	{ "cfg-noc-axi",              SWEET_DEV_USB_CBCR_CFGNOC },
	{ "aggre-axi",                SWEET_DEV_USB_CBCR_AGGRE },
	{ SWEET_DEV_USB_CBCR_AUX_NAME, SWEET_DEV_USB_CBCR_AUX },
	{ "clkref",                   SWEET_DEV_USB_CBCR_CLKREF },
};

constexpr uint32_t kDwc3Pa              = SWEET_DEV_USB_DWC3_PA;
constexpr uint32_t kDwc3Size            = 0x0000d000u;
constexpr uint32_t kQusb2Pa             = SWEET_DEV_USB_QUSB2_PA;
constexpr uint32_t kQusb2Size           = 0x00000400u;

constexpr uint32_t kMarkPa              = SWEET_DEV_MARK_PA;
constexpr uint32_t kMarkOffset          = 0u;
constexpr uint32_t kMarkGadget          = 0x100u;
constexpr uint32_t kMarkDale            = 0x110u;
constexpr uint32_t kMarkDaleOk          = 0x111u;
constexpr uint32_t kMarkTrbOk           = 0x112u;
constexpr uint32_t kMarkStep4Ok         = 0x113u;
constexpr uint32_t kMarkTrbWrite        = 0x114u;
constexpr uint32_t kMarkTrbSync         = 0x115u;
constexpr uint32_t kMarkTrbCmd          = 0x116u;
constexpr uint32_t kMarkTrbWait         = 0x117u;
constexpr uint32_t kMarkStep5           = 0x120u;
constexpr uint32_t kMarkStep5Ok         = 0x121u;
constexpr uint32_t kMarkRun             = 0x130u;
constexpr uint32_t kMarkRunOk           = 0x131u;

/* DWC3 core & device registers */
constexpr uint32_t kRegGctl             = 0xc110u;
constexpr uint32_t kRegGevntadrLo       = 0xc400u;
constexpr uint32_t kRegGevntadrHi       = 0xc404u;
constexpr uint32_t kRegGevntsiz         = 0xc408u;
constexpr uint32_t kRegGevntcount       = 0xc40cu;
constexpr uint32_t kRegDcfg             = 0xc700u;
constexpr uint32_t kRegDctl             = 0xc704u;
constexpr uint32_t kRegDevten           = 0xc708u;
constexpr uint32_t kRegDsts             = 0xc70cu;
constexpr uint32_t kRegDalepena         = 0xc720u;

static inline uint32_t regDepcmdPar2(unsigned n) { return 0xc800u + 0x10u * n; }
static inline uint32_t regDepcmdPar1(unsigned n) { return 0xc804u + 0x10u * n; }
static inline uint32_t regDepcmdPar0(unsigned n) { return 0xc808u + 0x10u * n; }
static inline uint32_t regDepcmd(unsigned n)     { return 0xc80cu + 0x10u * n; }

constexpr uint32_t kDctlRunStop         = (1u << 31);
constexpr uint32_t kDctlCsftrst         = (1u << 30);
constexpr uint32_t kDstsDevctrlhlt      = (1u << 22);

constexpr uint32_t kDepcmdSetEpConfig   = 1u;
constexpr uint32_t kDepcmdSetXferRsc    = 2u;
constexpr uint32_t kDepcmdSetStall      = 4u;
constexpr uint32_t kDepcmdClearStall    = 5u;
constexpr uint32_t kDepcmdStartXfer     = 6u;
constexpr uint32_t kDepcmdEndXfer       = 8u;
constexpr uint32_t kDepcmdDepStartCfg   = 9u;
constexpr uint32_t kDepcmdCmdIoc        = (1u << 8);
constexpr uint32_t kDepcmdCmdAct        = (1u << 10);
constexpr uint32_t kDepcmdHipriForceRm  = (1u << 11);
constexpr uint32_t kDepcmdParamShift    = 16u;
static inline uint32_t depcmdGetRscIdx(uint32_t v) { return (v >> 16) & 0x7fu; }

constexpr uint32_t kTrbHwo              = (1u << 0);
constexpr uint32_t kTrbLst              = (1u << 1);
constexpr uint32_t kTrbIspImi           = (1u << 10);
constexpr uint32_t kTrbIoc              = (1u << 11);
constexpr uint32_t kTrbCtlNormal        = (1u << 4);
constexpr uint32_t kTrbCtlSetup         = (2u << 4);
constexpr uint32_t kTrbCtlStatus2       = (3u << 4);
constexpr uint32_t kTrbCtlStatus3       = (4u << 4);
constexpr uint32_t kTrbCtlData          = (5u << 4);

/* DMA area layout (SIZE must stay 16 KiB-aligned, single allocation) */
constexpr uint32_t kUdEvt               = 0x0000u; /* event buffer, 4 KiB */
constexpr uint32_t kUdEvtSize           = 0x1000u;
constexpr uint32_t kUdTrbOut            = 0x1000u; /* ep0 OUT TRB */
constexpr uint32_t kUdTrbIn             = 0x1010u; /* ep0 IN TRB */
constexpr uint32_t kUdTrbRx             = 0x1020u; /* ep1 OUT (bulk, host -> phone) */
constexpr uint32_t kUdTrbTx             = 0x1030u; /* ep1 IN (bulk, phone -> host) */
constexpr uint32_t kUdSetup             = 0x1040u; /* 8-byte setup packet */
constexpr uint32_t kUdTrbInt            = 0x1050u; /* ep2 IN (interrupt, notifications) */
constexpr uint32_t kUdData              = 0x1100u; /* ep0 data stage, 512 bytes */
constexpr uint32_t kUdNotify            = 0x1300u; /* 10-byte notification */
constexpr uint32_t kUdRx                = 0x1400u; /* bulk OUT data (dropped), 512 bytes */
constexpr uint32_t kUdTx                = 0x2000u; /* console bytes waiting for host */
constexpr uint32_t kUdBulkMpsHs         = 512u;
constexpr uint32_t kUdBulkMpsFs         = 64u;
constexpr uint32_t kUdBulkMps           = kUdBulkMpsHs;
constexpr uint32_t kUdRxMax             = kUdBulkMpsHs;
constexpr uint32_t kUdTxMax             = 0x1fffu;
constexpr uint32_t kUdSize              = 0x4000u;

/* Physical endpoints: 2n = OUT, 2n+1 = IN */
constexpr unsigned kEpRx                = 2u; /* 0x01 bulk OUT */
constexpr unsigned kEpTx                = 3u; /* 0x81 bulk IN */
constexpr unsigned kEpInt               = 5u; /* 0x82 interrupt IN */
constexpr unsigned kUdMaxEps            = 8u;

/* sm8150-usb.dtsi: dwc3@a600000 GIC_SPI 133 -> architectural INTID 165. */
constexpr unsigned kUdIrqIntid          = 165u;
constexpr unsigned kUdIrqWord           = kUdIrqIntid / 32u;
constexpr uint32_t kUdIrqBit            = 1u << (kUdIrqIntid % 32u);
constexpr uint32_t kUdGicdPa            = 0x17a00000u;
constexpr uint32_t kUdIntMask           = (1u << 31);

/*
 * USB descriptors: one CDC-ACM function (serial console) behind an IAD.
 * VID 0x1209 / PID 0x0002 = pid.codes test ID.
 */
constexpr uint8_t kDevDesc[18] = {
	18, 1, 0x00, 0x02, 0xef, 0x02, 0x01, 64,
	0x09, 0x12, 0x02, 0x00, 0x00, 0x01, 1, 2, 3, 1,
};

constexpr uint8_t kDevQualDesc[10] = {
	10, 6, 0x00, 0x02, 0xef, 0x02, 0x01, 64, 1, 0,
};

constexpr uint8_t kCfgDesc[75] = {
	9, 2, 75, 0, 2, 1, 0, 0x80, 250,                /* config: 2 interfaces, 500 mA */
	8, 0x0b, 0, 2, 0x02, 0x02, 0x01, 0,             /* IAD: interfaces 0..1, CDC ACM */
	9, 4, 0, 0, 1, 0x02, 0x02, 0x01, 0,             /* comm interface 0, ACM + AT, 1 ep */
	5, 0x24, 0x00, 0x10, 0x01,                      /* header, CDC 1.10 */
	5, 0x24, 0x01, 0x00, 1,                         /* call management: none, data if 1 */
	4, 0x24, 0x02, 0x02,                            /* ACM: line coding + serial state */
	5, 0x24, 0x06, 0, 1,                            /* union: control 0, data 1 */
	7, 5, 0x82, 0x03, 16, 0, 8,                     /* ep 0x82 interrupt IN, 16 bytes */
	9, 4, 1, 0, 2, 0x0a, 0x00, 0x00, 0,             /* data interface 1: two bulk endpoints */
	7, 5, 0x81, 0x02, 0, 2, 0,                      /* ep 0x81 bulk IN, 512 (patched to 64 at FS) */
	7, 5, 0x01, 0x02, 0, 2, 0,                      /* ep 0x01 bulk OUT, 512 (patched to 64 at FS) */
};
constexpr size_t kCfgDescBulkInMpsOff   = 65u;
constexpr size_t kCfgDescBulkOutMpsOff  = 72u;
static_assert(kCfgDesc[61] == 7u && kCfgDesc[63] == 0x81u && kCfgDesc[68] == 7u && kCfgDesc[70] == 0x01u,
    "kCfgDesc bulk endpoint descriptor offsets mismatch");

constexpr const char *kUsbStrings[] = {
	NULL, "ios-sweet", "Sweet iOS serial console", "0001",
};

class SweetUsbGadget {
public:
	static SweetUsbGadget &shared(void) { return sInstance; }

	void probeAndStart(void);
	void notifyLog(void);
	bool handleIrq(unsigned int intid);

private:
	enum Ep0State : uint32_t {
		kEp0Setup = 0,
		kEp0Data,
		kEp0WaitStatus2,
		kEp0WaitStatus3,
		kEp0Status,
	};

	static SweetUsbGadget sInstance;

	vm_offset_t       fDwc = 0;
	vm_offset_t       fQs = 0;
	int               fVbusMode = 0;
	int               fVbusSyncEn = 0;
	vm_offset_t       fDma = 0;
	uint64_t          fDmaPa = 0;
	uint32_t          fEvtPos = 0;
	int               fSleepChan = 0;
	Ep0State          fState = kEp0Setup;
	bool              fDataIn = false;
	uint32_t          fEvents = 0;
	uint32_t          fPosted = 0;
	uint32_t          fTxSubmitted = 0;
	uint32_t          fTxCompleted = 0;
	uint32_t          fTxErrors = 0;
	bool              fConfigured = false;
	bool              fDtr = false;
	bool              fTxBusy = false;
	uint32_t          fSpeed = 0u; /* DSTS[2:0]: 0=HS, 1/3=FS, 4=SS */
	volatile int      fVbusPresent = 1;
	volatile uint32_t fResetPending = 0u;
	uint32_t          fSoftResets = 0u;
	bool              fEpActive[kUdMaxEps] = {};

	static constexpr uint32_t kResetVbusDrop  = (1u << 0);
	static constexpr uint32_t kResetVbusRise  = (1u << 1);
	static constexpr uint32_t kResetEpTimeout = (1u << 2);
	uint8_t           fEpRsc[kUdMaxEps] = {};
	uint64_t          fLogPos = 0;
	uint64_t          fLogPosNext = 0;
	volatile uint32_t fTxLock = 0;

	/* 0: inactive, 1: armed, 2: worker pending, 3: failed, 4: GIC probe. */
	volatile unsigned fIrqState = 0;
	volatile unsigned fIrqHits = 0;
	volatile unsigned fIrqProbeHits = 0;
	vm_offset_t       fGicd = 0;
	int               fIrqSleepChan = 0;
	bool              fIrqReady = false;
	unsigned          fIrqEmpty = 0;
	int               fLogChan = 0;
	volatile unsigned fLogStarted = 0;
	volatile unsigned fLogPending = 0;
	vm_offset_t       fImem = 0;

	static uint32_t rd32(vm_offset_t base, uint32_t off)
	{
		uint32_t v = *(volatile uint32_t *)(base + off);
		__asm__ volatile ("dmb oshld" ::: "memory");
		return v;
	}

	inline void dwcWr(uint32_t off, uint32_t v)
	{
		*(volatile uint32_t *)(fDwc + off) = v;
		__asm__ volatile ("dsb sy" ::: "memory");
	}

	inline uint32_t currentBulkMps(void) const
	{
		uint32_t sp = __atomic_load_n(&fSpeed, __ATOMIC_ACQUIRE);
		return (sp == 0u || sp == 4u) ? kUdBulkMpsHs : kUdBulkMpsFs;
	}

	inline uint32_t dwcRd(uint32_t off) const { return rd32(fDwc, off); }

	inline void txLockAcquire(void)
	{
		while (__atomic_exchange_n(&fTxLock, 1u, __ATOMIC_ACQUIRE) != 0u) {
			delay(1);
		}
	}

	inline void txLockRelease(void)
	{
		__atomic_store_n(&fTxLock, 0u, __ATOMIC_RELEASE);
	}

	uint32_t gicRd(unsigned off) const { return rd32(fGicd, off); }
	void gicWr(unsigned off, uint32_t value)
	{
		__asm__ volatile("dmb oshst" ::: "memory");
		*(volatile uint32_t *)(fGicd + off) = value;
		__asm__ volatile("dsb oshst" ::: "memory");
	}
	uint64_t gicRd64(unsigned off) const
	{
		uint64_t value = *(volatile uint64_t *)(fGicd + off);
		__asm__ volatile("dmb oshld" ::: "memory");
		return value;
	}
	void gicWr64(unsigned off, uint64_t value)
	{
		__asm__ volatile("dmb oshst" ::: "memory");
		*(volatile uint64_t *)(fGicd + off) = value;
		__asm__ volatile("dsb oshst" ::: "memory");
	}

	uint32_t markRead(void);
	void markWrite(uint32_t v);
	static const char *markName(uint32_t v);
	static uint32_t buildStringDesc(unsigned idx, uint8_t *out);

	bool gicWait(void) const;
	bool gicConfigure(void);
	bool gicProbe(void);
	void irqWait(unsigned observed);
	void irqFail(const char *reason);
	bool irqArm(void);

	void syncDma(uint32_t off, uint32_t len) const;
	void sleepMs(unsigned ms);
	int  epCmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2);
	int  startTrb(unsigned ep, uint32_t trb, uint32_t buf, uint32_t len, uint32_t ctl);
	void startEp0(unsigned ep, uint32_t buf, uint32_t len, uint32_t ctl);
	void startSetup(void);
	void stallEp0(void);
	void endTransfer(unsigned ep, bool force);
	void stopDataEps(void);
	void ep0ResetToSetup(const char *reason);
	void softResetController(const char *reason);
	void notifySerialState(void);
	void rxArm(void);
	void configureDataEps(void);
	void handleSetup(void);
	void handleVbusSession(int present);
	void handleEvent(uint32_t ev);
	void gadgetStart(vm_offset_t dwc);
	void eventWorkerLoop(void);
	void logWorkerLoop(void);

	static void vbusSessionCallback(int present);
	static void bringupThreadEntry(void *arg, wait_result_t wr);
	static void eventThreadEntry(void *arg, wait_result_t wr);
	static void logThreadEntry(void *arg, wait_result_t wr);
};

SweetUsbGadget SweetUsbGadget::sInstance;

uint32_t
SweetUsbGadget::markRead(void)
{
	if (kMarkPa == 0u) {
		return 0u;
	}
	if (fImem == 0) {
		fImem = ml_io_map(kMarkPa, 0x1000u);
	}
	return fImem ? *(volatile uint32_t *)(fImem + kMarkOffset) : 0u;
}

void
SweetUsbGadget::markWrite(uint32_t v)
{
	if (kMarkPa == 0u) {
		return;
	}
	(void)markRead();
	if (fImem) {
		*(volatile uint32_t *)(fImem + kMarkOffset) = v;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

const char *
SweetUsbGadget::markName(uint32_t v)
{
	switch (v) {
	case 0:            return "none";
	case kMarkGadget:  return "gadget entered";
	case kMarkDale:    return "before DALEPENA";
	case kMarkDaleOk:  return "DALEPENA written";
	case kMarkTrbOk:   return "ep0 TRB written (DEPCMD next)";
	case kMarkStep4Ok: return "step 4 done";
	case kMarkTrbWrite:return "TRB stores";
	case kMarkTrbSync: return "TRB cache sync";
	case kMarkTrbCmd:  return "TRB DEPCMD STARTTRANSFER";
	case kMarkTrbWait: return "TRB command wait";
	case kMarkStep5:   return "before QSCRATCH";
	case kMarkStep5Ok: return "QSCRATCH done";
	case kMarkRun:     return "before RUN_STOP";
	case kMarkRunOk:   return "RUN_STOP written";
	default:           return "unknown";
	}
}

void
SweetUsbGadget::probeAndStart(void)
{
	int enabled = 1;
	uint32_t gdscr;
	uint32_t cbcr[sizeof(kUsbCbcr) / sizeof(kUsbCbcr[0])];

	/* sweetusb=0 off, 1 (default) report state only, 2 also start the USB device */
	PE_parse_boot_argn("sweetusb", &enabled, sizeof(enabled));

	uint32_t prevMark = markRead();
	SWEET_LOG_DEBUG("SWEET USB: previous run marker 0x%08x (%s)\n", prevMark, markName(prevMark));
	markWrite(0x1u);
	if (!enabled) {
		return;
	}
	vm_offset_t gcc = ml_io_map(kGccPa, kGccSize);
	if (gcc == 0) {
		SWEET_LOG_ERROR("SWEET USB: GCC map failed\n");
		return;
	}
	gdscr = rd32(gcc, kGccUsb30PrimGdscr);
	SWEET_LOG_DEBUG("SWEET USB: GDSC usb30_prim 0x%08x (%s)\n", gdscr, (gdscr & (1u << 31)) ? "on" : "off");
	for (unsigned i = 0; i < sizeof(kUsbCbcr) / sizeof(kUsbCbcr[0]); i++) {
		cbcr[i] = rd32(gcc, kUsbCbcr[i].off);
		SWEET_LOG_DEBUG("SWEET USB: clk %-12s CBCR 0x%08x (%s)\n", kUsbCbcr[i].name, cbcr[i],
		    (cbcr[i] & kCbcrClkOff) ? "off" : "on");
	}
	bool clocksOn = (gdscr & (1u << 31)) && !(cbcr[0] & kCbcrClkOff) && !(cbcr[3] & kCbcrClkOff);
	if (!clocksOn) {
		SWEET_LOG_WARN("SWEET USB: controller unpowered or unclocked; DWC3 not read\n");
		return;
	}
	vm_offset_t dwc = ml_io_map(kDwc3Pa, kDwc3Size);
	if (dwc == 0) {
		SWEET_LOG_ERROR("SWEET USB: DWC3 map failed\n");
		return;
	}
	SWEET_LOG_DEBUG("SWEET USB: DWC3 GSNPSID 0x%08x GCTL 0x%08x GSTS 0x%08x GUSB2PHYCFG 0x%08x\n",
	    rd32(dwc, 0xc120u), rd32(dwc, 0xc110u), rd32(dwc, 0xc118u), rd32(dwc, 0xc200u));
	SWEET_LOG_DEBUG("SWEET USB: DWC3 DCFG 0x%08x DCTL 0x%08x DEVTEN 0x%08x DSTS 0x%08x DALEPENA 0x%08x\n",
	    rd32(dwc, 0xc700u), rd32(dwc, 0xc704u), rd32(dwc, 0xc708u), rd32(dwc, 0xc70cu),
	    rd32(dwc, 0xc720u));
	SWEET_LOG_DEBUG("SWEET USB: DWC3 GEVNTADR 0x%08x%08x GEVNTSIZ 0x%08x GEVNTCOUNT 0x%08x GHWPARAMS0 0x%08x\n",
	    rd32(dwc, 0xc404u), rd32(dwc, 0xc400u), rd32(dwc, 0xc408u), rd32(dwc, 0xc40cu),
	    rd32(dwc, 0xc140u));
	SWEET_LOG_DEBUG("SWEET USB: GHWPARAMS0 mode=%u mwidth=%u swidth=%u awidth=%u\n",
	    rd32(dwc, 0xc140u) & 0x3u, (rd32(dwc, 0xc140u) >> 8) & 0xffu,
	    (rd32(dwc, 0xc140u) >> 16) & 0xffu, (rd32(dwc, 0xc140u) >> 24) & 0xffu);
	if (enabled >= 2) {
		SWEET_LOG_INFO("SWEET USB: gadget on its own thread, deferred\n");
		thread_t t;
		if (kernel_thread_start(&SweetUsbGadget::bringupThreadEntry, (void *)dwc, &t) == KERN_SUCCESS) {
			thread_deallocate(t);
		}
		return;
	}
	if (cbcr[5] & kCbcrClkOff) {
		SWEET_LOG_WARN("SWEET USB: ahb2phy clock off; QUSB2 PHY not read\n");
		return;
	}
	vm_offset_t phy = ml_io_map(kQusb2Pa, kQusb2Size);
	if (phy == 0) {
		return;
	}
	SWEET_LOG_DEBUG("SWEET USB: PHY UTMI_CTRL0 0x%08x UTMI_CTRL1 0x%08x UTMI_CTRL5(POR) 0x%08x\n",
	    rd32(phy, 0x3cu), rd32(phy, 0x40u), rd32(phy, 0x50u));
	SWEET_LOG_DEBUG("SWEET USB: PHY COMMON0 0x%08x COMMON1 0x%08x COMMON2 0x%08x CTRL1 0x%08x CTRL2 0x%08x\n",
	    rd32(phy, 0x54u), rd32(phy, 0x58u), rd32(phy, 0x5cu), rd32(phy, 0x60u), rd32(phy, 0x64u));
	SWEET_LOG_DEBUG("SWEET USB: PHY CFG0 0x%08x REFCLK_CTRL 0x%08x OVR 0x%08x/0x%08x/0x%08x/0x%08x\n",
	    rd32(phy, 0x94u), rd32(phy, 0xa0u), rd32(phy, 0x6cu), rd32(phy, 0x70u),
	    rd32(phy, 0x74u), rd32(phy, 0x78u));

	vm_offset_t qs = ml_io_map(kQscratchPa, 0x100u);
	if (qs != 0) {
		SWEET_LOG_DEBUG("SWEET USB: QSCRATCH HS_PHY_CTRL 0x%08x SS_PHY_CTRL 0x%08x GENERAL_CFG 0x%08x\n",
		    rd32(qs, kQscratchHsPhyCtrl), rd32(qs, kQscratchSsPhyCtrl), rd32(qs, 0x08u));
	}
}

void
SweetUsbGadget::notifyLog(void)
{
	if (__atomic_load_n(&fLogStarted, __ATOMIC_ACQUIRE) &&
	    __atomic_exchange_n(&fLogPending, 1u, __ATOMIC_ACQ_REL) == 0u) {
		thread_wakeup((event_t)&fLogChan);
	}
}

bool
SweetUsbGadget::gicWait(void) const
{
	for (unsigned i = 0; i < 1000u; ++i) {
		if ((gicRd(0u) & (1u << 31)) == 0u) {
			return true;
		}
		delay(1);
	}
	return false;
}

bool
SweetUsbGadget::gicConfigure(void)
{
	unsigned off = 4u * kUdIrqWord;
	uint32_t typer = gicRd(0x004u);
	if (((typer & 0x1fu) + 1u) * 32u <= kUdIrqIntid) {
		return false;
	}
	gicWr(0x180u + off, kUdIrqBit);
	if (!gicWait()) {
		return false;
	}
	gicWr(0x080u + off, gicRd(0x080u + off) | kUdIrqBit);
	unsigned cfgOff = 0xc00u + 4u * (kUdIrqIntid / 16u);
	unsigned cfgShift = 2u * (kUdIrqIntid % 16u);
	gicWr(cfgOff, gicRd(cfgOff) & ~(3u << cfgShift));
	unsigned priOff = 0x400u + (kUdIrqIntid & ~3u);
	unsigned priShift = 8u * (kUdIrqIntid & 3u);
	uint32_t priority = gicRd(priOff);
	gicWr(priOff, (priority & ~(0xffu << priShift)) | (0xa0u << priShift));
	gicWr64(0x6000u + 8u * kUdIrqIntid, 0ULL); /* boot CPU MPIDR */
	if (!gicWait()) {
		return false;
	}
	uint32_t ctlr = gicRd(0u);
	uint32_t group = gicRd(0x080u + off);
	uint32_t cfg = (gicRd(cfgOff) >> cfgShift) & 3u;
	uint32_t pri = (gicRd(priOff) >> priShift) & 0xffu;
	uint64_t route = gicRd64(0x6000u + 8u * kUdIrqIntid);
	SWEET_LOG_DEBUG("SWEET USB IRQ: GIC intid=%u ctlr=%#x group-read=%u cfg=%u pri=%#x route=%#llx\n",
	    kUdIrqIntid, ctlr, (group & kUdIrqBit) ? 1 : 0, cfg, pri, (unsigned long long)route);
	return (ctlr & 2u) != 0u && cfg == 0u && pri == 0xa0u && route == 0ULL;
}

bool
SweetUsbGadget::gicProbe(void)
{
	unsigned off = 4u * kUdIrqWord;
	uint32_t pending = gicRd(0x200u + off) & kUdIrqBit;
	uint32_t active = gicRd(0x300u + off) & kUdIrqBit;
	if ((dwcRd(kRegGevntsiz) & kUdIntMask) == 0u || pending || active) {
		SWEET_LOG_WARN("SWEET USB IRQ: GIC probe refused mask=%u pending=%u active=%u\n",
		    (dwcRd(kRegGevntsiz) & kUdIntMask) ? 1 : 0,
		    pending ? 1 : 0, active ? 1 : 0);
		return false;
	}
	__atomic_store_n(&fIrqProbeHits, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&fIrqState, 4u, __ATOMIC_RELEASE);
	gicWr(0x100u + off, kUdIrqBit);
	if (!gicWait() || (gicRd(0x100u + off) & kUdIrqBit) == 0u) {
		__atomic_store_n(&fIrqState, 3u, __ATOMIC_RELEASE);
		gicWr(0x180u + off, kUdIrqBit);
		SWEET_LOG_ERROR("SWEET USB IRQ: GIC probe enable/wait failed\n");
		return false;
	}
	gicWr(0x200u + off, kUdIrqBit);
	for (unsigned i = 0; i < 1000u; ++i) {
		if (__atomic_load_n(&fIrqProbeHits, __ATOMIC_ACQUIRE)) {
			break;
		}
		delay(100);
	}
	__atomic_store_n(&fIrqState, 3u, __ATOMIC_RELEASE);
	gicWr(0x180u + off, kUdIrqBit);
	gicWr(0x280u + off, kUdIrqBit);
	bool clear = gicWait();
	for (unsigned i = 0; clear && i < 1000u; ++i) {
		pending = gicRd(0x200u + off) & kUdIrqBit;
		active = gicRd(0x300u + off) & kUdIrqBit;
		if (!pending && !active) {
			break;
		}
		if (i == 999u) {
			clear = false;
		} else {
			delay(1);
		}
	}
	unsigned hits = __atomic_load_n(&fIrqProbeHits, __ATOMIC_ACQUIRE);
	SWEET_LOG_INFO("SWEET USB IRQ: software-pending probe hits=%u clear=%u pending=%u active=%u\n",
	    hits, clear ? 1 : 0, pending ? 1 : 0, active ? 1 : 0);
	return hits == 1u && clear;
}

bool
SweetUsbGadget::handleIrq(unsigned int intid)
{
	if (intid != kUdIrqIntid) {
		return false;
	}
	unsigned state = __atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE);
	if (state == 4u) {
		gicWr(0x180u + 4u * kUdIrqWord, kUdIrqBit);
		__atomic_add_fetch(&fIrqProbeHits, 1u, __ATOMIC_RELEASE);
		return true;
	}
	unsigned expected = 1u;
	if (__atomic_compare_exchange_n(&fIrqState, &expected, 2u, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		gicWr(0x180u + 4u * kUdIrqWord, kUdIrqBit);
		__atomic_add_fetch(&fIrqHits, 1u, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&fIrqSleepChan);
		return true;
	}
	if (expected == 2u || expected == 3u) {
		gicWr(0x180u + 4u * kUdIrqWord, kUdIrqBit);
		return true;
	}
	return false;
}

void
SweetUsbGadget::syncDma(uint32_t off, uint32_t len) const
{
	flush_dcache64((addr64_t)(fDmaPa + off), len, TRUE);
}

void
SweetUsbGadget::sleepMs(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline((event_t)&fSleepChan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

void
SweetUsbGadget::irqWait(unsigned observed)
{
	(void)assert_wait((event_t)&fIrqSleepChan, THREAD_UNINT);
	if (__atomic_load_n(&fIrqHits, __ATOMIC_ACQUIRE) != observed ||
	    __atomic_load_n(&fResetPending, __ATOMIC_ACQUIRE) != 0u ||
	    __atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE) == 3u) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	}
	thread_block(THREAD_CONTINUE_NULL);
}

void
SweetUsbGadget::irqFail(const char *reason)
{
	__atomic_store_n(&fIrqState, 3u, __ATOMIC_RELEASE);
	if (fGicd) {
		gicWr(0x180u + 4u * kUdIrqWord, kUdIrqBit);
	}
	dwcWr(kRegGevntsiz, dwcRd(kRegGevntsiz) | kUdIntMask);
	__atomic_store_n(&fLogStarted, 0u, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&fIrqSleepChan);
	thread_wakeup((event_t)&fLogChan);
	SWEET_LOG_ERROR("SWEET USB IRQ: FAILED %s hits=%u empty=%u; gadget stopped\n",
	    reason, __atomic_load_n(&fIrqHits, __ATOMIC_ACQUIRE), fIrqEmpty);
}

bool
SweetUsbGadget::irqArm(void)
{
	if (!fIrqReady) {
		return false;
	}
	__atomic_store_n(&fIrqState, 1u, __ATOMIC_RELEASE);
	gicWr(0x100u + 4u * kUdIrqWord, kUdIrqBit);
	bool waited = gicWait();
	bool enabled = (gicRd(0x100u + 4u * kUdIrqWord) & kUdIrqBit) != 0u;
	unsigned state = __atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE);
	if (!waited || (!enabled && state == 1u) || state == 3u) {
		irqFail("GIC enable readback");
		return false;
	}
	dwcWr(kRegGevntsiz, dwcRd(kRegGevntsiz) & ~kUdIntMask);
	if (dwcRd(kRegGevntsiz) & kUdIntMask) {
		irqFail("DWC3 event unmask readback");
		return false;
	}
	SWEET_LOG_INFO("SWEET USB IRQ: armed intid=%u size=%#x pending=%u\n",
	    kUdIrqIntid, dwcRd(kRegGevntsiz), dwcRd(kRegGevntcount) & 0xffffu);
	return true;
}

int
SweetUsbGadget::epCmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	int rc = -1;
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	IOQcomDWC3::epcmdPhyBeginStatic();
#endif
	dwcWr(regDepcmdPar0(ep), p0);
	dwcWr(regDepcmdPar1(ep), p1);
	dwcWr(regDepcmdPar2(ep), p2);
	dwcWr(regDepcmd(ep), cmd | kDepcmdCmdAct);
	for (int i = 0; i < 5000; i++) {
		uint32_t v = dwcRd(regDepcmd(ep));
		if (!(v & kDepcmdCmdAct)) {
			uint32_t status = (v >> 12) & 0xfu;
			if (status) {
				SWEET_LOG_WARN("SWEET USB: ep%u cmd 0x%x status %u\n", ep, cmd & 0xfu, status);
				goto out;
			}
			if (ep < kUdMaxEps) {
				uint32_t op = cmd & 0xfu;
				if (op == kDepcmdStartXfer) {
					fEpRsc[ep] = (uint8_t)depcmdGetRscIdx(v);
					fEpActive[ep] = true;
				} else if (op == kDepcmdEndXfer) {
					fEpActive[ep] = false;
					fEpRsc[ep] = 0u;
				}
			}
			rc = 0;
			goto out;
		}
		delay(1);
	}
	SWEET_LOG_ERROR("SWEET USB: ep%u cmd 0x%x timeout\n", ep, cmd & 0xfu);
	if (ep <= 1u || (cmd & 0xfu) == kDepcmdEndXfer) {
		__atomic_fetch_or(&fResetPending, kResetEpTimeout, __ATOMIC_ACQ_REL);
	}
out:
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	IOQcomDWC3::epcmdPhyEndStatic();
#endif
	return rc;
}

int
SweetUsbGadget::startTrb(unsigned ep, uint32_t trb, uint32_t buf, uint32_t len, uint32_t ctl)
{
	volatile uint32_t *t = (volatile uint32_t *)(fDma + trb);
	uint64_t bpa = fDmaPa + buf;

	t[0] = (uint32_t)bpa;
	t[1] = (uint32_t)(bpa >> 32);
	t[2] = len;
	t[3] = ctl | kTrbHwo | kTrbLst | kTrbIspImi | kTrbIoc;
	syncDma(trb, 16u);
	if (len) {
		syncDma(buf, len);
	}
	markWrite(kMarkTrbCmd);
	uint64_t tpa = fDmaPa + trb;
	int err = epCmd(ep, kDepcmdStartXfer, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0u);
	markWrite(kMarkTrbWait);
	return err;
}

void
SweetUsbGadget::startEp0(unsigned ep, uint32_t buf, uint32_t len, uint32_t ctl)
{
	(void)startTrb(ep, ep ? kUdTrbIn : kUdTrbOut, buf, len, ctl);
}

void
SweetUsbGadget::startSetup(void)
{
	fState = kEp0Setup;
	startEp0(0u, kUdSetup, 8u, kTrbCtlSetup);
}

void
SweetUsbGadget::stallEp0(void)
{
	(void)epCmd(0u, kDepcmdSetStall, 0u, 0u, 0u);
	startSetup();
}

void
SweetUsbGadget::endTransfer(unsigned ep, bool force)
{
	if (ep >= kUdMaxEps || !fEpActive[ep]) {
		return;
	}
	if (ep != 0u && fEpRsc[ep] == 0u) {
		fEpActive[ep] = false;
		return;
	}
	uint32_t cmd = kDepcmdEndXfer | kDepcmdCmdIoc |
	    ((uint32_t)fEpRsc[ep] << kDepcmdParamShift);
	if (force) {
		cmd |= kDepcmdHipriForceRm;
	}
	(void)epCmd(ep, cmd, 0u, 0u, 0u);
	fEpActive[ep] = false;
	fEpRsc[ep] = 0u;
	delay(100);
}

void
SweetUsbGadget::stopDataEps(void)
{
	static const unsigned dataEps[3] = { kEpRx, kEpTx, kEpInt };
	txLockAcquire();
	for (unsigned i = 0; i < 3u; i++) {
		endTransfer(dataEps[i], true);
	}
	dwcWr(kRegDalepena, dwcRd(kRegDalepena) & 0x3u);
	fTxBusy = false;
	txLockRelease();
}

void
SweetUsbGadget::ep0ResetToSetup(const char *reason)
{
	if (!__atomic_load_n(&fVbusPresent, __ATOMIC_ACQUIRE)) {
		fEpActive[0] = false;
		fEpActive[1] = false;
		fEpRsc[0] = 0u;
		fEpRsc[1] = 0u;
		fState = kEp0Setup;
		__atomic_fetch_or(&fResetPending, kResetVbusDrop, __ATOMIC_ACQ_REL);
		return;
	}
	if (fState != kEp0Setup) {
		unsigned prevState = (unsigned)fState;
		unsigned activeEp = (fState == kEp0Data)
		    ? (fDataIn ? 1u : 0u)
		    : (fDataIn ? 0u : 1u);
		SWEET_LOG_INFO("SWEET USB: ep0 %s recovery state=%u data-in=%u ep0-act=%u ep1-act=%u\n",
		    reason, prevState, fDataIn ? 1u : 0u,
		    fEpActive[0] ? 1u : 0u, fEpActive[1] ? 1u : 0u);
		endTransfer(activeEp, true);
		endTransfer(activeEp ^ 1u, true);
		(void)epCmd(0u, kDepcmdClearStall, 0u, 0u, 0u);
		fState = kEp0Setup;
		startSetup();
	} else {
		(void)epCmd(0u, kDepcmdClearStall, 0u, 0u, 0u);
		if (!fEpActive[0]) {
			startSetup();
		}
	}
}

void
SweetUsbGadget::softResetController(const char *reason)
{
	if (fDwc == 0) {
		return;
	}
	txLockAcquire();
	__atomic_store_n(&fConfigured, false, __ATOMIC_RELEASE);
	fTxBusy = false;
	for (unsigned ep = 0u; ep < kUdMaxEps; ep++) {
		fEpActive[ep] = false;
		fEpRsc[ep] = 0u;
	}
	txLockRelease();
	fDtr = false;
	fState = kEp0Setup;
	fDataIn = false;
	__atomic_store_n(&fSpeed, 0u, __ATOMIC_RELEASE);

	/* Mask device events and keep USB2/USB3 PHYs awake across halt + DCTL.CSFTRST + EP0 setup. */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	IOQcomDWC3::epcmdPhyBeginStatic();
#endif
	dwcWr(kRegGevntsiz, dwcRd(kRegGevntsiz) | kUdIntMask);
	dwcWr(kRegDctl, dwcRd(kRegDctl) & ~kDctlRunStop);
	for (int i = 0; i < 500 && !(dwcRd(kRegDsts) & kDstsDevctrlhlt); i++) {
		delay(100);
	}

	dwcWr(kRegDctl, kDctlCsftrst);
	int rwait;
	for (rwait = 0; rwait < 1000 && (dwcRd(kRegDctl) & kDctlCsftrst); rwait++) {
		delay(100);
	}
	if (dwcRd(kRegDctl) & kDctlCsftrst) {
#if defined(ARM64_BOARD_CONFIG_MH2LM)
		IOQcomDWC3::epcmdPhyEndStatic();
#endif
		SWEET_LOG_ERROR("SWEET USB: soft-reset (%s) stuck\n", reason ? reason : "?");
		return;
	}

	/* Re-initialize event ring, DCFG, DEVTEN, and EP0/EP1 (same sequence as gadgetStart). */
	dwcWr(kRegGevntadrLo, (uint32_t)(fDmaPa + kUdEvt));
	dwcWr(kRegGevntadrHi, (uint32_t)((fDmaPa + kUdEvt) >> 32));
	dwcWr(kRegGevntsiz, kUdIntMask | kUdEvtSize);
	uint32_t stale = dwcRd(kRegGevntcount) & 0xffffu;
	if (stale) {
		dwcWr(kRegGevntcount, stale);
	}
	fEvtPos = 0u;
	fIrqEmpty = 0u;

	uint32_t dcfg = dwcRd(kRegDcfg) & ~(7u | (0x7fu << 3));
	dwcWr(kRegDcfg, dcfg);
	dwcWr(kRegDevten, 0x57u);
	dwcWr(kRegGctl, (dwcRd(kRegGctl) & ~(3u << 12)) | (2u << 12));

	if (epCmd(0u, kDepcmdDepStartCfg, 0u, 0u, 0u) ||
	    epCmd(0u, kDepcmdSetEpConfig, (0u << 1) | (64u << 3), (1u << 8) | (1u << 10) | (0u << 25), 0u) ||
	    epCmd(0u, kDepcmdSetXferRsc, 1u, 0u, 0u) ||
	    epCmd(1u, kDepcmdSetEpConfig, (0u << 1) | (64u << 3), (1u << 8) | (1u << 10) | (1u << 25), 0u) ||
	    epCmd(1u, kDepcmdSetXferRsc, 1u, 0u, 0u)) {
#if defined(ARM64_BOARD_CONFIG_MH2LM)
		IOQcomDWC3::epcmdPhyEndStatic();
#endif
		SWEET_LOG_ERROR("SWEET USB: soft-reset (%s) ep0 setup failed\n", reason ? reason : "?");
		return;
	}
	dwcWr(kRegDalepena, 0x3u);
	dwcWr(kRegGevntsiz, dwcRd(kRegGevntsiz) & ~kUdIntMask);

	int vbus = __atomic_load_n(&fVbusPresent, __ATOMIC_ACQUIRE);
	if (vbus) {
		dwcWr(kRegDctl, dwcRd(kRegDctl) | kDctlRunStop);
		for (int i = 0; i < 500 && (dwcRd(kRegDsts) & kDstsDevctrlhlt); i++) {
			delay(100);
		}
		startSetup();
	}
	uint32_t dsts = dwcRd(kRegDsts);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	IOQcomDWC3::epcmdPhyEndStatic();
#endif
	fSoftResets++;
	SWEET_LOG_INFO("SWEET USB: soft-reset #%u (%s) vbus=%d dsts=0x%08x\n",
	    fSoftResets, reason ? reason : "?", vbus, dsts);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	IOQcomDWC3::notifyLinkStatic(vbus ? 1u : 0u, dsts);
	if (!vbus) {
		IOQcomDWC3::notifyConfigStatic(false, 0u, dsts);
	}
#endif
}

uint32_t
SweetUsbGadget::buildStringDesc(unsigned idx, uint8_t *out)
{
	if (idx == 0u) {
		out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04; /* en-US */
		return 4u;
	}
	if (idx >= sizeof(kUsbStrings) / sizeof(kUsbStrings[0])) {
		return 0u;
	}
	const char *str = kUsbStrings[idx];
	uint32_t n = 2u;
	for (; *str && n < 126u; str++) {
		out[n++] = (uint8_t)*str;
		out[n++] = 0u;
	}
	out[0] = (uint8_t)n;
	out[1] = 3u;
	return n;
}

void
SweetUsbGadget::notifySerialState(void)
{
	uint8_t *n = (uint8_t *)(fDma + kUdNotify);
	n[0] = 0xa1; n[1] = 0x20;       /* SERIAL_STATE */
	n[2] = 0; n[3] = 0;             /* wValue */
	n[4] = 0; n[5] = 0;             /* wIndex: interface 0 */
	n[6] = 2; n[7] = 0;             /* wLength: 2 */
	n[8] = fDtr ? 0x03 : 0x00;      /* DCD | DSR */
	n[9] = 0;
	(void)startTrb(kEpInt, kUdTrbInt, kUdNotify, 10u, kTrbCtlNormal);
}

void
SweetUsbGadget::rxArm(void)
{
	(void)startTrb(kEpRx, kUdTrbRx, kUdRx, currentBulkMps(), kTrbCtlNormal);
}

void
SweetUsbGadget::configureDataEps(void)
{
	if (fConfigured) {
		return;
	}
	uint32_t mps = currentBulkMps();
	if (epCmd(0u, kDepcmdDepStartCfg | (2u << 16), 0u, 0u, 0u) ||
	    epCmd(kEpRx, kDepcmdSetEpConfig, (2u << 1) | (mps << 3), (1u << 8) | ((uint32_t)kEpRx << 25), 0u) ||
	    epCmd(kEpRx, kDepcmdSetXferRsc, 1u, 0u, 0u) ||
	    epCmd(kEpTx, kDepcmdSetEpConfig, (2u << 1) | (mps << 3) | (1u << 17), (1u << 8) | ((uint32_t)kEpTx << 25), 0u) ||
	    epCmd(kEpTx, kDepcmdSetXferRsc, 1u, 0u, 0u) ||
	    epCmd(kEpInt, kDepcmdSetEpConfig, (3u << 1) | (16u << 3) | (2u << 17),
	    (1u << 8) | (7u << 16) | ((uint32_t)kEpInt << 25), 0u) ||
	    epCmd(kEpInt, kDepcmdSetXferRsc, 1u, 0u, 0u)) {
		SWEET_LOG_ERROR("SWEET USB: data endpoints setup failed\n");
		return;
	}
	dwcWr(kRegDalepena, dwcRd(kRegDalepena) | (1u << kEpRx) | (1u << kEpTx) | (1u << kEpInt));
	__atomic_store_n(&fConfigured, true, __ATOMIC_RELEASE);
	rxArm();
	notifySerialState();
	SWEET_LOG_INFO("SWEET USB: ACM endpoints configured mps=%u\n", mps);
}

void
SweetUsbGadget::handleSetup(void)
{
	const uint8_t *st = (const uint8_t *)(fDma + kUdSetup);
	uint8_t *data = (uint8_t *)(fDma + kUdData);
	uint8_t type = st[0], req = st[1];
	uint16_t value = (uint16_t)(st[2] | (st[3] << 8));
	uint16_t index = (uint16_t)(st[4] | (st[5] << 8));
	uint16_t length = (uint16_t)(st[6] | (st[7] << 8));
	uint32_t n = 0;
	bool ok = true;

	if (fEvents <= 200u) {
		SWEET_LOG_DEBUG("SWEET USB: setup %02x %02x %04x %04x len %u\n", type, req, value, index, length);
	}
	fDataIn = (type & 0x80u) != 0u;
	if ((type & 0x60u) == 0x20u) { /* CDC class request */
		switch (req) {
		case 0x20: /* SET_LINE_CODING */
			ok = (length == 7u);
			break;
		case 0x21: /* GET_LINE_CODING: 115200 8N1 */
			data[0] = 0x00; data[1] = 0xc2; data[2] = 0x01; data[3] = 0x00;
			data[4] = 0;
			data[5] = 0;
			data[6] = 8;
			n = 7u;
			ok = (length >= 7u);
			break;
		case 0x22: /* SET_CONTROL_LINE_STATE: bit0 DTR, bit1 RTS */
			fDtr = (value & 1u) != 0u;
			ok = (length == 0u);
			if (ok) {
				SWEET_LOG_INFO("SWEET USB: port %s by the host\n", fDtr ? "opened" : "closed");
				notifySerialState();
			}
			break;
		case 0x23: /* SEND_BREAK */
			ok = (length == 0u);
			break;
		default:
			ok = (length == 0u);
			break;
		}
	} else if ((type & 0x60u) != 0u) {
		ok = false;
	} else if (req == 6u) { /* GET_DESCRIPTOR */
		switch (value >> 8) {
		case 1:
			memcpy(data, kDevDesc, sizeof(kDevDesc));
			n = sizeof(kDevDesc);
			break;
		case 2: {
			uint32_t mps = currentBulkMps();
			memcpy(data, kCfgDesc, sizeof(kCfgDesc));
			data[kCfgDescBulkInMpsOff] = (uint8_t)(mps & 0xffu);
			data[kCfgDescBulkInMpsOff + 1u] = (uint8_t)((mps >> 8) & 0xffu);
			data[kCfgDescBulkOutMpsOff] = (uint8_t)(mps & 0xffu);
			data[kCfgDescBulkOutMpsOff + 1u] = (uint8_t)((mps >> 8) & 0xffu);
			n = sizeof(kCfgDesc);
			break;
		}
		case 3:
			n = buildStringDesc(value & 0xffu, data);
			ok = n != 0u;
			break;
		case 6: /* DEVICE_QUALIFIER */
			memcpy(data, kDevQualDesc, sizeof(kDevQualDesc));
			n = sizeof(kDevQualDesc);
			break;
		case 7: { /* OTHER_SPEED_CONFIGURATION */
			uint32_t otherMps = (currentBulkMps() == kUdBulkMpsHs) ? kUdBulkMpsFs : kUdBulkMpsHs;
			memcpy(data, kCfgDesc, sizeof(kCfgDesc));
			data[1] = 7u;
			data[kCfgDescBulkInMpsOff] = (uint8_t)(otherMps & 0xffu);
			data[kCfgDescBulkInMpsOff + 1u] = (uint8_t)((otherMps >> 8) & 0xffu);
			data[kCfgDescBulkOutMpsOff] = (uint8_t)(otherMps & 0xffu);
			data[kCfgDescBulkOutMpsOff + 1u] = (uint8_t)((otherMps >> 8) & 0xffu);
			n = sizeof(kCfgDesc);
			break;
		}
		default: ok = false; break;
		}
	} else if (req == 5u) { /* SET_ADDRESS */
		uint32_t dcfg = dwcRd(kRegDcfg) & ~(0x7fu << 3);
		dwcWr(kRegDcfg, dcfg | ((uint32_t)(value & 0x7fu) << 3));
		SWEET_LOG_DEBUG("SWEET USB: address %u\n", value & 0x7fu);
	} else if (req == 9u) { /* SET_CONFIGURATION */
		if (value == 1u) {
			configureDataEps();
		} else if (value == 0u) {
			__atomic_store_n(&fConfigured, false, __ATOMIC_RELEASE);
			stopDataEps();
		}
		notifyLog();
		SWEET_LOG_INFO("SWEET USB: configured (%u)\n", value);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
		IOQcomDWC3::notifyConfigStatic(fConfigured,
		    fConfigured ? ((uint32_t)kCfgDesc[8] * 2u) : 100u, dwcRd(kRegDsts));
#endif
	} else if (req == 8u) { /* GET_CONFIGURATION */
		data[0] = fConfigured ? 1 : 0; n = 1u;
	} else if (req == 0u) { /* GET_STATUS */
		data[0] = 0; data[1] = 0; n = 2u;
	} else if (req == 11u) { /* SET_INTERFACE */
	} else if (req == 10u) { /* GET_INTERFACE */
		data[0] = 0; n = 1u;
	} else if (req == 1u || req == 3u) { /* CLEAR/SET_FEATURE */
	} else {
		ok = false;
	}
	if (!ok) {
		SWEET_LOG_WARN("SWEET USB: stall %02x %02x\n", type, req);
		stallEp0();
		return;
	}
	if (length == 0u) {
		fState = kEp0WaitStatus2;
		return;
	}
	fState = kEp0Data;
	if (fDataIn) {
		if (n > length) {
			n = length;
		}
		startEp0(1u, kUdData, n, kTrbCtlData);
	} else {
		uint32_t dlen = length > 512u ? 512u : length;
		startEp0(0u, kUdData, dlen, kTrbCtlData);
	}
}

void
SweetUsbGadget::handleVbusSession(int present)
{
	if (fQs == 0 || fVbusMode < 1 || !fVbusSyncEn) {
		return;
	}
	__atomic_store_n(&fVbusPresent, present ? 1 : 0, __ATOMIC_RELEASE);
	uint32_t hs = rd32(fQs, kQscratchHsPhyCtrl);
	uint32_t next;
	if (present) {
		next = hs | kUtmiOtgVbusValid | kSwSessvldSel;
	} else {
		next = (hs | kSwSessvldSel) & ~kUtmiOtgVbusValid;
		__atomic_store_n(&fConfigured, false, __ATOMIC_RELEASE);
		fDtr = false;
	}
	if (next != hs) {
		*(volatile uint32_t *)(fQs + kQscratchHsPhyCtrl) = next;
		__asm__ volatile ("dsb sy" ::: "memory");
		SWEET_LOG_INFO("SWEET USB: VBUS %s -> QSCRATCH HS_PHY_CTRL 0x%08x -> 0x%08x\n",
		    present ? "rise" : "drop", hs, rd32(fQs, kQscratchHsPhyCtrl));
		__atomic_fetch_or(&fResetPending, present ? kResetVbusRise : kResetVbusDrop, __ATOMIC_ACQ_REL);
		thread_wakeup((event_t)&fIrqSleepChan);
	}
}

void
SweetUsbGadget::vbusSessionCallback(int present)
{
	sInstance.handleVbusSession(present);
}

void
SweetUsbGadget::logWorkerLoop(void)
{
	fLogPos = sweet_log_position();
	fLogPos = fLogPos > 65536ULL ? fLogPos - 65536ULL : 0ULL;
	__atomic_store_n(&fLogStarted, 1u, __ATOMIC_RELEASE);
	for (;;) {
		if (__atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE) == 3u) {
			break;
		}
		__atomic_store_n(&fLogPending, 0u, __ATOMIC_RELEASE);
		if (__atomic_load_n(&fConfigured, __ATOMIC_ACQUIRE) && !fTxBusy) {
			uint64_t next = fLogPos;
			uint32_t mps = currentBulkMps();
			uint32_t n = sweet_log_copy(&next, (char *)(fDma + kUdTx), kUdTxMax);
			if (n > 1u && (n % mps) == 0u) {
				next = fLogPos;
				n = sweet_log_copy(&next, (char *)(fDma + kUdTx), n - 1u);
			}
			if (n) {
				txLockAcquire();
				if (__atomic_load_n(&fConfigured, __ATOMIC_ACQUIRE) && !fTxBusy) {
					fLogPosNext = next;
					fTxBusy = true;
					fPosted += n;
					fTxSubmitted++;
					if (fTxSubmitted <= 3u) {
						SWEET_LOG_DEBUG("SWEET USB: console TX submit %u bytes\n", n);
					}
					if (startTrb(kEpTx, kUdTrbTx, kUdTx, n, kTrbCtlNormal) != 0) {
						fTxBusy = false;
						if (++fTxErrors <= 3u) {
							SWEET_LOG_WARN("SWEET USB: console TX submit failed\n");
						}
					}
				}
				txLockRelease();
			}
		}
		(void)assert_wait((event_t)&fLogChan, THREAD_UNINT);
		if (__atomic_exchange_n(&fLogPending, 0u, __ATOMIC_ACQ_REL)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	__atomic_store_n(&fLogStarted, 0u, __ATOMIC_RELEASE);
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

void
SweetUsbGadget::handleEvent(uint32_t ev)
{
	if (ev & 1u) { /* device event */
		uint32_t type = (ev >> 8) & 0xfu;
		if (type == 1u) { /* USB reset */
			__atomic_store_n(&fConfigured, false, __ATOMIC_RELEASE);
			fDtr = false;
			stopDataEps();
			ep0ResetToSetup("reset");
			dwcWr(kRegDcfg, dwcRd(kRegDcfg) & ~(0x7fu << 3));
			notifyLog();
			SWEET_LOG_INFO("SWEET USB: bus reset\n");
#if defined(ARM64_BOARD_CONFIG_MH2LM)
			uint32_t rstDsts = dwcRd(kRegDsts);
			IOQcomDWC3::notifyLinkStatic(1u, rstDsts);
			IOQcomDWC3::notifyConfigStatic(false, 100u, rstDsts);
#endif
		} else if (type == 2u) { /* connect done */
			uint32_t dsts = dwcRd(kRegDsts);
			uint32_t speed = dsts & 7u;
			__atomic_store_n(&fSpeed, speed, __ATOMIC_RELEASE);
			uint32_t ep0Mps = (speed == 4u) ? 512u : 64u;
			(void)epCmd(0u, kDepcmdSetEpConfig, (0u << 1) | (ep0Mps << 3) | (2u << 30),
			    (1u << 8) | (1u << 10) | (0u << 25), 0u);
			(void)epCmd(1u, kDepcmdSetEpConfig, (0u << 1) | (ep0Mps << 3) | (2u << 30),
			    (1u << 8) | (1u << 10) | (1u << 25), 0u);
			if (fState == kEp0Setup && !fEpActive[0]) {
				startSetup();
			}
			SWEET_LOG_INFO("SWEET USB: connected, speed %u mps %u\n", speed, currentBulkMps());
#if defined(ARM64_BOARD_CONFIG_MH2LM)
			IOQcomDWC3::notifyLinkStatic(1u, dsts);
			IOQcomDWC3::notifyConfigStatic(false, (speed == 4u) ? 150u : 100u, dsts);
#endif
		} else if (type == 0u) { /* disconnect */
			__atomic_store_n(&fConfigured, false, __ATOMIC_RELEASE);
			fDtr = false;
			stopDataEps();
			ep0ResetToSetup("disconnect");
			SWEET_LOG_INFO("SWEET USB: disconnect\n");
#if defined(ARM64_BOARD_CONFIG_MH2LM)
			IOQcomDWC3::notifyLinkStatic(0u, dwcRd(kRegDsts));
#endif
		} else if (type == 4u) { /* wakeup / resume */
			SWEET_LOG_INFO("SWEET USB: resume\n");
#if defined(ARM64_BOARD_CONFIG_MH2LM)
			IOQcomDWC3::notifyLinkStatic(1u, dwcRd(kRegDsts));
#endif
		} else if (type == 6u) { /* U3/L2/L1 suspend */
			SWEET_LOG_INFO("SWEET USB: suspend\n");
#if defined(ARM64_BOARD_CONFIG_MH2LM)
			IOQcomDWC3::notifyLinkStatic(2u, dwcRd(kRegDsts));
#endif
		}
		return;
	}
	unsigned ep = (ev >> 1) & 0x1fu;
	unsigned type = (ev >> 6) & 0xfu;
	unsigned status = (ev >> 12) & 0xfu;

	if (ep == kEpTx && type == 1u) {
		txLockAcquire();
		fEpActive[kEpTx] = false;
		fEpRsc[kEpTx] = 0u;
		fLogPos = fLogPosNext;
		fTxBusy = false;
		txLockRelease();
		notifyLog();
		if (++fTxCompleted <= 3u) {
			SWEET_LOG_DEBUG("SWEET USB: console TX complete %u\n", fTxCompleted);
		}
		return;
	}
	if (type == 1u && ep < kUdMaxEps) {
		fEpActive[ep] = false;
		fEpRsc[ep] = 0u;
	}
	if (ep == kEpRx && type == 1u) {
		if (__atomic_load_n(&fConfigured, __ATOMIC_ACQUIRE)) {
			rxArm();
		}
		return;
	}
	if (ep == kEpInt && type == 1u) {
		return;
	}
	if (ep > 1u) {
		return;
	}
	if (type == 1u) { /* XferComplete */
		switch (fState) {
		case kEp0Setup:
			syncDma(kUdSetup, 8u);
			handleSetup();
			break;
		case kEp0Data:
			fState = kEp0WaitStatus3;
			break;
		case kEp0Status:
			startSetup();
			break;
		default:
			break;
		}
		return;
	}
	if (type == 3u && status == 1u && fState == kEp0Data) {
		unsigned expectEp = fDataIn ? 1u : 0u;
		if (ep != expectEp) {
			endTransfer(expectEp, false);
			stallEp0();
			return;
		}
	}
	if (type == 3u && status == 2u) { /* XferNotReady, control status phase */
		if (fState == kEp0WaitStatus2 || fState == kEp0WaitStatus3) {
			uint32_t ctl = fState == kEp0WaitStatus3 ? kTrbCtlStatus3 : kTrbCtlStatus2;
			fState = kEp0Status;
			startEp0(ep, kUdData, 0u, ctl);
		}
	}
}

void
SweetUsbGadget::eventWorkerLoop(void)
{
	for (;;) {
		unsigned observed = __atomic_load_n(&fIrqHits, __ATOMIC_ACQUIRE);
		unsigned irqState = __atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE);
		if (irqState == 3u) {
			break;
		}
		uint32_t resetMask = __atomic_exchange_n(&fResetPending, 0u, __ATOMIC_ACQ_REL);
		if (resetMask != 0u) {
			const char *why = (resetMask & kResetEpTimeout) ? "ep-timeout"
			    : (resetMask & kResetVbusRise) ? "vbus-rise" : "vbus-drop";
			softResetController(why);
			if (irqState == 2u) {
				unsigned expected = 2u;
				if (__atomic_compare_exchange_n(&fIrqState, &expected,
				    1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					gicWr(0x100u + 4u * kUdIrqWord, kUdIrqBit);
				}
			}
			continue;
		}
		uint32_t count = dwcRd(kRegGevntcount) & 0xffffu;
		if (count) {
			syncDma(kUdEvt, kUdEvtSize);
			for (uint32_t done = 0; done < count; done += 4u) {
				uint32_t ev = *(volatile uint32_t *)(fDma + kUdEvt + fEvtPos);
				fEvtPos = (fEvtPos + 4u) % kUdEvtSize;
				if (fEvents++ < 200u) {
					SWEET_LOG_DEBUG("SWEET USB: event 0x%08x\n", ev);
				}
				handleEvent(ev);
				if (__atomic_load_n(&fResetPending, __ATOMIC_ACQUIRE) != 0u) {
					break;
				}
			}
			dwcWr(kRegGevntcount, count);
		}
		if (__atomic_load_n(&fResetPending, __ATOMIC_ACQUIRE) != 0u) {
			if (irqState == 2u) {
				unsigned expected = 2u;
				if (__atomic_compare_exchange_n(&fIrqState, &expected,
				    1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					gicWr(0x100u + 4u * kUdIrqWord, kUdIrqBit);
				}
			}
			continue;
		}
		if (__atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE) == 3u) {
			break;
		}
		if (irqState == 2u) {
			if (count == 0u && ++fIrqEmpty >= 16u) {
				irqFail("16 empty IRQ wakeups");
				break;
			}
			if (count) {
				fIrqEmpty = 0u;
			}
			if (observed <= 16u || (observed & 255u) == 0u) {
				SWEET_LOG_INFO("SWEET USB IRQ: hit irq=%u bytes=%u events=%u empty=%u\n",
				    observed, count, fEvents, fIrqEmpty);
			}
			if ((observed & 127u) == 0u) {
				SWEET_LOG_INFO("SWEET USB IRQ: counters hits=%u empty=%u count=%u TX=%u/%u err=%u\n",
				    observed, fIrqEmpty, dwcRd(kRegGevntcount) & 0xffffu,
				    fTxCompleted, fTxSubmitted, fTxErrors);
			}
			unsigned expected = 2u;
			if (!__atomic_compare_exchange_n(&fIrqState, &expected,
			    1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				break;
			}
			gicWr(0x100u + 4u * kUdIrqWord, kUdIrqBit);
			if (__atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE) == 3u) {
				gicWr(0x180u + 4u * kUdIrqWord, kUdIrqBit);
				break;
			}
		}
		if ((dwcRd(kRegGevntcount) & 0xffffu) != 0u) {
			continue;
		}
		irqWait(observed);
	}
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

void
SweetUsbGadget::bringupThreadEntry(void *arg, wait_result_t wr __unused)
{
	int delayS = 15;
	(void)PE_parse_boot_argn("sweetusbdelay", &delayS, sizeof(delayS));
	if (delayS < 0) {
		delayS = 0;
	}
	if (delayS > 0) {
		SWEET_LOG_INFO("SWEET USB: waiting %d s before touching the controller\n", delayS);
		sInstance.sleepMs((unsigned)delayS * 1000u);
	}
	sInstance.gadgetStart((vm_offset_t)arg);
}

void
SweetUsbGadget::eventThreadEntry(void *arg __unused, wait_result_t wr __unused)
{
	sInstance.eventWorkerLoop();
}

void
SweetUsbGadget::logThreadEntry(void *arg __unused, wait_result_t wr __unused)
{
	sInstance.logWorkerLoop();
}

void
SweetUsbGadget::gadgetStart(vm_offset_t dwc)
{
	thread_t thread;

	fDwc = dwc;
	SWEET_LOG_DEBUG("SWEET USB: gadget step 0: DMA\n");
	int dmaMb = 0;
	(void)PE_parse_boot_argn("sweetusbdma", &dmaMb, sizeof(dmaMb));
	if (dmaMb > 0) {
		fDmaPa = (uint64_t)dmaMb << 20;
		fDma = ml_io_map((vm_offset_t)fDmaPa, kUdSize);
		if (fDma == 0) {
			SWEET_LOG_ERROR("SWEET USB: cannot map DMA at 0x%llx\n", (unsigned long long)fDmaPa);
			return;
		}
		bzero((void *)fDma, kUdSize);
		SWEET_LOG_DEBUG("SWEET USB: DMA forced to 0x%llx (sweetusbdma=%d)\n",
		    (unsigned long long)fDmaPa, dmaMb);
	} else {
		if (kmem_alloc_contig(kernel_map, &fDma, kUdSize, PAGE_MASK, 0, 0,
		    (kma_flags_t)(KMA_DATA | KMA_ZERO | KMA_PERMANENT), VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			SWEET_LOG_ERROR("SWEET USB: no DMA memory\n");
			return;
		}
		ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)fDma);
		if (!pn) {
			SWEET_LOG_ERROR("SWEET USB: DMA memory has no physical page\n");
			return;
		}
		fDmaPa = ptoa_64(pn);
		SWEET_LOG_DEBUG("SWEET USB: DMA at 0x%llx (%s)\n", (unsigned long long)fDmaPa,
		    (fDmaPa + kUdSize - 1u) >> 32 ? "above 4 GiB" : "below 4 GiB");
	}

	SWEET_LOG_DEBUG("SWEET USB: gadget step 1: DCTL soft reset (GCTL 0x%08x)\n", dwcRd(kRegGctl));
	dwcWr(kRegDctl, kDctlCsftrst);
	int i;
	for (i = 0; i < 500 && (dwcRd(kRegDctl) & kDctlCsftrst); i++) {
		delay(1000);
	}
	if (dwcRd(kRegDctl) & kDctlCsftrst) {
		SWEET_LOG_ERROR("SWEET USB: soft reset stuck after %d ms, GCTL 0x%08x DCFG 0x%08x\n",
		    i, dwcRd(kRegGctl), dwcRd(kRegDcfg));
		return;
	}
	SWEET_LOG_INFO("SWEET USB: soft reset done after %d ms, GCTL 0x%08x DCFG 0x%08x\n",
	    i, dwcRd(kRegGctl), dwcRd(kRegDcfg));

	SWEET_LOG_DEBUG("SWEET USB: GTXFIFOSIZ %08x %08x %08x %08x GRXFIFOSIZ %08x GHWPARAMS3 %08x\n",
	    dwcRd(0xc300u), dwcRd(0xc304u), dwcRd(0xc308u), dwcRd(0xc30cu),
	    dwcRd(0xc380u), dwcRd(0xc14cu));
	SWEET_LOG_DEBUG("SWEET USB: gadget step 2: event buffer + DCFG/DEVTEN\n");
	dwcWr(kRegGevntadrHi, 0xffffffffu);
	uint32_t hiProbe = dwcRd(kRegGevntadrHi);
	dwcWr(kRegGevntadrHi, 0u);
	SWEET_LOG_DEBUG("SWEET USB: GEVNTADRHI kept 0x%08x of 0xffffffff (%s)\n", hiProbe,
	    (hiProbe >> 8) ? "64-bit addresses" : "32-bit addresses only");

	dwcWr(kRegGevntadrLo, (uint32_t)(fDmaPa + kUdEvt));
	dwcWr(kRegGevntadrHi, (uint32_t)((fDmaPa + kUdEvt) >> 32));
	dwcWr(kRegGevntsiz, kUdIntMask | kUdEvtSize);
	dwcWr(kRegGevntcount, dwcRd(kRegGevntcount) & 0xffffu);
	fEvtPos = 0u;
	SWEET_LOG_DEBUG("SWEET USB: GEVNTADR readback 0x%08x%08x size 0x%08x\n",
	    dwcRd(kRegGevntadrHi), dwcRd(kRegGevntadrLo), dwcRd(kRegGevntsiz));
	fGicd = ml_io_map(kUdGicdPa, 0x10000u);
	fIrqReady = fGicd && gicConfigure() && gicProbe();
	if (!fIrqReady) {
		SWEET_LOG_ERROR("SWEET USB IRQ: GIC setup failed; gadget disabled\n");
		return;
	}

	uint32_t dcfg = dwcRd(kRegDcfg) & ~(7u | (0x7fu << 3));
	dwcWr(kRegDcfg, dcfg);
	dwcWr(kRegDevten, 0x57u);

	SWEET_LOG_DEBUG("SWEET USB: gadget step 3: endpoint 0 setup\n");
	if (epCmd(0u, kDepcmdDepStartCfg, 0u, 0u, 0u) ||
	    epCmd(0u, kDepcmdSetEpConfig, (0u << 1) | (64u << 3), (1u << 8) | (1u << 10) | (0u << 25), 0u) ||
	    epCmd(0u, kDepcmdSetXferRsc, 1u, 0u, 0u) ||
	    epCmd(1u, kDepcmdSetEpConfig, (0u << 1) | (64u << 3), (1u << 8) | (1u << 10) | (1u << 25), 0u) ||
	    epCmd(1u, kDepcmdSetXferRsc, 1u, 0u, 0u)) {
		SWEET_LOG_ERROR("SWEET USB: endpoint 0 setup failed\n");
		return;
	}
	SWEET_LOG_DEBUG("SWEET USB: gadget step 4: DALEPENA + setup engine\n");
	int maxstep = 99;
	(void)PE_parse_boot_argn("sweetusbstep", &maxstep, sizeof(maxstep));
	if (maxstep < 4) {
		SWEET_LOG_INFO("SWEET USB: stopping before step 4 (sweetusbstep=%d)\n", maxstep);
		return;
	}
	SWEET_LOG_DEBUG("SWEET USB:   - DALEPENA write\n");
	markWrite(kMarkDale);
	dwcWr(kRegDalepena, 0x3u);
	markWrite(kMarkDaleOk);
	markWrite(kMarkStep4Ok);
	SWEET_LOG_DEBUG("SWEET USB:   - step 4 done\n");

	int vbus = SWEET_DEV_USB_VBUS_DEFAULT;
	(void)PE_parse_boot_argn("sweetvbus", &vbus, sizeof(vbus));
	if (maxstep < 5) {
		SWEET_LOG_INFO("SWEET USB: stopping before step 5 (sweetusbstep=%d)\n", maxstep);
		return;
	}
	SWEET_LOG_DEBUG("SWEET USB: gadget step 5: QSCRATCH mode %d (0 none, 1 HS, 2 HS+SS)\n", vbus);
	markWrite(kMarkStep5);
	vm_offset_t qs = ml_io_map(kQscratchPa, 0x100u);
	fQs = qs;
	fVbusMode = vbus;
	int vbusSync = 1;
	(void)PE_parse_boot_argn("sweetusbvbus", &vbusSync, sizeof(vbusSync));
	fVbusSyncEn = vbusSync ? 1 : 0;
	if (qs != 0) {
		uint32_t hs = rd32(qs, kQscratchHsPhyCtrl);
		uint32_t ss = rd32(qs, kQscratchSsPhyCtrl);
		SWEET_LOG_DEBUG("SWEET USB: QSCRATCH HS_PHY_CTRL 0x%08x SS_PHY_CTRL 0x%08x GENERAL_CFG 0x%08x\n",
		    hs, ss, rd32(qs, 0x08u));
		if (vbus >= 1) {
			SWEET_LOG_DEBUG("SWEET USB:   - HS VBUS override write\n");
			*(volatile uint32_t *)(qs + kQscratchHsPhyCtrl) = hs | kUtmiOtgVbusValid | kSwSessvldSel;
			__asm__ volatile ("dsb sy" ::: "memory");
			hs = rd32(qs, kQscratchHsPhyCtrl);
			SWEET_LOG_DEBUG("SWEET USB:   - HS_PHY_CTRL now 0x%08x\n", hs);
		}
		if (vbus >= 2) {
			SWEET_LOG_DEBUG("SWEET USB:   - SS PHY write\n");
			*(volatile uint32_t *)(qs + kQscratchSsPhyCtrl) = ss | kLane0PwrPresent;
			__asm__ volatile ("dsb sy" ::: "memory");
			SWEET_LOG_DEBUG("SWEET USB:   - SS_PHY_CTRL now 0x%08x\n", rd32(qs, kQscratchSsPhyCtrl));
		}
	}
	if (vbus == 3) {
		vm_offset_t phy2 = ml_io_map(kQusb2Pa, kQusb2Size);
		if (phy2 != 0) {
			uint8_t c1 = *(volatile uint8_t *)(phy2 + 0x58u);
			uint8_t c2 = *(volatile uint8_t *)(phy2 + 0x60u);
			SWEET_LOG_DEBUG("SWEET USB:   - PHY VBUS override (COMMON1 0x%02x CTRL1 0x%02x)\n", c1, c2);
			*(volatile uint8_t *)(phy2 + 0x58u) = (uint8_t)(c1 | (1u << 4));
			*(volatile uint8_t *)(phy2 + 0x60u) = (uint8_t)(c2 | 1u);
			__asm__ volatile ("dsb sy" ::: "memory");
			SWEET_LOG_DEBUG("SWEET USB:   - PHY now COMMON1 0x%02x CTRL1 0x%02x\n",
			    *(volatile uint8_t *)(phy2 + 0x58u), *(volatile uint8_t *)(phy2 + 0x60u));
		}
	}

	if (maxstep < 6) {
		SWEET_LOG_INFO("SWEET USB: stopping before step 6 (sweetusbstep=%d)\n", maxstep);
		return;
	}
	SWEET_LOG_DEBUG("SWEET USB: GCTL PRTCAPDIR was %u\n", (dwcRd(kRegGctl) >> 12) & 3u);
	dwcWr(kRegGctl, (dwcRd(kRegGctl) & ~(3u << 12)) | (2u << 12));
	SWEET_LOG_DEBUG("SWEET USB: gadget step 6: RUN_STOP\n");
	markWrite(kMarkRun);
	dwcWr(kRegDctl, dwcRd(kRegDctl) | kDctlRunStop);
	markWrite(kMarkRunOk);
	for (i = 0; i < 500 && (dwcRd(kRegDsts) & kDstsDevctrlhlt); i++) {
		delay(1000);
	}
	uint32_t runDsts = dwcRd(kRegDsts);
	SWEET_LOG_INFO("SWEET USB: running (DSTS 0x%08x after %d ms), DMA at 0x%llx\n",
	    runDsts, i, (unsigned long long)fDmaPa);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	IOQcomDWC3::notifyGadgetStatic(true, runDsts);
	IOQcomDWC3::setVbusHookStatic(&SweetUsbGadget::vbusSessionCallback);
#endif
	SWEET_LOG_DEBUG("SWEET USB:   - arming ep0 setup now that the controller runs\n");
	startSetup();
	if (!irqArm()) {
		SWEET_LOG_ERROR("SWEET USB IRQ: arm failed; gadget disabled\n");
		return;
	}
	if (kernel_thread_start(&SweetUsbGadget::eventThreadEntry, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		irqFail("event worker creation");
		return;
	}
	if (kernel_thread_start(&SweetUsbGadget::logThreadEntry, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		irqFail("log worker creation");
	}
}

} // namespace

#if defined(ARM64_BOARD_CONFIG_MH2LM)
void
IOQcomDWC3::startGadgetPlatform(void)
{
	SweetUsbGadget::shared().probeAndStart();
}
#endif

extern "C" void
sweet_usb_log_notify(void)
{
	SweetUsbGadget::shared().notifyLog();
}

extern "C" bool
sweet_usb_irq(unsigned int intid)
{
	return SweetUsbGadget::shared().handleIrq(intid);
}

#endif /* ARM64_BOARD_CONFIG_SWEET && SWEET_DEV_USB */
