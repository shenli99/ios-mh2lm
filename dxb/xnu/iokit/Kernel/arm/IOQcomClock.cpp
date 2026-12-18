/* SM8150 unified clock entry, read-only candidate C1-01..C1-04.
 *
 * Contract of this candidate, in one place:
 *  - The entry is a single IOService matched from an opt-in ADT node
 *    (sweet,clock-provider). start() builds locks/event resources only; it
 *    never waits for a controller and never maps a controller window.
 *  - Controllers register their identity and lifetime with the entry. Their
 *    resource tables, windows, rates and register access stay inside each CC
 *    backend; the entry stores no resource and performs no MMIO.
 *  - A consumer resolves a stable name through its own sweet,clock-names /
 *    sweet,clocks properties. Binding is read-only: it records a
 *    (controller, local ID, generation) triple and retains it for the life of
 *    the handle; withdrawal invalidates every earlier generation.
 *  - Descriptors declare possible/selected parents, register-access
 *    dependencies, required supply domains and rate-to-corner ceilings. The
 *    admission walk proves those declarations against what is registered right
 *    now; it does not power, vote, set a rate or reset anything.
 *  - Every hardware operation is Unsupported in this candidate, from the base
 *    controller default and from the capability gate, whichever applies.
 *
 * Zero register writes: this file contains no device-memory access at all. */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomClock.h"
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

/* XNU does not provide a super alias; every in-kernel IOService subclass
 * declares it next to its metaclass definitions. */
#define super IOService

OSDefineMetaClassAndAbstractStructors(IOQcomClockController,IOService);
OSDefineMetaClassAndAbstractStructors(IOQcomPowerCornerProvider,OSObject);
OSDefineMetaClassAndStructors(IOQcomClockHandle,OSObject);
OSDefineMetaClassAndStructors(IOQcomClockDomainHandle,OSObject);
OSDefineMetaClassAndStructors(IOQcomClockPllHandle,OSObject);
OSDefineMetaClassAndStructors(IOQcomClockProvider,IOService);

enum : unsigned { kIOQcomLogBuf=40, kIOQcomNameMax=32, kIOQcomNameBlobMax=8*(kIOQcomNameMax+1),
 kIOQcomPairBytes=8, kIOQcomProbeLocalMax=8, kIOQcomRateSamples=2 };

/* The published entry. A backend that is not a child of the entry cannot rely
 * on IOKit start order, so the entry makes itself findable and the backend
 * waits a bounded time instead of failing or half-registering. */
static IOQcomClockProvider *gPublishedProvider=NULL;

/* Diagnostics run this long after the entry starts. This is a duration in
 * nanoseconds, not a count of absolute-time ticks: the two only agree when the
 * timebase divides 1 GHz, and the deadline below is built in ticks. */
enum : uint64_t { kIOQcomDiagDelayNs=5000000000ULL };

IOQcomClockProvider *IOQcomClockProvider::publishedProvider(void)
{
	return __atomic_load_n(&gPublishedProvider,__ATOMIC_ACQUIRE);
}

static const char *clockDepName(uint32_t reason)
{
	switch (reason) {
	case kIOQcomDepReady: return "ready";
	case kIOQcomDepControllerAbsent: return "controller-absent";
	case kIOQcomDepParentController: return "parent-controller-absent";
	case kIOQcomDepParentClock: return "parent-clock-absent";
	case kIOQcomDepCycle: return "cycle";
	case kIOQcomDepDomain: return "domain-absent";
	case kIOQcomDepAccess: return "access-absent";
	case kIOQcomDepUnknownParent: return "parent-unknown";
	case kIOQcomDepDepth: return "depth";
	default: return "malformed";
	}
}

static void clockResource(char *buffer,unsigned size,uint32_t controller,uint32_t localID)
{
	snprintf(buffer,size,"cc%u:0x%x",controller,localID);
}

/* C5-05: the parent identities this tree is able to name. This is a vocabulary,
 * not a table of what any clock has: whether a given clock's parent map carries
 * one of these is the clock's own answer, and the answer for a source it does
 * not list has to be the owner's `no-such-parent` rather than this list's
 * membership - otherwise the ring would report this driver's vocabulary instead
 * of the hardware's map. `Local` and `Unknown` are absent on purpose: a local
 * parent is an identity only together with a controller and a local ID, which no
 * single source word carries, and `Unknown` has no name to print. */
static const struct { uint32_t source; const char *name; } clockSources[] = {
	{ kIOQcomSourceXO, "xo" },
	{ kIOQcomSourceXODiv4, "xo-div4" },
	{ kIOQcomSourceGPLL0Main, "gpll0-main" },
	{ kIOQcomSourceGPLL0Even, "gpll0-even" },
};
enum { kIOQcomClockSources=(unsigned)(sizeof clockSources/sizeof clockSources[0]) };

static const char *clockSourceName(uint32_t source)
{
	/* Zero is not a missing name, it is the absence of a request: a row that
	 * nothing named says `none`, and a caller that named an identity nobody here
	 * has a word for says `unnamed`. Both are honest, and telling them apart is
	 * the whole difference between "this pass asked for the arrived parent" and
	 * "this pass asked for something this build cannot name". */
	if (source==kIOQcomSourceNone) return "none";
	for (unsigned i=0;i<kIOQcomClockSources;i++) {
		if (clockSources[i].source==source) return clockSources[i].name;
	}
	return "unnamed";
}

static const char *clockConsumerName(IOService *service)
{
	const char *name=service?service->getName():NULL;
	return name?name:"consumer?";
}

static uint32_t clockLE32(const unsigned char *bytes)
{
	return (uint32_t)bytes[0]|((uint32_t)bytes[1]<<8)|((uint32_t)bytes[2]<<16)|((uint32_t)bytes[3]<<24);
}

/* C5-01: the verdict is a word the provider chose, so it prints as a word. A
 * numeric code here would make every reader look up a table to learn whether the
 * domain was on - and `unknown` is the answer the reader needs to notice. */
static const char *domainVerdictName(uint32_t verdict)
{
	switch (verdict) {
	case kIOQcomDomainOn: return "on";
	case kIOQcomDomainOff: return "off";
	case kIOQcomDomainUnreadable: return "unreadable";
	default: return "unknown";
	}
}

/* A supply name is printed, not a bit: `cx` is the only rail this build
 * declares, and a value outside the enum must not read as a rail at all. */
static const char *domainSupplyName(uint32_t domain)
{
	switch (domain) {
	case kIOQcomDomainCX: return "cx";
	case 0: return "none";
	default: return "unknown";
	}
}

/* C5-07: PLL variant and provider verdict words, printed as names rather than
 * enum numbers so a ring stays self-describing. */
static const char *pllKindName(uint32_t kind)
{
	switch (kind) {
	case kIOQcomPllTrion: return "trion";
	default: return "unknown";
	}
}

static const char *pllVerdictName(uint32_t verdict)
{
	switch (verdict) {
	case kIOQcomPllStopped: return "stopped";
	case kIOQcomPllRunning: return "running";
	case kIOQcomPllFsm: return "fsm";
	case kIOQcomPllPartial: return "partial";
	case kIOQcomPllUnreadable: return "unreadable";
	default: return "unknown";
	}
}

/* C5-10: constraint mode names for ring auditability. */
static const char *rateModeName(uint32_t mode)
{
	switch (mode) {
	case kIOQcomRateConstraintRange: return "range";
	case kIOQcomRateConstraintExact: return "exact";
	default: return "unknown";
	}
}

/* C5-11: semantic corner names for ring auditability. */
static const char *cornerLevelName(uint32_t corner)
{
	switch (corner) {
	case kIOQcomCornerOff: return "off";
	case kIOQcomCornerMinSVS: return "min-svs";
	case kIOQcomCornerLowSVS: return "low-svs";
	case kIOQcomCornerSVS: return "svs";
	case kIOQcomCornerNominal: return "nominal";
	case kIOQcomCornerTurbo: return "turbo";
	default: return "unknown";
	}
}

/* Structural validation of one descriptor. Identity, kind, halt semantics,
 * parent shape and the capability vocabulary are the whole contract a
 * controller may publish in this candidate. */
static bool clockDescriptorValid(const IOQcomClockInfo *info)
{
	const uint32_t known=kIOQcomCapQueryConfig|kIOQcomCapQueryRate|kIOQcomCapEnable|
	 kIOQcomCapDisable|kIOQcomCapSetRate|kIOQcomCapReset;
	if (info->possibleCount>kIOQcomMaxParents) return false;
	if (info->capabilities&~known) return false;
	/* Two shapes, not one: a register-backed clock decodes a configuration and
	 * must be able to say so, while a vote-only resource has no register to
	 * decode and must not claim QueryConfig. A vote may also claim Enable (C4-02)
	 * and Disable (C4-03) - one command each, submitted through the shared
	 * channel - but nothing else: a vote has no register to write, so a QueryConfig,
	 * SetRate or Reset claim is refused for that kind here rather than at the
	 * first caller. What Disable means for this kind is the backend's to state:
	 * giving back a vote, not switching a clock off. */
	if (info->kind==kIOQcomClockVote) {
		if (info->halt!=kIOQcomHaltNone) return false;
		if (!(info->capabilities&kIOQcomCapQueryRate)) return false;
		if (info->capabilities&(kIOQcomCapQueryConfig|
		 kIOQcomCapSetRate|kIOQcomCapReset)) return false;
	} else {
		if (info->kind!=kIOQcomClockBranch&&info->kind!=kIOQcomClockRCG) return false;
		if (info->halt!=kIOQcomHaltCheck&&info->halt!=kIOQcomHaltDelay) return false;
		if (!(info->capabilities&kIOQcomCapQueryConfig)) return false;
	}
	for (unsigned i=0;i<info->possibleCount;i++) {
		const IOQcomClockParent &parent=info->possible[i];
		if (parent.source>kIOQcomSourceUnknown) return false;
		if (parent.source==kIOQcomSourceNone) return false;
		if (parent.source==kIOQcomSourceLocal&&
		 (parent.controller==0||parent.controller>=kIOQcomCCMax||parent.localID==0)) return false;
	}
	return true;
}

/* sweet,clock-names is a concatenation of NUL-terminated UTF-8 strings and
 * sweet,clocks is the parallel little-endian (controller, local ID) u32 pair
 * table. Both live on the consumer's nub; the entry never guesses. */
struct IOQcomClockBinding { uint32_t controller, localID; };

static IOReturn clockParseBindings(IOService *consumer,const char *name,
 IOQcomClockBinding *items,unsigned *countOut,unsigned *matchOut)
{
	unsigned starts[kIOQcomBindingMax], lengths[kIOQcomBindingMax];
	if (!consumer||!name||!*name) return kIOReturnBadArgument;
	size_t length=0;
	while (name[length]) {
		if (++length>=kIOQcomNameMax) return kIOReturnBadArgument;
	}
	OSObject *namesObject=consumer->getProperty("sweet,clock-names");
	OSObject *clocksObject=consumer->getProperty("sweet,clocks");
	if (!namesObject||!clocksObject) return kIOReturnNotFound;
	OSData *names=OSDynamicCast(OSData,namesObject);
	OSData *clocks=OSDynamicCast(OSData,clocksObject);
	if (!names||!clocks) return kIOReturnBadArgument;
	const unsigned char *nameBytes=(const unsigned char *)names->getBytesNoCopy();
	const unsigned char *pairBytes=(const unsigned char *)clocks->getBytesNoCopy();
	unsigned nameLength=names->getLength();
	if (!nameBytes||nameLength==0||nameLength>kIOQcomNameBlobMax||!pairBytes) return kIOReturnBadArgument;
	unsigned count=0,start=0;
	for (unsigned i=0;i<nameLength;i++) {
		if (nameBytes[i]) continue;
		unsigned entryLength=i-start;
		if (entryLength==0||entryLength>=kIOQcomNameMax) return kIOReturnBadArgument;
		if (count>=kIOQcomBindingMax) return kIOReturnBadArgument;
		starts[count]=start;
		lengths[count]=entryLength;
		count++;
		start=i+1;
	}
	if (start!=nameLength) return kIOReturnBadArgument;
	if (count==0||clocks->getLength()!=count*kIOQcomPairBytes) return kIOReturnBadArgument;
	for (unsigned i=0;i<count;i++) {
		items[i].controller=clockLE32(pairBytes+i*kIOQcomPairBytes);
		items[i].localID=clockLE32(pairBytes+i*kIOQcomPairBytes+4);
		if (items[i].controller==0||items[i].controller>=kIOQcomCCMax||
		 items[i].localID==0) return kIOReturnBadArgument;
	}
	/* Duplicate names would make one request select two clocks: reject the
	 * whole table rather than pick one silently. */
	for (unsigned i=0;i<count;i++) {
		for (unsigned j=i+1;j<count;j++) {
			if (lengths[i]==lengths[j]&&!memcmp(nameBytes+starts[i],nameBytes+starts[j],lengths[i]))
				return kIOReturnBadArgument;
		}
	}
	unsigned match=count;
	for (unsigned i=0;i<count;i++) {
		if (!strncmp((const char *)nameBytes+starts[i],name,kIOQcomNameMax)) { match=i; break; }
	}
	if (match==count) return kIOReturnNotFound;
	*countOut=count;
	*matchOut=match;
	return kIOReturnSuccess;
}

IOReturn IOQcomClockController::enableClock(uint32_t,uint64_t)
{
	return kIOReturnUnsupported;
}

IOReturn IOQcomClockController::disableClock(uint32_t,uint64_t)
{
	return kIOReturnUnsupported;
}

/* C5-04. A controller with no divider encoding refuses the rate *and* says why
 * in the one place the caller owns: the outcome structure it was handed. The
 * request itself is never echoed back as an achieved rate. */
IOReturn IOQcomClockController::setClockRate(uint32_t,uint64_t,IOQcomClockRate *rate)
{
	if (rate) rate->detail="owner-unsupported";
	return kIOReturnUnsupported;
}

/* C4-06: a controller that keeps no transport-confirmation cache has nothing to
 * invalidate, and says so instead of pretending the call succeeded. That is not
 * a failure of the invalidation feature - it is the feature's scope stated by
 * the default it leaves in place. */
IOReturn IOQcomClockController::invalidateCache(unsigned *)
{
	return kIOReturnUnsupported;
}

/* C8-01: controllers without RPMh SLEEP state-set semantics refuse SLEEP
 * demand mutations and queries instead of silently accepting them. */
IOReturn IOQcomClockController::setSleepDemand(uint32_t,uint64_t,bool,
 IOQcomClockSleepState *state)
{
	if (state) memset(state,0,sizeof *state);
	return kIOReturnUnsupported;
}

IOReturn IOQcomClockController::copySleepState(uint32_t,uint64_t,
 IOQcomClockSleepState *state)
{
	if (state) memset(state,0,sizeof *state);
	return kIOReturnUnsupported;
}

/* C8-02: controllers without RPMh WAKE state-set semantics refuse WAKE
 * demand mutations and queries instead of silently accepting them. */
IOReturn IOQcomClockController::setWakeDemand(uint32_t,uint64_t,bool,
 uint32_t,IOQcomClockWakeState *state)
{
	if (state) memset(state,0,sizeof *state);
	return kIOReturnUnsupported;
}

IOReturn IOQcomClockController::copyWakeState(uint32_t,uint64_t,
 IOQcomClockWakeState *state)
{
	if (state) memset(state,0,sizeof *state);
	return kIOReturnUnsupported;
}

/* C8-04: controllers not connected to IOKit's Power Plane refuse PM queries
 * and transitions instead of faking a power parent. */
IOReturn IOQcomClockController::copyPmState(IOQcomClockPmState *state)
{
	if (state) memset(state,0,sizeof *state);
	return kIOReturnUnsupported;
}

IOReturn IOQcomClockController::requestPmTransition(uint32_t,
 IOQcomClockPmState *state)
{
	if (state) memset(state,0,sizeof *state);
	return kIOReturnUnsupported;
}

bool IOQcomClockController::copyClockName(uint32_t,char *,unsigned)
{
	return false;
}

bool IOQcomClockController::ownsHandoffClock(uint32_t) const
{
	return false;
}

/* C5-01: a controller publishes no domain until a card gives it one to publish.
 * The three defaults answer for the whole family, so a backend that never
 * implemented a domain cannot answer as if it owned one. */
unsigned IOQcomClockController::copyDomainIDs(uint32_t *,unsigned)
{
	return 0;
}

IOReturn IOQcomClockController::copyDomainInfo(uint32_t,IOQcomDomainInfo *)
{
	return kIOReturnUnsupported;
}

IOReturn IOQcomClockController::copyDomainState(uint32_t,IOQcomDomainState *)
{
	return kIOReturnUnsupported;
}

/* C5-02: the switch defaults to absent, exactly as the domain itself does. A
 * backend that publishes a power capability but leaves this default in place is
 * refused by the gate before its own code runs, so the two declarations cannot
 * drift apart silently. */
IOReturn IOQcomClockController::powerDomainOn(uint32_t,IOQcomDomainPower *)
{
	return kIOReturnUnsupported;
}

/* C5-03: the off direction defaults to absent for the same reason, and the gate
 * refuses a backend that published the capability without the code. */
IOReturn IOQcomClockController::powerDomainOff(uint32_t,IOQcomDomainPower *)
{
	return kIOReturnUnsupported;
}

/* C5-07: PLL defaults refuse until a backend explicitly publishes one. */
unsigned IOQcomClockController::copyPllIDs(uint32_t *,unsigned)
{
	return 0;
}

IOReturn IOQcomClockController::copyPllInfo(uint32_t,IOQcomPllInfo *)
{
	return kIOReturnUnsupported;
}

IOReturn IOQcomClockController::copyPllState(uint32_t,IOQcomPllState *)
{
	return kIOReturnUnsupported;
}

IOReturn IOQcomClockController::startPll(uint32_t,IOQcomPllStart *attempt)
{
	if (attempt) {
		attempt->stage="admission";
		attempt->detail="owner-unsupported";
	}
	return kIOReturnUnsupported;
}

IOReturn IOQcomClockController::stopPll(uint32_t,IOQcomPllStop *attempt)
{
	if (attempt) {
		attempt->stage="admission";
		attempt->detail="owner-unsupported";
	}
	return kIOReturnUnsupported;
}

bool IOQcomClockController::copyPllName(uint32_t,char *,unsigned)
{
	return false;
}

/* ------------------------------------------------------------------ handle */

void IOQcomClockHandle::free(void)
{
	IOQcomClockProvider *provider=fProvider;
	IOService *consumer=fConsumer;
	fProvider=NULL;
	fConsumer=NULL;
	if (provider) {
		if (provider->fLock) {
			IOLockLock(provider->fLock);
			if (provider->fHandles) provider->fHandles--;
			IOLockUnlock(provider->fLock);
		}
		provider->release();
	}
	OSSafeReleaseNULL(consumer);
	OSObject::free();
}

IOReturn IOQcomClockHandle::copyInfo(IOQcomClockInfo *info)
{
	if (!info||!fProvider) return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	IOReturn result=fProvider->retainController(fController,fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	memset(info,0,sizeof *info);
	result=controller->copyClockInfo(fLocalID,info);
	controller->release();
	return result;
}

IOReturn IOQcomClockHandle::copyState(IOQcomClockState *state)
{
	if (!state||!fProvider) return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	IOReturn result=fProvider->retainController(fController,fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	memset(state,0,sizeof *state);
	result=controller->copyClockState(fLocalID,state);
	controller->release();
	return result;
}

/* Admission precedes the capability gate: a clock whose declared dependency is
 * missing reports NotReady even when its backend claims Enable. The backend is
 * only reached after admission passes and it owns the final refusal. */
IOReturn IOQcomClockHandle::enable(void)
{
	if (!fProvider) return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	IOReturn result=fProvider->retainController(fController,fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	IOQcomClockInfo info;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,fController,fLocalID);
	uint32_t reason=kIOQcomDepReady;
	result=fProvider->admitInternal(controller,fLocalID,clockConsumerName(fConsumer),&info,
	 &reason,true,false);
	if (result!=kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s token=%llu generation=%llu phase=enable result=%d detail=%s\n",
		 resource,clockConsumerName(fConsumer),(unsigned long long)fToken,
		 (unsigned long long)fGeneration,result,clockDepName(reason));
	} else {
		if (!(info.capabilities&kIOQcomCapEnable)) {
			result=kIOReturnUnsupported;
			SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s consumer=%s token=%llu generation=%llu phase=enable result=%d detail=capability-absent\n",
			 resource,clockConsumerName(fConsumer),(unsigned long long)fToken,
			 (unsigned long long)fGeneration,result);
		} else {
			result=controller->enableClock(fLocalID,fToken);
			SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s consumer=%s token=%llu generation=%llu phase=enable result=%d\n",
			 resource,clockConsumerName(fConsumer),(unsigned long long)fToken,
			 (unsigned long long)fGeneration,result);
		}
	}
	controller->release();
	return result;
}

/* Disabling removes a requirement, so it needs register access only: a missing
 * parent or supply never blocks turning a clock off. */
IOReturn IOQcomClockHandle::disable(void)
{
	if (!fProvider) return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	IOReturn result=fProvider->retainController(fController,fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	IOQcomClockInfo info;
	uint32_t reason=kIOQcomDepReady;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,fController,fLocalID);
	result=fProvider->admit(controller,fLocalID,clockConsumerName(fConsumer),&info,&reason,false);
	if (result==kIOReturnSuccess) {
		/* Pinned means the clock's own state is not a consumer's to switch off,
		 * and that is exactly what a vote withdrawal does not attempt: it retires
		 * this master's request through the channel the vote was cast on. So the
		 * pinned refusal is asked for every other kind, and a vote reaches its
		 * backend's own hold check instead of being stopped by a rule aimed at
		 * register-backed clocks. */
		if (info.pinned&&info.kind!=kIOQcomClockVote) {
			result=kIOReturnNotPermitted;
			SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s token=%llu generation=%llu phase=disable result=%d detail=pinned-clock\n",
			 resource,clockConsumerName(fConsumer),(unsigned long long)fToken,
			 (unsigned long long)fGeneration,result);
		} else if (!(info.capabilities&kIOQcomCapDisable)) {
			result=kIOReturnUnsupported;
			SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s consumer=%s token=%llu generation=%llu phase=disable result=%d detail=capability-absent\n",
			 resource,clockConsumerName(fConsumer),(unsigned long long)fToken,
			 (unsigned long long)fGeneration,result);
		} else {
			result=controller->disableClock(fLocalID,fToken);
			SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s consumer=%s token=%llu generation=%llu phase=disable result=%d\n",
			 resource,clockConsumerName(fConsumer),(unsigned long long)fToken,
			 (unsigned long long)fGeneration,result);
		}
	}
	controller->release();
	return result;
}

/* C4-06: the explicit invalidation, reached through a bound handle.
 *
 * No admission check, no capability bit and no dependency walk: this call does
 * not change a clock, so none of the questions that guard a state change apply
 * to it. What it does need is the controller to still be this handle's - the
 * retention below is the same one enable/disable take, so a handle whose
 * provider has stopped cannot invalidate somebody else's cache. A backend
 * without a confirmation cache refuses and the caller prints that refusal
 * rather than a verdict about a cache that does not exist. */
IOReturn IOQcomClockHandle::invalidateCache(unsigned *epoch)
{
	if (epoch) *epoch=0;
	if (!fProvider) return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	IOReturn result=fProvider->retainController(fController,fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	result=controller->invalidateCache(epoch);
	controller->release();
	return result;
}

/* C8-01: software-only SLEEP demand mutation/query through a bound handle.
 * Never touches hardware or ACTIVE triggers; withdrawn controller returns
 * NotReady via retainController(). */
IOReturn IOQcomClockHandle::setSleepDemand(bool demand,IOQcomClockSleepState *state)
{
	if (state) memset(state,0,sizeof *state);
	if (!fProvider) return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	IOReturn result=fProvider->retainController(fController,fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	result=controller->setSleepDemand(fLocalID,fToken,demand,state);
	controller->release();
	return result;
}

IOReturn IOQcomClockHandle::copySleepState(IOQcomClockSleepState *state)
{
	if (!state||!fProvider) return kIOReturnBadArgument;
	memset(state,0,sizeof *state);
	IOQcomClockController *controller=NULL;
	IOReturn result=fProvider->retainController(fController,fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	result=controller->copySleepState(fLocalID,fToken,state);
	controller->release();
	return result;
}

/* C8-02: software-only WAKE demand mutation/query through a bound handle.
 * Never touches hardware or ACTIVE triggers; withdrawn controller returns
 * NotReady via retainController(). */
IOReturn IOQcomClockHandle::setWakeDemand(bool demand,uint32_t requestedLevel,
 IOQcomClockWakeState *state)
{
	if (state) memset(state,0,sizeof *state);
	if (!fProvider) return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	IOReturn result=fProvider->retainController(fController,fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	result=controller->setWakeDemand(fLocalID,fToken,demand,requestedLevel,state);
	controller->release();
	return result;
}

IOReturn IOQcomClockHandle::copyWakeState(IOQcomClockWakeState *state)
{
	if (!state||!fProvider) return kIOReturnBadArgument;
	memset(state,0,sizeof *state);
	IOQcomClockController *controller=NULL;
	IOReturn result=fProvider->retainController(fController,fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	result=controller->copyWakeState(fLocalID,fToken,state);
	controller->release();
	return result;
}

/* ----------------------------------------------------------- domain handle */

/* C5-01. The reference is as thin as the clock handle and for the same reason:
 * it holds an identity and a generation, never a controller pointer, so a
 * withdrawn owner turns every later call into NotReady instead of a stale view.
 * copyInfo is a table read in the owner; copyState is the only path that can
 * touch a register, and it runs the provider's gate first. */
void IOQcomClockDomainHandle::free(void)
{
	IOQcomClockProvider *provider=fProvider;
	IOService *consumer=fConsumer;
	fProvider=NULL;
	fConsumer=NULL;
	if (provider) {
		if (fCounted&&provider->fLock) {
			IOLockLock(provider->fLock);
			if (provider->fHandles) provider->fHandles--;
			IOLockUnlock(provider->fLock);
			fCounted=false;
		}
		provider->release();
	}
	OSSafeReleaseNULL(consumer);
	OSObject::free();
}

IOReturn IOQcomClockDomainHandle::copyInfo(IOQcomDomainInfo *info)
{
	if (!info||!fProvider) return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	IOReturn result=fProvider->retainController(fController,fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	memset(info,0,sizeof *info);
	result=controller->copyDomainInfo(fLocalID,info);
	controller->release();
	return result;
}

IOReturn IOQcomClockDomainHandle::copyState(IOQcomDomainState *state)
{
	if (!state||!fProvider) return kIOReturnBadArgument;
	return fProvider->copyDomainStateInternal(fController,fLocalID,fGeneration,
	 "handle",state,true);
}

/* C5-02. The transition goes through the provider for the same reason the query
 * does: the gates live there, and a handle that reached the owner directly would
 * be a second admission path with its own idea of what "dependency satisfied"
 * means. `power` carries the owner's account of what happened, including the
 * zero-store case the card exists to keep visible. */
IOReturn IOQcomClockDomainHandle::powerOn(IOQcomDomainPower *power)
{
	if (!power||!fProvider) return kIOReturnBadArgument;
	return fProvider->setDomainPowerInternal(fController,fLocalID,fGeneration,
	 "handle",power,true);
}

/* C5-03: the collapse, through the same gate. The declaration is passed through
 * untouched - this layer has nothing to add to "what has the caller stopped" and
 * no business filling in a bit on its behalf. */
IOReturn IOQcomClockDomainHandle::powerOff(const IOQcomDomainQuiesce *quiesce,
 IOQcomDomainPower *power)
{
	if (!power||!fProvider) return kIOReturnBadArgument;
	return fProvider->setDomainPowerOffInternal(fController,fLocalID,fGeneration,
	 "handle",quiesce,power,true);
}

/* -------------------------------------------------------------- pll handle */

/* C5-07: handle for one published PLL, thin for the same reason as the domain
 * handle. Every hardware-touching method enters the provider's gates first. */
void IOQcomClockPllHandle::free(void)
{
	IOQcomClockProvider *provider=fProvider;
	IOService *consumer=fConsumer;
	fProvider=NULL;
	fConsumer=NULL;
	if (provider) {
		if (fCounted&&provider->fLock) {
			IOLockLock(provider->fLock);
			if (provider->fHandles) provider->fHandles--;
			IOLockUnlock(provider->fLock);
			fCounted=false;
		}
		provider->release();
	}
	OSSafeReleaseNULL(consumer);
	OSObject::free();
}

IOReturn IOQcomClockPllHandle::copyInfo(IOQcomPllInfo *info)
{
	if (!info||!fProvider) return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	IOReturn result=fProvider->retainController(fController,fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	memset(info,0,sizeof *info);
	result=controller->copyPllInfo(fLocalID,info);
	controller->release();
	return result;
}

IOReturn IOQcomClockPllHandle::copyState(IOQcomPllState *state)
{
	if (!state||!fProvider) return kIOReturnBadArgument;
	return fProvider->copyPllStateInternal(fController,fLocalID,fGeneration,
	 "handle",state,true);
}

IOReturn IOQcomClockPllHandle::startPll(IOQcomPllStart *attempt)
{
	if (!attempt||!fProvider) return kIOReturnBadArgument;
	return fProvider->startPllInternal(fController,fLocalID,fGeneration,
	 "handle",attempt,true);
}

IOReturn IOQcomClockPllHandle::stopPll(IOQcomPllStop *attempt)
{
	if (!attempt||!fProvider) return kIOReturnBadArgument;
	return fProvider->stopPllInternal(fController,fLocalID,fGeneration,
	 "handle",attempt,true);
}

/* ---------------------------------------------------------------- provider */

/* The entry never reads its own nub's name table: bindings are declared by
 * consumers. Report what this node declares so a boot that pins something is
 * not confused with one that pins nothing; the count is the only honest
 * answer here, a capacity constant would look like a successful bind. */
static unsigned clockDeclaredBindings(IOService *service)
{
	OSData *names=service?OSDynamicCast(OSData,service->getProperty("sweet,clock-names")):NULL;
	if (!names) return 0;
	const unsigned char *bytes=(const unsigned char *)names->getBytesNoCopy();
	unsigned length=names->getLength(),count=0;
	if (!bytes||!length) return 0;
	for (unsigned i=0;i<length;i++) if (bytes[i]==0) count++;
	return count;
}

/* sweet,clock-diag=1 on the matched node turns the diagnostic backend on. The
 * boot argument path stays for images that have room for it, but this device's
 * firmware rejects an argument list past 607 bytes and the shipped list
 * already takes 605, so the device tree is the only usable request here. A
 * property that is present but malformed is a configuration error, not a
 * silent no. */
static bool clockDiagRequested(IOService *service)
{
	int mode=0;
	if (PE_parse_boot_argn("sweetclock",&mode,sizeof mode)&&mode) return true;
	OSData *property=service?OSDynamicCast(OSData,service->getProperty("sweet,clock-diag")):NULL;
	if (!property) return false;
	const void *bytes=property->getBytesNoCopy();
	if (property->getLength()==4&&bytes&&!memcmp(bytes,"\1\0\0\0",4)) return true;
	SWEET_LOG_WARN("SWEET CLOCK: planID=C1 phase=start result=%d detail=bad-diag-property\n",
	 kIOReturnBadArgument);
	return false;
}

bool IOQcomClockProvider::start(IOService *provider)
{
	if (fLock||fReady) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 phase=start result=%d detail=already-started\n",
		 kIOReturnBusy);
		return false;
	}
	if (!provider||!super::start(provider)) return false;
	OSData *abi=OSDynamicCast(OSData,provider->getProperty("sweet,clock-abi"));
	if (!abi||abi->getLength()!=4||memcmp(abi->getBytesNoCopy(),"\1\0\0\0",4)) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C1 phase=start result=%d detail=missing-clock-abi\n",
		 kIOReturnBadArgument);
		return false;
	}
	fLock=IOLockAlloc();
	if (!fLock) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C1 phase=start result=%d detail=no-lock\n",
		 kIOReturnNoMemory);
		return false;
	}
	for (unsigned id=0;id<kIOQcomCCMax;id++) {
		fSlots[id].controller=NULL;
		fSlots[id].generation=0;
		fSlots[id].active=false;
	}
	fNextGeneration=1;
	fNextToken=0;
	fHandles=0;
	fNextLedgerToken=1;
	memset(fLedger,0,sizeof fLedger);
	fNextRateToken=1;
	memset(fRateEntries,0,sizeof fRateEntries);
	fPowerProvider=NULL;
	memset(fConsumerGroups,0,sizeof fConsumerGroups);
	memset(fConsumerLeases,0,sizeof fConsumerLeases);
	fNextBindingID=1;
	fNextConsumerToken=kSweetClockLeaseTokenBase;
	memset(&fClockLeaseDoor,0,sizeof fClockLeaseDoor);
	fClockLeaseDoorPublished=false;
	fStopping=false;
	fDiagCall=thread_call_allocate(diagnose,this);
	if (!fDiagCall) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C1 phase=start result=%d detail=no-diagnostic-call\n",
		 kIOReturnNoMemory);
		IOLockFree(fLock);
		fLock=NULL;
		return false;
	}
	fReady=true;
	__atomic_store_n(&gPublishedProvider,this,__ATOMIC_RELEASE);
	publishClockLeaseDoor();
	SWEET_LOG_INFO("SWEET CLOCK: planID=C1 phase=start result=0 detail=entry-ready bindings=%u\n",
	 clockDeclaredBindings(provider));
	/* Diagnostics are opt-in: the default boot performs no clock request and
	 * leaves every backend absent. */
	if (clockDiagRequested(provider)) {
		/* Delayed rather than immediate: the backend windows are separate
		 * IOServices and start in an order IOKit does not fix, so the probe
		 * runs once both are likely up instead of reporting an empty entry.
		 * The delay is a duration; the deadline is an absolute-time tick
		 * count. Handing the raw nanosecond constant to the timer asks for
		 * this duration only on a 1 GHz timebase - at this board's 19.2 MHz
		 * (device-tree timebase-frequency) it is 260 seconds, which is past
		 * the point where the ring is pulled, so the listing never appeared
		 * at all. */
		uint64_t delay=0;
		nanoseconds_to_absolutetime(kIOQcomDiagDelayNs,&delay);
		thread_call_enter_delayed(fDiagCall,mach_absolute_time()+delay);
	}
	registerService();
	return true;
}

void IOQcomClockProvider::stop(IOService *provider)
{
	bool first=!fStopping;
	withdrawClockLeaseDoor();
	IOQcomClockController *dead[kIOQcomCCMax];
	IOQcomPowerCornerProvider *deadPower=NULL;
	IOQcomClockHandle *deadHandles[kIOQcomConsumerGroupMax*kSweetClockLeaseMaxHandles];
	unsigned deadCount=0, deadHandleCount=0;
	thread_call_t call=NULL;
	if (fLock) {
		IOLockLock(fLock);
		fReady=false;
		fStopping=true;
		call=fDiagCall;
		fDiagCall=NULL;
		deadPower=fPowerProvider;
		fPowerProvider=NULL;
		for (unsigned id=0;id<kIOQcomCCMax;id++) {
			if (!fSlots[id].active) continue;
			dead[deadCount++]=fSlots[id].controller;
			fSlots[id].controller=NULL;
			fSlots[id].generation=0;
			fSlots[id].active=false;
		}
		for (unsigned g=0;g<kIOQcomConsumerGroupMax;g++) {
			if (!fConsumerGroups[g].active) continue;
			for (unsigned h=0;h<fConsumerGroups[g].handleCount&&h<kSweetClockLeaseMaxHandles;h++) {
				if (fConsumerGroups[g].handles[h])
					deadHandles[deadHandleCount++]=fConsumerGroups[g].handles[h];
				fConsumerGroups[g].handles[h]=NULL;
			}
			fConsumerGroups[g].active=false;
		}
		memset(fConsumerGroups,0,sizeof fConsumerGroups);
		memset(fConsumerLeases,0,sizeof fConsumerLeases);
		/* Every registration is gone, so every demand entry is void. */
		memset(fLedger,0,sizeof fLedger);
		memset(fRateEntries,0,sizeof fRateEntries);
		IOLockUnlock(fLock);
	}
	__atomic_store_n(&gPublishedProvider,NULL,__ATOMIC_RELEASE);
	if (call) {
		thread_call_cancel_wait(call);
		thread_call_free(call);
	}
	for (unsigned i=0;i<deadHandleCount;i++) OSSafeReleaseNULL(deadHandles[i]);
	OSSafeReleaseNULL(deadPower);
	for (unsigned i=0;i<deadCount;i++) OSSafeReleaseNULL(dead[i]);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C1 phase=stop result=0 withdrawn=%u\n",deadCount);
	if (first) super::stop(provider);
}

void IOQcomClockProvider::free(void)
{
	IOQcomClockController *dead[kIOQcomCCMax];
	IOQcomPowerCornerProvider *deadPower=NULL;
	unsigned deadCount=0;
	if (fDiagCall) {
		thread_call_cancel_wait(fDiagCall);
		thread_call_free(fDiagCall);
		fDiagCall=NULL;
	}
	if (fLock) {
		IOLockLock(fLock);
		deadPower=fPowerProvider;
		fPowerProvider=NULL;
		for (unsigned id=0;id<kIOQcomCCMax;id++) {
			if (!fSlots[id].active) continue;
			dead[deadCount++]=fSlots[id].controller;
			fSlots[id].controller=NULL;
			fSlots[id].generation=0;
			fSlots[id].active=false;
		}
		IOLockUnlock(fLock);
	}
	OSSafeReleaseNULL(deadPower);
	for (unsigned i=0;i<deadCount;i++) OSSafeReleaseNULL(dead[i]);
	if (fHandles) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C1 phase=free result=%d detail=%llu-live-handles\n",
		 kIOReturnBusy,(unsigned long long)fHandles);
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock=NULL;
	}
	fReady=false;
	fStopping=true;
	__atomic_store_n(&gPublishedProvider,NULL,__ATOMIC_RELEASE);
	super::free();
}

IOReturn IOQcomClockProvider::registerController(IOQcomClockController *controller)
{
	if (!controller) return kIOReturnBadArgument;
	uint32_t id=controller->clockControllerID();
	if (id==0||id>=kIOQcomCCMax) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=cc%u consumer=provider phase=register result=%d detail=identity-out-of-range\n",
		 id,kIOReturnBadArgument);
		return kIOReturnBadArgument;
	}
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,id,0);
	if (!fLock) return kIOReturnNotReady;
	uint64_t generation=0;
	IOLockLock(fLock);
	bool live=fReady&&!fStopping;
	bool taken=live&&fSlots[id].active;
	if (live&&!taken) {
		controller->retain();
		fSlots[id].controller=controller;
		fSlots[id].generation=fNextGeneration++;
		if (fNextGeneration==0) fNextGeneration=1;
		generation=fSlots[id].generation;
		fSlots[id].active=true;
	}
	IOLockUnlock(fLock);
	if (!live) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=provider phase=register result=%d detail=provider-not-ready\n",
		 resource,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	if (taken) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=provider phase=register result=%d detail=duplicate-controller-id\n",
		 resource,kIOReturnBusy);
		return kIOReturnBusy;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s consumer=provider phase=register result=0 generation=%llu\n",
	 resource,(unsigned long long)generation);
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::withdrawController(IOQcomClockController *controller)
{
	if (!controller) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOQcomClockController *victim=NULL;
	IOLockLock(fLock);
	for (unsigned id=0;id<kIOQcomCCMax;id++) {
		if (!fSlots[id].active||fSlots[id].controller!=controller) continue;
		victim=fSlots[id].controller;
		fSlots[id].controller=NULL;
		fSlots[id].generation=0;
		fSlots[id].active=false;
		break;
	}
	IOLockUnlock(fLock);
	if (!victim) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 consumer=provider phase=withdraw result=%d detail=not-registered\n",
		 kIOReturnNotFound);
		return kIOReturnNotFound;
	}
	/* A withdrawn registration owes no demand: its ledger and rate-constraint
	 * entries are dropped before anyone can mistake them for a replacement's state. */
	ledgerForget(victim->clockControllerID());
	rateConstraintForget(victim->clockControllerID());
	consumerLeaseForget(victim->clockControllerID());
	SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=cc%u consumer=provider phase=withdraw result=0\n",
	 victim->clockControllerID());
	victim->release();
	return kIOReturnSuccess;
}

/* Zero-write evidence for the whole entry: ask every registered backend while
 * holding a reference to it, so a stop racing the query cannot free the object
 * under the call. */
uint64_t IOQcomClockProvider::registeredWrites(void)
{
	IOQcomClockController *held[kIOQcomCCMax];
	unsigned count=0;
	uint64_t writes=0;
	if (fLock) {
		IOLockLock(fLock);
		for (unsigned id=0;id<kIOQcomCCMax;id++) {
			if (!fSlots[id].active||!fSlots[id].controller) continue;
			fSlots[id].controller->retain();
			held[count++]=fSlots[id].controller;
		}
		IOLockUnlock(fLock);
	}
	for (unsigned i=0;i<count;i++) {
		writes+=held[i]->registerWrites();
		held[i]->release();
	}
	return writes;
}

unsigned IOQcomClockProvider::registeredControllers(void)
{
	unsigned count=0;
	if (!fLock) return 0;
	IOLockLock(fLock);
	for (unsigned id=0;id<kIOQcomCCMax;id++) {
		if (fSlots[id].active&&fSlots[id].controller) count++;
	}
	IOLockUnlock(fLock);
	return count;
}

/* ---- C1-05 demand ledger --------------------------------------------------
 * The entry table is fixed size and touched only under fLock, so acquire and
 * release never allocate on the path a controller's start() runs on. Everything
 * that decides is done under the lock; the row is printed after it is dropped. */
IOQcomClockProvider::LedgerEntry *
IOQcomClockProvider::ledgerEntry(uint32_t controller,uint32_t localID,uint64_t generation,bool create)
{
	for (unsigned i=0;i<kIOQcomLedgerEntries;i++) {
		if (fLedger[i].active&&fLedger[i].controller==controller&&fLedger[i].localID==localID)
			return &fLedger[i];
	}
	if (!create) return NULL;
	for (unsigned i=0;i<kIOQcomLedgerEntries;i++) {
		if (fLedger[i].active) continue;
		memset(&fLedger[i],0,sizeof fLedger[i]);
		fLedger[i].controller=controller;
		fLedger[i].localID=localID;
		fLedger[i].generation=generation;
		fLedger[i].active=true;
		return &fLedger[i];
	}
	return NULL;
}

IOQcomClockProvider::LedgerEntry *
IOQcomClockProvider::ledgerToken(uint32_t token,unsigned *index)
{
	for (unsigned i=0;i<kIOQcomLedgerEntries;i++) {
		if (!fLedger[i].active) continue;
		for (unsigned slot=0;slot<kIOQcomLedgerHolders;slot++) {
			if (fLedger[i].tokens[slot]!=token) continue;
			if (index) *index=slot;
			return &fLedger[i];
		}
	}
	if (index) *index=kIOQcomLedgerHolders;
	return NULL;
}

void IOQcomClockProvider::ledgerForget(uint32_t controller)
{
	if (!fLock) return;
	IOLockLock(fLock);
	for (unsigned i=0;i<kIOQcomLedgerEntries;i++) {
		if (!fLedger[i].active||fLedger[i].controller!=controller) continue;
		memset(fLedger[i].tokens,0,sizeof fLedger[i].tokens);
		fLedger[i].holders=0;
		fLedger[i].desired=0;
		fLedger[i].pending=0;
		fLedger[i].confirmed=0;
		fLedger[i].active=false;
	}
	IOLockUnlock(fLock);
}

IOReturn IOQcomClockProvider::ledgerAcquire(uint32_t controller,uint32_t localID,
 const char *consumer,uint32_t *token,bool *openedTransition)
{
	if (token) *token=0;
	if (openedTransition) *openedTransition=false;
	if (!consumer||!token) return kIOReturnBadArgument;
	if (controller==0||controller>=kIOQcomCCMax) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controller,localID);
	IOReturn result=kIOReturnSuccess;
	uint64_t generation=0, stale=0, transitions=0;
	unsigned holders=0, issued=0, pending=0, confirmed=0;
	bool opened=false, staleReset=false;
	IOLockLock(fLock);
	if (!fReady||fStopping||!fSlots[controller].active||!fSlots[controller].controller) {
		result=kIOReturnNotReady;
	} else {
		generation=fSlots[controller].generation;
		LedgerEntry *entry=ledgerEntry(controller,localID,generation,true);
		if (!entry) {
			result=kIOReturnNoResources;
		} else {
			if (entry->generation!=generation) {
				/* A different registration of the same identity: its demand is
				 * void. The counters stay so the audit keeps the history. */
				stale=entry->generation;
				staleReset=true;
				memset(entry->tokens,0,sizeof entry->tokens);
				entry->holders=0;
				entry->desired=0;
				entry->pending=0;
				entry->confirmed=0;
				entry->generation=generation;
			}
			unsigned slot=0;
			while (slot<kIOQcomLedgerHolders&&entry->tokens[slot]) slot++;
			if (slot>=kIOQcomLedgerHolders) {
				result=kIOReturnNoResources;
			} else {
				issued=fNextLedgerToken++;
				if (fNextLedgerToken==0) fNextLedgerToken=1;
				while (issued==0||ledgerToken(issued,NULL)) {
					issued=fNextLedgerToken++;
					if (fNextLedgerToken==0) fNextLedgerToken=1;
				}
				entry->tokens[slot]=issued;
				entry->holders++;
				if (entry->holders==1) {
					entry->desired=1;
					entry->pending=1;
					entry->transitions++;
					opened=true;
				}
				holders=entry->holders;
				pending=entry->pending;
				confirmed=entry->confirmed;
				transitions=entry->transitions;
				*token=issued;
				if (openedTransition) *openedTransition=opened;
			}
		}
	}
	IOLockUnlock(fLock);
	if (staleReset) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=acquire result=0 detail=stale-generation entry-generation=%llu generation=%llu\n",
		 resource,consumer,(unsigned long long)stale,(unsigned long long)generation);
	}
	if (result!=kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=acquire result=%d\n",
		 resource,consumer,result);
		return result;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=acquire result=0 token=%u holders=%u desired=1 pending=%u confirmed=%u transitions=%llu transition=%s\n",
	 resource,consumer,issued,holders,pending,confirmed,(unsigned long long)transitions,
	 opened?"new":"shared");
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::ledgerComplete(uint32_t token,bool confirmed)
{
	if (!token) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	uint32_t controller=0, localID=0, holders=0, pending=0, state=0;
	unsigned index=0;
	bool found=false;
	uint64_t confirmations=0;
	IOLockLock(fLock);
	LedgerEntry *entry=ledgerToken(token,&index);
	if (entry) {
		controller=entry->controller;
		localID=entry->localID;
		if (confirmed) entry->confirmed=1;
		entry->pending=0;
		if (confirmed) entry->confirmations++;
		holders=entry->holders;
		pending=entry->pending;
		state=entry->confirmed;
		confirmations=entry->confirmations;
		found=true;
	}
	IOLockUnlock(fLock);
	if (!found) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=cc phase=confirm result=%d token=%u detail=unknown-token\n",
		 kIOReturnNotFound,token);
		return kIOReturnNotFound;
	}
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controller,localID);
	if (!confirmed) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s phase=confirm result=%d token=%u holders=%u pending=0 confirmed=%u detail=not-confirmed\n",
		 resource,kIOReturnNotReady,token,holders,state);
		return kIOReturnNotReady;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s phase=confirm result=0 token=%u holders=%u pending=%u confirmed=1 confirmations=%llu\n",
	 resource,token,holders,pending,(unsigned long long)confirmations);
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::ledgerRelease(uint32_t token,bool stopped,bool *lastHolder)
{
	if (lastHolder) *lastHolder=false;
	if (!token) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	uint32_t controller=0, localID=0, holders=0, desired=0, pending=0, state=0;
	uint64_t transitions=0, confirmations=0;
	bool found=false, last=false;
	unsigned index=0;
	IOLockLock(fLock);
	LedgerEntry *entry=ledgerToken(token,&index);
	if (entry&&index<kIOQcomLedgerHolders) {
		entry->tokens[index]=0;
		if (entry->holders) entry->holders--;
		holders=entry->holders;
		last=entry->holders==0;
		if (last) {
			entry->desired=0;
			entry->transitions++;
			if (stopped) {
				entry->confirmed=0;
				entry->pending=0;
				entry->confirmations++;
			} else {
				/* The executor says the clock is still running: the demand is
				 * recorded as owed, not as satisfied. */
				entry->pending=1;
			}
		}
		desired=entry->desired;
		pending=entry->pending;
		state=entry->confirmed;
		transitions=entry->transitions;
		confirmations=entry->confirmations;
		controller=entry->controller;
		localID=entry->localID;
		found=true;
	}
	IOLockUnlock(fLock);
	if (!found) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=cc phase=release result=%d token=%u detail=unknown-token\n",
		 kIOReturnNotFound,token);
		return kIOReturnNotFound;
	}
	if (lastHolder) *lastHolder=last;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controller,localID);
	if (last&&!stopped) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C1 resource=%s phase=release result=%d token=%u holders=0 desired=0 pending=%u confirmed=%u detail=hardware-still-on\n",
		 resource,kIOReturnIOError,token,pending,state);
		return kIOReturnIOError;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s phase=release result=0 token=%u holders=%u desired=%u pending=%u confirmed=%u transitions=%llu confirmations=%llu\n",
	 resource,token,holders,desired,pending,state,(unsigned long long)transitions,
	 (unsigned long long)confirmations);
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::ledgerInspect(uint32_t controller,uint32_t localID,
 uint32_t token,IOQcomClockLedgerState *state)
{
	if (!state) return kIOReturnBadArgument;
	memset(state,0,sizeof *state);
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	LedgerEntry *entry=token?ledgerToken(token,NULL):ledgerEntry(controller,localID,0,false);
	if (entry) {
		state->controller=entry->controller;
		state->localID=entry->localID;
		state->token=token;
		state->holders=entry->holders;
		state->desired=entry->desired;
		state->pending=entry->pending;
		state->confirmed=entry->confirmed;
		state->generation=entry->generation;
		state->transitions=entry->transitions;
		state->confirmations=entry->confirmations;
	}
	IOLockUnlock(fLock);
	return entry?kIOReturnSuccess:kIOReturnNotFound;
}

IOReturn IOQcomClockProvider::retainController(uint32_t id,uint64_t generation,
 IOQcomClockController **out,uint64_t *generationOut)
{
	if (out) *out=NULL;
	if (generationOut) *generationOut=0;
	if (!fLock) return kIOReturnNotReady;
	if (id==0||id>=kIOQcomCCMax) return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	uint64_t observed=0;
	IOLockLock(fLock);
	if (fReady&&!fStopping) {
		Slot &slot=fSlots[id];
		if (slot.active&&slot.controller&&
		 (generation==0||slot.generation==generation)) {
			controller=slot.controller;
			controller->retain();
			observed=slot.generation;
		}
	}
	IOLockUnlock(fLock);
	if (!controller) return kIOReturnNotReady;
	if (out) *out=controller;
	if (generationOut) *generationOut=observed;
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::acquireClock(IOService *consumer,const char *name,
 IOQcomClockHandle **out)
{
	if (out) *out=NULL;
	if (!consumer||!name||!*name||!out) return kIOReturnBadArgument;
	IOQcomClockBinding items[kIOQcomBindingMax];
	unsigned count=0,match=0;
	IOReturn result=clockParseBindings(consumer,name,items,&count,&match);
	if (result!=kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=name:%s consumer=%s phase=bind result=%d detail=declared-bindings-unusable\n",
		 name,clockConsumerName(consumer),result);
		return result;
	}
	uint32_t controllerID=items[match].controller,localID=items[match].localID;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	IOQcomClockController *controller=NULL;
	uint64_t generation=0;
	result=retainController(controllerID,0,&controller,&generation);
	if (result!=kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=bind result=%d detail=controller-not-registered\n",
		 resource,clockConsumerName(consumer),kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	IOQcomClockHandle *handle=OSTypeAlloc(IOQcomClockHandle);
	if (!handle||!handle->init()) {
		OSSafeReleaseNULL(handle);
		controller->release();
		return kIOReturnNoMemory;
	}
	handle->fProvider=this;
	retain();
	handle->fConsumer=consumer;
	consumer->retain();
	handle->fController=controllerID;
	handle->fLocalID=localID;
	handle->fGeneration=generation;
	handle->fToken=0;
	IOLockLock(fLock);
	Slot &slot=fSlots[controllerID];
	bool live=fReady&&!fStopping&&slot.active&&slot.generation==generation&&
	 slot.controller==controller;
	if (live) {
		fNextToken++;
		if (fNextToken==0) fNextToken=1;
		handle->fToken=fNextToken;
		fHandles++;
	}
	IOLockUnlock(fLock);
	controller->release();
	if (!live) {
		handle->release();
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=bind result=%d detail=registration-withdrawn\n",
		 resource,clockConsumerName(consumer),kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s consumer=%s token=%llu generation=%llu phase=bind result=0 bindings=%u\n",
	 resource,clockConsumerName(consumer),(unsigned long long)handle->fToken,
	 (unsigned long long)generation,count);
	*out=handle;
	return kIOReturnSuccess;
}

/* C6-04: bind one migrated handoff clock into a real IOQcomClockHandle without
 * requiring ADT properties. Touches zero hardware registers. */
IOReturn IOQcomClockProvider::acquireClockHandle(IOService *consumer,
 uint32_t controllerID,uint32_t localID,IOQcomClockHandle **out)
{
	if (out) *out=NULL;
	if (!consumer||!out||controllerID==0||controllerID>=kIOQcomCCMax||localID==0)
		return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	uint64_t generation=0;
	IOReturn result=retainController(controllerID,0,&controller,&generation);
	if (result!=kIOReturnSuccess) return kIOReturnNotReady;
	if (!controller->ownsHandoffClock(localID)) {
		controller->release();
		return kIOReturnNotFound;
	}
	IOQcomClockHandle *handle=OSTypeAlloc(IOQcomClockHandle);
	if (!handle||!handle->init()) {
		OSSafeReleaseNULL(handle);
		controller->release();
		return kIOReturnNoMemory;
	}
	handle->fProvider=this;
	retain();
	handle->fConsumer=consumer;
	consumer->retain();
	handle->fController=controllerID;
	handle->fLocalID=localID;
	handle->fGeneration=generation;
	handle->fToken=0;
	IOLockLock(fLock);
	Slot &slot=fSlots[controllerID];
	bool live=fReady&&!fStopping&&slot.active&&slot.generation==generation&&
	 slot.controller==controller;
	if (live) {
		fNextToken++;
		if (fNextToken==0) fNextToken=1;
		handle->fToken=fNextToken;
		fHandles++;
	}
	IOLockUnlock(fLock);
	controller->release();
	if (!live) {
		handle->release();
		return kIOReturnNotReady;
	}
	*out=handle;
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::clockLeaseBindThunk(void *context,IOService *consumer,
 const char *groupName,uint32_t controller,const uint32_t *localIDs,unsigned count,
 uint32_t mask,SweetClockLeaseBindOp *op)
{
	IOQcomClockProvider *self=(IOQcomClockProvider *)context;
	return self?self->bindConsumerClockGroup(consumer,groupName,controller,localIDs,count,mask,op):kIOReturnNotReady;
}

void IOQcomClockProvider::clockLeaseUnbindThunk(void *context,uint32_t bindingID)
{
	IOQcomClockProvider *self=(IOQcomClockProvider *)context;
	if (self) self->unbindConsumerClockGroup(bindingID);
}

IOReturn IOQcomClockProvider::clockLeaseAcquireThunk(void *context,uint32_t bindingID,
 const char *role,uint32_t mask,bool silent,SweetClockLeaseOp *op)
{
	IOQcomClockProvider *self=(IOQcomClockProvider *)context;
	return self?self->acquireConsumerLease(bindingID,role,mask,silent,op):kIOReturnNotReady;
}

IOReturn IOQcomClockProvider::clockLeaseReleaseThunk(void *context,uint32_t bindingID,
 uint64_t token,const char *role,bool silent,SweetClockLeaseOp *op)
{
	IOQcomClockProvider *self=(IOQcomClockProvider *)context;
	return self?self->releaseConsumerLease(bindingID,token,role,silent,op):kIOReturnNotReady;
}

IOReturn IOQcomClockProvider::clockLeaseValidateThunk(void *context,uint32_t bindingID,
 uint64_t token,uint64_t *generationOut)
{
	IOQcomClockProvider *self=(IOQcomClockProvider *)context;
	return self?self->validateConsumerLease(bindingID,token,generationOut):kIOReturnNotReady;
}

void IOQcomClockProvider::publishClockLeaseDoor(void)
{
	fClockLeaseDoor.name="IOQcomClockProvider";
	fClockLeaseDoor.context=this;
	fClockLeaseDoor.bindGroup=IOQcomClockProvider::clockLeaseBindThunk;
	fClockLeaseDoor.unbindGroup=IOQcomClockProvider::clockLeaseUnbindThunk;
	fClockLeaseDoor.acquireLease=IOQcomClockProvider::clockLeaseAcquireThunk;
	fClockLeaseDoor.releaseLease=IOQcomClockProvider::clockLeaseReleaseThunk;
	fClockLeaseDoor.validateLease=IOQcomClockProvider::clockLeaseValidateThunk;
	if (!sweet_clock_lease_door_publish(&fClockLeaseDoor)) {
		memset(&fClockLeaseDoor,0,sizeof fClockLeaseDoor);
		fClockLeaseDoorPublished=false;
		return;
	}
	fClockLeaseDoorPublished=true;
}

void IOQcomClockProvider::withdrawClockLeaseDoor(void)
{
	if (!fClockLeaseDoorPublished) return;
	sweet_clock_lease_door_withdraw(&fClockLeaseDoor);
	fClockLeaseDoorPublished=false;
	memset(&fClockLeaseDoor,0,sizeof fClockLeaseDoor);
}

void IOQcomClockProvider::consumerLeaseForget(uint32_t controller)
{
	if (!fLock) return;
	IOLockLock(fLock);
	for (unsigned i=0;i<kIOQcomConsumerLeaseMax;i++) {
		if (fConsumerLeases[i].active&&fConsumerLeases[i].controller==controller) {
			fConsumerLeases[i].active=false;
			fConsumerLeases[i].token=0;
		}
	}
	for (unsigned g=0;g<kIOQcomConsumerGroupMax;g++) {
		if (fConsumerGroups[g].active&&fConsumerGroups[g].controller==controller) {
			fConsumerGroups[g].holders=0;
		}
	}
	IOLockUnlock(fLock);
}

IOReturn IOQcomClockProvider::bindConsumerClockGroup(IOService *consumer,
 const char *groupName,uint32_t controller,const uint32_t *localIDs,unsigned count,
 uint32_t mask,SweetClockLeaseBindOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->controller=controller;
	op->mask=mask;
	op->owner="IOQcomClockProvider";
	op->stage="bind";
	if (!consumer||!localIDs||count==0||count>kSweetClockLeaseMaxHandles||!mask||
	    controller==0||controller>=kIOQcomCCMax) {
		op->detail="bad-argument";
		return kIOReturnBadArgument;
	}
	if (!fLock) {
		op->detail="provider-not-ready";
		return kIOReturnNotReady;
	}
	const char *cname=groupName&&*groupName?groupName:clockConsumerName(consumer);
	const bool isCore=(strncmp(cname,"SweetMDSS-Core",14)==0);
	const bool isRsc=(strncmp(cname,"SweetMDSS-RSC",13)==0);
	const bool isMdp=(strncmp(cname,"SweetMDSS-MDP",13)==0);
	const char *bindPhase=isCore?"core-bind":(isRsc?"rsc-bind":(isMdp?"mdp-bind":"dsi-bind"));
	IOQcomClockHandle *bound[kSweetClockLeaseMaxHandles]={};
	uint64_t gen=0;
	for (unsigned i=0;i<count;i++) {
		IOReturn rc=acquireClockHandle(consumer,controller,localIDs[i],&bound[i]);
		if (rc!=kIOReturnSuccess) {
			for (unsigned j=0;j<i;j++) OSSafeReleaseNULL(bound[j]);
			op->detail=(rc==kIOReturnNotFound)?"clock-not-owned":"controller-absent";
			char res[kIOQcomLogBuf];
			clockResource(res,sizeof res,controller,localIDs[i]);
			SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=%s result=%d detail=%s index=%u\n",
			 res,cname,bindPhase,rc,op->detail,i);
			return rc;
		}
		if (i==0) gen=bound[i]->generation();
		else if (bound[i]->generation()!=gen) {
			for (unsigned j=0;j<=i;j++) OSSafeReleaseNULL(bound[j]);
			op->detail="generation-changed";
			return kIOReturnNotReady;
		}
	}
	uint32_t bid=0;
	IOReturn rc=kIOReturnNoResources;
	IOLockLock(fLock);
	bool live=fReady&&!fStopping&&fSlots[controller].active&&
	 fSlots[controller].generation==gen;
	if (!live) {
		rc=kIOReturnNotReady;
		op->detail="registration-withdrawn";
	} else {
		for (unsigned g=0;g<kIOQcomConsumerGroupMax;g++) {
			if (fConsumerGroups[g].active) continue;
			bid=fNextBindingID++;
			if (fNextBindingID==0) fNextBindingID=1;
			ConsumerGroup &grp=fConsumerGroups[g];
			memset(&grp,0,sizeof grp);
			grp.bindingID=bid;
			grp.controller=controller;
			grp.mask=mask;
			grp.handleCount=count;
			grp.holders=0;
			grp.generation=gen;
			grp.firstHandleToken=bound[0]->token();
			for (unsigned i=0;i<count;i++) {
				grp.localIDs[i]=localIDs[i];
				grp.handles[i]=bound[i];
			}
			snprintf(grp.consumerName,sizeof grp.consumerName,"%s",cname);
			grp.active=true;
			rc=kIOReturnSuccess;
			break;
		}
		if (rc==kIOReturnNoResources) op->detail="group-slots-full";
	}
	IOLockUnlock(fLock);
	if (rc!=kIOReturnSuccess) {
		for (unsigned i=0;i<count;i++) OSSafeReleaseNULL(bound[i]);
		return rc;
	}
	op->bindingID=bid;
	op->handleCount=count;
	op->generation=gen;
	op->firstHandleToken=bound[0]->token();
	op->detail="bound";
	char res[kIOQcomLogBuf];
	clockResource(res,sizeof res,controller,localIDs[0]);
	if (isCore) {
		SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=core-bind result=0 binding=%u generation=%llu handles=%u mask=%#x first-handle=%llu\n",
		 res,cname,bid,(unsigned long long)gen,count,mask,
		 (unsigned long long)op->firstHandleToken);
	} else if (isRsc) {
		SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=rsc-bind result=0 binding=%u generation=%llu handles=%u mask=%#x first-handle=%llu\n",
		 res,cname,bid,(unsigned long long)gen,count,mask,
		 (unsigned long long)op->firstHandleToken);
	} else if (isMdp) {
		SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=mdp-bind result=0 binding=%u generation=%llu handles=%u mask=%#x first-handle=%llu\n",
		 res,cname,bid,(unsigned long long)gen,count,mask,
		 (unsigned long long)op->firstHandleToken);
	} else {
		SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=dsi-bind result=0 binding=%u generation=%llu handles=%u mask=%#x first-handle=%llu\n",
		 res,cname,bid,(unsigned long long)gen,count,mask,
		 (unsigned long long)op->firstHandleToken);
	}
	return kIOReturnSuccess;
}

void IOQcomClockProvider::unbindConsumerClockGroup(uint32_t bindingID)
{
	if (!bindingID||!fLock) return;
	IOQcomClockHandle *dead[kSweetClockLeaseMaxHandles]={};
	unsigned deadCount=0;
	IOLockLock(fLock);
	for (unsigned i=0;i<kIOQcomConsumerLeaseMax;i++) {
		if (fConsumerLeases[i].active&&fConsumerLeases[i].bindingID==bindingID) {
			fConsumerLeases[i].active=false;
			fConsumerLeases[i].token=0;
		}
	}
	for (unsigned g=0;g<kIOQcomConsumerGroupMax;g++) {
		if (!fConsumerGroups[g].active||fConsumerGroups[g].bindingID!=bindingID) continue;
		for (unsigned h=0;h<fConsumerGroups[g].handleCount&&h<kSweetClockLeaseMaxHandles;h++) {
			dead[deadCount++]=fConsumerGroups[g].handles[h];
			fConsumerGroups[g].handles[h]=NULL;
		}
		fConsumerGroups[g].active=false;
		fConsumerGroups[g].holders=0;
		break;
	}
	IOLockUnlock(fLock);
	for (unsigned i=0;i<deadCount;i++) OSSafeReleaseNULL(dead[i]);
}

IOReturn IOQcomClockProvider::acquireConsumerLease(uint32_t bindingID,
 const char *role,uint32_t mask,bool silent,SweetClockLeaseOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->bindingID=bindingID;
	op->mask=mask;
	op->owner="IOQcomClockProvider";
	op->stage="lease";
	if (!bindingID||!role||!*role||!mask) {
		op->detail="bad-argument";
		return kIOReturnBadArgument;
	}
	if (!fLock) {
		op->detail="provider-not-ready";
		return kIOReturnNotReady;
	}
	IOReturn rc=kIOReturnNotFound;
	uint32_t controller=0, firstLocal=0, holders=0, handleCount=0;
	uint64_t token=0, gen=0;
	char cname[32]="SweetMDSS";
	IOLockLock(fLock);
	if (!fReady||fStopping) {
		rc=kIOReturnNotReady;
		op->detail="provider-stopped";
	} else {
		ConsumerGroup *grp=NULL;
		for (unsigned g=0;g<kIOQcomConsumerGroupMax;g++) {
			if (fConsumerGroups[g].active&&fConsumerGroups[g].bindingID==bindingID) {
				grp=&fConsumerGroups[g];
				break;
			}
		}
		if (!grp) {
			rc=kIOReturnNotFound;
			op->detail="binding-not-found";
		} else if (grp->mask!=mask) {
			rc=kIOReturnBadArgument;
			op->detail="mask-mismatch";
		} else if (!fSlots[grp->controller].active||
		           fSlots[grp->controller].generation!=grp->generation) {
			rc=kIOReturnNotReady;
			op->detail="generation-stale";
		} else {
			unsigned slot=kIOQcomConsumerLeaseMax;
			for (unsigned i=0;i<kIOQcomConsumerLeaseMax;i++) {
				if (!fConsumerLeases[i].active) { slot=i; break; }
			}
			if (slot==kIOQcomConsumerLeaseMax) {
				rc=kIOReturnNoResources;
				op->detail="lease-slots-full";
			} else {
				token=++fNextConsumerToken;
				if (token<=kSweetClockLeaseTokenBase) {
					fNextConsumerToken=kSweetClockLeaseTokenBase+1;
					token=fNextConsumerToken;
				}
				fConsumerLeases[slot].token=token;
				fConsumerLeases[slot].generation=grp->generation;
				fConsumerLeases[slot].bindingID=bindingID;
				fConsumerLeases[slot].controller=grp->controller;
				fConsumerLeases[slot].mask=mask;
				fConsumerLeases[slot].active=true;
				grp->holders++;
				controller=grp->controller;
				firstLocal=grp->localIDs[0];
				holders=grp->holders;
				handleCount=grp->handleCount;
				gen=grp->generation;
				snprintf(cname,sizeof cname,"%s",grp->consumerName);
				rc=kIOReturnSuccess;
				op->detail="acquired";
			}
		}
	}
	IOLockUnlock(fLock);
	if (rc!=kIOReturnSuccess) return rc;
	op->token=token;
	op->generation=gen;
	op->holders=holders;
	op->handleCount=handleCount;
	if (!silent) {
		char res[kIOQcomLogBuf];
		clockResource(res,sizeof res,controller,firstLocal);
		if (strncmp(role,"core-",5)==0) {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=core-lease-acquire result=0 role=%s token=%llu generation=%llu mask=%#x holders=%u handles=%u\n",
			 res,cname,role,(unsigned long long)token,(unsigned long long)gen,
			 mask,holders,handleCount);
		} else if (strncmp(role,"rsc-",4)==0) {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=rsc-lease-acquire result=0 role=%s token=%llu generation=%llu mask=%#x holders=%u handles=%u\n",
			 res,cname,role,(unsigned long long)token,(unsigned long long)gen,
			 mask,holders,handleCount);
		} else if (strncmp(role,"mdp-",4)==0) {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=mdp-lease-acquire result=0 role=%s token=%llu generation=%llu mask=%#x holders=%u handles=%u\n",
			 res,cname,role,(unsigned long long)token,(unsigned long long)gen,
			 mask,holders,handleCount);
		} else {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=dsi-lease-acquire result=0 role=%s token=%llu generation=%llu mask=%#x holders=%u handles=%u\n",
			 res,cname,role,(unsigned long long)token,(unsigned long long)gen,
			 mask,holders,handleCount);
		}
	}
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::releaseConsumerLease(uint32_t bindingID,
 uint64_t token,const char *role,bool silent,SweetClockLeaseOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->bindingID=bindingID;
	op->token=token;
	op->owner="IOQcomClockProvider";
	op->stage="lease";
	if (!bindingID||!token||!role||!*role) {
		op->detail="bad-argument";
		return kIOReturnBadArgument;
	}
	if (!fLock) {
		op->detail="provider-not-ready";
		return kIOReturnNotReady;
	}
	IOReturn rc=kIOReturnNotFound;
	uint32_t controller=0, firstLocal=0, mask=0, holders=0, handleCount=0;
	uint64_t gen=0;
	char cname[32]="SweetMDSS";
	IOLockLock(fLock);
	if (!fReady||fStopping) {
		rc=kIOReturnNotReady;
		op->detail="provider-stopped";
	} else {
		ConsumerGroup *grp=NULL;
		for (unsigned g=0;g<kIOQcomConsumerGroupMax;g++) {
			if (fConsumerGroups[g].active&&fConsumerGroups[g].bindingID==bindingID) {
				grp=&fConsumerGroups[g];
				break;
			}
		}
		if (!grp) {
			rc=kIOReturnNotFound;
			op->detail="binding-not-found";
		} else if (!fSlots[grp->controller].active||
		           fSlots[grp->controller].generation!=grp->generation) {
			rc=kIOReturnNotReady;
			op->detail="generation-stale";
		} else {
			for (unsigned i=0;i<kIOQcomConsumerLeaseMax;i++) {
				if (!fConsumerLeases[i].active||fConsumerLeases[i].token!=token||
				    fConsumerLeases[i].bindingID!=bindingID) continue;
				fConsumerLeases[i].active=false;
				fConsumerLeases[i].token=0;
				if (grp->holders) grp->holders--;
				controller=grp->controller;
				firstLocal=grp->localIDs[0];
				mask=grp->mask;
				holders=grp->holders;
				handleCount=grp->handleCount;
				gen=grp->generation;
				snprintf(cname,sizeof cname,"%s",grp->consumerName);
				rc=kIOReturnSuccess;
				op->detail="released";
				break;
			}
			if (rc!=kIOReturnSuccess) op->detail="token-not-found";
		}
	}
	IOLockUnlock(fLock);
	if (rc!=kIOReturnSuccess) return rc;
	op->mask=mask;
	op->generation=gen;
	op->holders=holders;
	op->handleCount=handleCount;
	if (!silent) {
		char res[kIOQcomLogBuf];
		clockResource(res,sizeof res,controller,firstLocal);
		if (strncmp(role,"core-",5)==0) {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=core-lease-release result=0 role=%s token=%llu generation=%llu mask=%#x holders=%u\n",
			 res,cname,role,(unsigned long long)token,(unsigned long long)gen,
			 mask,holders);
		} else if (strncmp(role,"rsc-",4)==0) {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=rsc-lease-release result=0 role=%s token=%llu generation=%llu mask=%#x holders=%u\n",
			 res,cname,role,(unsigned long long)token,(unsigned long long)gen,
			 mask,holders);
		} else if (strncmp(role,"mdp-",4)==0) {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=mdp-lease-release result=0 role=%s token=%llu generation=%llu mask=%#x holders=%u\n",
			 res,cname,role,(unsigned long long)token,(unsigned long long)gen,
			 mask,holders);
		} else {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=%s phase=dsi-lease-release result=0 role=%s token=%llu generation=%llu mask=%#x holders=%u\n",
			 res,cname,role,(unsigned long long)token,(unsigned long long)gen,
			 mask,holders);
		}
	}
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::validateConsumerLease(uint32_t bindingID,
 uint64_t token,uint64_t *generationOut)
{
	if (generationOut) *generationOut=0;
	if (!bindingID||!token) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOReturn rc=kIOReturnNotFound;
	uint64_t gen=0;
	IOLockLock(fLock);
	if (!fReady||fStopping) {
		rc=kIOReturnNotReady;
	} else {
		ConsumerGroup *grp=NULL;
		for (unsigned g=0;g<kIOQcomConsumerGroupMax;g++) {
			if (fConsumerGroups[g].active&&fConsumerGroups[g].bindingID==bindingID) {
				grp=&fConsumerGroups[g];
				break;
			}
		}
		if (!grp) {
			rc=kIOReturnNotFound;
		} else if (!fSlots[grp->controller].active||
		           fSlots[grp->controller].generation!=grp->generation) {
			rc=kIOReturnNotReady;
		} else {
			for (unsigned i=0;i<kIOQcomConsumerLeaseMax;i++) {
				if (fConsumerLeases[i].active&&fConsumerLeases[i].token==token&&
				    fConsumerLeases[i].bindingID==bindingID) {
					gen=grp->generation;
					rc=kIOReturnSuccess;
					break;
				}
			}
		}
	}
	IOLockUnlock(fLock);
	if (rc==kIOReturnSuccess&&generationOut) *generationOut=gen;
	return rc;
}

/* C5-01. A domain is named by the pair the published listing prints - the same
 * pair, in the same spelling, that a reader of the ring already knows. No
 * property table is consulted: nothing on this build consumes a domain yet, and
 * an ABI invented for one reader would outlive its reason. The owner is asked
 * whether it publishes the ID, so an ID that another controller owns is refused
 * here instead of being decoded from the wrong table. */
IOReturn IOQcomClockProvider::acquireDomain(IOService *consumer,uint32_t controllerID,
 uint32_t localID,IOQcomClockDomainHandle **out)
{
	if (out) *out=NULL;
	if (!consumer||!out||controllerID==0||controllerID>=kIOQcomCCMax||localID==0)
		return kIOReturnBadArgument;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	IOQcomClockController *controller=NULL;
	uint64_t generation=0;
	IOReturn result=retainController(controllerID,0,&controller,&generation);
	if (result!=kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-bind result=%d detail=controller-absent reads=0\n",
		 resource,clockConsumerName(consumer),kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	IOQcomDomainInfo info;
	memset(&info,0,sizeof info);
	result=controller->copyDomainInfo(localID,&info);
	if (result!=kIOReturnSuccess||info.controller!=controllerID||info.localID!=localID) {
		controller->release();
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-bind result=%d detail=domain-not-published reads=0\n",
		 resource,clockConsumerName(consumer),kIOReturnNotFound);
		return kIOReturnNotFound;
	}
	IOQcomClockDomainHandle *handle=OSTypeAlloc(IOQcomClockDomainHandle);
	if (!handle||!handle->init()) {
		OSSafeReleaseNULL(handle);
		controller->release();
		return kIOReturnNoMemory;
	}
	handle->fProvider=this;
	retain();
	handle->fConsumer=consumer;
	consumer->retain();
	handle->fController=controllerID;
	handle->fLocalID=localID;
	handle->fGeneration=generation;
	handle->fCounted=false;
	/* The same registration that answered copyDomainInfo must still be the one
	 * registered, or the handle would name a generation that is gone. The
	 * reference taken above is what makes the comparison exact. */
	IOLockLock(fLock);
	Slot &slot=fSlots[controllerID];
	bool live=fReady&&!fStopping&&slot.active&&slot.generation==generation&&
	 slot.controller==controller;
	if (live) {
		handle->fCounted=true;
		fHandles++;
	}
	IOLockUnlock(fLock);
	controller->release();
	if (!live) {
		handle->release();
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-bind result=%d detail=registration-withdrawn reads=0\n",
		 resource,clockConsumerName(consumer),kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-bind result=0 generation=%llu gdscr=%#x access=cc%u:0x%x supply=%s caps=%#x owned=%u reads=0\n",
	 resource,clockConsumerName(consumer),(unsigned long long)generation,
	 info.registerOffset,info.accessController,info.accessLocalID,
	 domainSupplyName(info.domain),info.capabilities,info.owned?1:0);
	*out=handle;
	return kIOReturnSuccess;
}

/* C5-01. The order of the four refusals is the card's order: identity, then the
 * capability that says a state even exists to ask for, then the supply the state
 * would be attributed to, then the clock that must be on before the word may be
 * read. All four return before `copyDomainState`, so a refused query leaves the
 * owner's read counter and the trace untouched - that is what makes `reads=0`
 * on the refusal row a fact about the code path and not about a lucky schedule.
 *
 * The verdict is set here and not by the owner: one place decides what `on` is
 * allowed to mean, and it is the place that knows which supply was declared. */
IOReturn IOQcomClockProvider::copyDomainStateInternal(uint32_t controllerID,
 uint32_t localID,uint64_t generation,const char *consumer,IOQcomDomainState *state,
 bool log)
{
	if (!state) return kIOReturnBadArgument;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	memset(state,0,sizeof *state);
	state->verdict=kIOQcomDomainUnreadable;
	IOQcomClockController *controller=NULL;
	IOReturn result=retainController(controllerID,generation,&controller,NULL);
	if (result!=kIOReturnSuccess) {
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-query result=%d detail=controller-absent reads=0\n",
		 resource,consumer,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	IOQcomDomainInfo info;
	memset(&info,0,sizeof info);
	result=controller->copyDomainInfo(localID,&info);
	if (result!=kIOReturnSuccess||info.controller!=controllerID||info.localID!=localID) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-query result=%d detail=domain-not-published reads=0\n",
		 resource,consumer,kIOReturnNotFound);
		return kIOReturnNotFound;
	}
	state->identity=info;
	if (!(info.capabilities&kIOQcomDomainCapQueryState)) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-query result=%d detail=capability-absent caps=%#x reads=0\n",
		 resource,consumer,kIOReturnUnsupported,info.capabilities);
		return kIOReturnUnsupported;
	}
	/* No declared supply means there is nothing the switch state could be
	 * attributed to, so the query is refused before the register is touched
	 * rather than answered with a bit that proves only the local switch. */
	if (info.domain==0) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-query result=%d detail=supply-absent reads=0\n",
		 resource,consumer,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	if (info.accessController) {
		IOQcomClockController *access=NULL;
		if (retainController(info.accessController,0,&access,NULL)==kIOReturnSuccess) {
			IOQcomClockState clock;
			memset(&clock,0,sizeof clock);
			if (access->copyClockState(info.accessLocalID,&clock)==kIOReturnSuccess) {
				state->accessEnable=clock.enableBit?1:0;
				state->accessRaw=clock.raw[0];
			}
			access->release();
		}
		if (!state->accessEnable) {
			controller->release();
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-query result=%d detail=access-absent access=cc%u:0x%x enable=0 reads=0\n",
			 resource,consumer,kIOReturnNotReady,info.accessController,
			 info.accessLocalID);
			return kIOReturnNotReady;
		}
	}
	/* One read, by the only writer of that window. `probe` is a separate
	 * structure so a backend that clears what it is handed cannot erase the
	 * identity and gate facts the caller already resolved. */
	IOQcomDomainState probe;
	memset(&probe,0,sizeof probe);
	probe.identity=info;
	result=controller->copyDomainState(localID,&probe);
	controller->release();
	if (result!=kIOReturnSuccess||!probe.readable) {
		state->reads=probe.reads;
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-query result=%d detail=domain-unreadable reads=%llu\n",
		 resource,consumer,kIOReturnNotReady,(unsigned long long)probe.reads);
		return kIOReturnNotReady;
	}
	state->raw=probe.raw;
	state->powerOn=probe.powerOn;
	state->deviceOn=probe.deviceOn;
	state->hwControl=probe.hwControl;
	state->swOverride=probe.swOverride;
	state->swCollapse=probe.swCollapse;
	state->inherited=probe.inherited;
	state->reads=probe.reads;
	state->readable=true;
	/* What `on` is allowed to mean. A switch bit is evidence only while the
	 * domain is ours to switch and the rail behind it is one this build names;
	 * otherwise the honest answer is unknown, never on. */
	if (info.domain!=kIOQcomDomainCX) state->verdict=kIOQcomDomainUnknown;
	else if (probe.hwControl||probe.swOverride) state->verdict=kIOQcomDomainUnknown;
	else state->verdict=probe.deviceOn?kIOQcomDomainOn:kIOQcomDomainOff;
	/* The console keeps 254 bytes per row and the full struct spelling is 267 of
	 * them, so the six derived flags are printed under the first three letters of
	 * the field each one comes from (powerOn, deviceOn, hwControl, swOverride,
	 * swCollapse, inherited). The word they were derived from is on the same row,
	 * so a reader checking the decode still compares it to `raw`. */
	if (log) SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-query result=0 verdict=%s pwr=%u dev=%u hwctl=%u ovr=%u col=%u inh=%u owned=%u supply=%s access=cc%u:0x%x enable=%u access-raw=%#x raw=%#x reads=%llu\n",
	 resource,consumer,domainVerdictName(state->verdict),state->powerOn?1:0,
	 state->deviceOn?1:0,
	 state->hwControl?1:0,state->swOverride?1:0,state->swCollapse?1:0,
	 state->inherited?1:0,info.owned?1:0,domainSupplyName(info.domain),
	 info.accessController,info.accessLocalID,state->accessEnable,state->accessRaw,
	 state->raw,(unsigned long long)state->reads);
	return kIOReturnSuccess;
}

/* C5-02. The transition, gated by the same four questions the query asks and in
 * the same order, because a write is only as harmless as the read that preceded
 * it: if the state could not be read, it cannot be switched; if the rail behind
 * it is not one this build names, there is nothing the switch state could be
 * attributed to; if the access clock is not on, the write would race the very
 * prerequisite the declaration names; and if the backend says it holds no switch
 * (`owned` false), the caller is asking this layer to do something the owner
 * never offered. Every refusal returns before the owner is called, so the
 * refused path leaves the window untouched - which is what makes "依赖不全
 * 不得写" a property of the code and not of the caller's discipline.
 *
 * The demand ledger is not involved: a domain transition is not a clock vote,
 * and this candidate does not pretend a domain on means the rail is at voltage. */
/* C5-03. One question the owner cannot answer and the gate must: does the domain
 * have a live user this API cannot see? The DISPCC backend knows the display
 * driver treats its own GDSCR as an admission prerequisite, so it declares that
 * class on the domain; asking the registry is then the difference between "no
 * consumer holds a handle" and "no one is using the hardware". A class the owner
 * does not declare is not looked up at all, so a backend that names no sharer
 * pays no registry walk and cannot be refused for one.
 *
 * `copyMatchingService` returns a retained object (OSPtr is a raw pointer on this
 * build, so the release is the caller's), and the dictionary it matched with is
 * ours to release either way. */
static bool
domainUserPresent(const char *className)
{
	if (!className||!className[0]) return false;
	OSDictionary *matching=IOService::serviceMatching(className);
	if (!matching) return false;
	IOService *service=IOService::copyMatchingService(matching);
	matching->release();
	if (!service) return false;
	service->release();
	return true;
}

/* The admission both directions share, in one place so a later card cannot drift
 * the two apart: `phase` names the direction on every row (so the on path's ring
 * text is exactly what C5-02 printed), `capability` is the bit this direction
 * needs, and `quiesce`/`userGate` are the off direction's own questions, inert on
 * the on path. Success hands back a retained controller and the declared facts;
 * every refusal releases before returning and leaves the caller's struct zeroed.
 *
 * The off gates are evaluated before the capability word on purpose: a boot whose
 * display service is live must be refused for that reason, not for "this backend
 * published no off capability", because only the first one is true of the state. */
IOReturn
IOQcomClockProvider::admitDomainWrite(uint32_t controllerID,uint32_t localID,
 uint64_t generation,const char *consumer,const char *phase,uint32_t capability,
 const IOQcomDomainQuiesce *quiesce,bool userGate,IOQcomClockController **out,
 IOQcomDomainInfo *info,bool log)
{
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	*out=NULL;
	memset(info,0,sizeof *info);
	IOQcomClockController *controller=NULL;
	IOReturn result=retainController(controllerID,generation,&controller,NULL);
	if (result!=kIOReturnSuccess) {
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=controller-absent stores=0 polls=0\n",
		 resource,consumer,phase,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	result=controller->copyDomainInfo(localID,info);
	if (result!=kIOReturnSuccess||info->controller!=controllerID||info->localID!=localID) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=domain-not-published stores=0 polls=0\n",
		 resource,consumer,phase,kIOReturnNotFound);
		return kIOReturnNotFound;
	}
	if (userGate) {
		/* The owner's declared sharer, checked before anything else the direction
		 * needs: while a user this API cannot stop is live, no declaration the
		 * caller could make would be true, so there is nothing to weigh. */
		if (domainUserPresent(info->userClass)) {
			controller->release();
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=users-present class=%s stores=0 polls=0\n",
			 resource,consumer,phase,kIOReturnBusy,info->userClass);
			return kIOReturnBusy;
		}
		/* A missing declaration is not "nothing needed stopping": the safe reading
		 * of an absent argument is the strict one, and it says so by name. */
		if (!quiesce) {
			controller->release();
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=quiesce-absent stores=0 polls=0\n",
			 resource,consumer,phase,kIOReturnBadArgument);
			return kIOReturnBadArgument;
		}
		if ((quiesce->stopped&kIOQcomDomainQuiesceAll)!=kIOQcomDomainQuiesceAll) {
			controller->release();
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=quiesce-incomplete stopped=%#x want=%#x stores=0 polls=0\n",
			 resource,consumer,phase,kIOReturnNotReady,quiesce->stopped,
			 (uint32_t)kIOQcomDomainQuiesceAll);
			return kIOReturnNotReady;
		}
		/* Two counts that are not the same fact: one caller could not count, the
		 * other counted and found somebody. Both refuse, under separate names. */
		if (quiesce->users==kIOQcomDomainUsersUnknown) {
			controller->release();
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=users-unknown stores=0 polls=0\n",
			 resource,consumer,phase,kIOReturnNotReady);
			return kIOReturnNotReady;
		}
		if (quiesce->users) {
			controller->release();
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=users-remaining users=%u stores=0 polls=0\n",
			 resource,consumer,phase,kIOReturnBusy,quiesce->users);
			return kIOReturnBusy;
		}
	}
	if (!(info->capabilities&capability)) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=capability-absent caps=%#x stores=0 polls=0\n",
		 resource,consumer,phase,kIOReturnUnsupported,info->capabilities);
		return kIOReturnUnsupported;
	}
	/* The supply is checked before the switch, not after the fact: a domain on
	 * a rail this build cannot name has no verdict it could report, so there is
	 * no transition it may perform. An undeclared supply and one this tree has
	 * no word for are separate refusals because they need separate fixes. */
	if (info->domain==0) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=supply-absent stores=0 polls=0\n",
		 resource,consumer,phase,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	if (info->domain!=kIOQcomDomainCX) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=supply-unknown supply=%#x stores=0 polls=0\n",
		 resource,consumer,phase,kIOReturnUnsupported,info->domain);
		return kIOReturnUnsupported;
	}
	if (!info->owned) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=not-owned stores=0 polls=0\n",
		 resource,consumer,phase,kIOReturnUnsupported);
		return kIOReturnUnsupported;
	}
	if (info->accessController) {
		IOQcomClockController *access=NULL;
		uint32_t enable=0;
		if (retainController(info->accessController,0,&access,NULL)==kIOReturnSuccess) {
			IOQcomClockState clock;
			memset(&clock,0,sizeof clock);
			if (access->copyClockState(info->accessLocalID,&clock)==kIOReturnSuccess)
				enable=clock.enableBit?1:0;
			access->release();
		}
		if (!enable) {
			controller->release();
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=access-absent access=cc%u:0x%x enable=0 stores=0 polls=0\n",
			 resource,consumer,phase,kIOReturnNotReady,info->accessController,
			 info->accessLocalID);
			return kIOReturnNotReady;
		}
	}
	*out=controller;
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::setDomainPowerInternal(uint32_t controllerID,
 uint32_t localID,uint64_t generation,const char *consumer,IOQcomDomainPower *power,
 bool log)
{
	if (!power) return kIOReturnBadArgument;
	memset(power,0,sizeof *power);
	IOQcomDomainInfo info;
	IOQcomClockController *controller=NULL;
	IOReturn result=admitDomainWrite(controllerID,localID,generation,consumer,
	 "domain-power",kIOQcomDomainCapPowerOn,NULL,false,&controller,&info,log);
	if (result!=kIOReturnSuccess) return result;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	IOQcomDomainPower attempt;
	memset(&attempt,0,sizeof attempt);
	result=controller->powerDomainOn(localID,&attempt);
	controller->release();
	*power=attempt;
	const char *detail=attempt.detail?attempt.detail:"unnamed";
	if (result!=kIOReturnSuccess) {
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-power result=%d detail=%s before=%#x after=%#x control=%#x stores=%u polls=%u reads=%u transitioned=%u\n",
		 resource,consumer,result,detail,attempt.before,attempt.after,
		 attempt.control,attempt.stores,attempt.polls,attempt.reads,
		 attempt.transitioned?1:0);
		return result;
	}
	/* Success is printed as one row with everything the attempt knows, in the
	 * order a reader checks it: what the gate let through (money: the store and
	 * its value), what the block then said (after), and how long it took to say
	 * it (polls). `transitioned=0` is not a failure and not a pass either - it
	 * says this boot wrote nothing because there was nothing to write. */
	if (log) SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-power result=0 detail=%s before=%#x after=%#x control=%#x stores=%u polls=%u reads=%u transitioned=%u completed=%u\n",
	 resource,consumer,detail,attempt.before,attempt.after,attempt.control,
	 attempt.stores,attempt.polls,attempt.reads,attempt.transitioned?1:0,
	 attempt.completed?1:0);
	return kIOReturnSuccess;
}

/* C5-03. The same admission plus the two questions the direction creates, then
 * one store that sets the software-collapse request with every other bit
 * preserved. This is the mirror of the on path and is written to stay one: the
 * refusals are the same refusals (the gate produces them), the two boundary bits
 * are checked in the same order, an already-off domain gets no store, and an
 * exhausted wait keeps the store and says the collapse is pending rather than
 * pretending the word went back.
 *
 * What this entry deliberately does not do: it does not lower a supply vote, drop
 * a clock vote, stop a DMA or mask an interrupt. Those are the caller's
 * declarations (`quiesce`) and its own contracts; this layer has no handle on any
 * of them, and a driver that faked one would be reporting a shutdown it did not
 * perform. It also does not verify that the domain is really at zero: no word in
 * this window proves the rail collapsed, so the row says `completed` about the
 * block's own test and nothing about voltage. */
IOReturn IOQcomClockProvider::setDomainPowerOffInternal(uint32_t controllerID,
 uint32_t localID,uint64_t generation,const char *consumer,
 const IOQcomDomainQuiesce *quiesce,IOQcomDomainPower *power,bool log)
{
	if (!power) return kIOReturnBadArgument;
	memset(power,0,sizeof *power);
	IOQcomDomainInfo info;
	IOQcomClockController *controller=NULL;
	IOReturn result=admitDomainWrite(controllerID,localID,generation,consumer,
	 "domain-off",kIOQcomDomainCapPowerOff,quiesce,true,&controller,&info,log);
	if (result!=kIOReturnSuccess) return result;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	IOQcomDomainPower attempt;
	memset(&attempt,0,sizeof attempt);
	result=controller->powerDomainOff(localID,&attempt);
	controller->release();
	*power=attempt;
	const char *detail=attempt.detail?attempt.detail:"unnamed";
	const uint32_t stopped=quiesce?quiesce->stopped:0;
	if (result!=kIOReturnSuccess) {
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-off result=%d detail=%s before=%#x after=%#x control=%#x stores=%u polls=%u reads=%u transitioned=%u stopped=%#x\n",
		 resource,consumer,result,detail,attempt.before,attempt.after,
		 attempt.control,attempt.stores,attempt.polls,attempt.reads,
		 attempt.transitioned?1:0,stopped);
		return result;
	}
	/* `transitioned=1` with `stores=1` is the card's money; `transitioned=0` with
	 * `stores=0` says the domain was already collapsed when this call looked, which
	 * is a different boot and reported as one. `completed` is the block's own
	 * off-test at `after`, never this layer's opinion of the rail. */
	if (log) SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=domain-off result=0 detail=%s before=%#x after=%#x control=%#x stores=%u polls=%u reads=%u transitioned=%u completed=%u stopped=%#x\n",
	 resource,consumer,detail,attempt.before,attempt.after,attempt.control,
	 attempt.stores,attempt.polls,attempt.reads,attempt.transitioned?1:0,
	 attempt.completed?1:0,stopped);
	return kIOReturnSuccess;
}

/* C5-04. A rate request is a configuration write, so its gate set is narrower
 * than the on/off path and deliberately so: no supply, no dependency walk, no
 * access clock. What it has to prove is that this caller may speak for the clock
 * at all and that nobody else is using the thing it is about to reconfigure.
 *
 * The refusals, in the order they are asked: the descriptor (an unregistered or
 * malformed identity), the capability word (a backend that cannot encode a rate
 * at all), `pinned` (a clock whose state is not a consumer's to change - the
 * same rule disable enforces), a declared partner (a second consumer of the same
 * gate whose own expectation this write would silently move), and an outstanding
 * demand (somebody is holding the clock on right now, while this card may only
 * write a divider on a clock that is stopped).
 *
 * The demand test is a read of the ledger, never an acquisition. Acquiring would
 * register a demand this pass does not have - `desired=1` is a claim that the
 * clock should be on - and a rate probe that fabricated one would be reporting
 * use it never made. `ledgerInspect` answers the question the card asks ("is
 * anyone holding this?") and says NotFound when no entry exists, which is the
 * ordinary case and means nobody is.
 *
 * Encoding legality is not asked here. The provider does not know what divider
 * values a backend's table holds, so the owner refuses by name and this layer
 * reports that refusal instead of inventing a range of its own. */
IOReturn IOQcomClockProvider::setClockRateInternal(uint32_t controllerID,
 uint32_t localID,uint64_t generation,const char *consumer,const char *phase,
 uint64_t hz,IOQcomClockRate *rate,bool log)
{
	if (!rate) return kIOReturnBadArgument;
	/* C5-05: the wanted parent travels in the answer structure, so it has to be
	 * lifted out before the answer is cleared and put back before the owner runs:
	 * a request that named a parent must not lose it to this layer's bookkeeping,
	 * and a refusal row has to print the identity that was asked for. */
	uint32_t wantedParent=rate->parentSource;
	memset(rate,0,sizeof *rate);
	rate->parentSource=wantedParent;
	rate->requestedHz=hz;
	if (!consumer) consumer="unknown";
	if (!phase) phase="rate-set";
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	IOQcomClockInfo info;
	memset(&info,0,sizeof info);
	IOQcomClockLedgerState ledger;
	IOQcomClockController *controller=NULL;
	const char *detail="none";
	uint32_t holders=0;
	IOReturn result=retainController(controllerID,generation,&controller,NULL);
	if (result!=kIOReturnSuccess) {
		result=kIOReturnNotReady;
		detail="controller-absent";
	} else {
		/* The ledger is read for every request, before the descriptor, so the row
		 * carries a live holder count instead of a zero that only means "not
		 * asked". It is a fLock read and touches no register. */
		if (ledgerInspect(controllerID,localID,0,&ledger)==kIOReturnSuccess) holders=ledger.holders;
		result=controller->copyClockInfo(localID,&info);
		if (result!=kIOReturnSuccess) {
			result=kIOReturnNotReady;
			detail="descriptor-absent";
		} else if (!clockDescriptorValid(&info)||
		 info.controller!=controller->clockControllerID()||info.localID!=localID) {
			result=kIOReturnBadArgument;
			detail="descriptor-malformed";
		} else if (!(info.capabilities&kIOQcomCapSetRate)) {
			result=kIOReturnUnsupported;
			detail="capability-absent";
		} else if (info.pinned) {
			result=kIOReturnNotPermitted;
			detail="pinned-clock";
		} else if (info.sharedWith) {
			result=kIOReturnNotPermitted;
			detail="shared-clock";
		} else if (holders) {
			result=kIOReturnBusy;
			detail="busy-holder";
		} else {
			result=controller->setClockRate(localID,hz,rate);
			detail=rate->detail?rate->detail:"unnamed";
		}
		controller->release();
	}
	rate->detail=detail;
	/* Both rows are spelled for the console's line buffer, not for the struct.
	 * A Sweet row is formatted into the serial buffer and everything past it is
	 * dropped with the newline, so the row arrives cut off and the next row is
	 * glued onto it - an unreadable ring. The full record therefore prints the
	 * two words a reader has to be able to check by hand and nothing the counters
	 * beside it already say: the divider pair and the configuration pair carry
	 * `changed`, the store rows carry every value written including the command
	 * word with its update bit, and the detail word carries whether the update
	 * retired or timed out. `loads` is dropped for the same reason: the polls it
	 * was printed beside are the wait, and the reads are the owner's business.
	 * C5-05 appends the parent identity and the selector pair for the same
	 * reason: the two fields the card can move are the divider and the selector,
	 * so a row that printed only one of them could not be read as a change of
	 * either.
	 * Worst case (a three-digit divider, two 9-digit rates and a 32-bit word
	 * pair) stays inside the budget with room to spare. */
	if (result!=kIOReturnSuccess) {
		/* A refusal is a row: the caller that was told no is the one thing the
		 * next boot's reader cannot reconstruct from the outcome structure, and a
		 * silent refusal would look exactly like a request nobody made. It prints
		 * the word it read, because that word is what most of the refusals are
		 * about (`update-pending` is bit 0, `root-enabled` is bit 1). */
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=%d detail=%s hz=%llu from-hz=%llu div=%u cfg=%#x cmd=%#x holders=%u stores=%u polls=%u parent=%s sel=%u\n",
		 resource,consumer,phase,result,detail,(unsigned long long)rate->requestedHz,
		 (unsigned long long)rate->fromHz,rate->fromDiv,rate->beforeCfg,
		 rate->beforeCmd,holders,rate->stores,rate->polls,
		 clockSourceName(rate->parentSource),rate->fromSel);
		return result;
	}
	/* The success row prints the frequencies the owner derived from the words it
	 * read back, not the number that was asked for: those two differ whenever the
	 * encoding rounds, and this row exists so the difference is visible. The
	 * request itself is not printed: an answered request is by definition the row
	 * below, because the table only answers when an encoding produces exactly the
	 * number asked for - two integers that a reader can only compare, on a row
	 * that has no budget for the comparison. */
	if (log) SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=%s result=0 detail=%s from-hz=%llu to-hz=%llu div=%u->%u cfg=%#x->%#x cmd=%#x holders=%u stores=%u polls=%u parent=%s sel=%u->%u\n",
	 resource,consumer,phase,detail,
	 (unsigned long long)rate->fromHz,(unsigned long long)rate->toHz,rate->fromDiv,
	 rate->toDiv,rate->beforeCfg,rate->afterCfg,rate->beforeCmd,holders,
	 rate->stores,rate->polls,clockSourceName(rate->parentSource),rate->fromSel,
	 rate->toSel);
	return kIOReturnSuccess;
}

/* C5-04 diagnostics. One pass over every clock this build claims a divider
 * encoding for, so no local ID is hardwired here either. The arrival rate comes
 * from the state query, which derives it from the fields; the forward request is
 * half of it; the restore asks for the arrival rate again.
 *
 * Why half of the arrival rate and not a constant: the provider owns no rate
 * table. What is legal is the owner's answer, and it refuses the rest by name,
 * so a sample whose arrival rate cannot be halved ends the pass with
 * `rate-unsupported` on the ring and nothing written. A number compiled in here
 * would move that decision out of the backend that can actually make it.
 *
 * Why the restore is a fresh request rather than a replay of the arrival words:
 * after the forward write those words no longer hold the arrival encoding, so
 * the restore's own `from` fields are the evidence that the first write landed.
 * It is also asked when the forward write was refused - a refusal stores nothing,
 * so the restore then finds the arrival encoding already in place and reports
 * `already-encoded` with zero stores, which is a cheaper and more honest proof
 * than trusting that the refusal was clean.
 *
 * C5-05 runs first inside a sample: the same request shape, with the parent
 * named instead of inherited, asked of every identity this tree can name. It is
 * a sweep of refusals around the one success - the map's verdict for sources
 * this board never selected - and it is what turns "the selector did not move"
 * from an absence into a reading.
 *
 * The pass runs last of the domain writes and before the terminal row, because
 * that terminal row claims how many stores the whole diagnostic made. */
unsigned
IOQcomClockProvider::diagnoseRate(IOService *consumer,uint64_t *totalStores)
{
	if (totalStores) *totalStores=0;
	if (!consumer) return 0;
	struct RateSample { uint32_t controller, localID; char name[kIOQcomNameMax]; };
	RateSample samples[kIOQcomRateSamples];
	unsigned count=0;
	for (uint32_t id=1;id<kIOQcomCCMax&&count<kIOQcomRateSamples;id++) {
		if (id==kIOQcomCCDiagnostic) continue;
		for (uint32_t localID=1;localID<=kIOQcomProbeLocalMax;localID++) {
			IOQcomClockController *owner=NULL;
			if (retainController(id,0,&owner,NULL)!=kIOReturnSuccess) break;
			IOQcomClockInfo info;
			memset(&info,0,sizeof info);
			bool found=owner->copyClockInfo(localID,&info)==kIOReturnSuccess;
			bool candidate=found&&(info.capabilities&kIOQcomCapSetRate);
			bool named=false;
			if (candidate) {
				samples[count].controller=id;
				samples[count].localID=localID;
				named=owner->copyClockName(localID,samples[count].name,
				 sizeof samples[count].name);
			}
			owner->release();
			if (!candidate) continue;
			if (!named) snprintf(samples[count].name,sizeof samples[count].name,
			 "cc%u:0x%x",id,localID);
			if (++count>=kIOQcomRateSamples) break;
		}
	}
	const char *consumerName=clockConsumerName(consumer);
	unsigned attempts=0,refusals=0,changed=0,restored=0,skipped=0;
	/* C5-05 counts its own rows and keeps them out of the attempt/refusal pair
	 * above on purpose: `attempts` and `refusals` are the tallies of the one
	 * configuration change this pass claims, and folding four map probes into
	 * them would make a boot that changed nothing look busier than it was. */
	unsigned parents=0,parentRefusals=0;
	/* C5-06 keeps its own pair for the same reason C5-05 does, one step further:
	 * a fractional request is not an attempt to change this pass's sample, it is
	 * a probe of what the type can encode, so folding it into `attempts` would
	 * make a one-change boot read as two and folding it into `refusals` would
	 * blame the integer table for a fraction. The pair is what lets a reader see
	 * the two modes apart - `fractional=fractional-refusals` is the shape of a
	 * type with no counter, which is the only shape this board can produce. */
	unsigned fractional=0,fractionalRefusals=0;
	uint64_t stores=0,polls=0;
	const char *doneDetail=count?"no-change":"no-sample";
	for (unsigned i=0;i<count;i++) {
		const RateSample &sample=samples[i];
		IOQcomClockState state;
		memset(&state,0,sizeof state);
		IOQcomClockController *owner=NULL;
		IOReturn queried=kIOReturnNotReady;
		if (retainController(sample.controller,0,&owner,NULL)==kIOReturnSuccess) {
			queried=owner->copyClockState(sample.localID,&state);
			owner->release();
		}
		if (queried!=kIOReturnSuccess||!state.rateKnown||!state.configuredHz) {
			/* No derived arrival rate means no forward target and no restore value.
			 * The pass says so and moves on: writing a rate this query could not
			 * read would be the one thing the card forbids. */
			skipped++;
			char resource[kIOQcomLogBuf];
			clockResource(resource,sizeof resource,sample.controller,sample.localID);
			SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=rate-skip result=%d detail=origin-rate-unknown query=%d known=%u hz=%llu\n",
			 resource,consumerName,kIOReturnUnsupported,queried,
			 state.rateKnown?1:0,(unsigned long long)state.configuredHz);
			continue;
		}
		/* C5-05: put every parent identity this tree can name in front of this
		 * sample's own map, at the rate the sample already produces. The owner
		 * answers for each: the source it lists and can price comes back
		 * `already-encoded` with no store, a source it lists but cannot price
		 * comes back `parent-rate-unknown`, and a source no row lists comes back
		 * `no-such-parent`. Asking at the arrival rate is what keeps the sweep
		 * write-free - the only encoding that produces that rate from a parent
		 * this backend accepts is the one already in the field - and it is the
		 * only way a refusal can be on the ring at all: an unasked parent and a
		 * refused one would otherwise read the same.
		 *
		 * The arrived source is asked too, on purpose. Its row is the positive
		 * control: it is the one identity the map has to resolve and price for
		 * the pass to have got this far, so if it ever comes back anything else
		 * the ring says so before the forward request runs. */
		for (unsigned p=0;p<kIOQcomClockSources;p++) {
			IOQcomClockRate probe;
			memset(&probe,0,sizeof probe);
			probe.parentSource=clockSources[p].source;
			IOReturn tried=setClockRateInternal(sample.controller,sample.localID,0,
			 consumerName,"rate-parent",state.configuredHz,&probe,true);
			parents++;
			if (tried!=kIOReturnSuccess) parentRefusals++;
			stores+=probe.stores;
			polls+=probe.polls;
		}
		/* C5-06: one fractional request per sample, made before the change pair
		 * and never instead of it. Three fifths of what the sample already
		 * produces is deliberately neither a table rate nor a multiple of one: a
		 * divider counts whole parent ticks, so 3/5 needs the counter the divider
		 * cannot stand in for, and the answer names that. It runs first because a
		 * type that did declare a counter would answer with a store, and a field
		 * written here would move the arrival rate the forward request below reads
		 * - which is exactly the corruption the ring should show rather than
		 * hide. The request is worth making on this board even though the answer
		 * cannot be yes: `mnd-width-zero` is a row only a request can produce, and
		 * an untried fraction and a refused one would otherwise read the same. */
		IOQcomClockRate fraction;
		memset(&fraction,0,sizeof fraction);
		fraction.parentSource=state.selected.source;
		IOReturn frac=setClockRateInternal(sample.controller,sample.localID,0,
		 consumerName,"rate-fraction",(state.configuredHz*3)/5,&fraction,true);
		fractional++;
		if (frac!=kIOReturnSuccess) fractionalRefusals++;
		stores+=fraction.stores;
		polls+=fraction.polls;
		IOQcomClockRate forward;
		memset(&forward,0,sizeof forward);
		/* The forward and the restore name the parent they mean. The rate is a
		 * property of the pair, so a request that named none would be asking the
		 * owner to guess which parent this pass had in mind. */
		forward.parentSource=state.selected.source;
		IOReturn set=setClockRateInternal(sample.controller,sample.localID,0,consumerName,
		 "rate-set",state.configuredHz/2,&forward,true);
		attempts++;
		if (set!=kIOReturnSuccess) refusals++;
		stores+=forward.stores;
		polls+=forward.polls;
		if (forward.changed) { changed++; doneDetail="rate-changed"; }
		IOQcomClockRate back;
		memset(&back,0,sizeof back);
		back.parentSource=state.selected.source;
		IOReturn restore=setClockRateInternal(sample.controller,sample.localID,0,consumerName,
		 "rate-restore",state.configuredHz,&back,true);
		attempts++;
		if (restore!=kIOReturnSuccess) {
			refusals++;
			/* A restore that failed leaves the sample at whatever the forward
			 * write put there, so the pass names that state instead of the one it
			 * set out to reach. */
			if (forward.changed) doneDetail="restore-incomplete";
		} else if (back.changed) {
			restored++;
		}
		stores+=back.stores;
		polls+=back.polls;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 consumer=%s phase=rate-done result=0 detail=%s samples=%u attempts=%u refusals=%u changed=%u restored=%u skipped=%u stores=%llu polls=%llu writes=%llu parents=%u parent-refusals=%u fractional=%u fractional-refusals=%u\n",
	 consumerName,doneDetail,count,attempts,refusals,changed,restored,
	 skipped,(unsigned long long)stores,(unsigned long long)polls,
	 (unsigned long long)registeredWrites(),parents,parentRefusals,
	 fractional,fractionalRefusals);
	if (totalStores) *totalStores=stores;
	return changed;
}

/* C5-01 diagnostics. The listing asks every registered controller which domains
 * it owns and queries what it finds, so no ID is hardwired here: the pass reports
 * whatever the backends of this build publish. It then asks for one domain that
 * is not published, on a controller that is registered but publishes none, so
 * the refusal path is on the same ring as the success and leaves no reads.
 *
 * The pair used for that probe is (cc1:0x1): it is a clock in that controller's
 * clock table - the very clock this domain names as its access prerequisite - and
 * no domain in any table. The ring therefore shows identity is per type: the same
 * numbers are a gate as a clock and nothing as a domain.
 *
 * C5-03 appends the collapse to the same pass, after the query, and the ordering
 * is the point: the ring shows the domain's state first and only then the attempt
 * to take it down. Nothing in this tree can stop the users of a domain, so the
 * declaration is the honest empty one; on a board where the display service is
 * live the gate refuses before the declaration is ever weighed, and the row names
 * the class it found. */
void IOQcomClockProvider::diagnoseDomains(IOService *consumer)
{
	if (!consumer) return;
	unsigned published=0,queries=0,refusals=0;
	/* C5-02 counters. `stores` is summed from what the owner says it wrote, not
	 * from what this pass asked for: the two differ exactly when the domain was
	 * already on, which is the case the card has to be able to report. */
	unsigned powerAttempts=0,powerRefusals=0,transitions=0;
	/* C5-03 counters, kept apart from the on direction's on purpose: a boot that
	 * refused the collapse must not be summed into the boot that powered the
	 * domain. This pass can only ever add to the refusal column - see below. */
	unsigned offAttempts=0,offRefusals=0;
	unsigned long long stores=0;
	uint32_t withoutDomain=0,probeID=0;
	for (uint32_t id=1;id<kIOQcomCCMax;id++) {
		IOQcomClockController *controller=NULL;
		if (retainController(id,0,&controller,NULL)!=kIOReturnSuccess) continue;
		uint32_t ids[kIOQcomDomainMax];
		unsigned count=controller->copyDomainIDs(ids,kIOQcomDomainMax);
		controller->release();
		if (count>kIOQcomDomainMax) count=kIOQcomDomainMax;
		if (!count) {
			if (!withoutDomain) { withoutDomain=id; probeID=1; }
			continue;
		}
		for (unsigned i=0;i<count;i++) {
			published++;
			IOQcomClockDomainHandle *handle=NULL;
			IOReturn result=acquireDomain(consumer,id,ids[i],&handle);
			if (result!=kIOReturnSuccess) { refusals++; continue; }
			/* The transition comes first: the card's order is "take it from
			 * off to on, then perform the allowed read-only access", so the
			 * query below is the access the transition was for. */
			IOQcomDomainPower power;
			powerAttempts++;
			IOReturn powered=setDomainPowerInternal(id,ids[i],handle->generation(),
			 clockConsumerName(consumer),&power,true);
			stores+=power.stores;
			if (powered!=kIOReturnSuccess) powerRefusals++;
			else if (power.transitioned) transitions++;
			IOQcomDomainState state;
			result=copyDomainStateInternal(id,ids[i],handle->generation(),
			 clockConsumerName(consumer),&state,true);
			if (result==kIOReturnSuccess) queries++; else refusals++;
			/* C5-03 asks once, and asks as what this pass is: a reader that
			 * stopped no DMA, took no clock vote, masked no interrupt and reset
			 * nothing. The declaration is therefore the empty one, and the pass is
			 * refused - by name, on the ring. Nothing here writes, and no row of
			 * this pass ever claims a collapse: the moment a display-side stop
			 * contract exists, its owner can make the declaration this one may not,
			 * and `off-attempts` and `off-refusals` will part. */
			IOQcomDomainQuiesce quiesce;
			memset(&quiesce,0,sizeof quiesce);
			IOQcomDomainPower off;
			offAttempts++;
			IOReturn refused=setDomainPowerOffInternal(id,ids[i],handle->generation(),
			 clockConsumerName(consumer),&quiesce,&off,true);
			stores+=off.stores;
			if (refused!=kIOReturnSuccess) offRefusals++;
			handle->release();
		}
	}
	if (withoutDomain) {
		IOQcomClockDomainHandle *handle=NULL;
		if (acquireDomain(consumer,withoutDomain,probeID,&handle)==kIOReturnSuccess)
			handle->release();
		else refusals++;
	}
	/* `detail` is the card's own verdict and it is derived, not asserted: a boot
	 * that stored nothing and found the domain on says `inherited-on` - it saw a
	 * state, it did not make one - and only a boot that performed a transition
	 * says `powered`. C5-03 adds no word of its own here on purpose: the collapse
	 * is a column and, when it is refused, a row that names the reason. A word for
	 * "went down" that this pass cannot earn would be a claim waiting to be read
	 * as one. None of these words imply the rail moved. */
	const char *detail;
	if (!queries) detail="no-query";
	else if (transitions) detail="powered";
	else detail="inherited-on";
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 consumer=%s phase=domain-done result=0 detail=%s domains=%u queries=%u refusals=%u writes=%llu attempts=%u powered=%u transitions=%u off-attempts=%u off-refusals=%u\n",
	 clockConsumerName(consumer),detail,published,queries,refusals,
	 (unsigned long long)stores,powerAttempts,powerAttempts-powerRefusals,
	 transitions,offAttempts,offRefusals);
}

/* ----------------------------------------------------------- PLL, C5-07 */

/* C5-07: bind one published PLL by (controller, local ID). Touches no register:
 * identity is per resource type, so a clock ID in GCC's table is refused as
 * pll-not-published rather than resolved as a clock. */
IOReturn IOQcomClockProvider::acquirePll(IOService *consumer,uint32_t controllerID,
 uint32_t localID,IOQcomClockPllHandle **out)
{
	if (out) *out=NULL;
	if (!consumer||!out||controllerID==0||controllerID>=kIOQcomCCMax||localID==0)
		return kIOReturnBadArgument;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	IOQcomClockController *controller=NULL;
	uint64_t generation=0;
	IOReturn result=retainController(controllerID,0,&controller,&generation);
	if (result!=kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-bind result=%d detail=controller-absent reads=0\n",
		 resource,clockConsumerName(consumer),kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	IOQcomPllInfo info;
	memset(&info,0,sizeof info);
	result=controller->copyPllInfo(localID,&info);
	if (result!=kIOReturnSuccess||info.controller!=controllerID||info.localID!=localID) {
		controller->release();
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-bind result=%d detail=pll-not-published reads=0\n",
		 resource,clockConsumerName(consumer),kIOReturnNotFound);
		return kIOReturnNotFound;
	}
	IOQcomClockPllHandle *handle=OSTypeAlloc(IOQcomClockPllHandle);
	if (!handle||!handle->init()) {
		OSSafeReleaseNULL(handle);
		controller->release();
		return kIOReturnNoMemory;
	}
	handle->fProvider=this;
	retain();
	handle->fConsumer=consumer;
	consumer->retain();
	handle->fController=controllerID;
	handle->fLocalID=localID;
	handle->fGeneration=generation;
	handle->fCounted=false;
	IOLockLock(fLock);
	Slot &slot=fSlots[controllerID];
	bool live=fReady&&!fStopping&&slot.active&&slot.generation==generation&&
	 slot.controller==controller;
	if (live) {
		handle->fCounted=true;
		fHandles++;
	}
	IOLockUnlock(fLock);
	controller->release();
	if (!live) {
		handle->release();
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-bind result=%d detail=registration-withdrawn reads=0\n",
		 resource,clockConsumerName(consumer),kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-bind result=0 generation=%llu kind=%s offset=%#x access=cc%u:0x%x supply=%s caps=%#x owned=%u reads=0\n",
	 resource,clockConsumerName(consumer),(unsigned long long)generation,
	 pllKindName(info.kind),info.registerOffset,info.accessController,
	 info.accessLocalID,domainSupplyName(info.domain),info.capabilities,
	 info.owned?1:0);
	*out=handle;
	return kIOReturnSuccess;
}

/* C5-07 read-only PLL state decode, gated identically to domain-query: identity,
 * capability, declared supply and live re-read of the access clock before the
 * owner reads a single PLL word. Verdict policy lives here only: a partially
 * started PLL is never called stopped, and an unnamed supply stays unknown. */
IOReturn IOQcomClockProvider::copyPllStateInternal(uint32_t controllerID,
 uint32_t localID,uint64_t generation,const char *consumer,IOQcomPllState *state,
 bool log)
{
	if (!state) return kIOReturnBadArgument;
	if (!consumer) consumer="unknown";
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	memset(state,0,sizeof *state);
	state->verdict=kIOQcomPllUnreadable;
	IOQcomClockController *controller=NULL;
	IOReturn result=retainController(controllerID,generation,&controller,NULL);
	if (result!=kIOReturnSuccess) {
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-query result=%d detail=controller-absent reads=0\n",
		 resource,consumer,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	IOQcomPllInfo info;
	memset(&info,0,sizeof info);
	result=controller->copyPllInfo(localID,&info);
	if (result!=kIOReturnSuccess||info.controller!=controllerID||info.localID!=localID) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-query result=%d detail=pll-not-published reads=0\n",
		 resource,consumer,kIOReturnNotFound);
		return kIOReturnNotFound;
	}
	state->identity=info;
	if (!(info.capabilities&kIOQcomPllCapQueryState)) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-query result=%d detail=capability-absent caps=%#x reads=0\n",
		 resource,consumer,kIOReturnUnsupported,info.capabilities);
		return kIOReturnUnsupported;
	}
	if (info.domain==0) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-query result=%d detail=supply-absent reads=0\n",
		 resource,consumer,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	if (info.accessController) {
		IOQcomClockController *access=NULL;
		if (retainController(info.accessController,0,&access,NULL)==kIOReturnSuccess) {
			IOQcomClockState clock;
			memset(&clock,0,sizeof clock);
			if (access->copyClockState(info.accessLocalID,&clock)==kIOReturnSuccess) {
				state->accessEnable=clock.enableBit?1:0;
				state->accessRaw=clock.raw[0];
			}
			access->release();
		}
		if (!state->accessEnable) {
			controller->release();
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-query result=%d detail=access-absent access=cc%u:0x%x enable=0 reads=0\n",
			 resource,consumer,kIOReturnNotReady,info.accessController,
			 info.accessLocalID);
			return kIOReturnNotReady;
		}
	}
	IOQcomPllState probe;
	memset(&probe,0,sizeof probe);
	probe.identity=info;
	result=controller->copyPllState(localID,&probe);
	controller->release();
	if (result!=kIOReturnSuccess||!probe.readable) {
		state->reads=probe.reads;
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-query result=%d detail=pll-unreadable reads=%llu\n",
		 resource,consumer,kIOReturnNotReady,(unsigned long long)probe.reads);
		return kIOReturnNotReady;
	}
	state->mode=probe.mode;
	state->lVal=probe.lVal;
	state->calVal=probe.calVal;
	state->alphaVal=probe.alphaVal;
	state->opmode=probe.opmode;
	state->userCtl=probe.userCtl;
	state->configuredHz=probe.configuredHz;
	state->lockDet=probe.lockDet;
	state->activeFlag=probe.activeFlag;
	state->fsmEnabled=probe.fsmEnabled;
	state->resetN=probe.resetN;
	state->outCtrl=probe.outCtrl;
	state->outEnabled=probe.outEnabled;
	state->configured=probe.configured;
	state->stopped=probe.stopped;
	state->running=probe.running;
	state->partial=probe.partial;
	state->reads=probe.reads;
	state->readable=true;
	/* Verdict policy: partial beats everything so a timed-out or half-started
	 * PLL is never reported as stopped or releasable. */
	if (info.domain!=kIOQcomDomainCX) state->verdict=kIOQcomPllUnknown;
	else if (probe.partial) state->verdict=kIOQcomPllPartial;
	else if (probe.fsmEnabled) state->verdict=kIOQcomPllFsm;
	else if (probe.running) state->verdict=kIOQcomPllRunning;
	else if (probe.stopped) state->verdict=kIOQcomPllStopped;
	else state->verdict=kIOQcomPllPartial;
	if (log) SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-query result=0 verdict=%s mode=%#x l=%#x cal=%#x a=%#x op=%#x usr=%#x hz=%llu cfg=%u run=%u fsm=%u reads=%llu\n",
	 resource,consumer,pllVerdictName(state->verdict),state->mode,state->lVal,
	 state->calVal,state->alphaVal,state->opmode,state->userCtl,
	 (unsigned long long)state->configuredHz,state->configured?1:0,
	 state->running?1:0,state->fsmEnabled?1:0,(unsigned long long)state->reads);
	return kIOReturnSuccess;
}

/* C5-07 start admission. Competing live owner (`userClass`) is checked before
 * capability and access clock so a board where SweetMDSS still owns DISPCC PLL1
 * (until C6-08) refuses with that exact name and zero stores instead of racing
 * the display core bring-up. */
IOReturn IOQcomClockProvider::admitPllStart(uint32_t controllerID,uint32_t localID,
 uint64_t generation,const char *consumer,IOQcomClockController **out,
 IOQcomPllInfo *info,bool log)
{
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	*out=NULL;
	memset(info,0,sizeof *info);
	IOQcomClockController *controller=NULL;
	IOReturn result=retainController(controllerID,generation,&controller,NULL);
	if (result!=kIOReturnSuccess) {
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-start result=%d stage=admission detail=controller-absent stores=0 polls=0\n",
		 resource,consumer,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	result=controller->copyPllInfo(localID,info);
	if (result!=kIOReturnSuccess||info->controller!=controllerID||info->localID!=localID) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-start result=%d stage=admission detail=pll-not-published stores=0 polls=0\n",
		 resource,consumer,kIOReturnNotFound);
		return kIOReturnNotFound;
	}
	if (domainUserPresent(info->userClass)) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-start result=%d stage=admission detail=users-present class=%s stores=0 polls=0\n",
		 resource,consumer,kIOReturnBusy,info->userClass);
		return kIOReturnBusy;
	}
	if (!(info->capabilities&kIOQcomPllCapStart)) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-start result=%d stage=admission detail=capability-absent caps=%#x stores=0 polls=0\n",
		 resource,consumer,kIOReturnUnsupported,info->capabilities);
		return kIOReturnUnsupported;
	}
	if (info->domain==0) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-start result=%d stage=admission detail=supply-absent stores=0 polls=0\n",
		 resource,consumer,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	if (info->domain!=kIOQcomDomainCX) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-start result=%d stage=admission detail=supply-unknown supply=%#x stores=0 polls=0\n",
		 resource,consumer,kIOReturnUnsupported,info->domain);
		return kIOReturnUnsupported;
	}
	if (!info->owned) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-start result=%d stage=admission detail=not-owned stores=0 polls=0\n",
		 resource,consumer,kIOReturnUnsupported);
		return kIOReturnUnsupported;
	}
	if (info->accessController) {
		IOQcomClockController *access=NULL;
		uint32_t enable=0;
		if (retainController(info->accessController,0,&access,NULL)==kIOReturnSuccess) {
			IOQcomClockState clock;
			memset(&clock,0,sizeof clock);
			if (access->copyClockState(info->accessLocalID,&clock)==kIOReturnSuccess)
				enable=clock.enableBit?1:0;
			access->release();
		}
		if (!enable) {
			controller->release();
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-start result=%d stage=admission detail=access-absent access=cc%u:0x%x enable=0 stores=0 polls=0\n",
			 resource,consumer,kIOReturnNotReady,info->accessController,
			 info->accessLocalID);
			return kIOReturnNotReady;
		}
	}
	*out=controller;
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::startPllInternal(uint32_t controllerID,
 uint32_t localID,uint64_t generation,const char *consumer,IOQcomPllStart *attempt,
 bool log)
{
	if (!attempt) return kIOReturnBadArgument;
	if (!consumer) consumer="unknown";
	memset(attempt,0,sizeof *attempt);
	IOQcomPllInfo info;
	IOQcomClockController *controller=NULL;
	IOReturn result=admitPllStart(controllerID,localID,generation,consumer,
	 &controller,&info,log);
	if (result!=kIOReturnSuccess) {
		attempt->stage="admission";
		if (result==kIOReturnBusy) attempt->detail="users-present";
		else if (result==kIOReturnNotFound) attempt->detail="pll-not-published";
		else if (result==kIOReturnUnsupported) {
			if (!(info.capabilities&kIOQcomPllCapStart)) attempt->detail="capability-absent";
			else if (info.domain!=kIOQcomDomainCX) attempt->detail="supply-unknown";
			else attempt->detail="not-owned";
		} else {
			if (!info.controller) attempt->detail="controller-absent";
			else if (info.domain==0) attempt->detail="supply-absent";
			else attempt->detail="access-absent";
		}
		return result;
	}
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	IOQcomPllStart outcome;
	memset(&outcome,0,sizeof outcome);
	result=controller->startPll(localID,&outcome);
	controller->release();
	*attempt=outcome;
	const char *stage=outcome.stage?outcome.stage:"admission";
	const char *detail=outcome.detail?outcome.detail:"unnamed";
	if (result!=kIOReturnSuccess) {
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-start result=%d stage=%s detail=%s mode=%#x->%#x op=%#x usr=%#x stores=%u polls=%u part=%u\n",
		 resource,consumer,result,stage,detail,outcome.beforeMode,outcome.afterMode,
		 outcome.afterOpmode,outcome.afterUser,outcome.stores,outcome.polls,
		 outcome.partial?1:0);
		return result;
	}
	if (log) SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-start result=0 stage=%s detail=%s mode=%#x->%#x op=%#x usr=%#x hz=%llu stores=%u polls=%u lock=%u out=%u\n",
	 resource,consumer,stage,detail,outcome.beforeMode,outcome.afterMode,
	 outcome.afterOpmode,outcome.afterUser,(unsigned long long)outcome.configuredHz,
	 outcome.stores,outcome.polls,outcome.locked?1:0,outcome.outputEnabled?1:0);
	return kIOReturnSuccess;
}

/* C5-08: stop admission and dispatch. Mirrors admitPllStart with kIOQcomPllCapStop
 * so a competing user class, missing stop capability, unknown supply, unowned row
 * or disabled access clock all fail closed at stage=admission with zero stores. */
IOReturn IOQcomClockProvider::admitPllStop(uint32_t controllerID,uint32_t localID,
 uint64_t generation,const char *consumer,IOQcomClockController **out,
 IOQcomPllInfo *info,bool log)
{
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	*out=NULL;
	memset(info,0,sizeof *info);
	IOQcomClockController *controller=NULL;
	IOReturn result=retainController(controllerID,generation,&controller,NULL);
	if (result!=kIOReturnSuccess) {
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-stop result=%d stage=admission detail=controller-absent stores=0 polls=0\n",
		 resource,consumer,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	result=controller->copyPllInfo(localID,info);
	if (result!=kIOReturnSuccess||info->controller!=controllerID||info->localID!=localID) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-stop result=%d stage=admission detail=pll-not-published stores=0 polls=0\n",
		 resource,consumer,kIOReturnNotFound);
		return kIOReturnNotFound;
	}
	if (domainUserPresent(info->userClass)) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-stop result=%d stage=admission detail=users-present class=%s stores=0 polls=0\n",
		 resource,consumer,kIOReturnBusy,info->userClass);
		return kIOReturnBusy;
	}
	if (!(info->capabilities&kIOQcomPllCapStop)) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-stop result=%d stage=admission detail=capability-absent caps=%#x stores=0 polls=0\n",
		 resource,consumer,kIOReturnUnsupported,info->capabilities);
		return kIOReturnUnsupported;
	}
	if (info->domain==0) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-stop result=%d stage=admission detail=supply-absent stores=0 polls=0\n",
		 resource,consumer,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	if (info->domain!=kIOQcomDomainCX) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-stop result=%d stage=admission detail=supply-unknown supply=%#x stores=0 polls=0\n",
		 resource,consumer,kIOReturnUnsupported,info->domain);
		return kIOReturnUnsupported;
	}
	if (!info->owned) {
		controller->release();
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-stop result=%d stage=admission detail=not-owned stores=0 polls=0\n",
		 resource,consumer,kIOReturnUnsupported);
		return kIOReturnUnsupported;
	}
	if (info->accessController) {
		IOQcomClockController *access=NULL;
		uint32_t enable=0;
		if (retainController(info->accessController,0,&access,NULL)==kIOReturnSuccess) {
			IOQcomClockState clock;
			memset(&clock,0,sizeof clock);
			if (access->copyClockState(info->accessLocalID,&clock)==kIOReturnSuccess)
				enable=clock.enableBit?1:0;
			access->release();
		}
		if (!enable) {
			controller->release();
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-stop result=%d stage=admission detail=access-absent access=cc%u:0x%x enable=0 stores=0 polls=0\n",
			 resource,consumer,kIOReturnNotReady,info->accessController,
			 info->accessLocalID);
			return kIOReturnNotReady;
		}
	}
	*out=controller;
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::stopPllInternal(uint32_t controllerID,
 uint32_t localID,uint64_t generation,const char *consumer,IOQcomPllStop *attempt,
 bool log)
{
	if (!attempt) return kIOReturnBadArgument;
	if (!consumer) consumer="unknown";
	memset(attempt,0,sizeof *attempt);
	IOQcomPllInfo info;
	IOQcomClockController *controller=NULL;
	IOReturn result=admitPllStop(controllerID,localID,generation,consumer,
	 &controller,&info,log);
	if (result!=kIOReturnSuccess) {
		attempt->stage="admission";
		if (result==kIOReturnBusy) attempt->detail="users-present";
		else if (result==kIOReturnNotFound) attempt->detail="pll-not-published";
		else if (result==kIOReturnUnsupported) {
			if (!(info.capabilities&kIOQcomPllCapStop)) attempt->detail="capability-absent";
			else if (info.domain!=kIOQcomDomainCX) attempt->detail="supply-unknown";
			else attempt->detail="not-owned";
		} else {
			if (!info.controller) attempt->detail="controller-absent";
			else if (info.domain==0) attempt->detail="supply-absent";
			else attempt->detail="access-absent";
		}
		return result;
	}
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	IOQcomPllStop outcome;
	memset(&outcome,0,sizeof outcome);
	result=controller->stopPll(localID,&outcome);
	controller->release();
	*attempt=outcome;
	const char *stage=outcome.stage?outcome.stage:"admission";
	const char *detail=outcome.detail?outcome.detail:"unnamed";
	if (result!=kIOReturnSuccess) {
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-stop result=%d stage=%s detail=%s mode=%#x->%#x op=%#x->%#x usr=%#x->%#x stores=%u polls=%u unc=%u\n",
		 resource,consumer,result,stage,detail,outcome.beforeMode,outcome.afterMode,
		 outcome.beforeOpmode,outcome.afterOpmode,outcome.beforeUser,outcome.afterUser,
		 outcome.stores,outcome.polls,outcome.uncertain?1:0);
		return result;
	}
	if (log) SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=pll-stop result=0 stage=%s detail=%s mode=%#x->%#x op=%#x->%#x usr=%#x->%#x stores=%u polls=%u\n",
	 resource,consumer,stage,detail,outcome.beforeMode,outcome.afterMode,
	 outcome.beforeOpmode,outcome.afterOpmode,outcome.beforeUser,outcome.afterUser,
	 outcome.stores,outcome.polls);
	return kIOReturnSuccess;
}

/* C5-07 diagnostics. Enumerates every controller for published PLLs, queries
 * each one's arrival registers read-only under the live access-clock gate, then
 * asks the provider to start it. On this board SweetMDSS still owns DISPCC PLL1
 * until C6-08, so the query records the real arrival words on the ring and the
 * start stops at admission with `users-present class=SweetMDSS` and zero stores;
 * one unpublished pair (cc1:0x1) is also probed to keep type identity visible. */
unsigned IOQcomClockProvider::diagnosePlls(IOService *consumer,uint64_t *totalStores)
{
	if (totalStores) *totalStores=0;
	if (!consumer) return 0;
	unsigned published=0,queries=0,refusals=0;
	unsigned attempts=0,started=0,startRefusals=0,partial=0;
	uint64_t stores=0;
	uint32_t withoutPll=0,probeID=0;
	const char *consumerName=clockConsumerName(consumer);
	for (uint32_t id=1;id<kIOQcomCCMax;id++) {
		IOQcomClockController *controller=NULL;
		if (retainController(id,0,&controller,NULL)!=kIOReturnSuccess) continue;
		uint32_t ids[kIOQcomPllMax];
		unsigned count=controller->copyPllIDs(ids,kIOQcomPllMax);
		controller->release();
		if (count>kIOQcomPllMax) count=kIOQcomPllMax;
		if (!count) {
			if (!withoutPll) { withoutPll=id; probeID=1; }
			continue;
		}
		for (unsigned i=0;i<count;i++) {
			published++;
			IOQcomClockPllHandle *handle=NULL;
			IOReturn result=acquirePll(consumer,id,ids[i],&handle);
			if (result!=kIOReturnSuccess) { refusals++; continue; }
			IOQcomPllState state;
			result=copyPllStateInternal(id,ids[i],handle->generation(),
			 consumerName,&state,true);
			if (result==kIOReturnSuccess) queries++; else refusals++;
			IOQcomPllStart attempt;
			attempts++;
			IOReturn startResult=startPllInternal(id,ids[i],handle->generation(),
			 consumerName,&attempt,true);
			stores+=attempt.stores;
			if (startResult==kIOReturnSuccess) {
				started++;
			} else {
				startRefusals++;
				if (attempt.partial) partial++;
			}
			handle->release();
		}
	}
	if (withoutPll) {
		IOQcomClockPllHandle *handle=NULL;
		if (acquirePll(consumer,withoutPll,probeID,&handle)==kIOReturnSuccess)
			handle->release();
		else refusals++;
	}
	const char *detail;
	if (!published) detail="no-pll";
	else if (started) detail="pll-started";
	else if (partial) detail="partial-start";
	else if (startRefusals) detail="start-refused";
	else detail="no-start";
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 consumer=%s phase=pll-done result=0 detail=%s plls=%u queries=%u refusals=%u attempts=%u started=%u start-refusals=%u partial=%u writes=%llu\n",
	 consumerName,detail,published,queries,refusals,attempts,started,
	 startRefusals,partial,(unsigned long long)stores);
	if (totalStores) *totalStores=stores;
	return started;
}

/* ------------------------------------------- rate arbitration, C5-10 */

IOQcomClockProvider::RateConstraintEntry *
IOQcomClockProvider::rateEntry(uint32_t controller,uint32_t localID,
 uint64_t generation,bool create)
{
	for (unsigned i=0;i<kIOQcomRateEntries;i++) {
		if (fRateEntries[i].active&&fRateEntries[i].controller==controller&&
		 fRateEntries[i].localID==localID)
			return &fRateEntries[i];
	}
	if (!create) return NULL;
	for (unsigned i=0;i<kIOQcomRateEntries;i++) {
		if (fRateEntries[i].active) continue;
		memset(&fRateEntries[i],0,sizeof fRateEntries[i]);
		fRateEntries[i].controller=controller;
		fRateEntries[i].localID=localID;
		fRateEntries[i].generation=generation;
		fRateEntries[i].active=true;
		return &fRateEntries[i];
	}
	return NULL;
}

IOQcomClockProvider::RateConstraintEntry *
IOQcomClockProvider::rateToken(uint32_t token,unsigned *index)
{
	if (!token) {
		if (index) *index=kIOQcomRateHolders;
		return NULL;
	}
	for (unsigned i=0;i<kIOQcomRateEntries;i++) {
		if (!fRateEntries[i].active) continue;
		for (unsigned slot=0;slot<kIOQcomRateHolders;slot++) {
			if (fRateEntries[i].slots[slot].token!=token) continue;
			if (index) *index=slot;
			return &fRateEntries[i];
		}
	}
	if (index) *index=kIOQcomRateHolders;
	return NULL;
}

void IOQcomClockProvider::rateConstraintForget(uint32_t controller)
{
	if (!fLock) return;
	IOLockLock(fLock);
	for (unsigned i=0;i<kIOQcomRateEntries;i++) {
		if (!fRateEntries[i].active||fRateEntries[i].controller!=controller) continue;
		memset(&fRateEntries[i],0,sizeof fRateEntries[i]);
	}
	IOLockUnlock(fLock);
}

void
IOQcomClockProvider::rateEntryBounds(const RateConstraintEntry *entry,
 uint64_t *effMin,uint64_t *effMax)
{
	uint64_t lo=0, hi=0;
	bool first=true;
	if (entry&&entry->active&&entry->holders) {
		for (unsigned s=0;s<kIOQcomRateHolders;s++) {
			if (!entry->slots[s].token) continue;
			if (first) {
				lo=entry->slots[s].minHz;
				hi=entry->slots[s].maxHz;
				first=false;
			} else {
				if (entry->slots[s].minHz>lo) lo=entry->slots[s].minHz;
				if (entry->slots[s].maxHz<hi) hi=entry->slots[s].maxHz;
			}
		}
	}
	if (effMin) *effMin=lo;
	if (effMax) *effMax=hi;
}

static bool
rateConstraintValid(const IOQcomRateConstraint *c)
{
	if (!c) return false;
	if (c->mode!=kIOQcomRateConstraintRange&&c->mode!=kIOQcomRateConstraintExact)
		return false;
	if (!c->minHz||!c->maxHz||c->minHz>c->maxHz) return false;
	if (c->mode==kIOQcomRateConstraintExact&&c->minHz!=c->maxHz) return false;
	return true;
}

/* C5-10: arbitrate min/max/exact constraints from multiple consumers on a clock.
 * Every incompatibility - disjoint bounds, conflicting exact rate, or an
 * unauthorized shared-parent rate/mux change - is rejected before any hardware
 * store, leaving prior constraints and hardware configuration untouched. */
IOReturn IOQcomClockProvider::requestRateConstraintInternal(uint32_t controllerID,
 uint32_t localID,const char *consumer,uint32_t *token,
 const IOQcomRateConstraint *constraint,IOQcomRateArbitration *arb,bool log)
{
	if (arb) {
		memset(arb,0,sizeof *arb);
		arb->stage="constraints";
		arb->detail="invalid-constraint";
	}
	if (!consumer||!consumer[0]) consumer="unknown";
	if (!token||!constraint||!arb||controllerID==0||controllerID>=kIOQcomCCMax||localID==0)
		return kIOReturnBadArgument;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	const uint32_t reqToken=*token;
	if (!rateConstraintValid(constraint)) {
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=%d stage=constraints detail=invalid-constraint m=%s req=%llu..%llu eff=0..0 par=%s tok=%u act=0 st=0\n",
		 resource,consumer,kIOReturnBadArgument,rateModeName(constraint->mode),
		 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
		 clockSourceName(constraint->parentSource),reqToken);
		return kIOReturnBadArgument;
	}
	if (!fLock) {
		arb->detail="controller-absent";
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=%d stage=constraints detail=controller-absent m=%s req=%llu..%llu eff=0..0 par=%s tok=%u act=0 st=0\n",
		 resource,consumer,kIOReturnNotReady,rateModeName(constraint->mode),
		 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
		 clockSourceName(constraint->parentSource),reqToken);
		return kIOReturnNotReady;
	}
	IOQcomClockController *controller=NULL;
	uint64_t generation=0;
	IOReturn result=retainController(controllerID,0,&controller,&generation);
	if (result!=kIOReturnSuccess) {
		arb->detail="controller-absent";
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=%d stage=constraints detail=controller-absent m=%s req=%llu..%llu eff=0..0 par=%s tok=%u act=0 st=0\n",
		 resource,consumer,kIOReturnNotReady,rateModeName(constraint->mode),
		 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
		 clockSourceName(constraint->parentSource),reqToken);
		return kIOReturnNotReady;
	}
	IOQcomClockInfo info;
	memset(&info,0,sizeof info);
	result=controller->copyClockInfo(localID,&info);
	const char *gateDetail=NULL;
	IOReturn gateResult=kIOReturnSuccess;
	if (result!=kIOReturnSuccess) {
		gateResult=kIOReturnNotReady;
		gateDetail="descriptor-absent";
	} else if (!clockDescriptorValid(&info)||
	 info.controller!=controller->clockControllerID()||info.localID!=localID) {
		gateResult=kIOReturnBadArgument;
		gateDetail="descriptor-malformed";
	} else if (!(info.capabilities&kIOQcomCapSetRate)) {
		gateResult=kIOReturnUnsupported;
		gateDetail="capability-absent";
	} else if (info.pinned) {
		gateResult=kIOReturnNotPermitted;
		gateDetail="pinned-clock";
	} else if (info.sharedWith) {
		gateResult=kIOReturnNotPermitted;
		gateDetail="shared-clock";
	}
	if (gateResult!=kIOReturnSuccess) {
		controller->release();
		arb->stage="constraints";
		arb->detail=gateDetail;
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=%d stage=constraints detail=%s m=%s req=%llu..%llu eff=0..0 par=%s tok=%u act=0 st=0\n",
		 resource,consumer,gateResult,gateDetail,rateModeName(constraint->mode),
		 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
		 clockSourceName(constraint->parentSource),reqToken);
		return gateResult;
	}
	/* Phase 1: pure in-memory intersection and shared-parent authorization check
	 * under fLock, strictly BEFORE touching hardware. */
	uint32_t oldHolders=0, oldParent=kIOQcomSourceNone;
	uint64_t oldEffMin=0, oldEffMax=0, oldHz=0;
	uint64_t candMin=constraint->minHz, candMax=constraint->maxHz;
	uint32_t wantedParent=constraint->parentSource;
	uint32_t otherHolders=0;
	bool allOthersAllowParent=true;
	bool childProtected=false;
	const char *preStage=NULL, *preDetail=NULL;
	IOReturn preResult=kIOReturnSuccess;
	IOLockLock(fLock);
	if (!fReady||fStopping||!fSlots[controllerID].active||
	 fSlots[controllerID].generation!=generation) {
		preResult=kIOReturnNotReady;
		preStage="constraints";
		preDetail="controller-absent";
	} else {
		RateConstraintEntry *existing=rateEntry(controllerID,localID,generation,false);
		if (existing&&existing->generation!=generation) {
			memset(existing,0,sizeof *existing);
			existing=NULL;
		}
		unsigned existingSlot=kIOQcomRateHolders;
		if (reqToken) {
			if (existing) {
				for (unsigned s=0;s<kIOQcomRateHolders;s++) {
					if (existing->slots[s].token==reqToken) { existingSlot=s; break; }
				}
			}
			if (existingSlot>=kIOQcomRateHolders) {
				preResult=kIOReturnNotFound;
				preStage="constraints";
				preDetail="unknown-token";
			}
		} else {
			if (existing) {
				if (existing->holders>=kIOQcomRateHolders) {
					preResult=kIOReturnNoResources;
					preStage="constraints";
					preDetail="holders-full";
				}
			} else {
				bool hasFree=false;
				for (unsigned i=0;i<kIOQcomRateEntries;i++) {
					if (!fRateEntries[i].active) { hasFree=true; break; }
				}
				if (!hasFree) {
					preResult=kIOReturnNoResources;
					preStage="constraints";
					preDetail="table-full";
				}
			}
		}
		if (existing) {
			oldHolders=existing->holders;
			oldParent=existing->activeParent;
			oldHz=existing->currentHz;
			rateEntryBounds(existing,&oldEffMin,&oldEffMax);
		}
		if (preResult==kIOReturnSuccess) {
			bool anyExact=(constraint->mode==kIOQcomRateConstraintExact);
			bool parentConflict=false;
			uint32_t explicitParent=constraint->parentSource;
			if (existing) {
				for (unsigned s=0;s<kIOQcomRateHolders;s++) {
					if (!existing->slots[s].token||s==existingSlot) continue;
					const RateConstraintHolder &h=existing->slots[s];
					otherHolders++;
					if (h.minHz>candMin) candMin=h.minHz;
					if (h.maxHz<candMax) candMax=h.maxHz;
					if (h.mode==kIOQcomRateConstraintExact) anyExact=true;
					if (!h.allowParentChange) allOthersAllowParent=false;
					if (h.parentSource!=kIOQcomSourceNone) {
						if (explicitParent!=kIOQcomSourceNone&&explicitParent!=h.parentSource)
							parentConflict=true;
						else if (explicitParent==kIOQcomSourceNone)
							explicitParent=h.parentSource;
					}
				}
			}
			if (wantedParent==kIOQcomSourceNone) {
				if (explicitParent!=kIOQcomSourceNone) wantedParent=explicitParent;
				else if (existing&&existing->activeParent!=kIOQcomSourceNone)
					wantedParent=existing->activeParent;
			}
			/* Check 1: shared clock mux/parent authorization before any HW access. */
			if (otherHolders>0) {
				if (parentConflict) {
					preResult=kIOReturnNotPermitted;
					preStage="no-write-rejection";
					preDetail="shared-parent-denied";
				} else if (existing&&existing->activeParent!=kIOQcomSourceNone&&
				 wantedParent!=kIOQcomSourceNone&&wantedParent!=existing->activeParent&&
				 !(constraint->allowParentChange&&allOthersAllowParent)) {
					preResult=kIOReturnNotPermitted;
					preStage="no-write-rejection";
					preDetail="shared-parent-denied";
				}
			}
			/* Check 2: rate bound intersection before any HW access. */
			if (preResult==kIOReturnSuccess&&candMin>candMax) {
				preResult=kIOReturnBusy;
				preStage="no-write-rejection";
				preDetail=anyExact?"exact-conflict":"range-conflict";
			}
			/* Check 3: is this clock a declared local parent of any active constrained
			 * child clock? If so, modifying its rate/parent requires explicit
			 * allowParentChange authorization across requester and every child holder. */
			if (preResult==kIOReturnSuccess) {
				for (unsigned i=0;i<kIOQcomRateEntries&&!childProtected;i++) {
					const RateConstraintEntry &e=fRateEntries[i];
					if (!e.active||!e.holders) continue;
					if (e.controller==controllerID&&e.localID==localID) continue;
					bool isParent=false;
					for (unsigned p=0;p<e.parentCount;p++) {
						if (e.parentController[p]==controllerID&&e.parentLocalID[p]==localID) {
							isParent=true;
							break;
						}
					}
					if (!isParent) continue;
					bool childAllows=constraint->allowParentChange;
					for (unsigned s=0;s<kIOQcomRateHolders&&childAllows;s++) {
						if (e.slots[s].token&&!e.slots[s].allowParentChange)
							childAllows=false;
					}
					if (!childAllows) childProtected=true;
				}
			}
		}
	}
	IOLockUnlock(fLock);
	if (preResult!=kIOReturnSuccess) {
		controller->release();
		arb->token=reqToken;
		arb->activeHolders=oldHolders;
		arb->effectiveMinHz=oldEffMin;
		arb->effectiveMaxHz=oldEffMax;
		arb->arrivedHz=oldHz;
		arb->resolvedHz=oldHz;
		arb->parentSource=oldParent;
		arb->stores=0;
		arb->polls=0;
		arb->changed=false;
		arb->applied=false;
		arb->stage=preStage;
		arb->detail=preDetail;
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=%d stage=%s detail=%s m=%s req=%llu..%llu eff=%llu..%llu par=%s tok=%u act=%u st=0\n",
		 resource,consumer,preResult,preStage,preDetail,rateModeName(constraint->mode),
		 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
		 (unsigned long long)oldEffMin,(unsigned long long)oldEffMax,
		 clockSourceName(constraint->parentSource),reqToken,oldHolders);
		return preResult;
	}
	/* Phase 2: live hardware state query. Never relies on cached HW rate. */
	IOQcomClockState state;
	memset(&state,0,sizeof state);
	IOReturn queried=controller->copyClockState(localID,&state);
	controller->release();
	if (queried!=kIOReturnSuccess||!state.rateKnown||!state.configuredHz) {
		arb->token=reqToken;
		arb->activeHolders=oldHolders;
		arb->effectiveMinHz=oldEffMin;
		arb->effectiveMaxHz=oldEffMax;
		arb->arrivedHz=0;
		arb->resolvedHz=0;
		arb->parentSource=oldParent;
		arb->stores=0;
		arb->polls=0;
		arb->stage="no-write-rejection";
		arb->detail="origin-rate-unknown";
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=%d stage=no-write-rejection detail=origin-rate-unknown m=%s req=%llu..%llu eff=%llu..%llu par=%s tok=%u act=%u st=0\n",
		 resource,consumer,kIOReturnUnsupported,rateModeName(constraint->mode),
		 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
		 (unsigned long long)oldEffMin,(unsigned long long)oldEffMax,
		 clockSourceName(constraint->parentSource),reqToken,oldHolders);
		return kIOReturnUnsupported;
	}
	const uint64_t arrivedHz=state.configuredHz;
	const uint32_t arrivedParent=state.selected.source;
	const uint32_t targetParent=(wantedParent!=kIOQcomSourceNone)?wantedParent:arrivedParent;
	const bool needParentMove=(targetParent!=arrivedParent);
	const bool needRateMove=(arrivedHz<candMin||arrivedHz>candMax);
	const bool needHwChange=needParentMove||needRateMove;
	if (needParentMove&&otherHolders>0&&!(constraint->allowParentChange&&allOthersAllowParent)) {
		arb->token=reqToken;
		arb->activeHolders=oldHolders;
		arb->effectiveMinHz=oldEffMin;
		arb->effectiveMaxHz=oldEffMax;
		arb->arrivedHz=arrivedHz;
		arb->resolvedHz=arrivedHz;
		arb->parentSource=arrivedParent;
		arb->stage="no-write-rejection";
		arb->detail="shared-parent-denied";
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=%d stage=no-write-rejection detail=shared-parent-denied m=%s req=%llu..%llu eff=%llu..%llu par=%s tok=%u act=%u st=0\n",
		 resource,consumer,kIOReturnNotPermitted,rateModeName(constraint->mode),
		 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
		 (unsigned long long)oldEffMin,(unsigned long long)oldEffMax,
		 clockSourceName(targetParent),reqToken,oldHolders);
		return kIOReturnNotPermitted;
	}
	if (needHwChange&&childProtected) {
		arb->token=reqToken;
		arb->activeHolders=oldHolders;
		arb->effectiveMinHz=oldEffMin;
		arb->effectiveMaxHz=oldEffMax;
		arb->arrivedHz=arrivedHz;
		arb->resolvedHz=arrivedHz;
		arb->parentSource=arrivedParent;
		arb->stage="no-write-rejection";
		arb->detail="shared-parent-denied";
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=%d stage=no-write-rejection detail=shared-parent-denied m=%s req=%llu..%llu eff=%llu..%llu par=%s tok=%u act=%u st=0\n",
		 resource,consumer,kIOReturnNotPermitted,rateModeName(constraint->mode),
		 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
		 (unsigned long long)oldEffMin,(unsigned long long)oldEffMax,
		 clockSourceName(targetParent),reqToken,oldHolders);
		return kIOReturnNotPermitted;
	}
	/* Phase 3: delegate hardware change (when required) to verified setRate. */
	uint64_t resolvedHz=arrivedHz;
	uint32_t resolvedParent=arrivedParent;
	uint32_t stores=0, polls=0;
	bool changed=false;
	const char *okDetail="rate-satisfied";
	if (needHwChange) {
		uint64_t targets[2]={0,0};
		unsigned nTargets=0;
		if (!needRateMove) {
			targets[0]=arrivedHz;
			nTargets=1;
		} else if (candMin==candMax) {
			targets[0]=candMin;
			nTargets=1;
		} else if (arrivedHz<candMin) {
			targets[0]=candMin;
			targets[1]=candMax;
			nTargets=2;
		} else {
			targets[0]=candMax;
			targets[1]=candMin;
			nTargets=2;
		}
		IOQcomClockRate rate;
		memset(&rate,0,sizeof rate);
		IOReturn hwResult=kIOReturnUnsupported;
		for (unsigned t=0;t<nTargets;t++) {
			memset(&rate,0,sizeof rate);
			rate.parentSource=targetParent;
			hwResult=setClockRateInternal(controllerID,localID,generation,consumer,
			 "arb-set",targets[t],&rate,false);
			stores+=rate.stores;
			polls+=rate.polls;
			if (hwResult==kIOReturnSuccess) break;
			if (hwResult!=kIOReturnUnsupported||rate.stores!=0) break;
		}
		if (hwResult!=kIOReturnSuccess) {
			const char *failStage=(stores==0)?"no-write-rejection":"arbitration";
			const char *failDetail=rate.detail?rate.detail:"rate-failed";
			arb->token=reqToken;
			arb->activeHolders=oldHolders;
			arb->effectiveMinHz=oldEffMin;
			arb->effectiveMaxHz=oldEffMax;
			arb->arrivedHz=arrivedHz;
			arb->resolvedHz=rate.toHz?rate.toHz:arrivedHz;
			arb->parentSource=arrivedParent;
			arb->stores=stores;
			arb->polls=polls;
			arb->changed=false;
			arb->applied=false;
			arb->stage=failStage;
			arb->detail=failDetail;
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=%d stage=%s detail=%s m=%s req=%llu..%llu eff=%llu..%llu par=%s tok=%u act=%u st=%u\n",
			 resource,consumer,hwResult,failStage,failDetail,rateModeName(constraint->mode),
			 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
			 (unsigned long long)oldEffMin,(unsigned long long)oldEffMax,
			 clockSourceName(targetParent),reqToken,oldHolders,stores);
			return hwResult;
		}
		if (rate.toHz<candMin||rate.toHz>candMax) {
			arb->token=reqToken;
			arb->activeHolders=oldHolders;
			arb->effectiveMinHz=oldEffMin;
			arb->effectiveMaxHz=oldEffMax;
			arb->arrivedHz=arrivedHz;
			arb->resolvedHz=rate.toHz;
			arb->parentSource=rate.parentSource;
			arb->stores=stores;
			arb->polls=polls;
			arb->stage="arbitration";
			arb->detail="rate-out-of-bounds";
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=%d stage=arbitration detail=rate-out-of-bounds m=%s req=%llu..%llu eff=%llu..%llu par=%s tok=%u act=%u st=%u\n",
			 resource,consumer,kIOReturnIOError,rateModeName(constraint->mode),
			 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
			 (unsigned long long)oldEffMin,(unsigned long long)oldEffMax,
			 clockSourceName(rate.parentSource),reqToken,oldHolders,stores);
			return kIOReturnIOError;
		}
		resolvedHz=rate.toHz;
		resolvedParent=rate.parentSource;
		changed=rate.changed;
		okDetail=changed?"rate-applied":"rate-satisfied";
	}
	/* Phase 4: commit constraint under fLock after re-verifying generation. */
	uint32_t issued=reqToken;
	uint32_t activeHolders=0;
	uint64_t effMin=0, effMax=0;
	IOReturn commitResult=kIOReturnSuccess;
	const char *commitStage="arbitration", *commitDetail=okDetail;
	IOLockLock(fLock);
	if (!fReady||fStopping||!fSlots[controllerID].active||
	 fSlots[controllerID].generation!=generation) {
		commitResult=kIOReturnNotReady;
		commitStage="constraints";
		commitDetail="controller-absent";
	} else {
		RateConstraintEntry *entry=rateEntry(controllerID,localID,generation,true);
		if (!entry) {
			commitResult=kIOReturnNoResources;
			commitStage="constraints";
			commitDetail="table-full";
		} else {
			if (entry->generation!=generation) {
				memset(entry,0,sizeof *entry);
				entry->controller=controllerID;
				entry->localID=localID;
				entry->generation=generation;
				entry->active=true;
			}
			unsigned slot=kIOQcomRateHolders;
			if (reqToken) {
				for (unsigned s=0;s<kIOQcomRateHolders;s++) {
					if (entry->slots[s].token==reqToken) { slot=s; break; }
				}
				if (slot>=kIOQcomRateHolders) {
					commitResult=kIOReturnNotFound;
					commitStage="constraints";
					commitDetail="unknown-token";
				}
			} else {
				for (unsigned s=0;s<kIOQcomRateHolders;s++) {
					if (!entry->slots[s].token) { slot=s; break; }
				}
				if (slot>=kIOQcomRateHolders) {
					commitResult=kIOReturnNoResources;
					commitStage="constraints";
					commitDetail="holders-full";
				} else {
					issued=fNextRateToken++;
					if (fNextRateToken==0) fNextRateToken=1;
					while (issued==0||rateToken(issued,NULL)) {
						issued=fNextRateToken++;
						if (fNextRateToken==0) fNextRateToken=1;
					}
					entry->holders++;
				}
			}
			if (commitResult==kIOReturnSuccess) {
				entry->slots[slot].token=issued;
				entry->slots[slot].mode=constraint->mode;
				entry->slots[slot].minHz=constraint->minHz;
				entry->slots[slot].maxHz=constraint->maxHz;
				entry->slots[slot].parentSource=constraint->parentSource;
				entry->slots[slot].allowParentChange=constraint->allowParentChange;
				entry->activeParent=resolvedParent;
				entry->currentHz=resolvedHz;
				entry->parentCount=0;
				for (unsigned p=0;p<info.possibleCount&&p<kIOQcomMaxParents;p++) {
					if (info.possible[p].source!=kIOQcomSourceLocal) continue;
					entry->parentController[entry->parentCount]=info.possible[p].controller;
					entry->parentLocalID[entry->parentCount]=info.possible[p].localID;
					entry->parentCount++;
				}
				activeHolders=entry->holders;
				rateEntryBounds(entry,&effMin,&effMax);
			}
		}
	}
	IOLockUnlock(fLock);
	if (commitResult!=kIOReturnSuccess) {
		arb->token=reqToken;
		arb->activeHolders=oldHolders;
		arb->effectiveMinHz=oldEffMin;
		arb->effectiveMaxHz=oldEffMax;
		arb->arrivedHz=arrivedHz;
		arb->resolvedHz=resolvedHz;
		arb->parentSource=resolvedParent;
		arb->stores=stores;
		arb->polls=polls;
		arb->stage=commitStage;
		arb->detail=commitDetail;
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=%d stage=%s detail=%s m=%s req=%llu..%llu eff=%llu..%llu par=%s tok=%u act=%u st=%u\n",
		 resource,consumer,commitResult,commitStage,commitDetail,rateModeName(constraint->mode),
		 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
		 (unsigned long long)oldEffMin,(unsigned long long)oldEffMax,
		 clockSourceName(resolvedParent),reqToken,oldHolders,stores);
		return commitResult;
	}
	*token=issued;
	arb->token=issued;
	arb->activeHolders=activeHolders;
	arb->effectiveMinHz=effMin;
	arb->effectiveMaxHz=effMax;
	arb->arrivedHz=arrivedHz;
	arb->resolvedHz=resolvedHz;
	arb->parentSource=resolvedParent;
	arb->stores=stores;
	arb->polls=polls;
	arb->changed=changed;
	arb->applied=true;
	arb->stage="arbitration";
	arb->detail=okDetail;
	if (log) SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-req result=0 stage=arbitration detail=%s m=%s req=%llu..%llu eff=%llu..%llu from=%llu to=%llu par=%s tok=%u act=%u st=%u p=%u\n",
	 resource,consumer,okDetail,rateModeName(constraint->mode),
	 (unsigned long long)constraint->minHz,(unsigned long long)constraint->maxHz,
	 (unsigned long long)effMin,(unsigned long long)effMax,
	 (unsigned long long)arrivedHz,(unsigned long long)resolvedHz,
	 clockSourceName(resolvedParent),issued,activeHolders,stores,polls);
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::releaseRateConstraintInternal(uint32_t token,
 const char *consumer,IOQcomRateArbitration *arb,bool log)
{
	if (arb) {
		memset(arb,0,sizeof *arb);
		arb->stage="constraints";
		arb->detail="unknown-token";
	}
	if (!consumer||!consumer[0]) consumer="unknown";
	if (!token||!arb) return kIOReturnBadArgument;
	if (!fLock) {
		arb->detail="controller-absent";
		return kIOReturnNotReady;
	}
	uint32_t controllerID=0, localID=0, activeHolders=0, activeParent=kIOQcomSourceNone;
	uint64_t effMin=0, effMax=0, currentHz=0;
	bool found=false;
	unsigned slot=kIOQcomRateHolders;
	IOLockLock(fLock);
	RateConstraintEntry *entry=rateToken(token,&slot);
	if (entry&&slot<kIOQcomRateHolders) {
		controllerID=entry->controller;
		localID=entry->localID;
		memset(&entry->slots[slot],0,sizeof entry->slots[slot]);
		if (entry->holders) entry->holders--;
		activeHolders=entry->holders;
		activeParent=entry->activeParent;
		currentHz=entry->currentHz;
		if (entry->holders) {
			rateEntryBounds(entry,&effMin,&effMax);
		} else {
			memset(entry,0,sizeof *entry);
			activeParent=kIOQcomSourceNone;
		}
		found=true;
	}
	IOLockUnlock(fLock);
	if (!found) {
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=cc0:0x0 consumer=%s phase=arb-rel result=%d stage=constraints detail=unknown-token tok=%u act=0 st=0\n",
		 consumer,kIOReturnNotFound,token);
		return kIOReturnNotFound;
	}
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	arb->token=0;
	arb->activeHolders=activeHolders;
	arb->effectiveMinHz=effMin;
	arb->effectiveMaxHz=effMax;
	arb->arrivedHz=currentHz;
	arb->resolvedHz=currentHz;
	arb->parentSource=activeParent;
	arb->stores=0;
	arb->polls=0;
	arb->changed=false;
	arb->applied=true;
	arb->stage="arbitration";
	arb->detail="constraint-released";
	if (log) SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=arb-rel result=0 stage=arbitration detail=constraint-released tok=%u act=%u eff=%llu..%llu st=0\n",
	 resource,consumer,token,activeHolders,(unsigned long long)effMin,
	 (unsigned long long)effMax);
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::requestRateConstraint(uint32_t controller,
 uint32_t localID,const char *consumer,uint32_t *token,
 const IOQcomRateConstraint *constraint,IOQcomRateArbitration *arb)
{
	return requestRateConstraintInternal(controller,localID,consumer,token,
	 constraint,arb,true);
}

IOReturn IOQcomClockProvider::releaseRateConstraint(uint32_t token,
 const char *consumer,IOQcomRateArbitration *arb)
{
	return releaseRateConstraintInternal(token,consumer,arb,true);
}

IOReturn IOQcomClockProvider::inspectRateConstraints(uint32_t controllerID,
 uint32_t localID,IOQcomRateArbitration *arb)
{
	if (!arb||controllerID==0||controllerID>=kIOQcomCCMax||localID==0)
		return kIOReturnBadArgument;
	memset(arb,0,sizeof *arb);
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	RateConstraintEntry *entry=rateEntry(controllerID,localID,0,false);
	if (entry&&entry->holders) {
		arb->activeHolders=entry->holders;
		rateEntryBounds(entry,&arb->effectiveMinHz,&arb->effectiveMaxHz);
		arb->arrivedHz=entry->currentHz;
		arb->resolvedHz=entry->currentHz;
		arb->parentSource=entry->activeParent;
		arb->applied=true;
		arb->stage="arbitration";
		arb->detail="active";
	} else {
		arb->stage="arbitration";
		arb->detail="empty";
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

/* C5-10 diagnostics. Discovers the first verified setRate clock across
 * registered non-diagnostic controllers (no hardwired ID), then runs two
 * diagnostic consumers (arb-a, arb-b) through:
 *   1) satisfiable range by arb-a (zero stores)
 *   2) disjoint min/max range by arb-b -> zero-write range-conflict
 *   3) conflicting exact rate by arb-b -> zero-write exact-conflict
 *   4) unauthorized alternate parent by arb-b -> zero-write shared-parent-denied
 *   5) compatible overlapping range by arb-b -> accepted, active=2, zero stores
 *   6) arb-a withdraws -> remaining range widens
 *   7) arb-b updates to exact halfHz -> real HW divider move (2 stores)
 *   8) arb-b withdraws -> active=0
 *   9) arb-a restores exact baseHz -> real HW restore (2 stores)
 *  10) arb-a withdraws -> active=0 */
unsigned IOQcomClockProvider::diagnoseRateArbitration(IOService *consumer,
 uint64_t *totalStores)
{
	if (totalStores) *totalStores=0;
	if (!consumer) return 0;
	uint32_t sampleCC=0, sampleID=0;
	for (uint32_t id=1;id<kIOQcomCCMax&&!sampleCC;id++) {
		if (id==kIOQcomCCDiagnostic) continue;
		for (uint32_t localID=1;localID<=kIOQcomProbeLocalMax;localID++) {
			IOQcomClockController *owner=NULL;
			if (retainController(id,0,&owner,NULL)!=kIOReturnSuccess) break;
			IOQcomClockInfo info;
			memset(&info,0,sizeof info);
			bool ok=owner->copyClockInfo(localID,&info)==kIOReturnSuccess&&
			 (info.capabilities&kIOQcomCapSetRate)&&!info.pinned&&!info.sharedWith;
			owner->release();
			if (ok) { sampleCC=id; sampleID=localID; break; }
		}
	}
	const char *consumerName=clockConsumerName(consumer);
	unsigned samples=sampleCC?1:0;
	unsigned requests=0, refusals=0, applied=0, restored=0, releases=0, active=0;
	uint64_t stores=0, polls=0;
	if (sampleCC) {
		IOQcomClockState state;
		memset(&state,0,sizeof state);
		IOQcomClockController *owner=NULL;
		IOReturn queried=kIOReturnNotReady;
		if (retainController(sampleCC,0,&owner,NULL)==kIOReturnSuccess) {
			queried=owner->copyClockState(sampleID,&state);
			owner->release();
		}
		if (queried==kIOReturnSuccess&&state.rateKnown&&state.configuredHz>=4) {
			const uint64_t baseHz=state.configuredHz;
			const uint64_t halfHz=baseHz/2;
			const uint64_t quarterHz=baseHz/4;
			const uint64_t threeQuarterHz=(baseHz*3)/4;
			const uint32_t baseParent=state.selected.source;
			const uint32_t altParent=(baseParent==kIOQcomSourceGPLL0Main)
			 ?kIOQcomSourceXO:kIOQcomSourceGPLL0Main;
			uint32_t tokA=0, tokB=0;
			IOQcomRateConstraint c;
			IOQcomRateArbitration arb;
			/* 1. arb-a holds [3/4, 1] of baseHz (satisfied at baseHz, 0 stores) */
			memset(&c,0,sizeof c);
			c.mode=kIOQcomRateConstraintRange;
			c.minHz=threeQuarterHz;
			c.maxHz=baseHz;
			c.parentSource=baseParent;
			c.allowParentChange=false;
			requests++;
			if (requestRateConstraintInternal(sampleCC,sampleID,"arb-a",&tokA,&c,&arb,true)!=kIOReturnSuccess)
				refusals++;
			stores+=arb.stores; polls+=arb.polls;
			/* 2. arb-b submits disjoint range [1/4, 1/2] -> range-conflict, 0 stores */
			memset(&c,0,sizeof c);
			c.mode=kIOQcomRateConstraintRange;
			c.minHz=quarterHz;
			c.maxHz=halfHz;
			c.parentSource=baseParent;
			c.allowParentChange=false;
			requests++;
			if (requestRateConstraintInternal(sampleCC,sampleID,"arb-b",&tokB,&c,&arb,true)!=kIOReturnSuccess)
				refusals++;
			stores+=arb.stores; polls+=arb.polls;
			/* 3. arb-b submits conflicting exact halfHz -> exact-conflict, 0 stores */
			memset(&c,0,sizeof c);
			c.mode=kIOQcomRateConstraintExact;
			c.minHz=halfHz;
			c.maxHz=halfHz;
			c.parentSource=baseParent;
			c.allowParentChange=false;
			requests++;
			if (requestRateConstraintInternal(sampleCC,sampleID,"arb-b",&tokB,&c,&arb,true)!=kIOReturnSuccess)
				refusals++;
			stores+=arb.stores; polls+=arb.polls;
			/* 4. arb-b asks unauthorized alternate parent -> shared-parent-denied, 0 stores */
			memset(&c,0,sizeof c);
			c.mode=kIOQcomRateConstraintRange;
			c.minHz=halfHz;
			c.maxHz=baseHz;
			c.parentSource=altParent;
			c.allowParentChange=false;
			requests++;
			if (requestRateConstraintInternal(sampleCC,sampleID,"arb-b",&tokB,&c,&arb,true)!=kIOReturnSuccess)
				refusals++;
			stores+=arb.stores; polls+=arb.polls;
			/* 5. arb-b submits compatible overlapping range [1/2, 1] -> active=2, 0 stores */
			memset(&c,0,sizeof c);
			c.mode=kIOQcomRateConstraintRange;
			c.minHz=halfHz;
			c.maxHz=baseHz;
			c.parentSource=baseParent;
			c.allowParentChange=false;
			requests++;
			if (requestRateConstraintInternal(sampleCC,sampleID,"arb-b",&tokB,&c,&arb,true)!=kIOReturnSuccess)
				refusals++;
			stores+=arb.stores; polls+=arb.polls;
			/* 6. arb-a withdraws its conflicting upper bound */
			if (tokA) {
				if (releaseRateConstraintInternal(tokA,"arb-a",&arb,true)==kIOReturnSuccess) {
					releases++;
					tokA=0;
				}
			}
			/* 7. arb-b updates to exact halfHz -> now satisfiable, moves HW divider */
			memset(&c,0,sizeof c);
			c.mode=kIOQcomRateConstraintExact;
			c.minHz=halfHz;
			c.maxHz=halfHz;
			c.parentSource=baseParent;
			c.allowParentChange=false;
			requests++;
			IOReturn moved=requestRateConstraintInternal(sampleCC,sampleID,"arb-b",&tokB,&c,&arb,true);
			if (moved!=kIOReturnSuccess) refusals++;
			else if (arb.changed) applied++;
			stores+=arb.stores; polls+=arb.polls;
			/* 8. arb-b withdraws before restoring arrival rate */
			if (tokB) {
				if (releaseRateConstraintInternal(tokB,"arb-b",&arb,true)==kIOReturnSuccess) {
					releases++;
					tokB=0;
				}
			}
			/* 9. arb-a restores exact baseHz -> moves HW divider back */
			memset(&c,0,sizeof c);
			c.mode=kIOQcomRateConstraintExact;
			c.minHz=baseHz;
			c.maxHz=baseHz;
			c.parentSource=baseParent;
			c.allowParentChange=false;
			requests++;
			IOReturn back=requestRateConstraintInternal(sampleCC,sampleID,"arb-a",&tokA,&c,&arb,true);
			if (back!=kIOReturnSuccess) refusals++;
			else if (arb.changed) { applied++; restored++; }
			stores+=arb.stores; polls+=arb.polls;
			/* 10. arb-a withdraws, leaving zero active constraints */
			if (tokA) {
				if (releaseRateConstraintInternal(tokA,"arb-a",&arb,true)==kIOReturnSuccess) {
					releases++;
					tokA=0;
				}
			}
			if (tokB) {
				if (releaseRateConstraintInternal(tokB,"arb-b",&arb,true)==kIOReturnSuccess) {
					releases++;
					tokB=0;
				}
			}
			IOQcomRateArbitration view;
			if (inspectRateConstraints(sampleCC,sampleID,&view)==kIOReturnSuccess)
				active=view.activeHolders;
		}
	}
	const char *detail;
	if (!samples) detail="no-sample";
	else if (refusals==3&&applied==2&&restored==1&&active==0) detail="arb-verified";
	else if (applied&&!restored) detail="restore-incomplete";
	else if (refusals&&!applied) detail="refusals-only";
	else detail="arb-incomplete";
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 consumer=%s phase=arb-done result=0 detail=%s samples=%u requests=%u refusals=%u applied=%u restored=%u releases=%u stores=%llu polls=%llu active=%u writes=%llu\n",
	 consumerName,detail,samples,requests,refusals,applied,restored,releases,
	 (unsigned long long)stores,(unsigned long long)polls,active,
	 (unsigned long long)registeredWrites());
	if (totalStores) *totalStores=stores;
	return applied;
}

/* --------------------------------- corner-coordinated scale-up, C5-11 */

bool IOQcomPowerCornerProvider::supportsLowerCorner(uint32_t) const { return false; }
IOReturn IOQcomPowerCornerProvider::lowerCorner(uint32_t,uint64_t *token)
{
	if (token) *token=0;
	return kIOReturnUnsupported;
}
IOReturn IOQcomPowerCornerProvider::retainSharedPeerCorner(uint32_t,uint64_t *token)
{
	if (token) *token=0;
	return kIOReturnUnsupported;
}

IOReturn IOQcomClockProvider::registerPowerProvider(IOQcomPowerCornerProvider *power)
{
	if (!power||!power->powerDomainID()) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOReturn result=kIOReturnSuccess;
	IOLockLock(fLock);
	if (!fReady||fStopping) result=kIOReturnNotReady;
	else if (fPowerProvider) result=kIOReturnBusy;
	else {
		power->retain();
		fPowerProvider=power;
	}
	IOLockUnlock(fLock);
	return result;
}

IOReturn IOQcomClockProvider::withdrawPowerProvider(IOQcomPowerCornerProvider *power)
{
	if (!power) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOQcomPowerCornerProvider *victim=NULL;
	IOLockLock(fLock);
	if (fPowerProvider==power) {
		victim=fPowerProvider;
		fPowerProvider=NULL;
	}
	IOLockUnlock(fLock);
	if (!victim) return kIOReturnNotFound;
	victim->release();
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::retainPowerProvider(IOQcomPowerCornerProvider **out)
{
	if (out) *out=NULL;
	if (!out||!fLock) return kIOReturnNotReady;
	IOQcomPowerCornerProvider *held=NULL;
	IOLockLock(fLock);
	if (fReady&&!fStopping&&fPowerProvider) {
		fPowerProvider->retain();
		held=fPowerProvider;
	}
	IOLockUnlock(fLock);
	if (!held) return kIOReturnUnsupported;
	*out=held;
	return kIOReturnSuccess;
}

/* Map a target frequency through the clock's declared cornerMaxHz[] ceilings:
 * index 0 -> MinSVS, 1 -> LowSVS, 2 -> SVS. Returns 0 if no table exists or
 * hz exceeds every declared ceiling. */
uint32_t IOQcomClockProvider::requiredCornerForRate(const IOQcomClockInfo *info,
 uint64_t hz)
{
	if (!info||!hz) return kIOQcomCornerOff;
	for (unsigned i=0;i<kIOQcomCornerCount;i++) {
		if (!info->cornerMaxHz[i]) continue;
		if (hz<=info->cornerMaxHz[i]) return (uint32_t)(kIOQcomCornerMinSVS+i);
	}
	return kIOQcomCornerOff;
}

/* C5-11 phase 1 (power-request): validate upward-only corner-crossing request,
 * verify power provider capability, and submit an asynchronous power-corner
 * raise WITHOUT holding fLock across providers. Performs zero clock writes. */
IOReturn IOQcomClockProvider::beginScaledRateUp(uint32_t controllerID,
 uint32_t localID,const char *consumer,uint64_t targetHz,uint32_t parentSource,
 IOQcomRateScaleOp *op)
{
	if (op) {
		memset(op,0,sizeof *op);
		op->state=kIOQcomScaleFailed;
		op->stage="power-request";
		op->detail="invalid-argument";
	}
	if (!consumer||!consumer[0]) consumer="unknown";
	if (!op||controllerID==0||controllerID>=kIOQcomCCMax||localID==0||!targetHz)
		return kIOReturnBadArgument;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	op->controller=controllerID;
	op->localID=localID;
	op->toHz=targetHz;
	op->parentSource=parentSource;
	IOQcomClockController *controller=NULL;
	IOReturn result=retainController(controllerID,0,&controller,NULL);
	if (result!=kIOReturnSuccess) {
		op->detail="controller-absent";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=%d stage=power-request detail=controller-absent from=0 to=%llu st=0\n",
		 resource,consumer,kIOReturnNotReady,(unsigned long long)targetHz);
		return kIOReturnNotReady;
	}
	IOQcomClockInfo info;
	memset(&info,0,sizeof info);
	result=controller->copyClockInfo(localID,&info);
	if (result!=kIOReturnSuccess||!clockDescriptorValid(&info)||
	 info.controller!=controllerID||info.localID!=localID) {
		controller->release();
		op->detail="descriptor-absent";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=%d stage=power-request detail=descriptor-absent from=0 to=%llu st=0\n",
		 resource,consumer,kIOReturnNotReady,(unsigned long long)targetHz);
		return kIOReturnNotReady;
	}
	if (!(info.capabilities&kIOQcomCapSetRate)||info.pinned||info.sharedWith) {
		controller->release();
		IOReturn rc=!(info.capabilities&kIOQcomCapSetRate)?kIOReturnUnsupported:kIOReturnNotPermitted;
		const char *det=!(info.capabilities&kIOQcomCapSetRate)?"capability-absent":
		 (info.pinned?"pinned-clock":"shared-clock");
		op->detail=det;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=%d stage=power-request detail=%s from=0 to=%llu st=0\n",
		 resource,consumer,rc,det,(unsigned long long)targetHz);
		return rc;
	}
	bool hasCornerTable=false;
	for (unsigned i=0;i<kIOQcomCornerCount;i++)
		if (info.cornerMaxHz[i]) hasCornerTable=true;
	if (!info.domain||!hasCornerTable) {
		controller->release();
		op->detail=info.domain?"corner-table-absent":"domain-absent";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=%d stage=power-request detail=%s from=0 to=%llu st=0\n",
		 resource,consumer,kIOReturnUnsupported,op->detail,(unsigned long long)targetHz);
		return kIOReturnUnsupported;
	}
	op->domain=info.domain;
	IOQcomClockState state;
	memset(&state,0,sizeof state);
	result=controller->copyClockState(localID,&state);
	controller->release();
	if (result!=kIOReturnSuccess||!state.rateKnown||!state.configuredHz) {
		op->detail="origin-rate-unknown";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=%d stage=power-request detail=origin-rate-unknown from=0 to=%llu st=0\n",
		 resource,consumer,kIOReturnUnsupported,(unsigned long long)targetHz);
		return kIOReturnUnsupported;
	}
	op->fromHz=state.configuredHz;
	op->resolvedHz=state.configuredHz;
	if (!op->parentSource) op->parentSource=state.selected.source;
	/* C5-11 is strictly upward-only; lowering belongs to C5-12. */
	if (targetHz<=state.configuredHz) {
		op->detail="not-upward";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=%d stage=power-request detail=not-upward from=%llu to=%llu st=0\n",
		 resource,consumer,kIOReturnBadArgument,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz);
		return kIOReturnBadArgument;
	}
	uint32_t fromCorner=requiredCornerForRate(&info,state.configuredHz);
	uint32_t toCorner=requiredCornerForRate(&info,targetHz);
	op->fromCorner=fromCorner;
	op->toCorner=toCorner;
	if (!toCorner) {
		op->detail="rate-above-table";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=%d stage=power-request detail=rate-above-table from=%llu to=%llu st=0\n",
		 resource,consumer,kIOReturnUnsupported,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz);
		return kIOReturnUnsupported;
	}
	if (toCorner<=fromCorner) {
		op->detail="no-corner-raise";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=%d stage=power-request detail=no-corner-raise from=%llu to=%llu st=0\n",
		 resource,consumer,kIOReturnBadArgument,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz);
		return kIOReturnBadArgument;
	}
	/* Retain power provider without holding fLock across any power calls. */
	IOQcomPowerCornerProvider *power=NULL;
	if (retainPowerProvider(&power)!=kIOReturnSuccess||!power||
	 power->powerDomainID()!=info.domain) {
		OSSafeReleaseNULL(power);
		op->detail="power-provider-absent";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=%d stage=power-request detail=power-provider-absent from=%llu to=%llu st=0\n",
		 resource,consumer,kIOReturnUnsupported,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz);
		return kIOReturnUnsupported;
	}
	if (!power->supportsCorner(toCorner)) {
		power->release();
		op->detail="corner-unsupported";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=%d stage=power-request detail=corner-unsupported from=%llu to=%llu st=0\n",
		 resource,consumer,kIOReturnUnsupported,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz);
		return kIOReturnUnsupported;
	}
	uint64_t ptok=0;
	IOReturn submitted=power->requestCorner(toCorner,&ptok);
	power->release();
	if (submitted!=kIOReturnSuccess||!ptok) {
		op->detail="power-request-failed";
		IOReturn rc=(submitted!=kIOReturnSuccess)?submitted:kIOReturnIOError;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=%d stage=power-request detail=power-request-failed from=%llu to=%llu st=0\n",
		 resource,consumer,rc,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz);
		return rc;
	}
	op->powerToken=ptok;
	op->powerRequested=true;
	op->state=kIOQcomScaleWaitingPower;
	op->stage="power-wait";
	op->detail="power-pending";
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-req result=0 stage=power-request domain=%s corner=%s->%s ptok=%llu from=%llu to=%llu\n",
	 resource,consumer,domainSupplyName(info.domain),cornerLevelName(fromCorner),
	 cornerLevelName(toCorner),(unsigned long long)ptok,
	 (unsigned long long)op->fromHz,(unsigned long long)targetHz);
	return kIOReturnSuccess;
}

/* C5-11 phase 2 & 3 (power-wait -> clock-apply): polls the asynchronous power
 * token without holding fLock. Only after real power confirmation does it
 * invoke C5-10/C5-04 to raise the clock. If clock-apply fails, the raised
 * power vote is intentionally kept (never lowered into an uncertain state). */
IOReturn IOQcomClockProvider::advanceScaledRateUp(const char *consumer,
 IOQcomRateScaleOp *op)
{
	if (!op||op->state!=kIOQcomScaleWaitingPower||!op->powerToken)
		return kIOReturnBadArgument;
	if (!consumer||!consumer[0]) consumer="unknown";
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,op->controller,op->localID);
	IOQcomPowerCornerProvider *power=NULL;
	if (retainPowerProvider(&power)!=kIOReturnSuccess||!power) {
		op->state=kIOQcomScaleFailed;
		op->stage="power-wait";
		op->detail="power-provider-withdrawn";
		op->powerUncertain=true;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-ack result=%d stage=power-wait detail=power-provider-withdrawn domain=%s corner=%s ptok=%llu unc=1 st=0\n",
		 resource,consumer,kIOReturnNotReady,domainSupplyName(op->domain),
		 cornerLevelName(op->toCorner),(unsigned long long)op->powerToken);
		return kIOReturnNotReady;
	}
	IOQcomPowerCornerStatus pst;
	memset(&pst,0,sizeof pst);
	op->powerPolls++;
	IOReturn polled=power->copyCornerStatus(op->powerToken,&pst);
	power->release();
	if (polled!=kIOReturnSuccess) {
		op->state=kIOQcomScaleFailed;
		op->stage="power-wait";
		op->detail="power-status-failed";
		op->powerUncertain=true;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-ack result=%d stage=power-wait detail=power-status-failed domain=%s corner=%s ptok=%llu unc=1 st=0\n",
		 resource,consumer,polled,domainSupplyName(op->domain),
		 cornerLevelName(op->toCorner),(unsigned long long)op->powerToken);
		return polled;
	}
	if (pst.state==kIOQcomPowerPending&&!pst.uncertain) {
		op->stage="power-wait";
		op->detail="power-pending";
		return kIOReturnNotReady;
	}
	if (pst.uncertain||pst.state==kIOQcomPowerUncertain) {
		op->state=kIOQcomScaleFailed;
		op->stage="power-wait";
		op->detail="power-uncertain";
		op->powerUncertain=true;
		IOReturn rc=(pst.result!=kIOReturnSuccess)?pst.result:kIOReturnIOError;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-ack result=%d stage=power-wait detail=power-uncertain domain=%s corner=%s ptok=%llu unc=1 st=0\n",
		 resource,consumer,rc,domainSupplyName(op->domain),
		 cornerLevelName(op->toCorner),(unsigned long long)op->powerToken);
		return rc;
	}
	if (pst.state!=kIOQcomPowerComplete||!pst.confirmed||pst.result!=kIOReturnSuccess) {
		op->state=kIOQcomScaleFailed;
		op->stage="power-wait";
		op->detail="power-failed";
		IOReturn rc=(pst.result!=kIOReturnSuccess)?pst.result:kIOReturnIOError;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-ack result=%d stage=power-wait detail=power-failed domain=%s corner=%s ptok=%llu unc=0 st=0\n",
		 resource,consumer,rc,domainSupplyName(op->domain),
		 cornerLevelName(op->toCorner),(unsigned long long)op->powerToken);
		return rc;
	}
	/* Power completion confirmed: emit power-ack BEFORE any clock write! */
	op->powerConfirmed=true;
	op->powerHeld=true;
	op->appliedLevel=pst.appliedLevel;
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-ack result=0 stage=power-wait domain=%s corner=%s ptok=%llu level=%u polls=%u\n",
	 resource,consumer,domainSupplyName(op->domain),cornerLevelName(op->toCorner),
	 (unsigned long long)op->powerToken,op->appliedLevel,op->powerPolls);
	/* Phase 3 (clock-apply): raise clock rate via C5-10 arbitration contract. */
	IOQcomRateConstraint exact;
	memset(&exact,0,sizeof exact);
	exact.mode=kIOQcomRateConstraintExact;
	exact.minHz=op->toHz;
	exact.maxHz=op->toHz;
	exact.parentSource=op->parentSource;
	exact.allowParentChange=false;
	IOQcomRateArbitration arb;
	memset(&arb,0,sizeof arb);
	uint32_t rtok=op->rateToken;
	IOReturn applied=requestRateConstraintInternal(op->controller,op->localID,
	 consumer,&rtok,&exact,&arb,false);
	op->stores+=arb.stores;
	op->polls+=arb.polls;
	op->resolvedHz=arb.resolvedHz?arb.resolvedHz:op->fromHz;
	if (applied!=kIOReturnSuccess||!arb.applied||arb.resolvedHz!=op->toHz) {
		/* C5-11 invariant: clock-apply failed after power was confirmed. NEVER
		 * lower the power corner automatically; keep powerHeld=true and report. */
		op->state=kIOQcomScaleFailed;
		op->stage="clock-apply";
		op->detail=arb.detail?arb.detail:"clock-apply-failed";
		IOReturn rc=(applied!=kIOReturnSuccess)?applied:kIOReturnIOError;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-apply result=%d stage=clock-apply detail=%s ptok=%llu from=%llu to=%llu st=%u power-held=1\n",
		 resource,consumer,rc,op->detail,(unsigned long long)op->powerToken,
		 (unsigned long long)op->fromHz,(unsigned long long)op->toHz,op->stores);
		return rc;
	}
	op->rateToken=rtok;
	op->clockApplied=true;
	op->state=kIOQcomScaleComplete;
	op->stage="clock-apply";
	op->detail="scale-applied";
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-apply result=0 stage=clock-apply detail=scale-applied ptok=%llu rtok=%u from=%llu to=%llu st=%u p=%u power-held=1\n",
	 resource,consumer,(unsigned long long)op->powerToken,op->rateToken,
	 (unsigned long long)op->fromHz,(unsigned long long)op->resolvedHz,
	 op->stores,op->polls);
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::scaleRateUp(uint32_t controllerID,uint32_t localID,
 const char *consumer,uint64_t targetHz,uint32_t parentSource,unsigned maxWaitMs,
 IOQcomRateScaleOp *op)
{
	IOReturn rc=beginScaledRateUp(controllerID,localID,consumer,targetHz,
	 parentSource,op);
	if (rc!=kIOReturnSuccess) return rc;
	if (!maxWaitMs) maxWaitMs=1;
	for (unsigned i=0;i<maxWaitMs;i++) {
		rc=advanceScaledRateUp(consumer,op);
		if (op->state!=kIOQcomScaleWaitingPower) return rc;
		if (i+1<maxWaitMs) IOSleep(1);
	}
	/* Wait budget exhausted while power is still pending: mark uncertain,
	 * perform zero clock writes, and never lower power. */
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	op->state=kIOQcomScaleFailed;
	op->stage="power-wait";
	op->detail="power-timeout";
	op->powerUncertain=true;
	SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-power-ack result=%d stage=power-wait detail=power-timeout domain=%s corner=%s ptok=%llu unc=1 st=0\n",
	 resource,consumer?consumer:"unknown",kIOReturnTimeout,
	 domainSupplyName(op->domain),cornerLevelName(op->toCorner),
	 (unsigned long long)op->powerToken);
	return kIOReturnTimeout;
}

/* C5-11 diagnostics. Discovers the first setRate clock with a declared
 * rate-to-corner table (cc1:0x5 gcc_pdm2_clk_src on SM8150: MIN_SVS 9.6 MHz ->
 * LOW_SVS 19.2 MHz). If no power provider is registered, reports
 * power-provider-absent with zero stores. Otherwise prepares the low point
 * (9.6 MHz) via C5-10 and executes one coordinated upward transition:
 *   ARC LowSVS request -> ARC ACTIVE ACK -> scale-power-ack -> clock 19.2 MHz.
 * Releases the clock constraint afterward while keeping the CX power vote held
 * (lowering power belongs to C5-12). */
unsigned IOQcomClockProvider::diagnoseRateScaleUp(IOService *consumer,
 uint64_t *totalStores)
{
	if (totalStores) *totalStores=0;
	if (!consumer) return 0;
	uint32_t sampleCC=0, sampleID=0;
	IOQcomClockInfo sampleInfo;
	memset(&sampleInfo,0,sizeof sampleInfo);
	for (uint32_t id=1;id<kIOQcomCCMax&&!sampleCC;id++) {
		if (id==kIOQcomCCDiagnostic) continue;
		for (uint32_t localID=1;localID<=kIOQcomProbeLocalMax;localID++) {
			IOQcomClockController *owner=NULL;
			if (retainController(id,0,&owner,NULL)!=kIOReturnSuccess) break;
			IOQcomClockInfo info;
			memset(&info,0,sizeof info);
			bool ok=owner->copyClockInfo(localID,&info)==kIOReturnSuccess&&
			 (info.capabilities&kIOQcomCapSetRate)&&!info.pinned&&!info.sharedWith&&
			 info.domain!=0&&info.cornerMaxHz[0]>0&&
			 info.cornerMaxHz[1]>info.cornerMaxHz[0];
			owner->release();
			if (ok) { sampleCC=id; sampleID=localID; sampleInfo=info; break; }
		}
	}
	const char *consumerName=clockConsumerName(consumer);
	unsigned samples=sampleCC?1:0;
	uint64_t stores=0, polls=0, ptok=0, fromHz=0, toHz=0;
	uint32_t fromCorner=kIOQcomCornerOff, toCorner=kIOQcomCornerOff, level=0;
	bool powerHeld=false;
	unsigned scaled=0;
	const char *detail=samples?"scale-failed":"no-sample";
	if (sampleCC) {
		IOQcomPowerCornerProvider *power=NULL;
		if (retainPowerProvider(&power)!=kIOReturnSuccess||!power||
		 power->powerDomainID()!=sampleInfo.domain) {
			OSSafeReleaseNULL(power);
			detail="power-provider-absent";
		} else {
			power->release();
			IOQcomClockState state;
			memset(&state,0,sizeof state);
			IOQcomClockController *owner=NULL;
			IOReturn queried=kIOReturnNotReady;
			if (retainController(sampleCC,0,&owner,NULL)==kIOReturnSuccess) {
				queried=owner->copyClockState(sampleID,&state);
				owner->release();
			}
			if (queried==kIOReturnSuccess&&state.rateKnown&&state.configuredHz) {
				const uint64_t lowHz=sampleInfo.cornerMaxHz[0];
				const uint64_t highHz=sampleInfo.cornerMaxHz[1];
				const uint32_t baseParent=state.selected.source;
				/* Move to low point (9.6 MHz, VDD_MIN) if arriving above it so
				 * C5-11 performs a genuine upward corner+rate transition. */
				bool atLow=(state.configuredHz==lowHz);
				if (!atLow) {
					IOQcomRateConstraint prep;
					memset(&prep,0,sizeof prep);
					prep.mode=kIOQcomRateConstraintExact;
					prep.minHz=lowHz;
					prep.maxHz=lowHz;
					prep.parentSource=baseParent;
					IOQcomRateArbitration prepArb, relArb;
					uint32_t prepTok=0;
					if (requestRateConstraintInternal(sampleCC,sampleID,"scale-prep",
					 &prepTok,&prep,&prepArb,false)==kIOReturnSuccess) {
						stores+=prepArb.stores;
						polls+=prepArb.polls;
						atLow=(prepArb.resolvedHz==lowHz);
						if (prepTok) (void)releaseRateConstraintInternal(prepTok,"scale-prep",&relArb,false);
					}
				}
				if (atLow) {
					IOQcomRateScaleOp op;
					IOReturn rc=scaleRateUp(sampleCC,sampleID,"scale-up",highHz,
					 baseParent,500,&op);
					stores+=op.stores;
					polls+=op.polls;
					ptok=op.powerToken;
					fromCorner=op.fromCorner;
					toCorner=op.toCorner;
					level=op.appliedLevel;
					fromHz=op.fromHz;
					toHz=op.resolvedHz;
					powerHeld=op.powerHeld;
					if (op.rateToken) {
						IOQcomRateArbitration relArb;
						(void)releaseRateConstraintInternal(op.rateToken,"scale-up",&relArb,false);
					}
					if (rc==kIOReturnSuccess&&op.clockApplied&&op.powerConfirmed) {
						scaled=1;
						detail="scale-verified";
					} else {
						detail=op.detail?op.detail:"scale-failed";
					}
				}
			}
		}
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 consumer=%s phase=scale-done result=0 detail=%s samples=%u ptok=%llu corner=%s->%s level=%u from=%llu to=%llu stores=%llu polls=%llu power-held=%u writes=%llu\n",
	 consumerName,detail,samples,(unsigned long long)ptok,
	 cornerLevelName(fromCorner),cornerLevelName(toCorner),level,
	 (unsigned long long)fromHz,(unsigned long long)toHz,
	 (unsigned long long)stores,(unsigned long long)polls,powerHeld?1u:0u,
	 (unsigned long long)registeredWrites());
	if (totalStores) *totalStores=stores;
	return scaled;
}

/* -------------------------------- corner-coordinated scale-down, C5-12 */

/* Check whether any OTHER active clock rate constraint in the same power domain
 * still requires a corner above the caller's target. Snapshots under fLock and
 * queries controller descriptors strictly OUTSIDE fLock (no cross-provider lock). */
uint32_t IOQcomClockProvider::sharedDomainRequiredCorner(uint32_t domain,
 uint32_t excludeController,uint32_t excludeLocalID,uint32_t excludeRateToken)
{
	if (!domain||!fLock) return kIOQcomCornerOff;
	struct PeerSnap { uint32_t controller, localID; uint64_t hz; };
	PeerSnap snaps[kIOQcomRateEntries];
	unsigned count=0;
	IOLockLock(fLock);
	for (unsigned i=0;i<kIOQcomRateEntries;i++) {
		const RateConstraintEntry &e=fRateEntries[i];
		if (!e.active||!e.holders) continue;
		if (e.controller==excludeController&&e.localID==excludeLocalID) {
			/* Any OTHER holder on the same clock whose minHz requires a higher corner */
			uint64_t otherReq=0;
			for (unsigned s=0;s<kIOQcomRateHolders;s++) {
				if (!e.slots[s].token||e.slots[s].token==excludeRateToken) continue;
				if (e.slots[s].minHz>otherReq) otherReq=e.slots[s].minHz;
			}
			if (otherReq) {
				snaps[count].controller=e.controller;
				snaps[count].localID=e.localID;
				snaps[count].hz=otherReq;
				count++;
			}
			continue;
		}
		uint64_t effMin=0, effMax=0;
		rateEntryBounds(&e,&effMin,&effMax);
		uint64_t reqHz=e.currentHz>effMin?e.currentHz:effMin;
		if (reqHz) {
			snaps[count].controller=e.controller;
			snaps[count].localID=e.localID;
			snaps[count].hz=reqHz;
			count++;
		}
	}
	IOLockUnlock(fLock);
	uint32_t highest=kIOQcomCornerOff;
	for (unsigned i=0;i<count;i++) {
		IOQcomClockController *owner=NULL;
		if (retainController(snaps[i].controller,0,&owner,NULL)!=kIOReturnSuccess)
			continue;
		IOQcomClockInfo info;
		memset(&info,0,sizeof info);
		IOReturn rc=owner->copyClockInfo(snaps[i].localID,&info);
		owner->release();
		if (rc!=kIOReturnSuccess||info.domain!=domain) continue;
		uint32_t c=requiredCornerForRate(&info,snaps[i].hz);
		if (c>highest) highest=c;
	}
	return highest;
}

/* C5-12 phase 1 & 2 (clock-lower -> shared-requirement -> corner-lower request):
 * Strictly lowers the clock FIRST; if clock lowering fails or becomes uncertain,
 * NEVER lowers power. Only after confirmed clock completion does it check shared
 * clock-domain requirements and, if unblocked, submit the consumer's own lower
 * corner vote without holding fLock. */
IOReturn IOQcomClockProvider::beginScaledRateDown(uint32_t controllerID,
 uint32_t localID,const char *consumer,uint64_t targetHz,uint32_t parentSource,
 IOQcomRateScaleDownOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->controller=controllerID;
	op->localID=localID;
	op->parentSource=parentSource;
	op->toHz=targetHz;
	op->state=kIOQcomScaleDownFailed;
	op->stage="clock-lower";
	op->detail="invalid-target";
	if (!consumer||!consumer[0]) consumer="unknown";
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controllerID,localID);
	if (!targetHz) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=%d stage=clock-lower detail=invalid-target from=0 to=0 unc=0 st=0\n",
		 resource,consumer,kIOReturnBadArgument);
		return kIOReturnBadArgument;
	}
	IOQcomClockController *owner=NULL;
	if (retainController(controllerID,0,&owner,NULL)!=kIOReturnSuccess) {
		op->detail="controller-absent";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=%d stage=clock-lower detail=controller-absent from=0 to=%llu unc=0 st=0\n",
		 resource,consumer,kIOReturnNotReady,(unsigned long long)targetHz);
		return kIOReturnNotReady;
	}
	IOQcomClockInfo info;
	memset(&info,0,sizeof info);
	IOReturn described=owner->copyClockInfo(localID,&info);
	if (described!=kIOReturnSuccess) {
		owner->release();
		op->detail="descriptor-absent";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=%d stage=clock-lower detail=descriptor-absent from=0 to=%llu unc=0 st=0\n",
		 resource,consumer,described,(unsigned long long)targetHz);
		return described;
	}
	op->domain=info.domain;
	if (!(info.capabilities&kIOQcomCapSetRate)||!info.domain||!info.cornerMaxHz[0]) {
		owner->release();
		op->detail=(!(info.capabilities&kIOQcomCapSetRate))?"capability-absent":
		 (!info.domain?"domain-absent":"corner-table-absent");
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=%d stage=clock-lower detail=%s from=0 to=%llu unc=0 st=0\n",
		 resource,consumer,kIOReturnUnsupported,op->detail,(unsigned long long)targetHz);
		return kIOReturnUnsupported;
	}
	IOQcomClockState cur;
	memset(&cur,0,sizeof cur);
	IOReturn queried=owner->copyClockState(localID,&cur);
	owner->release();
	if (queried!=kIOReturnSuccess||!cur.rateKnown||!cur.configuredHz) {
		op->detail="origin-rate-unknown";
		op->clockUncertain=true;
		IOReturn rc=(queried!=kIOReturnSuccess)?queried:kIOReturnNotReady;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=%d stage=clock-lower detail=origin-rate-unknown from=0 to=%llu unc=1 st=0\n",
		 resource,consumer,rc,(unsigned long long)targetHz);
		return rc;
	}
	op->fromHz=cur.configuredHz;
	op->resolvedHz=cur.configuredHz;
	if (targetHz>=cur.configuredHz) {
		op->detail="not-downward";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=%d stage=clock-lower detail=not-downward from=%llu to=%llu unc=0 st=0\n",
		 resource,consumer,kIOReturnBadArgument,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz);
		return kIOReturnBadArgument;
	}
	uint32_t fromCorner=requiredCornerForRate(&info,cur.configuredHz);
	uint32_t toCorner=requiredCornerForRate(&info,targetHz);
	op->fromCorner=fromCorner;
	op->toCorner=toCorner;
	if (!fromCorner||!toCorner) {
		op->detail="rate-above-table";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=%d stage=clock-lower detail=rate-above-table from=%llu to=%llu unc=0 st=0\n",
		 resource,consumer,kIOReturnUnsupported,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz);
		return kIOReturnUnsupported;
	}
	if (toCorner>=fromCorner) {
		op->detail="no-corner-lower";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=%d stage=clock-lower detail=no-corner-lower from=%llu to=%llu unc=0 st=0\n",
		 resource,consumer,kIOReturnBadArgument,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz);
		return kIOReturnBadArgument;
	}
	/* Pre-check power capability before moving the clock (zero clock writes if
	 * no power provider or lower capability is present). */
	IOQcomPowerCornerProvider *power=NULL;
	if (retainPowerProvider(&power)!=kIOReturnSuccess||!power||
	 power->powerDomainID()!=info.domain) {
		OSSafeReleaseNULL(power);
		op->stage="corner-lower";
		op->detail="power-provider-absent";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=%d stage=corner-lower detail=power-provider-absent from=%llu to=%llu unc=0 st=0\n",
		 resource,consumer,kIOReturnUnsupported,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz);
		return kIOReturnUnsupported;
	}
	if (!power->supportsLowerCorner(toCorner)) {
		power->release();
		op->stage="corner-lower";
		op->detail="corner-lower-unsupported";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=%d stage=corner-lower detail=corner-lower-unsupported from=%llu to=%llu unc=0 st=0\n",
		 resource,consumer,kIOReturnUnsupported,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz);
		return kIOReturnUnsupported;
	}
	power->release();
	/* Phase 1 (clock-lower): lower clock rate via C5-10 arbitration contract
	 * strictly BEFORE any power lowering. */
	IOQcomRateConstraint exact;
	memset(&exact,0,sizeof exact);
	exact.mode=kIOQcomRateConstraintExact;
	exact.minHz=targetHz;
	exact.maxHz=targetHz;
	exact.parentSource=parentSource;
	exact.allowParentChange=false;
	IOQcomRateArbitration arb;
	memset(&arb,0,sizeof arb);
	uint32_t rtok=0;
	IOReturn applied=requestRateConstraintInternal(controllerID,localID,consumer,
	 &rtok,&exact,&arb,false);
	op->stores=arb.stores;
	op->polls=arb.polls;
	op->resolvedHz=arb.resolvedHz?arb.resolvedHz:op->fromHz;
	if (applied!=kIOReturnSuccess||!arb.applied||arb.resolvedHz!=targetHz) {
		/* C5-12 invariant: clock lowering failed or left hardware state uncertain.
		 * FORBID any corner lowering; power remains untouched. */
		op->state=kIOQcomScaleDownFailed;
		op->stage="clock-lower";
		op->detail=arb.detail?arb.detail:"clock-lower-failed";
		op->clockLowered=false;
		op->clockUncertain=(arb.stores>0)||(!arb.resolvedHz);
		IOReturn rc=(applied!=kIOReturnSuccess)?applied:kIOReturnIOError;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=%d stage=clock-lower detail=%s from=%llu to=%llu unc=%u st=%u\n",
		 resource,consumer,rc,op->detail,(unsigned long long)op->fromHz,
		 (unsigned long long)targetHz,op->clockUncertain?1u:0u,op->stores);
		return rc;
	}
	op->clockLowered=true;
	op->rateToken=rtok;
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-clock result=0 stage=clock-lower detail=clock-lowered rtok=%u from=%llu to=%llu st=%u p=%u\n",
	 resource,consumer,op->rateToken,(unsigned long long)op->fromHz,
	 (unsigned long long)op->resolvedHz,op->stores,op->polls);
	/* Phase 2 (shared-requirement): check whether any other active clock
	 * consumer in the same power domain still requires a higher corner. */
	uint32_t sharedCorner=sharedDomainRequiredCorner(info.domain,controllerID,localID,rtok);
	if (sharedCorner>toCorner) {
		op->sharedBlocked=true;
		op->aggregateRetained=true;
		op->ownCorner=toCorner;
		op->aggregateCorner=sharedCorner;
		op->state=kIOQcomScaleDownComplete;
		op->stage="shared-requirement";
		op->detail="shared-clock-requires-corner";
		SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-power-ack result=0 stage=shared-requirement detail=shared-clock-requires-corner domain=%s own=%s agg=%s retained=1 ptok=0\n",
		 resource,consumer,domainSupplyName(info.domain),
		 cornerLevelName(toCorner),cornerLevelName(sharedCorner));
		return kIOReturnSuccess;
	}
	/* Phase 3 (corner-lower): clock is confirmed lowered and no clock-domain
	 * peer blocks lowering. Submit this consumer's own lower corner vote
	 * WITHOUT holding fLock. */
	if (retainPowerProvider(&power)!=kIOReturnSuccess||!power||
	 power->powerDomainID()!=info.domain) {
		OSSafeReleaseNULL(power);
		op->state=kIOQcomScaleDownFailed;
		op->stage="corner-lower";
		op->detail="power-provider-withdrawn";
		op->powerUncertain=true;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-power-req result=%d stage=corner-lower detail=power-provider-withdrawn domain=%s corner=%s->%s unc=1\n",
		 resource,consumer,kIOReturnNotReady,domainSupplyName(info.domain),
		 cornerLevelName(fromCorner),cornerLevelName(toCorner));
		return kIOReturnNotReady;
	}
	uint64_t ptok=0;
	IOReturn submitted=power->lowerCorner(toCorner,&ptok);
	power->release();
	if (submitted!=kIOReturnSuccess||!ptok) {
		/* C5-12 invariant: corner-lower failed -> keep known lowered clock rate
		 * and report uncertain power vote state. */
		op->state=kIOQcomScaleDownFailed;
		op->stage="corner-lower";
		op->detail="power-lower-failed";
		op->powerUncertain=true;
		IOReturn rc=(submitted!=kIOReturnSuccess)?submitted:kIOReturnIOError;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-power-req result=%d stage=corner-lower detail=power-lower-failed domain=%s corner=%s->%s unc=1\n",
		 resource,consumer,rc,domainSupplyName(info.domain),
		 cornerLevelName(fromCorner),cornerLevelName(toCorner));
		return rc;
	}
	op->powerToken=ptok;
	op->powerRequested=true;
	op->state=kIOQcomScaleDownWaitingPower;
	op->stage="corner-lower";
	op->detail="power-lower-pending";
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-power-req result=0 stage=corner-lower domain=%s corner=%s->%s ptok=%llu\n",
	 resource,consumer,domainSupplyName(info.domain),cornerLevelName(fromCorner),
	 cornerLevelName(toCorner),(unsigned long long)ptok);
	return kIOReturnSuccess;
}

/* C5-12 phase 3 completion poll: polls power-lowering token without holding
 * fLock. Separately records this consumer's own lower corner and the shared
 * power aggregate result; on failure/uncertainty keeps the confirmed lower
 * clock frequency and marks power state uncertain. */
IOReturn IOQcomClockProvider::advanceScaledRateDown(const char *consumer,
 IOQcomRateScaleDownOp *op)
{
	if (!op||op->state!=kIOQcomScaleDownWaitingPower||!op->powerToken||!op->clockLowered)
		return kIOReturnBadArgument;
	if (!consumer||!consumer[0]) consumer="unknown";
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,op->controller,op->localID);
	IOQcomPowerCornerProvider *power=NULL;
	if (retainPowerProvider(&power)!=kIOReturnSuccess||!power) {
		op->state=kIOQcomScaleDownFailed;
		op->stage="corner-lower";
		op->detail="power-provider-withdrawn";
		op->powerUncertain=true;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-power-ack result=%d stage=corner-lower detail=power-provider-withdrawn domain=%s ptok=%llu unc=1\n",
		 resource,consumer,kIOReturnNotReady,domainSupplyName(op->domain),
		 (unsigned long long)op->powerToken);
		return kIOReturnNotReady;
	}
	IOQcomPowerCornerStatus pst;
	memset(&pst,0,sizeof pst);
	op->powerPolls++;
	IOReturn polled=power->copyCornerStatus(op->powerToken,&pst);
	power->release();
	if (polled!=kIOReturnSuccess) {
		op->state=kIOQcomScaleDownFailed;
		op->stage="corner-lower";
		op->detail="power-status-failed";
		op->powerUncertain=true;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-power-ack result=%d stage=corner-lower detail=power-status-failed domain=%s ptok=%llu unc=1\n",
		 resource,consumer,polled,domainSupplyName(op->domain),
		 (unsigned long long)op->powerToken);
		return polled;
	}
	if (pst.state==kIOQcomPowerPending&&!pst.uncertain) {
		op->stage="corner-lower";
		op->detail="power-lower-pending";
		return kIOReturnNotReady;
	}
	if (pst.uncertain||pst.state==kIOQcomPowerUncertain) {
		op->state=kIOQcomScaleDownFailed;
		op->stage="corner-lower";
		op->detail="power-lower-uncertain";
		op->powerUncertain=true;
		IOReturn rc=(pst.result!=kIOReturnSuccess)?pst.result:kIOReturnIOError;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-power-ack result=%d stage=corner-lower detail=power-lower-uncertain domain=%s ptok=%llu unc=1\n",
		 resource,consumer,rc,domainSupplyName(op->domain),
		 (unsigned long long)op->powerToken);
		return rc;
	}
	if (pst.state!=kIOQcomPowerComplete||!pst.confirmed||pst.result!=kIOReturnSuccess) {
		op->state=kIOQcomScaleDownFailed;
		op->stage="corner-lower";
		op->detail="power-lower-failed";
		op->powerUncertain=true;
		IOReturn rc=(pst.result!=kIOReturnSuccess)?pst.result:kIOReturnIOError;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-power-ack result=%d stage=corner-lower detail=power-lower-failed domain=%s ptok=%llu unc=1\n",
		 resource,consumer,rc,domainSupplyName(op->domain),
		 (unsigned long long)op->powerToken);
		return rc;
	}
	op->powerLowered=true;
	op->ownCorner=pst.ownCorner?pst.ownCorner:op->toCorner;
	op->aggregateCorner=pst.aggregateCorner;
	op->appliedLevel=pst.appliedLevel;
	op->aggregateRetained=pst.aggregateRetained;
	op->state=kIOQcomScaleDownComplete;
	op->stage="corner-lower";
	op->detail=pst.aggregateRetained?"corner-lowered-agg-retained":"corner-lowered";
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-power-ack result=0 stage=corner-lower domain=%s own=%s agg=%s level=%u retained=%u ptok=%llu polls=%u\n",
	 resource,consumer,domainSupplyName(op->domain),
	 cornerLevelName(op->ownCorner),cornerLevelName(op->aggregateCorner),
	 op->appliedLevel,op->aggregateRetained?1u:0u,
	 (unsigned long long)op->powerToken,op->powerPolls);
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::scaleRateDown(uint32_t controllerID,
 uint32_t localID,const char *consumer,uint64_t targetHz,uint32_t parentSource,
 unsigned maxWaitMs,IOQcomRateScaleDownOp *op)
{
	IOReturn rc=beginScaledRateDown(controllerID,localID,consumer,targetHz,parentSource,op);
	if (rc!=kIOReturnSuccess||!op) return rc;
	if (op->state==kIOQcomScaleDownComplete) return kIOReturnSuccess;
	unsigned tries=maxWaitMs?maxWaitMs:1u;
	for (unsigned i=0;i<tries;i++) {
		rc=advanceScaledRateDown(consumer,op);
		if (rc==kIOReturnSuccess||op->state!=kIOQcomScaleDownWaitingPower)
			return rc;
		if (i+1<tries) IOSleep(1);
	}
	if (op->state==kIOQcomScaleDownWaitingPower) {
		op->state=kIOQcomScaleDownFailed;
		op->stage="corner-lower";
		op->detail="power-lower-timeout";
		op->powerUncertain=true;
		char resource[kIOQcomLogBuf];
		clockResource(resource,sizeof resource,op->controller,op->localID);
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=%s phase=scale-down-power-ack result=%d stage=corner-lower detail=power-lower-timeout domain=%s ptok=%llu unc=1\n",
		 resource,consumer&&consumer[0]?consumer:"unknown",kIOReturnTimeout,
		 domainSupplyName(op->domain),(unsigned long long)op->powerToken);
		return kIOReturnTimeout;
	}
	return rc;
}

/* C5-12 diagnostic pass: runs after diagnoseRateScaleUp (with cc1:0x5 at 19.2 MHz
 * and C5-11's own LOW_SVS vote held). Retains a shared peer LOW_SVS floor (so
 * warm display ARC rails never collapse to OFF), lowers cc1:0x5 19.2->9.6 MHz
 * FIRST, then lowers our consumer's own vote while recording own=min-svs vs
 * agg=low-svs retained=1 separately, and finally restores cc1:0x5 to arrival
 * 19.2 MHz. */
unsigned IOQcomClockProvider::diagnoseRateScaleDown(IOService *consumer,
 uint64_t *totalStores)
{
	if (totalStores) *totalStores=0;
	const char *consumerName=consumer&&consumer->getName()?consumer->getName():"sweetclock-diag";
	uint32_t sampleCC=0, sampleID=0;
	IOQcomClockInfo sampleInfo;
	memset(&sampleInfo,0,sizeof sampleInfo);
	for (uint32_t id=1;id<kIOQcomCCMax&&!sampleCC;id++) {
		if (id==kIOQcomCCDiagnostic) continue;
		for (uint32_t localID=1;localID<=kIOQcomProbeLocalMax;localID++) {
			IOQcomClockController *owner=NULL;
			if (retainController(id,0,&owner,NULL)!=kIOReturnSuccess) break;
			IOQcomClockInfo info;
			memset(&info,0,sizeof info);
			bool ok=owner->copyClockInfo(localID,&info)==kIOReturnSuccess&&
			 (info.capabilities&kIOQcomCapSetRate)&&info.domain&&
			 info.cornerMaxHz[0]&&info.cornerMaxHz[1]&&
			 info.cornerMaxHz[1]>info.cornerMaxHz[0];
			owner->release();
			if (ok) {
				sampleCC=id;
				sampleID=localID;
				sampleInfo=info;
				break;
			}
		}
	}
	unsigned samples=sampleCC?1:0;
	uint64_t stores=0, polls=0, ptok=0, fromHz=0, toHz=0;
	uint32_t ownCorner=kIOQcomCornerOff, aggCorner=kIOQcomCornerOff, level=0;
	bool retained=false;
	unsigned lowered=0;
	const char *detail=samples?"down-failed":"no-sample";
	if (sampleCC) {
		IOQcomPowerCornerProvider *power=NULL;
		if (retainPowerProvider(&power)!=kIOReturnSuccess||!power||
		 power->powerDomainID()!=sampleInfo.domain) {
			OSSafeReleaseNULL(power);
			detail="power-provider-absent";
		} else {
			/* Hold a real shared peer LOW_SVS floor before lowering our consumer's
			 * own vote: keeps shared display ARC rails safe during warm scanout AND
			 * proves shared-requirement aggregate retention on real silicon. */
			uint64_t peerTok=0;
			IOReturn peerRc=power->retainSharedPeerCorner(kIOQcomCornerLowSVS,&peerTok);
			power->release();
			if (peerRc!=kIOReturnSuccess||!peerTok) {
				detail="peer-floor-failed";
			} else {
				IOQcomClockState state;
				memset(&state,0,sizeof state);
				IOQcomClockController *owner=NULL;
				IOReturn queried=kIOReturnNotReady;
				if (retainController(sampleCC,0,&owner,NULL)==kIOReturnSuccess) {
					queried=owner->copyClockState(sampleID,&state);
					owner->release();
				}
				if (queried==kIOReturnSuccess&&state.rateKnown&&state.configuredHz) {
					const uint64_t lowHz=sampleInfo.cornerMaxHz[0];
					const uint64_t highHz=sampleInfo.cornerMaxHz[1];
					const uint32_t baseParent=state.selected.source;
					if (state.configuredHz==highHz) {
						IOQcomRateScaleDownOp op;
						IOReturn rc=scaleRateDown(sampleCC,sampleID,"scale-down",lowHz,
						 baseParent,500,&op);
						stores+=op.stores;
						polls+=op.polls;
						ptok=op.powerToken;
						ownCorner=op.ownCorner;
						aggCorner=op.aggregateCorner;
						level=op.appliedLevel;
						fromHz=op.fromHz;
						toHz=op.resolvedHz;
						retained=op.aggregateRetained;
						if (op.rateToken) {
							IOQcomRateArbitration relArb;
							(void)releaseRateConstraintInternal(op.rateToken,"scale-down",&relArb,false);
						}
						/* Restore cc1:0x5 back to boot-arrival 19.2 MHz while shared peer
						 * holds LOW_SVS (cx=64). */
						bool restored=false;
						if (op.clockLowered) {
							IOQcomRateConstraint back;
							memset(&back,0,sizeof back);
							back.mode=kIOQcomRateConstraintExact;
							back.minHz=highHz;
							back.maxHz=highHz;
							back.parentSource=baseParent;
							back.allowParentChange=false;
							IOQcomRateArbitration backArb, relArb;
							uint32_t backTok=0;
							if (requestRateConstraintInternal(sampleCC,sampleID,"scale-down-restore",
							 &backTok,&back,&backArb,false)==kIOReturnSuccess) {
								stores+=backArb.stores;
								polls+=backArb.polls;
								restored=(backArb.resolvedHz==highHz);
								if (backTok) (void)releaseRateConstraintInternal(backTok,"scale-down-restore",&relArb,false);
							}
						}
						if (rc==kIOReturnSuccess&&op.clockLowered&&op.powerLowered&&restored) {
							lowered=1;
							detail="down-verified";
						} else {
							detail=op.detail?op.detail:"down-failed";
						}
					}
				}
			}
		}
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 consumer=%s phase=scale-down-done result=0 detail=%s samples=%u ptok=%llu own=%s agg=%s level=%u retained=%u from=%llu to=%llu stores=%llu polls=%llu writes=%llu\n",
	 consumerName,detail,samples,(unsigned long long)ptok,
	 cornerLevelName(ownCorner),cornerLevelName(aggCorner),level,
	 retained?1u:0u,(unsigned long long)fromHz,(unsigned long long)toHz,
	 (unsigned long long)stores,(unsigned long long)polls,
	 (unsigned long long)registeredWrites());
	if (totalStores) *totalStores=stores;
	return lowered;
}

IOReturn IOQcomClockProvider::admitWalk(uint32_t controller,uint32_t localID,
 unsigned depth,Walk *walk,const char *consumer,uint32_t *reason,bool log)
{
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,controller,localID);
	if (depth>kIOQcomMaxDependencyDepth) {
		if (reason) *reason=kIOQcomDepDepth;
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=admit result=%d detail=%s\n",
		 resource,consumer,kIOReturnBadArgument,clockDepName(kIOQcomDepDepth));
		return kIOReturnBadArgument;
	}
	for (unsigned i=0;i<walk->count;i++) {
		if (walk->controller[i]==controller&&walk->localID[i]==localID) {
			if (reason) *reason=kIOQcomDepCycle;
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=admit result=%d detail=%s\n",
			 resource,consumer,kIOReturnBadArgument,clockDepName(kIOQcomDepCycle));
			return kIOReturnBadArgument;
		}
	}
	if (walk->count>=kIOQcomWalkMax) {
		if (reason) *reason=kIOQcomDepDepth;
		return kIOReturnBadArgument;
	}
	IOQcomClockController *owner=NULL;
	IOReturn result=retainController(controller,0,&owner,NULL);
	if (result!=kIOReturnSuccess) {
		if (reason) *reason=kIOQcomDepParentController;
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=admit result=%d detail=%s\n",
		 resource,consumer,kIOReturnNotReady,clockDepName(kIOQcomDepParentController));
		return kIOReturnNotReady;
	}
	IOQcomClockInfo info;
	memset(&info,0,sizeof info);
	result=owner->copyClockInfo(localID,&info);
	if (result!=kIOReturnSuccess||!clockDescriptorValid(&info)||
	 info.controller!=controller||info.localID!=localID) {
		owner->release();
		if (reason) *reason=kIOQcomDepParentClock;
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=admit result=%d detail=%s\n",
		 resource,consumer,kIOReturnNotReady,clockDepName(kIOQcomDepParentClock));
		return kIOReturnNotReady;
	}
	walk->controller[walk->count]=controller;
	walk->localID[walk->count]=localID;
	walk->count++;
	for (unsigned i=0;i<info.possibleCount;i++) {
		const IOQcomClockParent &parent=info.possible[i];
		if (parent.source!=kIOQcomSourceLocal) continue;
		result=admitWalk(parent.controller,parent.localID,depth+1,walk,consumer,reason,log);
		if (result!=kIOReturnSuccess) {
			owner->release();
			return result;
		}
	}
	walk->count--;
	owner->release();
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::admitInternal(IOQcomClockController *owner,uint32_t localID,
 const char *consumer,IOQcomClockInfo *info,uint32_t *reason,bool requirements,bool log)
{
	if (reason) *reason=kIOQcomDepReady;
	if (!owner||!info) return kIOReturnBadArgument;
	char resource[kIOQcomLogBuf];
	clockResource(resource,sizeof resource,owner->clockControllerID(),localID);
	memset(info,0,sizeof *info);
	IOReturn result=owner->copyClockInfo(localID,info);
	if (result!=kIOReturnSuccess) {
		if (reason) *reason=kIOQcomDepMalformed;
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=admit result=%d detail=%s\n",
		 resource,consumer,kIOReturnNotReady,clockDepName(kIOQcomDepMalformed));
		return kIOReturnNotReady;
	}
	if (!clockDescriptorValid(info)||info->controller!=owner->clockControllerID()||
	 info->localID!=localID) {
		if (reason) *reason=kIOQcomDepMalformed;
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=admit result=%d detail=%s\n",
		 resource,consumer,kIOReturnBadArgument,clockDepName(kIOQcomDepMalformed));
		return kIOReturnBadArgument;
	}
	for (uint32_t id=1;id<kIOQcomCCMax;id++) {
		if (!(info->accessDeps&(1u<<id))) continue;
		IOQcomClockController *dependency=NULL;
		if (retainController(id,0,&dependency,NULL)!=kIOReturnSuccess) {
			if (reason) *reason=kIOQcomDepAccess;
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=admit result=%d detail=%s dependency=cc%u\n",
			 resource,consumer,kIOReturnNotReady,clockDepName(kIOQcomDepAccess),id);
			return kIOReturnNotReady;
		}
		dependency->release();
	}
	if (!requirements) return kIOReturnSuccess;
	if (info->domain!=0) {
		if (reason) *reason=kIOQcomDepDomain;
		if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=admit result=%d detail=%s domain=%#x\n",
		 resource,consumer,kIOReturnNotReady,clockDepName(kIOQcomDepDomain),info->domain);
		return kIOReturnNotReady;
	}
	Walk walk;
	walk.count=0;
	walk.controller[0]=info->controller;
	walk.localID[0]=localID;
	walk.count=1;
	for (unsigned i=0;i<info->possibleCount;i++) {
		const IOQcomClockParent &parent=info->possible[i];
		if (parent.source==kIOQcomSourceUnknown) {
			if (reason) *reason=kIOQcomDepUnknownParent;
			if (log) SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=admit result=%d detail=%s\n",
			 resource,consumer,kIOReturnNotReady,clockDepName(kIOQcomDepUnknownParent));
			return kIOReturnNotReady;
		}
		if (parent.source!=kIOQcomSourceLocal) continue;
		result=admitWalk(parent.controller,parent.localID,1,&walk,consumer,reason,log);
		if (result!=kIOReturnSuccess) return result;
	}
	return kIOReturnSuccess;
}

IOReturn IOQcomClockProvider::admit(IOQcomClockController *owner,uint32_t localID,
 const char *consumer,IOQcomClockInfo *info,uint32_t *reason,bool requirements)
{
	return admitInternal(owner,localID,consumer,info,reason,requirements,true);
}

IOReturn IOQcomClockProvider::checkDependencies(IOQcomClockHandle *handle,uint32_t *reason)
{
	return checkDependenciesInternal(handle,reason,true);
}

IOReturn IOQcomClockProvider::checkDependenciesInternal(IOQcomClockHandle *handle,
 uint32_t *reason,bool log)
{
	if (reason) *reason=kIOQcomDepReady;
	if (!handle) return kIOReturnBadArgument;
	IOQcomClockController *controller=NULL;
	IOReturn result=retainController(handle->fController,handle->fGeneration,&controller,NULL);
	if (result!=kIOReturnSuccess) return result;
	IOQcomClockInfo info;
	result=admitInternal(controller,handle->fLocalID,clockConsumerName(handle->fConsumer),
	 &info,reason,true,log);
	controller->release();
	return result;
}

void IOQcomClockProvider::diagnose(thread_call_param_t param0,thread_call_param_t)
{
	IOQcomClockProvider *provider=(IOQcomClockProvider *)param0;
	if (provider) provider->runDiagnostics();
}

/* ------------------------------------------------- diagnostic backend, C1 */

struct IOQcomClockDiagEntry { uint32_t localID,kind,halt,capabilities,domain;
 unsigned parents; IOQcomClockParent parent[1]; };

/* Four clocks are enough to show every C1 fact on a device: a root sample, a
 * local child, a missing parent controller and an unsatisfied supply domain.
 * None of them has a window, a register or a write path. */
static const IOQcomClockDiagEntry diagClocks[]={
 {1,kIOQcomClockRCG,kIOQcomHaltDelay,kIOQcomCapQueryConfig|kIOQcomCapQueryRate,0,
  1,{{kIOQcomSourceXO,0,0}}},
 {2,kIOQcomClockBranch,kIOQcomHaltCheck,
  kIOQcomCapQueryConfig|kIOQcomCapQueryRate|kIOQcomCapEnable,0,
  1,{{kIOQcomSourceLocal,kIOQcomCCDiagnostic,1}}},
 {3,kIOQcomClockRCG,kIOQcomHaltDelay,
  kIOQcomCapQueryConfig|kIOQcomCapEnable,0,
  1,{{kIOQcomSourceLocal,kIOQcomCCGCC,0x30}}},
 {4,kIOQcomClockBranch,kIOQcomHaltCheck,
  kIOQcomCapQueryConfig|kIOQcomCapQueryRate|kIOQcomCapEnable|kIOQcomCapDisable,
  kIOQcomDomainCX,1,{{kIOQcomSourceXO,0,0}}},
};

class IOQcomClockDiagController : public IOQcomClockController {
 OSDeclareDefaultStructors(IOQcomClockDiagController);
public:
 uint32_t clockControllerID(void) const APPLE_KEXT_OVERRIDE { return kIOQcomCCDiagnostic; }
 IOReturn copyClockInfo(uint32_t localID,IOQcomClockInfo *info) APPLE_KEXT_OVERRIDE;
 IOReturn copyClockState(uint32_t localID,IOQcomClockState *state) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(IOQcomClockDiagController,IOQcomClockController);

static const IOQcomClockDiagEntry *diagFind(uint32_t localID)
{
	for (unsigned i=0;i<sizeof diagClocks/sizeof diagClocks[0];i++) {
		if (diagClocks[i].localID==localID) return &diagClocks[i];
	}
	return NULL;
}

IOReturn IOQcomClockDiagController::copyClockInfo(uint32_t localID,IOQcomClockInfo *info)
{
	const IOQcomClockDiagEntry *entry=diagFind(localID);
	if (!entry||!info) return kIOReturnNotFound;
	memset(info,0,sizeof *info);
	info->controller=kIOQcomCCDiagnostic;
	info->localID=entry->localID;
	info->kind=entry->kind;
	info->halt=entry->halt;
	info->capabilities=entry->capabilities;
	info->domain=entry->domain;
	info->possibleCount=entry->parents;
	for (unsigned i=0;i<entry->parents&&i<kIOQcomMaxParents;i++) info->possible[i]=entry->parent[i];
	return kIOReturnSuccess;
}

IOReturn IOQcomClockDiagController::copyClockState(uint32_t localID,IOQcomClockState *state)
{
	const IOQcomClockDiagEntry *entry=diagFind(localID);
	if (!entry||!state) return kIOReturnNotFound;
	memset(state,0,sizeof *state);
	state->enableBit=false;
	state->clockOffBit=true;
	state->haltTrusted=false;
	state->rootOff=false;
	state->updatePending=false;
	state->selected.source=kIOQcomSourceNone;
	if (entry->parents) state->selected=entry->parent[0];
	state->configuredHz=0;
	state->rateKnown=false;
	state->divX2=0;
	return kIOReturnSuccess;
}

/* One probe: a resource that exists right now, on a registered controller. */
struct IOQcomClockProbe { uint32_t controller, localID; char name[kIOQcomNameMax]; };

/* C8-01: software-only SLEEP demand diagnostic over RPMhCC (cc3:0x1 xo.lvl &
 * cc3:0x2 xo.lvl.ao). Never issues a TCS write, never triggers ACTIVE hardware,
 * never allocates extra C1 bind tokens, and leaves SLEEP desired cleanly
 * withdrawn at exit. */
void IOQcomClockProvider::diagnoseSleepDemand(IOService *consumer)
{
	IOQcomClockController *owner=NULL;
	if (retainController(kIOQcomCCRPMh,0,&owner,NULL)!=kIOReturnSuccess)
		return;
	const char *consumerName=consumer&&consumer->getName()?consumer->getName():"sweetclock-diag";
	const uint32_t primaryID=1u, aliasID=2u;
	const uint64_t tokA=1ULL, tokB=2ULL, tokAO=3ULL;
	IOQcomClockSleepState s0, s1, q1, qao, sao, s2, s3, s4;
	memset(&s0,0,sizeof s0); memset(&s1,0,sizeof s1);
	memset(&q1,0,sizeof q1); memset(&qao,0,sizeof qao);
	memset(&sao,0,sizeof sao); memset(&s2,0,sizeof s2);
	memset(&s3,0,sizeof s3); memset(&s4,0,sizeof s4);
	IOReturn r0=owner->copySleepState(primaryID,tokA,&s0);
	if (r0!=kIOReturnSuccess) {
		owner->release();
		return;
	}
	uint64_t activeTokBefore=s0.activeToken, activeGenBefore=s0.activeGeneration;
	uint32_t activeHoldersBefore=s0.activeHolders, activeLevelBefore=s0.activeLevel;
	IOReturn r1=owner->setSleepDemand(primaryID,tokA,true,&s1);
	IOReturn rq1=owner->copySleepState(primaryID,tokA,&q1);
	IOReturn rqao=owner->copySleepState(aliasID,tokAO,&qao);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=cc3:0x1 consumer=%s phase=sleep-query result=%d supported=%u alias-held=%u holders=%u desired=%#x confirmed=%u/%#x dirty=%u active-holders=%u active-tok=%llu active-gen=%llu\n",
	 consumerName,rq1,q1.supported?1u:0u,q1.aliasHeld?1u:0u,q1.sleepHolders,
	 q1.desiredLevel,q1.confirmedValid?1u:0u,q1.confirmedLevel,q1.dirty?1u:0u,
	 q1.activeHolders,(unsigned long long)q1.activeToken,
	 (unsigned long long)q1.activeGeneration);
	IOReturn rao=owner->setSleepDemand(aliasID,tokAO,true,&sao);
	IOReturn r2=owner->setSleepDemand(primaryID,tokB,true,&s2);
	IOReturn r3=owner->setSleepDemand(primaryID,tokA,false,&s3);
	IOReturn r4=owner->setSleepDemand(primaryID,tokB,false,&s4);
	bool aoRefused=(rao==kIOReturnUnsupported)&&!qao.supported&&!qao.aliasHeld&&
	               sao.sleepHolders==q1.sleepHolders&&sao.desiredLevel==q1.desiredLevel;
	bool activeUnchanged=(s4.activeToken==activeTokBefore)&&
	                     (s4.activeGeneration==activeGenBefore)&&
	                     (s4.activeHolders==activeHoldersBefore)&&
	                     (s4.activeLevel==activeLevelBefore);
	bool ok=(r1==kIOReturnSuccess)&&(rq1==kIOReturnSuccess)&&(rqao==kIOReturnSuccess)&&
	        aoRefused&&(r2==kIOReturnSuccess)&&(r3==kIOReturnSuccess)&&(r4==kIOReturnSuccess)&&
	        s0.supported&&!s0.dirty&&s0.desiredLevel==0u&&
	        s1.sleepHolders==1u&&s1.desiredLevel!=0u&&!s1.confirmedValid&&s1.dirty&&
	        q1.aliasHeld&&q1.desiredLevel==s1.desiredLevel&&q1.dirty&&
	        s2.sleepHolders==2u&&s2.desiredLevel==s1.desiredLevel&&s2.dirty&&
	        s3.sleepHolders==1u&&s3.desiredLevel==s1.desiredLevel&&s3.dirty&&
	        s4.sleepHolders==0u&&s4.desiredLevel==0u&&!s4.dirty&&!s4.confirmedValid&&
	        activeUnchanged;
	SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=cc3:0x1 consumer=%s phase=sleep-done result=%d detail=%s peak-desired=%#x final-desired=%#x final-dirty=%u ao-refused=%u active-unchanged=%u tcs-writes=0; software-only\n",
	 consumerName,ok?kIOReturnSuccess:kIOReturnIOError,
	 ok?"sleep-demand-saved":"sleep-demand-mismatch",
	 s1.desiredLevel,s4.desiredLevel,s4.dirty?1u:0u,aoRefused?1u:0u,
	 activeUnchanged?1u:0u);
	owner->release();
}

/* C8-02: software-only WAKE demand & ACTIVE-floor policy diagnostic over RPMhCC
 * (cc3:0x1 xo.lvl & cc3:0x2 xo.lvl.ao). Never issues a TCS write, never
 * triggers ACTIVE hardware, never mutates SLEEP state, and proves cross-alias
 * overwrite refusal plus explicit withdrawal leaving the ACTIVE floor intact. */
void IOQcomClockProvider::diagnoseWakeDemand(IOService *consumer)
{
	IOQcomClockController *owner=NULL;
	if (retainController(kIOQcomCCRPMh,0,&owner,NULL)!=kIOReturnSuccess)
		return;
	const char *consumerName=consumer&&consumer->getName()?consumer->getName():"sweetclock-diag";
	const uint32_t primaryID=1u, aliasID=2u;
	const uint64_t tokA=1ULL, tokB=2ULL;
	IOQcomClockWakeState w0, w1, w2, wovw, w3, w4;
	memset(&w0,0,sizeof w0); memset(&w1,0,sizeof w1);
	memset(&w2,0,sizeof w2); memset(&wovw,0,sizeof wovw);
	memset(&w3,0,sizeof w3); memset(&w4,0,sizeof w4);
	IOReturn r0=owner->copyWakeState(primaryID,tokA,&w0);
	if (r0!=kIOReturnSuccess) {
		owner->release();
		return;
	}
	uint64_t activeTokBefore=w0.activeToken, activeGenBefore=w0.activeGeneration;
	uint32_t activeHoldersBefore=w0.activeHolders, activeLevelBefore=w0.activeLevel;
	uint32_t sleepHoldersBefore=w0.sleepHolders, sleepDesiredBefore=w0.sleepDesiredLevel;
	bool sleepDirtyBefore=w0.sleepDirty;
	SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=cc3:0x1 consumer=%s phase=wake-query result=%d supported=%u policy=active-floor active-linked=%u exp-holders=%u exp-desired=%#x desired=%#x confirmed=%u/%#x dirty=%u active-tok=%llu active-gen=%llu\n",
	 consumerName,r0,w0.supported?1u:0u,w0.activeLinked?1u:0u,w0.explicitHolders,
	 w0.explicitDesiredLevel,w0.desiredLevel,w0.confirmedValid?1u:0u,
	 w0.confirmedLevel,w0.dirty?1u:0u,(unsigned long long)w0.activeToken,
	 (unsigned long long)w0.activeGeneration);
	IOReturn r1=owner->setWakeDemand(primaryID,tokA,true,0u,&w1);
	IOReturn r2=owner->setWakeDemand(aliasID,tokB,true,0u,&w2);
	IOReturn rovw=owner->setWakeDemand(aliasID,tokA,true,0u,&wovw);
	IOReturn r3=owner->setWakeDemand(primaryID,tokA,false,0u,&w3);
	IOReturn r4=owner->setWakeDemand(aliasID,tokB,false,0u,&w4);
	bool aoSupported=(r2==kIOReturnSuccess)&&w2.supported&&w2.aliasHeld&&
	                 w2.explicitHolders==2u&&w2.explicitDesiredLevel==w1.explicitDesiredLevel;
	bool ovwRefused=(rovw==kIOReturnNotPermitted)&&wovw.explicitHolders==2u&&
	                wovw.revisions==w2.revisions;
	bool sleepUnchanged=(w4.sleepHolders==sleepHoldersBefore)&&
	                    (w4.sleepDesiredLevel==sleepDesiredBefore)&&
	                    (w4.sleepDirty==sleepDirtyBefore);
	bool activeUnchanged=(w4.activeToken==activeTokBefore)&&
	                     (w4.activeGeneration==activeGenBefore)&&
	                     (w4.activeHolders==activeHoldersBefore)&&
	                     (w4.activeLevel==activeLevelBefore);
	bool ok=(r1==kIOReturnSuccess)&&aoSupported&&ovwRefused&&
	        (r3==kIOReturnSuccess)&&(r4==kIOReturnSuccess)&&
	        w0.supported&&w0.policy==kIOQcomWakePolicyActiveFloor&&
	        w0.explicitHolders==0u&&w0.explicitDesiredLevel==0u&&
	        !w0.confirmedValid&&
	        w1.explicitHolders==1u&&w1.explicitDesiredLevel!=0u&&
	        w1.desiredLevel==w1.explicitDesiredLevel&&!w1.confirmedValid&&w1.dirty&&
	        w3.explicitHolders==1u&&w3.explicitDesiredLevel==w1.explicitDesiredLevel&&
	        w4.explicitHolders==0u&&w4.explicitDesiredLevel==0u&&!w4.confirmedValid&&
	        (w4.activeLinked ? (w4.desiredLevel==w1.explicitDesiredLevel&&w4.dirty)
	                         : (w4.desiredLevel==0u&&!w4.dirty))&&
	        sleepUnchanged&&activeUnchanged;
	SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=cc3:0x1 consumer=%s phase=wake-done result=%d detail=%s policy=active-floor peak-exp=%#x final-exp=%#x final-eff=%#x ao-ok=%u ovw-ref=%u sleep-ok=%u active-ok=%u tcs-writes=0\n",
	 consumerName,ok?kIOReturnSuccess:kIOReturnIOError,
	 ok?"wake-demand-saved":"wake-demand-mismatch",
	 w1.explicitDesiredLevel,w4.explicitDesiredLevel,w4.desiredLevel,
	 aoSupported?1u:0u,ovwRefused?1u:0u,sleepUnchanged?1u:0u,
	 activeUnchanged?1u:0u);
	owner->release();
}

/* C8-04: verify IOQcomRPMhCC's live gIOPowerPlane attachment and explicit
 * refusal of unsupported OFF power transitions, proving zero TCS writes and
 * zero disturbance to ACTIVE/SLEEP/WAKE state. */
void IOQcomClockProvider::diagnosePowerPlane(IOService *consumer)
{
	IOQcomClockController *owner=NULL;
	if (retainController(kIOQcomCCRPMh,0,&owner,NULL)!=kIOReturnSuccess)
		return;
	const char *consumerName=consumer&&consumer->getName()?consumer->getName():"sweetclock-diag";
	IOQcomClockPmState pm0, pmOff;
	memset(&pm0,0,sizeof pm0);
	memset(&pmOff,0,sizeof pmOff);
	IOReturn r0=owner->copyPmState(&pm0);
	if (r0!=kIOReturnSuccess) {
		owner->release();
		return;
	}
	IOQcomClockWakeState wBefore, wAfter;
	memset(&wBefore,0,sizeof wBefore);
	memset(&wAfter,0,sizeof wAfter);
	(void)owner->copyWakeState(1u,1ULL,&wBefore);
	const char *parent0=pm0.parentName[0]?pm0.parentName:"none";
	SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=cc3:0x0 consumer=%s phase=pm-topology result=%d attached=%u joined=%u reg=%u reg-conn=%u parent=%s states=%u cur=%u on-acks=%u off-sup=%u; topology-only, no system sleep\n",
	 consumerName,r0,pm0.attachState==kIOQcomPmAttached?1u:0u,
	 pm0.joinedTree?1u:0u,pm0.registeredDriver?1u:0u,
	 pm0.registryConnected?1u:0u,parent0,pm0.powerStates,pm0.currentState,
	 pm0.onCallbacks,pm0.offSupported?1u:0u);
	IOReturn roff=owner->requestPmTransition(0u,&pmOff);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=cc3:0x0 consumer=%s phase=pm-refuse result=%d target=0 detail=power-off-unsupported cur=%u refusals=%u tcs-writes=0; no hardware transition\n",
	 consumerName,roff,pmOff.currentState,pmOff.refusedTransitions);
	(void)owner->copyWakeState(1u,1ULL,&wAfter);
	bool activeOk=(wAfter.activeToken==wBefore.activeToken)&&
	              (wAfter.activeGeneration==wBefore.activeGeneration)&&
	              (wAfter.activeHolders==wBefore.activeHolders)&&
	              (wAfter.activeLevel==wBefore.activeLevel);
	bool sleepOk=(wAfter.sleepHolders==wBefore.sleepHolders)&&
	             (wAfter.sleepDesiredLevel==wBefore.sleepDesiredLevel)&&
	             (wAfter.sleepDirty==wBefore.sleepDirty);
	bool wakeOk=(wAfter.explicitHolders==wBefore.explicitHolders)&&
	            (wAfter.explicitDesiredLevel==wBefore.explicitDesiredLevel)&&
	            (wAfter.desiredLevel==wBefore.desiredLevel)&&
	            (wAfter.dirty==wBefore.dirty);
	bool offRefused=(roff==kIOReturnUnsupported)&&!pmOff.offSupported&&
	                pmOff.currentState==1u&&pmOff.refusedTransitions>pm0.refusedTransitions;
	bool ok=(pm0.attachState==kIOQcomPmAttached)&&pm0.pmInitialized&&
	        pm0.joinedTree&&pm0.registeredDriver&&pm0.registryConnected&&
	        pm0.powerStates==2u&&pm0.currentState==1u&&!pm0.offSupported&&
	        offRefused&&activeOk&&sleepOk&&wakeOk;
	const char *parent1=pmOff.parentName[0]?pmOff.parentName:parent0;
	SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=cc3:0x0 consumer=%s phase=pm-done result=%d detail=%s parent=%s states=%u off-ref=%u active-ok=%u sleep-ok=%u wake-ok=%u tcs-writes=0; no system sleep\n",
	 consumerName,ok?kIOReturnSuccess:kIOReturnIOError,
	 ok?"pm-topology-connected":"pm-topology-mismatch",
	 parent1,pmOff.powerStates,offRefused?1u:0u,activeOk?1u:0u,
	 sleepOk?1u:0u,wakeOk?1u:0u);
	owner->release();
}

void IOQcomClockProvider::runDiagnostics(void)
{
	bool live=false;
	IOLockLock(fLock);
	live=fReady&&!fStopping;
	IOLockUnlock(fLock);
	if (!live) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 consumer=sweetclock-diag phase=diag result=%d detail=entry-not-ready\n",
		 kIOReturnNotReady);
		return;
	}
	IOQcomClockDiagController *diag=OSTypeAlloc(IOQcomClockDiagController);
	if (!diag||!diag->init()) {
		OSSafeReleaseNULL(diag);
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C1 consumer=sweetclock-diag phase=diag result=%d detail=no-backend\n",
		 kIOReturnNoMemory);
		return;
	}
	IOReturn result=registerController(diag);
	if (result!=kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C1 consumer=sweetclock-diag phase=diag result=%d detail=backend-register-failed\n",
		 result);
		diag->release();
		return;
	}
	diag->release();
	SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=cc%u consumer=sweetclock-diag phase=diag result=0 detail=backend-registered\n",
	 (unsigned)kIOQcomCCDiagnostic);
	/* The synthetic entries keep the C1 refusals observable; then every real
	 * backend contributes its own descriptors, so a device log lists the
	 * clocks that are actually registered instead of an assumed set. */
	static const char *const synthetic[]={"diag-core","diag-child","diag-orphan","diag-domain"};
	static_assert(kIOQcomBindingMax<=kIOQcomWalkMax,"probe table covers a full bind table");
	IOQcomClockProbe probes[kIOQcomWalkMax];
	unsigned count=0;
	for (unsigned i=0;i<sizeof synthetic/sizeof synthetic[0];i++) {
		probes[count].controller=kIOQcomCCDiagnostic;
		probes[count].localID=(uint32_t)(i+1);
		snprintf(probes[count].name,sizeof probes[count].name,"%s",synthetic[i]);
		count++;
	}
	/* The table is bounded by what the provider's parser accepts, not by the
	 * probe array: a listing it cannot parse would report every bind as
	 * malformed and hide the backends it exists to show. */
	for (uint32_t id=1;id<kIOQcomCCMax&&count<kIOQcomBindingMax;id++) {
		if (id==kIOQcomCCDiagnostic) continue;
		for (uint32_t localID=1;localID<=kIOQcomProbeLocalMax&&count<kIOQcomBindingMax;localID++) {
			IOQcomClockController *owner=NULL;
			if (retainController(id,0,&owner,NULL)!=kIOReturnSuccess) break;
			IOQcomClockInfo info;
			memset(&info,0,sizeof info);
			bool found=owner->copyClockInfo(localID,&info)==kIOReturnSuccess;
			bool named=false;
			if (found) {
				probes[count].controller=id;
				probes[count].localID=localID;
				named=owner->copyClockName(localID,probes[count].name,sizeof probes[count].name);
			}
			owner->release();
			if (!found) continue;
			if (!named) snprintf(probes[count].name,sizeof probes[count].name,"cc%u:0x%x",id,localID);
			count++;
		}
	}
	unsigned char nameBytes[kIOQcomNameBlobMax],pairBytes[kIOQcomWalkMax*kIOQcomPairBytes];
	unsigned nameLength=0, pairCount=0;
	bool truncated=false;
	for (unsigned i=0;i<count;i++) {
		unsigned length=(unsigned)strlen(probes[i].name)+1;
		if (nameLength+length>sizeof nameBytes) { truncated=true; break; }
		memcpy(nameBytes+nameLength,probes[i].name,length);
		nameLength+=length;
		uint32_t pair[2]={probes[i].controller,probes[i].localID};
		memcpy(pairBytes+pairCount*kIOQcomPairBytes,pair,kIOQcomPairBytes);
		pairCount++;
	}
	if (truncated) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C1 consumer=sweetclock-diag phase=diag result=%d detail=name-table-full bound=%u count=%u\n",
		 kIOReturnNoResources,(unsigned)sizeof nameBytes,count);
	}
	IOService *consumer=OSTypeAlloc(IOService);
	if (!consumer||!consumer->init()) {
		OSSafeReleaseNULL(consumer);
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C1 consumer=sweetclock-diag phase=diag result=%d detail=no-consumer\n",
		 kIOReturnNoMemory);
		return;
	}
	consumer->setName("sweetclock-diag");
	OSData *nameData=OSData::withBytes(nameBytes,nameLength);
	OSData *pairData=OSData::withBytes(pairBytes,pairCount*kIOQcomPairBytes);
	if (!nameData||!pairData) {
		OSSafeReleaseNULL(nameData);
		OSSafeReleaseNULL(pairData);
		consumer->release();
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C1 consumer=sweetclock-diag phase=diag result=%d detail=no-properties\n",
		 kIOReturnNoMemory);
		return;
	}
	consumer->setProperty("sweet,clock-names",nameData);
	consumer->setProperty("sweet,clocks",pairData);
	nameData->release();
	pairData->release();
	unsigned votes=0, withdrawals=0, repeats=0, invalidations=0, reattempts=0;
	/* C4-06: the invalidation below is a boot-wide event, not a per-probe one.
	 * Asked once, it says what the card says; asked for every probe it would
	 * turn a demonstrated epoch change into a habit of the diagnostic. */
	bool invalidated=false;
	/* C4-04: a backend may say two local IDs are one resource. The pair is then
	 * demonstrated once, as a pair - two separate single-clock dances would show
	 * two independent enables and never the shared edge, which is the whole thing
	 * that needs proving. */
	bool pairCovered=false;
	for (unsigned i=0;i<pairCount;i++) {
		IOQcomClockHandle *handle=NULL;
		char resource[kIOQcomLogBuf];
		clockResource(resource,sizeof resource,probes[i].controller,probes[i].localID);
		result=acquireClock(consumer,probes[i].name,&handle);
		if (result!=kIOReturnSuccess) {
			SWEET_LOG_WARN("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=diag-bind result=%d\n",
			 resource,probes[i].name,result);
			continue;
		}
		IOQcomClockInfo info;
		IOQcomClockState state;
		uint32_t reason=kIOQcomDepReady;
		IOReturn infoResult=handle->copyInfo(&info);
		IOReturn stateResult=handle->copyState(&state);
		IOReturn depResult=checkDependenciesInternal(handle,&reason,false);
		/* From C4-02 on a listing probe can cast a real vote, so its result is
		 * counted: the summary must not keep claiming a run wrote nothing when
		 * one of its handles asked the channel for an on-state. */
		IOReturn enableResult=handle->enable();
		if (infoResult==kIOReturnSuccess&&enableResult==kIOReturnSuccess&&
		    (info.capabilities&kIOQcomCapEnable)) votes++;
		SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s consumer=%s token=%llu generation=%llu phase=diag result=0 info=%d state=%d deps=%d depReason=%s enable=%d caps=%#x parents=%u domain=%#x\n",
		 resource,probes[i].name,(unsigned long long)handle->token(),
		 (unsigned long long)handle->generation(),infoResult,stateResult,
		 depResult,clockDepName(reason),enableResult,info.capabilities,
		 info.possibleCount,info.domain);
		/* A paired probe is not danced one clock at a time: the pair block below
		 * covers it, and the second probe of the pair only re-proves the shared
		 * enable with its own handle. */
		bool paired=infoResult==kIOReturnSuccess&&probes[i].controller==kIOQcomCCRPMh&&
		 info.sharedWith!=0;
		/* C4-05: before the pair block shows what sharing does, this name asks
		 * for the same state a second time. The ask is legal, it is the same
		 * consumer on the same handle, and the page has just confirmed that
		 * state - so the channel is expected to answer it without a second
		 * command. This count says only that the diag made the second ask; which
		 * way the channel answered is in the C4 rows, never in this number. */
		if (paired&&enableResult==kIOReturnSuccess) {
			if (handle->enable()==kIOReturnSuccess) repeats++;
		}
		/* C4-06: now the same name asks for the same state once more, with one
		 * explicit invalidation between the two asks. The invalidation is the
		 * controlled entry and nothing else happens through it - the demand this
		 * diag placed is still standing, so nothing is withdrawn, and nothing is
		 * re-issued on the consumer's behalf. The ask that follows is a fresh
		 * consumer request like any other; because the page has just declared it
		 * does not know what the resource holds, that request cannot be answered
		 * from the cache and has to be admitted and triggered again. Which of the
		 * two happened is in the C4 rows; the counts here say only that the diag
		 * invalidated once and asked once more. */
		if (paired&&enableResult==kIOReturnSuccess&&!invalidated) {
			unsigned epoch=0;
			IOReturn invalidateResult=handle->invalidateCache(&epoch);
			SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=invalidate result=%d epoch=%u detail=explicit; confirmed state unknown, demand untouched\n",
			 resource,probes[i].name,invalidateResult,epoch);
			if (invalidateResult==kIOReturnSuccess) {
				invalidations++;
				if (handle->enable()==kIOReturnSuccess) reattempts++;
			}
			invalidated=true;
		}
		if (paired&&enableResult==kIOReturnSuccess&&!pairCovered) {
			/* The pair, in the order that makes the aggregation visible: the first
			 * name casts the vote, the second adds a demand and sends nothing, the
			 * first gives its demand back while the second still stands (no error,
			 * no command), the second is the last holder and therefore owns the one
			 * off-rung command, and the first takes the vote again so the page ends
			 * holding what it held before the block. */
			unsigned other=count;
			char partnerResource[kIOQcomLogBuf];
			for (unsigned j=0;j<count;j++)
				if (probes[j].controller==info.controller&&probes[j].localID==info.sharedWith) { other=j; break; }
			IOQcomClockHandle *partnerHandle=NULL;
			IOReturn pairResult=kIOReturnNotFound;
			if (other<count) {
				clockResource(partnerResource,sizeof partnerResource,info.controller,info.sharedWith);
				if (acquireClock(consumer,probes[other].name,&partnerHandle)!=kIOReturnSuccess)
					partnerHandle=NULL;
			} else snprintf(partnerResource,sizeof partnerResource,"cc%u:0x%x",
			 (unsigned)info.controller,(unsigned)info.sharedWith);
			bool demonstrated=false;
			if (partnerHandle) {
				IOReturn shareResult=partnerHandle->enable();
				IOReturn giveResult=handle->disable();
				IOReturn retireResult=partnerHandle->disable();
				IOReturn backResult=handle->enable();
				/* Counted the way the single-clock dance is: the probe's own entry
				 * vote was already counted above, so what a demonstration step adds
				 * is a retirement, not another entry. */
				if (giveResult==kIOReturnSuccess) withdrawals++;
				if (retireResult==kIOReturnSuccess) withdrawals++;
				pairResult=shareResult!=kIOReturnSuccess ? shareResult :
				           giveResult!=kIOReturnSuccess ? giveResult :
				           retireResult!=kIOReturnSuccess ? retireResult : backResult;
				partnerHandle->release();
				demonstrated=true;
			}
			SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=diag-pair result=%d partner=%s detail=%s\n",
			 resource,probes[i].name,pairResult,partnerResource,
			 demonstrated ? "aggregate-demonstrated" : "no-partner");
			pairCovered=demonstrated;
		} else if (paired) {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C1 resource=%s consumer=%s phase=diag-pair result=0 partner=cc%u detail=dance-covered\n",
			 resource,probes[i].name,(unsigned)info.controller);
		}
		/* C4-03: when this probe actually cast a vote and its backend says it can
		 * take one back, the same handle gives it back and then takes it again.
		 * The withdraw proves the retirement path on a real resource with a real
		 * held vote behind it; the second enable puts the boot back in the state
		 * the diag found it in, so a probe cannot be the reason this page ends up
		 * holding something different from what it held before. Both are the
		 * handle's own calls, so both are admission-checked like any consumer's. */
		if (!paired&&enableResult==kIOReturnSuccess&&(info.capabilities&kIOQcomCapDisable)) {
			if (handle->disable()==kIOReturnSuccess) {
				withdrawals++;
				(void)handle->enable();
			}
		}
		handle->release();
	}
	/* C5-01 runs after the clock listing for the same reason the listing runs
	 * after the probe loop: the domain's access prerequisite is one of the clocks
	 * above, so the row that checks it is printed after the rows that describe
	 * it. It reuses the same consumer, so a domain reference can never be a
	 * different kind of peer from the clocks in the same pass. */
	diagnoseDomains(consumer);
	/* C5-04 runs after every pass that could make it wait - the listing and the
	 * domain queries have all released by now - and before the terminal row,
	 * because that row states how many stores the whole diagnostic made. Its
	 * return is the number of samples whose divider it actually moved, which is
	 * what decides whether the terminal row may still call this pass write-free. */
	uint64_t rateStores=0;
	unsigned rates=diagnoseRate(consumer,&rateStores);
	uint64_t pllStores=0;
	(void)diagnosePlls(consumer,&pllStores);
	uint64_t arbStores=0;
	(void)diagnoseRateArbitration(consumer,&arbStores);
	uint64_t scaleStores=0;
	(void)diagnoseRateScaleUp(consumer,&scaleStores);
	uint64_t scaleDownStores=0;
	(void)diagnoseRateScaleDown(consumer,&scaleDownStores);
	diagnoseSleepDemand(consumer);
	diagnoseWakeDemand(consumer);
	diagnosePowerPlane(consumer);
	consumer->release();
	/* Outcomes: any rate, arbitration, scale or PLL store keeps the row off zero-writes. */
	SWEET_LOG_INFO("SWEET CLOCK: planID=C1 consumer=sweetclock-diag phase=diag-done result=0 detail=%s votes=%u writes=%llu withdrawals=%u controllers=%u probes=%u repeats=%u invalidations=%u reattempts=%u rates=%u\n",
	 votes?"votes-applied":(rates?"rate-applied":(rateStores?"rate-incomplete":
	 (arbStores?"arb-applied":((scaleStores||scaleDownStores)?"scale-applied":(pllStores?"pll-applied":"zero-writes"))))),votes,
	 (unsigned long long)registeredWrites(),withdrawals,registeredControllers(),
	 count,repeats,invalidations,reattempts,rates);
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */
