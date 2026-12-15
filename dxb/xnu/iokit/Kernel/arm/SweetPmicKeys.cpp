/*
 * MH2LM PMIC keys IOService driven by SweetSpmiInterruptMux.
 * Volume-up is PM6150L SID 4 (not PM6150 SID 0). Key state is read through
 * PMIC observer channels while SweetSpmiInterruptMux owns IRQ routing and ACK.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetPmicKeys.h"
#include "IOQcomPDC.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/sweet_dev.h>
#include "../../../bsd/dev/sweet_spmi.h"
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" {
vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
void        ml_io_unmap(vm_offset_t, vm_size_t);
kern_return_t thread_terminate(thread_t);
void        sweet_hid_key(int key, int down);
void        delay(int usec);
}

#ifndef SWEET_DEV_VOL_GPIO_SID
#define SWEET_DEV_VOL_GPIO_SID 4
#endif
#ifndef SWEET_DEV_VOL_DOWN_PON
#define SWEET_DEV_VOL_DOWN_PON 1
#endif

class SweetPmicKeysDevice : public IOService {
	OSDeclareDefaultStructors(SweetPmicKeysDevice);
};
OSDefineMetaClassAndStructors(SweetPmicKeysDevice, IOService);
OSDefineMetaClassAndStructors(SweetPmicKeys, IOService);

vm_offset_t
SweetPmicKeys::mapIo(vm_offset_t address, vm_size_t size)
{
	return ml_io_map_unmappable(address, size, VM_WIMG_IO);
}

void
SweetPmicKeys::unmapIo(vm_offset_t address, vm_size_t size)
{
	if (address) {
		ml_io_unmap(trunc_page(address), round_page(size + (address & PAGE_MASK)));
	}
}

uint32_t
SweetPmicKeys::readReg32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

uint16_t
SweetPmicKeys::gpioPpid(uint32_t rtAddr)
{
	return (uint16_t)(((SWEET_DEV_VOL_GPIO_SID & 0xffu) << 8) |
	    ((rtAddr >> 8) & 0xffu));
}

uint16_t
SweetPmicKeys::findApid(uint16_t ppid, uint32_t count) const
{
	uint16_t found = kNoApid;
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t map = readReg32(fCore, 0x900u + 4u * i);
		if (map == 0 || ((map >> 8) & 0xfffu) != ppid) {
			continue;
		}
		uint32_t owner = readReg32(fCnfg, 0x700u + 4u * i) & 7u;
		if (found == kNoApid || owner == 0) {
			found = (uint16_t)i;
		}
	}
	return found;
}

bool
SweetPmicKeys::readByte(uint16_t apid, uint16_t addr, uint8_t *out)
{
	if (apid == kNoApid) {
		return false;
	}
	sweet_spmi_irq_lock();
	uint32_t off = 0x80u * apid; /* obs + EE(0)*0x10000 */
	uint32_t cmd = (1u << 27) | ((uint32_t)(addr & 0xffu) << 4);
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(fObs + off) = cmd; /* EXT_READL, one byte */
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 1000; ++i) {
		fLastStatus = readReg32(fObs, off + 0x08u);
		if (fLastStatus & 1u) {
			if (fLastStatus & 0x0eu) {
				sweet_spmi_irq_unlock();
				return false;
			}
			*out = (uint8_t)readReg32(fObs, off + 0x18u);
			sweet_spmi_irq_unlock();
			return true;
		}
		delay(1);
	}
	sweet_spmi_irq_unlock();
	return false;
}

bool
SweetPmicKeys::gpioInputOk(uint16_t apid, uint32_t rt,
    uint8_t *modeOut, uint8_t *enOut, uint8_t *subtypeOut)
{
	uint8_t mode = 0, en = 0, subtype = 0;
	if (!readByte(apid, (uint16_t)(rt + 0x30u), &mode) ||
	    !readByte(apid, (uint16_t)(rt + 0x36u), &en) ||
	    !readByte(apid, (uint16_t)(rt - 0x0bu), &subtype)) {
		return false;
	}
	*modeOut = mode;
	*enOut = en;
	*subtypeOut = subtype;
	unsigned dir = (subtype >= 0x10u && subtype <= 0x13u) ?
	    (mode & 3u) : ((mode >> 4) & 7u);
	return (en & 0x80u) != 0 && (dir == 0 || dir == 2);
}

