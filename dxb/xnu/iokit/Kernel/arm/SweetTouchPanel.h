/* Native service facade for the existing sole TouchComm worker. No MMIO: it
 * owns the GIC registration for the node (register/enable/mask through the
 * provider's IOService::*Interrupt path) and everything else stays in the
 * worker. */
#ifndef SWEET_TOUCH_PANEL_SERVICE_H
#define SWEET_TOUCH_PANEL_SERVICE_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include "../../../bsd/dev/sweet_touch_panel.h"
struct SweetTouchPanelStatus {
 uint64_t token;
 unsigned state;
 IOReturn result;
 bool quiesced, ready, uncertain, deepSleep;
};
enum SweetTouchPmAttachState : uint32_t {
 kSweetTouchPmDetached = 0,
 kSweetTouchPmDeferred = 1,
 kSweetTouchPmAttached = 2,
 kSweetTouchPmStopped  = 3,
 kSweetTouchPmFailed   = 4
};
struct SweetTouchPowerPlaneState {
 uint32_t attachState;
 uint32_t powerStates;
 uint32_t currentState;
 uint32_t onCallbacks;
 uint32_t refusedTransitions;
 IOReturn lastRefusal;
 bool pmInitialized;
 bool joinedTree;
 bool registeredDriver;
 bool registryConnected;
 bool offSupported;
 char parentName[32];
};
/*
 * sweettouchpanel: 1 = binding only, 2 = native worker, 3 = 2 plus the
 * delegated TLMM pad interrupt. Every consumer of the same boot argument must
 * accept 3 too; when MDSS did not, the lifecycle refused to start.
 */
static inline bool sweetTouchPanelNative(int mode)
{ return mode==2 || mode==3; }

class AGPIO;
class TLMMGPIOController;

/*
 * Q5 native TouchComm IOService backend operations. When a native I2C touch
 * driver (SweetSynapticsTCM) binds, SweetTouchPanel routes panel mailbox and
 * TLMM pad-IRQ callbacks to it instead of the legacy C worker.
 */
struct SweetTouchBackendOps {
 int  (*request)(void *ctx, unsigned resume, uint64_t *token);
 int  (*snapshot)(void *ctx, uint64_t token, struct sweet_touch_panel_status *out);
 void (*close)(void *ctx);
 void (*onIrq)(void *ctx);
};

class SweetTouchPanel : public IOService {
 OSDeclareDefaultStructors(SweetTouchPanel);
 IOWorkLoop *fLoop;
 IOCommandGate *fGate;
 IOTimerEventSource *fTimer;
 bool fGateAdded, fTimerAdded, fAccepting, fBusy, fTouched, fPoisoned;
 IOService *fIRQProvider;
 /* Pad path: the exclusive handle that owns gpio122, including its
  * interrupt enable bit and status latch. NULL on the nub path. */
 AGPIO *fIRQPin;
 bool fIRQRegistered;
 /* INTID 240 is the TLMM summary line. When the controller owns it the
  * interrupt is requested per pad and no GIC source touches this nub. */
 bool fIRQViaTLMM;
 IONotifier *fTlmmNotifier;
 bool fTlmmCompleted, fTlmmStopping, fServiceRegistered;
 unsigned fMode;
 uint64_t fSession, fClient, fNextClient, fDeadline;
 SweetTouchPanelStatus fStatus;
 /* L2-1: IOKit Power Plane (gIOPowerPlane) attachment state. Leaf lock fPmLock
  * is never held across PMinit/joinPMtree/registerPowerDriver/PMstop or fGate. */
 IOLock *fPmLock;
 IOService *fPmProvider;
 uint32_t fPmAttachState, fPmCurrentState, fPmOnCallbacks, fPmRefusedTransitions;
 IOReturn fPmLastRefusal;
 bool fPmInitialized, fPmJoined, fPmRegistered, fPmStopping;
 enum Operation { OpAttach, OpDetach, OpQuery, OpQuiesce, OpResume, OpStop, OpInfo, OpCancel, OpFailed };
 static IOReturn action(OSObject *,void *,void *,void *,void *);
 static void timerAction(OSObject *,IOTimerEventSource *);
 static bool tlmmReady(void *,TLMMGPIOController *);
 static uint64_t nowNS(void);
 bool attachTlmmIrq(TLMMGPIOController *);
 void finishRegistration(void);
 void refresh(void);
 void shutdown(void);
 bool attachPowerPlane(IOService *);
 bool retryPowerPlaneAttach(void);
 void detachPowerPlane(void);
 bool probePowerParent(char *, unsigned) const;
 void fillPowerPlaneState(SweetTouchPowerPlaneState *) const;
 IOReturn request(unsigned,uint64_t,uint64_t *);

 static IOSimpleLock *hookLock(void);
 static bool nativeEnter(const SweetTouchBackendOps **opsOut, void **ctxOut);
 static void nativeLeave(void);
 static int backendRequest(uint64_t session, unsigned resume, uint64_t *token);
 static int backendSnapshot(uint64_t session, uint64_t token, struct sweet_touch_panel_status *out);
 static int backendClose(uint64_t session);
 static SweetTouchPanel *hookEnter(void);
 static void hookLeave(void);
 static bool hookBind(SweetTouchPanel *panel);
 static void hookDetach(SweetTouchPanel *panel);
 static void tlmmIrqHandler(unsigned int pin, void *refcon);

 static SweetTouchPanel *sInstance;
 static IOSimpleLock *sHookLock;
 static unsigned sHookReaders;
 static bool sHooksClosing;
 static const SweetTouchBackendOps *sNativeOps;
 static void *sNativeCtx;
 static unsigned sNativeReaders;
 static bool sNativeClosing;
 static uint64_t sNextSession;
public:
 bool start(IOService *) APPLE_KEXT_OVERRIDE;
 bool willTerminate(IOService *,IOOptionBits) APPLE_KEXT_OVERRIDE;
 void stop(IOService *) APPLE_KEXT_OVERRIDE;
 void free(void) APPLE_KEXT_OVERRIDE;
 IOWorkLoop *getWorkLoop(void) const APPLE_KEXT_OVERRIDE { return fLoop; }
 IOReturn setPowerState(unsigned long, IOService *) APPLE_KEXT_OVERRIDE;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) APPLE_KEXT_OVERRIDE;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) APPLE_KEXT_OVERRIDE;
 IOReturn copyPowerPlaneState(SweetTouchPowerPlaneState *);
 IOReturn requestPowerPlaneTransition(unsigned long, SweetTouchPowerPlaneState *);
 /* GIC line ownership; called by the worker's C hooks. */
 void irqMask(void);
 void irqUnmask(void);
 /* Pad path only: the handle owns this pad's status latch. */
 void irqAck(void);
 bool irqPrepare(void);
 bool irqProbePending(bool);
 uint32_t irqConfiguration(void);
 bool irqConfigureInput(void);
 bool irqLevel(void) const;
 bool irqStatusPending(void) const;
 bool irqViaTlmm(void) const { return __atomic_load_n(&fIRQViaTLMM, __ATOMIC_ACQUIRE) && fIRQPin != NULL; }
 static bool bindNativeBackend(const SweetTouchBackendOps *ops, void *ctx);
 static void unbindNativeBackend(void *ctx);
 static bool panelIrqViaTlmm(void);
 static bool panelIrqConfigureInput(void);
 static bool panelIrqPrepare(void);
 static void panelIrqMask(void);
 static void panelIrqUnmask(void);
 static void panelIrqAck(void);
 static uint32_t panelIrqConfiguration(void);
 static bool panelIrqLevel(void);
 static bool panelIrqStatusPending(void);
 IOReturn attachConsumer(uint64_t *);
 IOReturn detachConsumer(uint64_t);
 IOReturn copyWorkerAvailable(bool *);
 IOReturn copyWorkerFailed(bool *);
 IOReturn copyStatus(uint64_t,uint64_t,SweetTouchPanelStatus *);
 /* Asynchronous worker operations, no MMIO in caller/provider. quiesced means
  * worker boundary + peripheral/GIC masked/active drained + HID contacts up.
  * It is not a touch sleep/rail-off proof. Resume requires caller-established
  * panel/rail readiness; re-identifies application and readbacks the format,
  * then rearms IRQ. No touch GPIO reset, supply or firmware write.
  * Stop cancels through the mailbox: an in-flight worker may finish bus STOP
  * and mask asynchronously, but stores no provider pointer and cannot call us.
  * Any submitted request retires this worker session on service close. */
 IOReturn quiesce(uint64_t,uint64_t *);
 IOReturn resume(uint64_t,uint64_t *);
 /* Consumer-scoped cancellation retires the exclusive mailbox session. It
  * does not stop this IOService or claim the worker already drained. */
 IOReturn cancelRequest(uint64_t,uint64_t);
};
class SweetTouchPanelClient : public OSObject {
 OSDeclareDefaultStructors(SweetTouchPanelClient);
 IOLock *fLock;
 IOWorkLoop *fLoop;
 IOInterruptEventSource *fEvent;
 IONotifier *fMatched, *fTerminated;
 SweetTouchPanel *fBackend;
 OSObject *fOwner;
 void (*fChanged)(OSObject *);
 bool fStopping, fEventAdded;
 static bool matched(void *,void *,IOService *,IONotifier *);
 static bool terminated(void *,void *,IOService *,IONotifier *);
 static void changed(OSObject *,IOInterruptEventSource *,int);
public:
 static SweetTouchPanelClient *withOwner(OSObject *,IOWorkLoop *,void (*)(OSObject *));
 bool watch(void);
 SweetTouchPanel *copyBackend(void);
 void stop(void);
 void free(void) APPLE_KEXT_OVERRIDE;
};
#endif
#endif
