#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetTouchPanel.h"
/* Pad-interrupt API; the mask/unmask helpers below are defined before the rest
 * of the includes, so it has to come first. */
#include <pexpert/arm64/tlmm_gpio.h>
#include "TLMMGPIOController.h"
#include <IOKit/IOLib.h>
#include <kern/sched_prim.h>

/* Worker entry points and the mask hooks come from sweet_touch_panel.h; the
 * local externs here only used to duplicate them. */

static SweetTouchPanel *gTouchPanel;
/* The singleton binding lock lives for the kernel's lifetime: a stable hook
 * can still be entered after the service has detached. It must never follow
 * a freed lock or regain permission to access raw registers. */
static IOSimpleLock *gTouchHookLock;
static unsigned gTouchHookReaders;
static bool gTouchHooksClosing;
static const SweetTouchBackendOps *gNativeBackendOps;
static void *gNativeBackendCtx;
static unsigned gNativeBackendReaders;
static bool gNativeBackendClosing;

static IOSimpleLock *
sweet_touch_hook_lock(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gTouchHookLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOSimpleLock *fresh = IOSimpleLockAlloc();
		if (!fresh) return NULL;
		IOSimpleLock *expected = NULL;
		if (__atomic_compare_exchange_n(&gTouchHookLock, &expected, fresh,
		    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			lock = fresh;
		} else {
			IOSimpleLockFree(fresh);
			lock = expected;
		}
	}
	return lock;
}

static bool
sweet_touch_native_enter(const SweetTouchBackendOps **opsOut, void **ctxOut)
{
	IOSimpleLock *lock = __atomic_load_n(&gTouchHookLock, __ATOMIC_ACQUIRE);
	if (!lock) return false;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	bool ok = !gNativeBackendClosing && gNativeBackendOps != NULL;
	if (ok) {
		++gNativeBackendReaders;
		*opsOut = gNativeBackendOps;
		*ctxOut = gNativeBackendCtx;
	}
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return ok;
}

static void
sweet_touch_native_leave(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gTouchHookLock, __ATOMIC_ACQUIRE);
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	if (--gNativeBackendReaders == 0 && gNativeBackendClosing) {
		thread_wakeup((event_t)&gNativeBackendReaders);
	}
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
}

bool
SweetTouchPanel::bindNativeBackend(const SweetTouchBackendOps *ops, void *ctx)
{
	if (!ops || !ctx) return false;
	IOSimpleLock *lock = sweet_touch_hook_lock();
	if (!lock) return false;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	bool available = !gNativeBackendOps && !gNativeBackendClosing;
	if (available) {
		gNativeBackendOps = ops;
		gNativeBackendCtx = ctx;
	}
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return available;
}

void
SweetTouchPanel::unbindNativeBackend(void *ctx)
{
	IOSimpleLock *lock = __atomic_load_n(&gTouchHookLock, __ATOMIC_ACQUIRE);
	if (!lock) return;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	if (gNativeBackendCtx != ctx) {
		IOSimpleLockUnlockEnableInterrupt(lock, saved);
		return;
	}
	gNativeBackendClosing = true;
	while (gNativeBackendReaders != 0) {
		(void)assert_wait((event_t)&gNativeBackendReaders, THREAD_UNINT);
		IOSimpleLockUnlockEnableInterrupt(lock, saved);
		thread_block(THREAD_CONTINUE_NULL);
		saved = IOSimpleLockLockDisableInterrupt(lock);
	}
	gNativeBackendOps = NULL;
	gNativeBackendCtx = NULL;
	gNativeBackendClosing = false;
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
}

static SweetTouchPanel *
sweet_touch_hook_enter(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gTouchHookLock, __ATOMIC_ACQUIRE);
	if (!lock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	SweetTouchPanel *panel = gTouchHooksClosing ? NULL : gTouchPanel;
	if (panel) ++gTouchHookReaders;
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return panel;
}

static void
sweet_touch_hook_leave(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gTouchHookLock, __ATOMIC_ACQUIRE);
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	if (--gTouchHookReaders == 0 && gTouchHooksClosing) {
		thread_wakeup((event_t)&gTouchHookReaders);
	}
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
}

static bool
sweet_touch_hook_bind(SweetTouchPanel *panel)
{
	/* Only the service holding sweet_touch_panel_open's exclusive session
	 * can reach binding; publish its permanent lock before any hook pointer. */
	IOSimpleLock *lock = sweet_touch_hook_lock();
	if (!lock) return false;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	bool available = !gTouchPanel && !gTouchHooksClosing;
	if (available) gTouchPanel = panel;
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return available;
}

static void
sweet_touch_hook_detach(SweetTouchPanel *panel)
{
	IOSimpleLock *lock = __atomic_load_n(&gTouchHookLock, __ATOMIC_ACQUIRE);
	if (!lock) return;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	if (gTouchPanel != panel) {
		IOSimpleLockUnlockEnableInterrupt(lock, saved);
		return;
	}
	gTouchHooksClosing = true;
	while (gTouchHookReaders != 0) {
		(void)assert_wait((event_t)&gTouchHookReaders, THREAD_UNINT);
		IOSimpleLockUnlockEnableInterrupt(lock, saved);
		thread_block(THREAD_CONTINUE_NULL);
		saved = IOSimpleLockLockDisableInterrupt(lock);
	}
	gTouchPanel = NULL;
	gTouchHooksClosing = false;
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
}

/*
 * Pad-interrupt entry: the controller already masked the summary line and
 * leaves a deferred pad's latch to its worker, so the top half runs unchanged.
 */
extern "C" void
sweet_touch_tlmm_irq(unsigned int pin, void *refcon)
{
	(void)pin;
	(void)refcon;
	const SweetTouchBackendOps *ops = NULL;
	void *ctx = NULL;
	if (sweet_touch_native_enter(&ops, &ctx)) {
		if (ops->onIrq) ops->onIrq(ctx);
		sweet_touch_native_leave();
		return;
	}
	sweet_touch_irq_action(NULL, NULL, NULL, 0);
}

static void
sweet_touch_panel_mask(void)
{
	SweetTouchPanel *panel = sweet_touch_hook_enter();
	if (!panel) return;
	panel->irqMask();
	sweet_touch_hook_leave();
}

static void
sweet_touch_panel_unmask(void)
{
	SweetTouchPanel *panel = sweet_touch_hook_enter();
	if (!panel) return;
	panel->irqUnmask();
	sweet_touch_hook_leave();
}

static bool
sweet_touch_panel_prepare(void)
{
	SweetTouchPanel *panel = sweet_touch_hook_enter();
	if (!panel) return false;
	bool result = panel->irqPrepare();
	sweet_touch_hook_leave();
	return result;
}

static bool
sweet_touch_panel_probe_pending(bool pending)
{
	SweetTouchPanel *panel = sweet_touch_hook_enter();
	if (!panel) return false;
	bool result = panel->irqProbePending(pending);
	sweet_touch_hook_leave();
	return result;
}

static uint32_t
sweet_touch_panel_configuration(void)
{
	SweetTouchPanel *panel = sweet_touch_hook_enter();
	if (!panel) return ~0u;
	uint32_t result = panel->irqConfiguration();
	sweet_touch_hook_leave();
	return result;
}

static void
sweet_touch_panel_ack(void)
{
	SweetTouchPanel *panel = sweet_touch_hook_enter();
	if (!panel) return;
	panel->irqAck();
	sweet_touch_hook_leave();
}

/*
 * Mask/unmask always go through whoever owns INTID 240. With the pad path the
 * controller already masked the line for the dispatch; these calls only keep it
 * masked until the worker stops, which is the same deferral as before, but the
 * controller owns the GIC registers.
 */
void
SweetTouchPanel::irqMask(void)
{
	/* Pad path: the handle owns the pad's interrupt enable bit, so masking
	 * cannot name a pin this object does not hold. */
	if (fIRQViaTLMM && fIRQPin) {
		(void) fIRQPin->maskInterrupt();
	} else if (fIRQProvider) {
		(void) fIRQProvider->disableInterrupt(0);
	}
}

void
SweetTouchPanel::irqUnmask(void)
{
	if (fIRQViaTLMM && fIRQPin) {
		(void) fIRQPin->resumeInterrupt();
	} else if (fIRQProvider) {
		(void) fIRQProvider->enableInterrupt(0);
	}
}

void
SweetTouchPanel::irqAck(void)
{
	if (fIRQViaTLMM && fIRQPin) {
		(void) fIRQPin->ackInterrupt();
	}
}
bool
SweetTouchPanel::irqPrepare(void)
{
	return fIRQViaTLMM && fIRQPin &&
	       fIRQPin->prepareInterrupt() == kIOReturnSuccess;
}

bool
SweetTouchPanel::irqProbePending(bool pending)
{
	return fIRQViaTLMM && fIRQPin &&
	       fIRQPin->setProbePending(pending) == kIOReturnSuccess;
}

uint32_t
SweetTouchPanel::irqConfiguration(void)
{
	struct tlmm_pin_config config;
	if (fIRQViaTLMM && fIRQPin &&
	    fIRQPin->getConfig(&config) == kIOReturnSuccess) {
		return config.intr_cfg;
	}
	return ~0u;
}

bool
SweetTouchPanel::irqConfigureInput(void)
{
	return fIRQViaTLMM && fIRQPin &&
	       fIRQPin->configure(TLMM_GPIO_MUX_GPIO, TLMM_GPIO_PULL_UP,
	           TLMM_GPIO_DRIVE_8MA, false, false) == kIOReturnSuccess;
}

bool
SweetTouchPanel::irqLevel(void) const
{
	return (fIRQViaTLMM && fIRQPin) ? fIRQPin->getValue() : true;
}

bool
SweetTouchPanel::irqStatusPending(void) const
{
	return (fIRQViaTLMM && fIRQPin) ? fIRQPin->isInterruptPending() : false;
}

bool
SweetTouchPanel::panelIrqViaTlmm(void)
{
	SweetTouchPanel *panel = sweet_touch_hook_enter();
	if (!panel) return false;
	bool result = panel->irqViaTlmm();
	sweet_touch_hook_leave();
	return result;
}

bool
SweetTouchPanel::panelIrqConfigureInput(void)
{
	SweetTouchPanel *panel = sweet_touch_hook_enter();
	if (!panel) return false;
	bool result = panel->irqConfigureInput();
	sweet_touch_hook_leave();
	return result;
}

bool
SweetTouchPanel::panelIrqPrepare(void)
{
	return sweet_touch_panel_prepare();
}

void
SweetTouchPanel::panelIrqMask(void)
{
	sweet_touch_panel_mask();
}

void
SweetTouchPanel::panelIrqUnmask(void)
{
	sweet_touch_panel_unmask();
}

void
SweetTouchPanel::panelIrqAck(void)
{
	sweet_touch_panel_ack();
}

uint32_t
SweetTouchPanel::panelIrqConfiguration(void)
{
	return sweet_touch_panel_configuration();
}

bool
SweetTouchPanel::panelIrqLevel(void)
{
	SweetTouchPanel *panel = sweet_touch_hook_enter();
	if (!panel) return true;
	bool result = panel->irqLevel();
	sweet_touch_hook_leave();
	return result;
}

bool
SweetTouchPanel::panelIrqStatusPending(void)
{
	SweetTouchPanel *panel = sweet_touch_hook_enter();
	if (!panel) return false;
	bool result = panel->irqStatusPending();
	sweet_touch_hook_leave();
	return result;
}

#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSData.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

enum : unsigned long {
 kSweetTouchPowerStateOff = 0,
 kSweetTouchPowerStateOn  = 1,
 kSweetTouchPowerStateCount = 2
};
static IOPMPowerState kSweetTouchPowerStates[kSweetTouchPowerStateCount] = {
 { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
 { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
   kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};
OSDefineMetaClassAndStructors(SweetTouchPanel,IOService);
OSDefineMetaClassAndStructors(SweetTouchPanelClient,OSObject);
struct TouchPanelRequest { unsigned op; uint64_t client,token; uint64_t *out; SweetTouchPanelStatus *status; bool *available; };
static IOReturn touchPanelReturn(int rc)
{
 switch (rc) {
 case 0:return kIOReturnSuccess;
 case EBUSY:return kIOReturnBusy;
 case ENOENT:return kIOReturnNotFound;
 case EINVAL:return kIOReturnBadArgument;
 case EOVERFLOW:return kIOReturnNoResources;
 case EAGAIN:return kIOReturnNotReady;
 default:return kIOReturnIOError;
 }
}
static int panelBackendRequest(uint64_t session, unsigned resume, uint64_t *token)
{
 const SweetTouchBackendOps *ops = NULL;
 void *ctx = NULL;
 if (sweet_touch_native_enter(&ops, &ctx)) {
  int rc = ops->request ? ops->request(ctx, resume, token) : EIO;
  sweet_touch_native_leave();
  return rc;
 }
 return sweet_touch_panel_request(session, resume, token);
}
static int panelBackendSnapshot(uint64_t session, uint64_t token, struct sweet_touch_panel_status *out)
{
 const SweetTouchBackendOps *ops = NULL;
 void *ctx = NULL;
 if (sweet_touch_native_enter(&ops, &ctx)) {
  int rc = ops->snapshot ? ops->snapshot(ctx, token, out) : EIO;
  sweet_touch_native_leave();
  return rc;
 }
 return sweet_touch_panel_snapshot(session, token, out);
}
static int panelBackendClose(uint64_t session)
{
 const SweetTouchBackendOps *ops = NULL;
 void *ctx = NULL;
 if (sweet_touch_native_enter(&ops, &ctx)) {
  if (ops->close) ops->close(ctx);
  sweet_touch_native_leave();
 }
 return sweet_touch_panel_close(session);
}
uint64_t SweetTouchPanel::nowNS(void)
{ uint64_t n=0; absolutetime_to_nanoseconds(mach_absolute_time(),&n); return n; }
bool SweetTouchPanel::attachTlmmIrq(TLMMGPIOController *pinController)
{
 if (!pinController) return false;
 AGPIO *pin = pinController->acquirePin(SWEET_TOUCH_IRQ_PIN, "sweet-touch-attention");
 if (!pin) return false;
 if (pin->setInterrupt(TLMM_IRQ_LEVEL_LOW, sweet_touch_tlmm_irq, this) != kIOReturnSuccess) {
  pin->put();
  return false;
 }
 fIRQPin = pin;
 __atomic_store_n(&fIRQViaTLMM, true, __ATOMIC_RELEASE);
 fIRQRegistered = true;
 /* The summary SPI belongs to the pin controller; this facade owns the pad. */
 sweet_touch_irq_delegate_line(1);
 SWEET_LOG_INFO("SWEET TOUCH PANEL: ATTENTION pad gpio%u claimed through its AGPIO handle and delegated to the TLMM summary line; no GIC source on the nub\n",SWEET_TOUCH_IRQ_PIN);
 return true;
}

void SweetTouchPanel::installIrqHooks(void)
{
 if (!fIRQRegistered) return;
 /* Function pointers are stable after installation. Detach gates the binding
  * and drains readers instead of racing the worker with pointer removal. */
 __atomic_store_n(&ts_irq_mask_fn,sweet_touch_panel_mask,__ATOMIC_RELEASE);
 __atomic_store_n(&ts_irq_unmask_fn,sweet_touch_panel_unmask,__ATOMIC_RELEASE);
 if (__atomic_load_n(&fIRQViaTLMM, __ATOMIC_ACQUIRE)) {
  __atomic_store_n(&ts_irq_ack_fn,sweet_touch_panel_ack,__ATOMIC_RELEASE);
  __atomic_store_n(&ts_irq_prepare_fn,sweet_touch_panel_prepare,__ATOMIC_RELEASE);
  __atomic_store_n(&ts_irq_probe_pending_fn,sweet_touch_panel_probe_pending,__ATOMIC_RELEASE);
  __atomic_store_n(&ts_irq_cfg_fn,sweet_touch_panel_configuration,__ATOMIC_RELEASE);
 }
}

void SweetTouchPanel::finishRegistration(void)
{
 bool expected = false;
 if (!__atomic_compare_exchange_n(&fServiceRegistered, &expected, true,
     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
  return;
 }
 installIrqHooks();
 SWEET_LOG_INFO("SWEET TOUCH PANEL: native binding mode=%u; sole legacy worker retained, no automatic pause/resume\n",fMode);
 registerService();
}

bool SweetTouchPanel::tlmmReady(void *ctx, TLMMGPIOController *gpio)
{
 SweetTouchPanel *self = (SweetTouchPanel *)ctx;
 if (!self || !gpio || __atomic_load_n(&self->fTlmmStopping, __ATOMIC_ACQUIRE) || self->isInactive()) {
  return true;
 }
 bool expected = false;
 if (!__atomic_compare_exchange_n(&self->fTlmmCompleted, &expected, true,
     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
  return false;
 }
 if (!self->attachTlmmIrq(gpio)) {
  SWEET_LOG_WARN("SWEET TOUCH PANEL: deferred TLMM gpio%u claim failed; publishing without GIC steal\n",
      SWEET_TOUCH_IRQ_PIN);
 }
 self->finishRegistration();
 return false;
}

bool SweetTouchPanel::start(IOService *p)
{
 int mode=0;(void)PE_parse_boot_argn("sweettouchpanel",&mode,sizeof(mode));
 /* Mode 3 is mode 2 plus the delegated pad interrupt (the ATTENTION line is
  * the TLMM summary, not a direct-connect GIC source). */
 if ((mode!=1 && !sweetTouchPanelNative(mode)) || !IOService::start(p)) return false;
 OSData *abi=OSDynamicCast(OSData,p->getProperty("sweet,touch-panel-abi"));
 if (!abi || abi->getLength()!=4 || memcmp(abi->getBytesNoCopy(),"\1\0\0\0",4)) return false;
 if (sweet_touch_panel_open(&fSession)!=0) return false;
 fMode=(unsigned)mode;
 fLoop=IOWorkLoop::workLoop();fGate=IOCommandGate::commandGate(this);
 fTimer=IOTimerEventSource::timerEventSource(this,timerAction);
 if (!fLoop || !fGate || !fTimer) return false;
 if (fLoop->addEventSource(fGate)!=kIOReturnSuccess) return false;
 fGateAdded=true;
 if (fLoop->addEventSource(fTimer)!=kIOReturnSuccess) return false;
 fTimerAdded=true;fAccepting=true;
 if (!sweet_touch_hook_bind(this)) return false;

 setProperty("SweetTouchPanelABI",1ULL,32);
 setProperty("SweetTouchPanelWritesEnabled",sweetTouchPanelNative(mode));
 (void)attachPowerPlane(p);

 /*
  * When native SweetSynapticsTCM is active (default: sweettouch!=0 &&
  * sweettouchlegacy==0), SweetSynapticsTCM owns ATTENTION pad gpio122 directly
  * via TLMMGPIOController. SweetTouchPanel serves purely as the panel lifecycle
  * facade (SweetMDSS <-> SweetSynapticsTCM) with zero GPIO/GIC claim.
  * Only explicit legacy C worker fallback (sweettouchlegacy=1) delegates gpio122
  * through SweetTouchPanel via TLMMGPIOController::watchController().
  */
 if (fMode==3) {
  int touchEnabled=1, touchLegacy=0;
  (void)PE_parse_boot_argn("sweettouch",&touchEnabled,sizeof(touchEnabled));
  (void)PE_parse_boot_argn("sweettouchlegacy",&touchLegacy,sizeof(touchLegacy));
  if (touchEnabled!=0 && touchLegacy==0) {
   SWEET_LOG_INFO("SWEET TOUCH PANEL: native SweetSynapticsTCM owns ATTENTION pad gpio%u directly; lifecycle facade only (no GPIO/GIC claim)\n",
       SWEET_TOUCH_IRQ_PIN);
   finishRegistration();
   return true;
  }
  TLMMGPIOController *gpio=TLMMGPIOController::copyController();
  if (gpio) {
   bool ok=attachTlmmIrq(gpio);
   gpio->release();
   if (ok) {
    finishRegistration();
    return true;
   }
  } else {
   fTlmmNotifier=TLMMGPIOController::watchController(&SweetTouchPanel::tlmmReady,this);
   if (fTlmmNotifier) {
    if (!__atomic_load_n(&fServiceRegistered, __ATOMIC_ACQUIRE)) {
     SWEET_LOG_INFO("SWEET TOUCH PANEL: TLMMGPIOController not ready yet; deferring ATTENTION pad gpio%u claim and registerService (async match, no GIC steal)\n",
         SWEET_TOUCH_IRQ_PIN);
    }
    return true;
   }
   SWEET_LOG_WARN("SWEET TOUCH PANEL: failed to watch TLMMGPIOController; falling back to ADT nub\n");
  }
 }

 /*
  * Legacy / non-delegated nub path: the ADT node carries <INTID TYPE FLAGS>
  * plus interrupt-parent; the provider owns the resolved source.
  */
 if (p->propertyExists("IOInterruptSpecifiers")) {
  if (p->registerInterrupt(0, NULL, (IOInterruptAction)sweet_touch_irq_action, NULL)==kIOReturnSuccess) {
   fIRQProvider=p;fIRQRegistered=true;
   /* INTID 240 is this nub's own source: the worker keeps its distributor
    * bit, because masking through the shared controller re-enters its lock. */
   sweet_touch_irq_own_line();
   SWEET_LOG_INFO("SWEET TOUCH PANEL: GIC source registered on the ADT nub\n");
  } else {
   SWEET_LOG_ERROR("SWEET TOUCH PANEL: GIC registration failed; touch IRQ unavailable\n");
  }
 } else {
  SWEET_LOG_ERROR("SWEET TOUCH PANEL: ADT node has no interrupt specifier; touch IRQ unavailable\n");
 }
 finishRegistration();
 return true;
}
void SweetTouchPanel::refresh(void)
{
 if (!fSession || !fStatus.token) return;
 sweet_touch_panel_status p={};
 int rc=panelBackendSnapshot(fSession,fStatus.token,&p);
 if (rc) { fStatus.state=SWEET_TOUCH_FAILED;fStatus.result=touchPanelReturn(rc); }
 else {
  fStatus.state=p.available ? p.state : (unsigned)SWEET_TOUCH_FAILED;
  bool pending=p.state==SWEET_TOUCH_PAUSE_REQUESTED || p.state==SWEET_TOUCH_PAUSING ||
      p.state==SWEET_TOUCH_RESUME_REQUESTED || p.state==SWEET_TOUCH_RESUMING;
  fStatus.quiesced=p.available && p.state==SWEET_TOUCH_QUIESCED;
  fStatus.ready=p.available && p.state==SWEET_TOUCH_RUNNING;
  fStatus.deepSleep=fStatus.quiesced && p.deep_sleep!=0u;
  fStatus.result=(fStatus.quiesced || fStatus.ready) ? kIOReturnSuccess :
      (pending && p.available ? kIOReturnNotReady : kIOReturnIOError);
  if (pending && p.available) return;
 }
 fBusy=false;
 if (fTimer) fTimer->cancelTimeout();
 if (fStatus.result!=kIOReturnSuccess) {
  fPoisoned=true;fStatus.uncertain=fTouched;fStatus.quiesced=fStatus.ready=fStatus.deepSleep=false;
  SWEET_LOG_ERROR("SWEET TOUCH PANEL: worker unavailable/failed token=%llu state=%u; no implicit resume\n",fStatus.token,fStatus.state);
 }
}
IOReturn SweetTouchPanel::action(OSObject *owner,void *arg,void *,void *,void *)
{
 SweetTouchPanel *s=(SweetTouchPanel *)owner;TouchPanelRequest &r=*(TouchPanelRequest *)arg;
 if (r.op==OpStop) {
  s->fAccepting=false;
  if (s->fTimer) s->fTimer->cancelTimeout();
  if (s->fSession) { (void)panelBackendClose(s->fSession);s->fSession=0; }
  if (s->fStatus.token) {
   s->fStatus.state=SWEET_TOUCH_STOPPED;s->fStatus.result=kIOReturnAborted;
   s->fStatus.quiesced=s->fStatus.ready=s->fStatus.deepSleep=false;s->fStatus.uncertain=s->fTouched;
  }
  s->fBusy=false;return kIOReturnSuccess;
 }
 if (r.op==OpQuery) {
  if (!r.client || r.client!=s->fClient || !r.token || r.token!=s->fStatus.token) return kIOReturnNotFound;
  if (s->fAccepting && !s->fPoisoned) s->refresh();
  *r.status=s->fStatus;return kIOReturnSuccess;
 }
 if (r.op==OpCancel) {
  if (!r.client || r.client!=s->fClient || !r.token || r.token!=s->fStatus.token) return kIOReturnNotFound;
  if (s->fTimer) s->fTimer->cancelTimeout();
  if (s->fSession) { (void)panelBackendClose(s->fSession);s->fSession=0; }
  s->fBusy=false;s->fPoisoned=true;
  s->fStatus.state=SWEET_TOUCH_STOPPED;s->fStatus.result=kIOReturnAborted;
  s->fStatus.quiesced=s->fStatus.ready=s->fStatus.deepSleep=false;s->fStatus.uncertain=s->fTouched;
  return kIOReturnSuccess;
 }
 if (!s->fAccepting || s->isInactive()) return kIOReturnNotReady;
 if (r.op==OpFailed) {
  if (!s->fSession) return kIOReturnNotReady;
  sweet_touch_panel_status p={};
  IOReturn rc=touchPanelReturn(panelBackendSnapshot(s->fSession,0,&p));
  *r.available=rc==kIOReturnSuccess && !p.available && p.state==(unsigned)SWEET_TOUCH_FAILED;
  return rc;
 }
 if (r.op==OpInfo) {
  sweet_touch_panel_status p={};
  IOReturn rc=touchPanelReturn(panelBackendSnapshot(s->fSession,0,&p));
  *r.available=!s->fPoisoned && rc==kIOReturnSuccess && p.available && p.state!=SWEET_TOUCH_FAILED && p.state!=SWEET_TOUCH_STOPPED;
  return rc;
 }
 if (r.op==OpAttach) {
  if (s->fPoisoned) return kIOReturnNotReady;
  if (s->fClient) return kIOReturnBusy;
  if (s->fNextClient==~0ULL) return kIOReturnNoResources;
  s->fClient=++s->fNextClient;*r.out=s->fClient;return kIOReturnSuccess;
 }
 if (!r.client || r.client!=s->fClient) return kIOReturnNotFound;
 if (r.op==OpDetach) {
  if (!s->fPoisoned) s->refresh();
  if (s->fBusy || s->fPoisoned || s->fStatus.quiesced) return kIOReturnBusy;
  s->fClient=0;s->fStatus={};return kIOReturnSuccess;
 }
 /* Mode 3 is mode 2 plus the delegated pad interrupt; only the IRQ delegate
  * differs, so the worker operations the panel lifecycle needs stay permitted.
  * Mode 1 remains metadata-only. */
 if (!sweetTouchPanelNative(s->fMode)) return kIOReturnNotPermitted;
 if (s->fPoisoned) return kIOReturnNotReady;
 if (s->fBusy) return kIOReturnBusy;
 uint64_t token=0;
 IOReturn rc=touchPanelReturn(panelBackendRequest(s->fSession,r.op==OpResume,&token));
 if (rc!=kIOReturnSuccess) return rc;
 s->fStatus={};s->fStatus.token=token;
 s->fStatus.state=r.op==OpResume ? SWEET_TOUCH_RESUME_REQUESTED : SWEET_TOUCH_PAUSE_REQUESTED;
 s->fStatus.result=kIOReturnNotReady;s->fBusy=s->fTouched=true;
 s->fDeadline=nowNS()+6000000000ULL;*r.out=token;s->fTimer->setTimeoutMS(1);
 return kIOReturnSuccess;
}
void SweetTouchPanel::timerAction(OSObject *owner,IOTimerEventSource *)
{
 SweetTouchPanel *s=(SweetTouchPanel *)owner;
 if (!s->fAccepting || s->isInactive() || !s->fBusy) return;
 s->refresh();
 if (!s->fBusy) return;
 if (nowNS()>=s->fDeadline) {
  (void)panelBackendClose(s->fSession);s->fSession=0;
  s->fBusy=false;s->fPoisoned=true;
  s->fStatus.state=SWEET_TOUCH_FAILED;s->fStatus.result=kIOReturnTimeout;
  s->fStatus.ready=s->fStatus.quiesced=s->fStatus.deepSleep=false;s->fStatus.uncertain=true;
  SWEET_LOG_ERROR("SWEET TOUCH PANEL: worker deadline; cancelled, no quiescence assumed\n");
  return;
 }
 s->fTimer->setTimeoutMS(1);
}
IOReturn SweetTouchPanel::request(unsigned op,uint64_t id,uint64_t *token)
{ if (!token) return kIOReturnBadArgument;*token=0;TouchPanelRequest r={};r.op=op;r.client=id;r.out=token;return fGateAdded ? fGate->runAction(action,&r) : kIOReturnNotReady; }
IOReturn SweetTouchPanel::attachConsumer(uint64_t *id)
{ (void)retryPowerPlaneAttach(); return request(OpAttach,0,id); }
IOReturn SweetTouchPanel::quiesce(uint64_t id,uint64_t *token) { return request(OpQuiesce,id,token); }
IOReturn SweetTouchPanel::resume(uint64_t id,uint64_t *token) { return request(OpResume,id,token); }
IOReturn SweetTouchPanel::detachConsumer(uint64_t id)
{ TouchPanelRequest r={};r.op=OpDetach;r.client=id;return fGateAdded ? fGate->runAction(action,&r) : kIOReturnNotReady; }
/* The worker's terminal exit clears availability. Query under the same gate
 * as close/stop so a retained provider cannot expose a retired session. */
IOReturn SweetTouchPanel::copyWorkerFailed(bool *failed)
{ if (!failed) return kIOReturnBadArgument;*failed=false;TouchPanelRequest r={};r.op=OpFailed;r.available=failed;return fGateAdded ? fGate->runAction(action,&r) : kIOReturnNotReady; }
IOReturn SweetTouchPanel::copyWorkerAvailable(bool *available)
{ if (!available) return kIOReturnBadArgument;*available=false;TouchPanelRequest r={};r.op=OpInfo;r.available=available;return fGateAdded ? fGate->runAction(action,&r) : kIOReturnNotReady; }
IOReturn SweetTouchPanel::copyStatus(uint64_t id,uint64_t token,SweetTouchPanelStatus *status)
{ if (!status) return kIOReturnBadArgument;*status={};TouchPanelRequest r={};r.op=OpQuery;r.client=id;r.token=token;r.status=status;return fGateAdded ? fGate->runAction(action,&r) : kIOReturnNotReady; }
IOReturn SweetTouchPanel::cancelRequest(uint64_t id,uint64_t token)
{ TouchPanelRequest r={};r.op=OpCancel;r.client=id;r.token=token;return fGateAdded ? fGate->runAction(action,&r) : kIOReturnNotReady; }
void SweetTouchPanel::shutdown(void)
{
 if (fGateAdded) { TouchPanelRequest r={};r.op=OpStop;(void)fGate->runAction(action,&r); }
 else if (fSession) { (void)panelBackendClose(fSession);fSession=0; }
 if (fTimerAdded) { fLoop->removeEventSource(fTimer);fTimerAdded=false; }
}
bool SweetTouchPanel::attachPowerPlane(IOService *provider)
{
 if (!fPmLock) fPmLock=IOLockAlloc();
 if (!fPmLock) return false;
 IOLockLock(fPmLock);
 if (fPmRegistered && !fPmStopping) {
  IOLockUnlock(fPmLock);
  return true;
 }
 fPmProvider=provider;
 fPmStopping=false;
 if (!provider || !IOService::getPMRootDomain()) {
  fPmAttachState=kSweetTouchPmDeferred;
  IOLockUnlock(fPmLock);
  return false;
 }
 IOLockUnlock(fPmLock);

 PMinit();
 IOLockLock(fPmLock);
 fPmInitialized=true;
 IOLockUnlock(fPmLock);

 provider->joinPMtree(this);
 IOLockLock(fPmLock);
 fPmJoined=true;
 IOLockUnlock(fPmLock);

 IOReturn rc=registerPowerDriver(this,kSweetTouchPowerStates,kSweetTouchPowerStateCount);
 if (rc!=kIOReturnSuccess) {
  PMstop();
  IOLockLock(fPmLock);
  fPmInitialized=false;
  fPmJoined=false;
  fPmRegistered=false;
  fPmAttachState=kSweetTouchPmFailed;
  fPmLastRefusal=rc;
  IOLockUnlock(fPmLock);
  return false;
 }
 IOLockLock(fPmLock);
 fPmRegistered=true;
 fPmCurrentState=(uint32_t)kSweetTouchPowerStateOn;
 fPmAttachState=kSweetTouchPmAttached;
 uint32_t curState=fPmCurrentState;
 uint32_t onAcks=fPmOnCallbacks;
 IOLockUnlock(fPmLock);

 char parent[32];
 bool regConn=probePowerParent(parent,sizeof(parent));
 SWEET_LOG_INFO("SWEET TOUCH PM: planID=L2-1 phase=pm-attach attached=1 joined=1 reg=1 reg-conn=%u parent=%s states=2 cur=%u on-acks=%u off-sup=0\n",
     regConn ? 1u : 0u, parent[0] ? parent : "none", curState, onAcks);
 return true;
}

bool SweetTouchPanel::retryPowerPlaneAttach(void)
{
 IOService *provider=NULL;
 if (!fPmLock) return false;
 IOLockLock(fPmLock);
 bool canRetry=(fPmAttachState==kSweetTouchPmDeferred) && !fPmStopping &&
               !fPmRegistered && (fPmProvider!=NULL);
 if (canRetry) provider=fPmProvider;
 IOLockUnlock(fPmLock);
 if (!canRetry) return false;
 return attachPowerPlane(provider);
}

void SweetTouchPanel::detachPowerPlane(void)
{
 bool needStop=false;
 if (fPmLock) {
  IOLockLock(fPmLock);
  fPmStopping=true;
  fPmProvider=NULL;
  needStop=fPmInitialized;
  fPmInitialized=false;
  fPmJoined=false;
  fPmRegistered=false;
  if (needStop || fPmAttachState!=kSweetTouchPmDetached)
   fPmAttachState=kSweetTouchPmStopped;
  IOLockUnlock(fPmLock);
 } else {
  needStop=fPmInitialized;
  fPmStopping=true;
  fPmProvider=NULL;
  fPmInitialized=false;
  fPmJoined=false;
  fPmRegistered=false;
  if (needStop) fPmAttachState=kSweetTouchPmStopped;
 }
 if (needStop) PMstop();
}

bool SweetTouchPanel::probePowerParent(char *nameBuf, unsigned nameSize) const
{
 if (nameBuf && nameSize) nameBuf[0]='\0';
 if (!gIOPowerPlane) return false;
 IORegistryEntry *hop1=copyParentEntry(gIOPowerPlane);
 if (!hop1) return false;
 IORegistryEntry *hop2=hop1->copyParentEntry(gIOPowerPlane);
 IORegistryEntry *target=hop2 ? hop2 : hop1;
 IORegistryEntry *root=(IORegistryEntry *)IOService::getPMRootDomain();
 const char *nm=target->getName();
 bool matched=(root && target==root) || (nm && strcmp(nm,"IOPMrootDomain")==0);
 if (nameBuf && nameSize && nm) snprintf(nameBuf,nameSize,"%s",nm);
 if (hop2) hop2->release();
 hop1->release();
 return matched;
}

void SweetTouchPanel::fillPowerPlaneState(SweetTouchPowerPlaneState *out) const
{
 if (!out) return;
 memset(out,0,sizeof *out);
 out->powerStates=(uint32_t)kSweetTouchPowerStateCount;
 out->offSupported=false;
 if (fPmLock) IOLockLock(fPmLock);
 out->attachState=fPmAttachState;
 out->currentState=fPmCurrentState;
 out->pmInitialized=fPmInitialized;
 out->joinedTree=fPmJoined;
 out->registeredDriver=fPmRegistered;
 out->onCallbacks=fPmOnCallbacks;
 out->refusedTransitions=fPmRefusedTransitions;
 out->lastRefusal=fPmLastRefusal;
 bool live=fPmRegistered && !fPmStopping;
 if (fPmLock) IOLockUnlock(fPmLock);
 if (live)
  out->registryConnected=probePowerParent(out->parentName,sizeof out->parentName);
}

IOReturn SweetTouchPanel::copyPowerPlaneState(SweetTouchPowerPlaneState *state)
{
 if (!state) return kIOReturnBadArgument;
 (void)retryPowerPlaneAttach();
 fillPowerPlaneState(state);
 return kIOReturnSuccess;
}

IOReturn SweetTouchPanel::requestPowerPlaneTransition(unsigned long targetState, SweetTouchPowerPlaneState *state)
{
 if (state) memset(state,0,sizeof *state);
 (void)retryPowerPlaneAttach();
 bool live=false;
 if (fPmLock) {
  IOLockLock(fPmLock);
  live=fPmRegistered && !fPmStopping;
  IOLockUnlock(fPmLock);
 }
 if (!live) {
  fillPowerPlaneState(state);
  return kIOReturnNotReady;
 }
 IOReturn rc=setPowerState(targetState,this);
 fillPowerPlaneState(state);
 return rc;
}

IOReturn SweetTouchPanel::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
 if (whatDevice!=this) return kIOPMAckImplied;
 if (!fPmLock) return kIOReturnNotReady;
 IOLockLock(fPmLock);
 if (fPmStopping || !fPmInitialized) {
  IOLockUnlock(fPmLock);
  return kIOPMAckImplied;
 }
 if (powerStateOrdinal==kSweetTouchPowerStateOn) {
  fPmCurrentState=(uint32_t)kSweetTouchPowerStateOn;
  fPmOnCallbacks++;
  IOLockUnlock(fPmLock);
  return kIOPMAckImplied;
 }
 /* Touch sleep/wake ordering is fenced with display supply rails by SweetMDSS;
  * refuse unsolicited root-domain OFF rather than bypassing the panel fence. */
 fPmRefusedTransitions++;
 fPmLastRefusal=kIOReturnUnsupported;
 IOLockUnlock(fPmLock);
 return kIOReturnUnsupported;
}

IOReturn SweetTouchPanel::powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *)
{
 return kIOPMAckImplied;
}

IOReturn SweetTouchPanel::powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *)
{
 return kIOPMAckImplied;
}

bool SweetTouchPanel::willTerminate(IOService *p,IOOptionBits o)
{ __atomic_store_n(&fTlmmStopping,true,__ATOMIC_RELEASE); detachPowerPlane(); shutdown(); return IOService::willTerminate(p,o); }
void SweetTouchPanel::stop(IOService *p)
{
 __atomic_store_n(&fTlmmStopping,true,__ATOMIC_RELEASE);
 if (fTlmmNotifier) { fTlmmNotifier->remove(); fTlmmNotifier=NULL; }
 detachPowerPlane();
 shutdown();
 sweet_touch_hook_detach(this);
 if (fIRQRegistered) {
  sweet_touch_irq_release_line();
  if (fIRQViaTLMM) {
   /* The cancelled worker must never regain raw register ownership after
    * its handle is returned; keep delegated mode latched until reboot. */
   if (fIRQPin) { (void)fIRQPin->disableInterrupt(); fIRQPin->put(); fIRQPin=NULL; }
  }
  else if (fIRQProvider) {
   (void)fIRQProvider->disableInterrupt(0);
   (void)fIRQProvider->unregisterInterrupt(0);
  }
  fIRQRegistered=false;fIRQProvider=NULL;__atomic_store_n(&fIRQViaTLMM,false,__ATOMIC_RELEASE);
 }
 if (fClient) SWEET_LOG_WARN("SWEET TOUCH PANEL: consumer still attached at stop; worker cancellation retained\n");
 IOService::stop(p);
}
void SweetTouchPanel::free(void)
{
 __atomic_store_n(&fTlmmStopping,true,__ATOMIC_RELEASE);
 if (fTlmmNotifier) { fTlmmNotifier->remove(); fTlmmNotifier=NULL; }
 detachPowerPlane();
 if (fPmLock) { IOLockFree(fPmLock); fPmLock=NULL; }
 shutdown();
 sweet_touch_hook_detach(this);
 if (fIRQRegistered) {
  sweet_touch_irq_release_line();
  if (fIRQViaTLMM) {
   /* The cancelled worker must never regain raw register ownership after
    * its handle is returned; keep delegated mode latched until reboot. */
   if (fIRQPin) { (void)fIRQPin->disableInterrupt(); fIRQPin->put(); fIRQPin=NULL; }
  }
  else if (fIRQProvider) {
   (void)fIRQProvider->disableInterrupt(0);
   (void)fIRQProvider->unregisterInterrupt(0);
  }
  fIRQRegistered=false;fIRQProvider=NULL;__atomic_store_n(&fIRQViaTLMM,false,__ATOMIC_RELEASE);
 }
 if (fGateAdded) { fLoop->removeEventSource(fGate);fGateAdded=false; }
 OSSafeReleaseNULL(fTimer);OSSafeReleaseNULL(fGate);OSSafeReleaseNULL(fLoop);
 IOService::free();
}
SweetTouchPanelClient *
SweetTouchPanelClient::withOwner(OSObject *owner, IOWorkLoop *loop, void (*changed)(OSObject *))
{
 if (!owner || !loop || !changed) return NULL;
 SweetTouchPanelClient *self=OSTypeAlloc(SweetTouchPanelClient);
 if (!self) return NULL;
 if (!self->init()) { self->release(); return NULL; }
 self->fOwner=owner; self->fChanged=changed; self->fLoop=loop; loop->retain();
 self->fLock=IOLockAlloc();
 self->fEvent=IOInterruptEventSource::interruptEventSource(self, SweetTouchPanelClient::changed);
 if (!self->fLock || !self->fEvent) { self->release(); return NULL; }
 self->fEvent->disable();
 if (loop->addEventSource(self->fEvent)!=kIOReturnSuccess) { self->release(); return NULL; }
 self->fEventAdded=true;
 return self;
}

bool
SweetTouchPanelClient::watch(void)
{
 OSDictionary *matching=IOService::serviceMatching("SweetTouchPanel");
 if (!matching) return false;
 fTerminated=IOService::addMatchingNotification(gIOTerminatedNotification,matching,terminated,this);
 if (fTerminated) fMatched=IOService::addMatchingNotification(gIOFirstMatchNotification,matching,matched,this);
 matching->release(); /* API retains the dictionary */
 if (!fTerminated || !fMatched) { stop(); return false; }
 fEvent->enable(); fEvent->interruptOccurred(NULL,NULL,0);
 return true;
}

bool
SweetTouchPanelClient::matched(void *target, void *, IOService *service, IONotifier *)
{
 SweetTouchPanelClient *self=(SweetTouchPanelClient *)target;
 SweetTouchPanel *backend=OSDynamicCast(SweetTouchPanel,service);
 if (!backend) return true;
 IOLockLock(self->fLock);
 if (!self->fStopping && !self->fBackend && !backend->isInactive()) {
  backend->retain(); self->fBackend=backend;
  self->fEvent->interruptOccurred(NULL,NULL,0);
 }
 IOLockUnlock(self->fLock);
 return true;
}

bool
SweetTouchPanelClient::terminated(void *target, void *, IOService *service, IONotifier *)
{
 SweetTouchPanelClient *self=(SweetTouchPanelClient *)target;
 SweetTouchPanel *old=NULL;
 IOLockLock(self->fLock);
 if (self->fBackend==service) {
  old=self->fBackend; self->fBackend=NULL;
  if (!self->fStopping) self->fEvent->interruptOccurred(NULL,NULL,0);
 }
 IOLockUnlock(self->fLock);
 /* No provider method or register access in notification context. In-flight
  * callers hold their own reference; provider checks inactive under its gate. */
 OSSafeReleaseNULL(old);
 return true;
}

void
SweetTouchPanelClient::changed(OSObject *owner, IOInterruptEventSource *, int)
{
 SweetTouchPanelClient *self=(SweetTouchPanelClient *)owner;
 IOLockLock(self->fLock); bool active=!self->fStopping; IOLockUnlock(self->fLock);
 if (active) self->fChanged(self->fOwner);
}

SweetTouchPanel *
SweetTouchPanelClient::copyBackend(void)
{
 IOLockLock(fLock);
 SweetTouchPanel *backend=!fStopping ? fBackend : NULL;
 if (backend) backend->retain();
 IOLockUnlock(fLock);
 return backend;
}

void
SweetTouchPanelClient::stop(void)
{
 if (fLock) { IOLockLock(fLock); fStopping=true; IOLockUnlock(fLock); }
 /* remove consumes the notifier and synchronizes callbacks. Never hold a
  * consumer lock/gate here: a replaying notification may be waiting on it. */
 if (fMatched) { fMatched->remove(); fMatched=NULL; }
 if (fTerminated) { fTerminated->remove(); fTerminated=NULL; }
 if (fEventAdded) {
  fEvent->disable(); fLoop->removeEventSource(fEvent); fEventAdded=false;
 }
 if (fLock) {
  IOLockLock(fLock); SweetTouchPanel *old=fBackend; fBackend=NULL; IOLockUnlock(fLock);
  OSSafeReleaseNULL(old);
 }
}

void
SweetTouchPanelClient::free(void)
{
 stop(); OSSafeReleaseNULL(fEvent); OSSafeReleaseNULL(fLoop);
 if (fLock) { IOLockFree(fLock); fLock=NULL; }
 OSObject::free();
}


#endif