void
SweetPmicKeys::diagPdc(void) const
{
	IOQcomPdcPinState st = {};
	IOReturn rc = IOQcomPDC::querySpi(kPmicIntid, &st);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET KEYS IRQ PDC: IOQcomPDC query failed intid=%u rc=%d\n", kPmicIntid, rc);
		return;
	}
	SWEET_LOG_DEBUG("SWEET KEYS IRQ PDC: pin=%u intid=%u enable-bank=%#x enabled=%u config=%#x (via IOQcomPDC)\n",
	    st.pin, kPmicIntid, st.bankValue, st.enabled ? 1u : 0u, st.config);
}

void
SweetPmicKeys::diagGic(void) const
{
	vm_offset_t gicd = mapIo(kGicdPa, 0x10000);
	if (!gicd) {
		SWEET_LOG_WARN("SWEET KEYS IRQ GIC: map failed pa=%#x\n", kGicdPa);
		return;
	}
	const uint32_t word = kPmicIntid / 32u;
	const uint32_t bit = kPmicIntid % 32u;
	const uint32_t group = readReg32(gicd, 0x80u + 4u * word);
	const uint32_t enabled = readReg32(gicd, 0x100u + 4u * word);
	const uint32_t pending = readReg32(gicd, 0x200u + 4u * word);
	const uint32_t active = readReg32(gicd, 0x300u + 4u * word);
	const uint32_t cfg = readReg32(gicd, 0xc00u + 4u * (kPmicIntid / 16u));
	const uint32_t priorityWord = readReg32(gicd, 0x400u + (kPmicIntid & ~3u));
	const uint32_t routerLo = readReg32(gicd, 0x6000u + 8u * kPmicIntid);
	const uint32_t routerHi = readReg32(gicd, 0x6004u + 8u * kPmicIntid);
	SWEET_LOG_DEBUG("SWEET KEYS IRQ GIC: intid=%u typer=%#x ctlr=%#x group=%u enabled=%u pending=%u active=%u cfg=%u priority=%#x router=%#x:%#x (read-only)\n",
	    kPmicIntid, readReg32(gicd, 0x004u), readReg32(gicd, 0x000u),
	    (group >> bit) & 1u, (enabled >> bit) & 1u,
	    (pending >> bit) & 1u, (active >> bit) & 1u,
	    (cfg >> (2u * (kPmicIntid % 16u))) & 3u,
	    (priorityWord >> (8u * (kPmicIntid & 3u))) & 0xffu,
	    routerHi, routerLo);
	unmapIo(gicd, 0x10000);
}

void
SweetPmicKeys::diagLine(const char *name, uint16_t apid, uint16_t rtAddr)
{
	uint8_t rt = 0, type = 0, high = 0, low = 0, enabled = 0, latched = 0;
	if (apid == kNoApid) {
		SWEET_LOG_WARN("SWEET KEYS IRQ CFG: %s skipped; no APID\n", name);
		return;
	}
	bool ok = readByte(apid, rtAddr, &rt) &&
	    readByte(apid, (uint16_t)(rtAddr + 1u), &type) &&
	    readByte(apid, (uint16_t)(rtAddr + 2u), &high) &&
	    readByte(apid, (uint16_t)(rtAddr + 3u), &low) &&
	    readByte(apid, (uint16_t)(rtAddr + 5u), &enabled) &&
	    readByte(apid, (uint16_t)(rtAddr + 8u), &latched);
	SWEET_LOG_DEBUG("SWEET KEYS IRQ CFG: %s apid=%u rt=%#x edge=%#x high=%#x low=%#x "
	    "enabled=%#x latched=%#x read-ok=%d\n", name, apid, rt, type, high,
	    low, enabled, latched, ok ? 1 : 0);
}

void
SweetPmicKeys::notifyIrq(unsigned events)
{
	(void)events;
	__atomic_add_fetch(&fIrqEvents, 1u, __ATOMIC_RELAXED);
	thread_wakeup((event_t)&fSleepChan);
}

void
SweetPmicKeys::signalFailed(void)
{
	__atomic_store_n(&fIrqFailed, 1u, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&fSleepChan);
}

void
SweetPmicKeys::handleEvent(unsigned events)
{
	if (events & 0x80000000u) {
		signalFailed();
	} else {
		notifyIrq(events);
	}
}

void
SweetPmicKeys::waitForEvent(unsigned observedEvents)
{
	(void)assert_wait((event_t)&fSleepChan, THREAD_UNINT);
	if (__atomic_load_n(&fIrqEvents, __ATOMIC_ACQUIRE) != observedEvents ||
	    __atomic_load_n(&fIrqFailed, __ATOMIC_ACQUIRE)) {
		thread_wakeup((event_t)&fSleepChan);
	}
	thread_block(THREAD_CONTINUE_NULL);
}

void
SweetPmicKeys::workerLoop(void)
{
	int state[3] = {0, 0, 0};
	unsigned errors = 0;
	for (;;) {
		if (__atomic_load_n(&fIrqFailed, __ATOMIC_ACQUIRE)) {
			for (int k = 0; k < 3; ++k) {
				if (state[k]) {
					sweet_hid_key(k, 0);
				}
			}
			SWEET_LOG_INFO("SWEET KEYS IRQ: worker stopped; pressed HID keys released\n");
			__atomic_store_n(&fWorkerRunning, 0u, __ATOMIC_RELEASE);
			thread_wakeup((event_t)&fWorkerRunning);
			(void)thread_terminate(current_thread());
			thread_block(THREAD_CONTINUE_NULL);
		}
		unsigned observedEvents = __atomic_load_n(&fIrqEvents, __ATOMIC_ACQUIRE);
		uint8_t pon = 0;
		bool pok = readByte(fPonApid, SWEET_DEV_PON_RT, &pon);
#if SWEET_DEV_KEYS_VOLUME
		uint8_t gpio = 0;
		bool gok = readByte(fGpioApid, SWEET_DEV_VOL_GPIO_RT, &gpio);
#if !SWEET_DEV_VOL_DOWN_PON
		uint8_t gpio2 = 0;
		bool g2ok = readByte(fGpio2Apid, SWEET_DEV_VOL_GPIO2_RT, &gpio2);
		int now[3] = {!!(pon & 1u), !(gpio & 1u), !(gpio2 & 1u)};
#else
		bool g2ok = true;
		int now[3] = {!!(pon & 1u), !(gpio & 1u), !!(pon & 2u)};
#endif
		if (!pok || !gok || !g2ok) {
			if ((errors++ % 250u) == 0) {
				SWEET_LOG_WARN("SWEET KEYS: read error pon-ok=%d gpio-ok=%d g2-ok=%d arb-status=%#x\n",
				    pok, gok, g2ok, fLastStatus);
			}
		} else {
			errors = 0;
		}
		for (int k = 0; k < 3; ++k) {
			bool ok = (k == 0) ? pok : (k == 1 ? gok :
			    (SWEET_DEV_VOL_DOWN_PON ? pok : g2ok));
			if (ok && now[k] != state[k]) {
				state[k] = now[k];
				SWEET_LOG_DEBUG("SWEET KEYS: key=%d down=%d pon=%#x gpio=%#x\n",
				    k, state[k], pon, gpio);
				sweet_hid_key(k, state[k]);
			}
		}
#else
		int now[3] = {!!(pon & 1u), 0, 0};
		if (!pok) {
			if ((errors++ % 250u) == 0) {
				SWEET_LOG_WARN("SWEET KEYS: read error pon-ok=%d arb-status=%#x\n",
				    pok, fLastStatus);
			}
		} else {
			errors = 0;
		}
		if (pok && now[0] != state[0]) {
			state[0] = now[0];
			SWEET_LOG_DEBUG("SWEET KEYS: key=0 down=%d pon=%#x\n", state[0], pon);
			sweet_hid_key(0, state[0]);
		}
#endif
		waitForEvent(observedEvents);
	}
}

void
SweetPmicKeys::workerEntry(void *arg, wait_result_t result)
{
	(void)result;
	SweetPmicKeys *self = (SweetPmicKeys *)arg;
	if (self) {
		self->workerLoop();
	}
}

bool
SweetPmicKeys::prepareHardware(void)
{
	int enabled = 1;
	int irqDiag = 0;
	if (fBackendStarted) {
		return false;
	}
	fBackendStarted = true;
	(void)PE_parse_boot_argn("sweetkeys", &enabled, sizeof(enabled));
	(void)PE_parse_boot_argn("sweetkeysirqdiag", &irqDiag, sizeof(irqDiag));
	if (!enabled) {
		SWEET_LOG_INFO("SWEET KEYS: disabled (sweetkeys=0)\n");
		stopWorker();
		return false;
	}
	if (sweet_spmi_init() != 0) {
		SWEET_LOG_ERROR("SWEET KEYS IRQ: shared SPMI transport unavailable; keys disabled\n");
		return false;
	}
	fCore = mapIo(SWEET_DEV_SPMI_CORE_PA, 0x2000);
	fCnfg = mapIo(SWEET_DEV_SPMI_CFG_PA, 0x1000);
	fObs = mapIo(SWEET_DEV_SPMI_OBS_PA, 0x10000);
	if (!fCore || !fCnfg || !fObs) {
		SWEET_LOG_ERROR("SWEET KEYS: MMIO mapping failed\n");
		stopWorker();
		return false;
	}
	fVersion = readReg32(fCore, 0);
	uint32_t count = readReg32(fCore, 4) & 0x7ffu;
	if (fVersion < 0x50000000u || fVersion >= 0x70000000u ||
	    count == 0 || count > 512) {
		SWEET_LOG_ERROR("SWEET KEYS: unsupported arbiter version=%#x apids=%u\n",
		    fVersion, count);
		stopWorker();
		return false;
	}
	fPonApid = findApid(0x008, count);
	uint8_t pon = 0;
	bool pok = readByte(fPonApid, SWEET_DEV_PON_RT, &pon);
#if SWEET_DEV_KEYS_VOLUME
	uint16_t upPpid = gpioPpid(SWEET_DEV_VOL_GPIO_RT);
	fGpioApid = findApid(upPpid, count);
	uint8_t gpio = 0, mode = 0, en = 0, subtype = 0;
	bool gok = readByte(fGpioApid, SWEET_DEV_VOL_GPIO_RT, &gpio);
	bool upOk = gpioInputOk(fGpioApid, SWEET_DEV_VOL_GPIO_RT, &mode, &en, &subtype);
	SWEET_LOG_DEBUG("SWEET KEYS: arb=%#x apids=%u pon-apid=%u volup-ppid=%#x apid=%u pon=%#x/%d gpio=%#x/%d mode=%#x en=%#x subtype=%#x input=%d\n",
	    fVersion, count, fPonApid, upPpid, fGpioApid,
	    pon, pok, gpio, gok, mode, en, subtype, upOk);
	if (!upOk) {
		SWEET_LOG_WARN("SWEET KEYS: volume-up GPIO not confirmed enabled as input; volume-up withheld, PMIC unchanged\n");
		fGpioApid = kNoApid;
	}
#if !SWEET_DEV_VOL_DOWN_PON
	uint16_t downPpid = gpioPpid(SWEET_DEV_VOL_GPIO2_RT);
	fGpio2Apid = findApid(downPpid, count);
	uint8_t gpio2 = 0, mode2 = 0, en2 = 0, subtype2 = 0;
	bool g2ok = readByte(fGpio2Apid, SWEET_DEV_VOL_GPIO2_RT, &gpio2);
	bool downOk = gpioInputOk(fGpio2Apid, SWEET_DEV_VOL_GPIO2_RT, &mode2, &en2, &subtype2);
	SWEET_LOG_DEBUG("SWEET KEYS: voldown-ppid=%#x apid=%u gpio=%#x/%d mode=%#x en=%#x subtype=%#x input=%d\n",
	    downPpid, fGpio2Apid, gpio2, g2ok, mode2, en2, subtype2, downOk);
	if (!downOk) {
		SWEET_LOG_WARN("SWEET KEYS: volume-down GPIO not confirmed enabled as input; volume-down withheld, PMIC unchanged\n");
		fGpio2Apid = kNoApid;
	}
	if (!pok && !gok && !g2ok) {
#else
	if (!pok && !gok) {
#endif
		SWEET_LOG_WARN("SWEET KEYS: no readable keys\n");
	}
	if (!pok || !gok || !upOk) {
		SWEET_LOG_ERROR("SWEET KEYS IRQ: initial PMIC state unavailable; keys disabled\n");
		stopWorker();
		return false;
	}
#else
	SWEET_LOG_DEBUG("SWEET KEYS: arb=%#x apids=%u pon-apid=%u pon=%#x/%d (volume keys unmapped)\n",
	    fVersion, count, fPonApid, pon, pok);
	if (!pok) {
		SWEET_LOG_WARN("SWEET KEYS: no readable power key\n");
	}
#endif
	if (irqDiag != 0) {
		unsigned mask = (unsigned)irqDiag;
		SWEET_LOG_DEBUG("SWEET KEYS IRQ: read-only diagnostic mask=%#x\n", mask);
		if ((mask & 0x3e7u) != 0) {
			if (sweet_spmi_init() != 0) {
				SWEET_LOG_WARN("SWEET KEYS IRQ: shared SPMI preflight unavailable\n");
			} else {
				if ((mask & 0x02u) != 0) {
					sweet_spmi_irq_diag_source(0u, SWEET_DEV_PON_RT >> 8, "keys-pon");
				}
				if ((mask & 0x20u) != 0) {
					sweet_spmi_irq_diag_source_parts(0u, SWEET_DEV_PON_RT >> 8,
					    "keys-pon", SWEET_SPMI_IRQ_DIAG_ROUTE_META);
				}
				if ((mask & 0x40u) != 0) {
					sweet_spmi_irq_diag_source_parts(0u, SWEET_DEV_PON_RT >> 8,
					    "keys-pon", SWEET_SPMI_IRQ_DIAG_ROUTE_OWNER);
				}
				if ((mask & 0x80u) != 0) {
					sweet_spmi_irq_diag_source_parts(0u, SWEET_DEV_PON_RT >> 8,
					    "keys-pon", SWEET_SPMI_IRQ_DIAG_ROUTE_CHANNEL);
				}
				if ((mask & 0x100u) != 0) {
					sweet_spmi_irq_diag_source_parts(0u, SWEET_DEV_PON_RT >> 8,
					    "keys-pon", SWEET_SPMI_IRQ_DIAG_ROUTE_ENABLE);
				}
				if ((mask & 0x200u) != 0) {
					sweet_spmi_irq_diag_source_parts(0u, SWEET_DEV_PON_RT >> 8,
					    "keys-pon", SWEET_SPMI_IRQ_DIAG_ROUTE_STATUS);
				}
#if SWEET_DEV_KEYS_VOLUME
				if ((mask & 0x04u) != 0) {
					sweet_spmi_irq_diag_source(SWEET_DEV_VOL_GPIO_SID,
					    SWEET_DEV_VOL_GPIO_RT >> 8, "keys-volume-up");
				}
#endif
			}
		}
		if ((mask & 0x08u) != 0) {
			diagLine("pon", fPonApid, SWEET_DEV_PON_RT);
		}
#if SWEET_DEV_KEYS_VOLUME
		if ((mask & 0x10u) != 0) {
			diagLine("volume-up", fGpioApid, SWEET_DEV_VOL_GPIO_RT);
		}
#endif
		if ((mask & 0x400u) != 0) {
			diagPdc();
		}
		if ((mask & 0x800u) != 0) {
			diagGic();
		}
	}
	return true;
}

bool
SweetPmicKeys::startWorker(void)
{
	thread_t thread;
	__atomic_store_n(&fIrqFailed, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&fWorkerRunning, 1u, __ATOMIC_RELEASE);
	kern_return_t kr = kernel_thread_start(&SweetPmicKeys::workerEntry, this, &thread);
	if (kr == KERN_SUCCESS) {
		thread_deallocate(thread);
		return true;
	}
	__atomic_store_n(&fWorkerRunning, 0u, __ATOMIC_RELEASE);
	signalFailed();
	SWEET_LOG_ERROR("SWEET KEYS: kernel_thread_start failed %d\n", kr);
	return false;
}

void
SweetPmicKeys::stopWorker(void)
{
	signalFailed();
	while (__atomic_load_n(&fWorkerRunning, __ATOMIC_ACQUIRE)) {
		(void)assert_wait((event_t)&fWorkerRunning, THREAD_UNINT);
		if (!__atomic_load_n(&fWorkerRunning, __ATOMIC_ACQUIRE)) {
			thread_wakeup((event_t)&fWorkerRunning);
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	unmapIo(fObs, 0x10000);
	unmapIo(fCnfg, 0x1000);
	unmapIo(fCore, 0x2000);
	fObs = fCnfg = fCore = 0;
}

void
SweetPmicKeys::muxEvent(void *context, unsigned events)
{
	SweetPmicKeys *self = (SweetPmicKeys *)context;
	if (events & SWEET_MUX_FAILED) {
		self->setProperty("SweetKeysIRQHealthy", false);
		self->stopWorker();
		return;
	}
	if (events & SWEET_MUX_READY) {
		if (!self->startWorker()) {
			self->connection->detach();
			self->stopWorker();
			self->setProperty("SweetKeysIRQHealthy", false);
			return;
		}
		self->setProperty("SweetKeysIRQHealthy", true);
		SWEET_LOG_INFO("SWEET KEYS IRQ: three routes active; IRQ-only\n");
	}
	if (events & SWEET_KEYS_IRQ_ALL) {
		self->handleEvent(events);
	}
}

bool
SweetPmicKeys::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty("SweetKeysIRQHealthy", false);
	loop = IOWorkLoop::workLoop();
	if (loop) {
		(void)loop->runAction(subscribeAction, this);
	}
	if (!connection) {
		shutdown();
		IOService::stop(provider);
		SWEET_LOG_ERROR("SWEET KEYS IRQ: consumer matching setup failed; keys disabled\n");
		return false;
	}
	provider->setProperty("SweetKeysClientStarted", true);
	registerService();
	return true;
}

bool
SweetPmicKeys::prepareBackend(void *context)
{
	SweetPmicKeys *self = (SweetPmicKeys *)context;
	SWEET_LOG_INFO("SWEET KEYS IRQ: preparing backend on consumer workloop before attach\n");
	self->backendPrepared = self->prepareHardware();
	return self->backendPrepared;
}

IOReturn
SweetPmicKeys::subscribeAction(OSObject *owner, void *, void *, void *, void *)
{
	SweetPmicKeys *self = OSDynamicCast(SweetPmicKeys, owner);
	self->connection = SweetSpmiMuxClient::withOwner(self, self->loop,
	    SWEET_MUX_KEYS, SWEET_KEYS_IRQ_ALL, muxEvent, self, prepareBackend);
	return self->connection ? kIOReturnSuccess : kIOReturnNoMemory;
}

void
SweetPmicKeys::shutdown(void)
{
	if (connection) {
		connection->stop();
	}
	if (backendPrepared) {
		stopWorker();
		backendPrepared = false;
	}
}

bool
SweetPmicKeys::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
SweetPmicKeys::stop(IOService *provider)
{
	shutdown();
	IOService::stop(provider);
}

void
SweetPmicKeys::free(void)
{
	shutdown();
	OSSafeReleaseNULL(connection);
	OSSafeReleaseNULL(loop);
	IOService::free();
}

void
SweetPmicKeys::startPlatform(void)
{
	int enabled = 1;
	(void)PE_parse_boot_argn("sweetkeys", &enabled, sizeof(enabled));
	if (!enabled) {
		SWEET_LOG_INFO("SWEET KEYS: disabled (sweetkeys=0)\n");
		return;
	}
	IOPlatformExpert *platform = IOService::getPlatform();
	SweetPmicKeysDevice *nub = new SweetPmicKeysDevice;
	if (!platform || !nub) {
		OSSafeReleaseNULL(nub);
		return;
	}
	if (!nub->init() || !nub->attach(platform)) {
		nub->release();
		return;
	}
	nub->setName("mh2lm-pmic-keys");
	nub->registerService(kIOServiceSynchronous);
	if (nub->getProperty("SweetKeysClientStarted") != kOSBooleanTrue) {
		SWEET_LOG_ERROR("SWEET KEYS IRQ: consumer IOService failed to match/start\n");
		(void)nub->terminate(kIOServiceSynchronous);
	}
	nub->release();
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */
