/* SM8150 RPMhCC backend: the C4-01 registration candidate.
 *
 * What this file does, in order: validate the node's identity and the resource
 * name it declares, match that name against the vendor table transcribed
 * below, ask the RPMh service - through its gate - what the command DB says
 * about that name, register the controller, and publish one descriptor plus
 * the declaration row that names the DB entry it came from.
 *
 * There is no mapping, no channel, no TCS slot and no store in this
 * translation unit. The RPMh block remains the only writer of the command
 * array and the only owner of the command-DB page; this backend only reads one
 * named entry through that owner and never keeps a copy of the page.
 *
 * Refusal attribution follows the card's own vocabulary, and each refusal
 * names which of the three sources disagreed: identity/property failures are
 * phase=register with detail=missing-abi, missing-variant or variant-mismatch,
 * a name the vendor
 * table does not carry is detail=unknown-resource, a name whose declared class
 * disagrees is detail=class-mismatch, and a missing or malformed DB entry is
 * detail=channel-absent / resource-absent with the DB's own verdict as
 * result=. Nothing is defaulted: a missing entry never becomes a guessed
 * address, and a malformed one never becomes a zero level.
 *
 * Nothing here is an opt-in: an image that carries the sweet,rpmhcc node gets
 * these rows, and an image that does not gets none of them. */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomRPMhCC.h"
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

#define super IOQcomClockController

OSDefineMetaClassAndStructors(IOQcomRPMhCC,IOQcomClockController);

enum : unsigned { kIOQcomLogBuf=40 };

/* The vendor rows, and the one this card registers.
 *
 * xo.lvl is bi_tcxo's ARC resource: DEFINE_CLK_RPMH_ARC(sm8150, bi_tcxo,
 * bi_tcxo_ao, "xo.lvl", 0x3, 0x0, &apps_rsc, 19200000) in clk-rpmh.c, i.e.
 * resource class ARC, on level 0x3, off level 0x0, and a rate the table
 * states rather than a register that reports it. It is the sample because the
 * *.lvl / slave-3 / levels[0]==0 namespace is the one this board already
 * proves every boot for cx.lvl, mx.lvl and mmcx.lvl; because the firmware's
 * own set-point table names xo.lvl beside those three; and because its rate
 * has a same-boot independent witness in the cc1 XO decode. The C0 inventory
 * names no RPMh clock, so this row is an evidence artifact and not a consumer
 * demand - C4-02 must not inherit a consumer from it. */
static const IOQcomRpmClock rpmhClocks[] = {
	{ "xo.lvl", 3, 0x3, 0x0, kIOQcomRpmXoHz, true },
};

/* planID=C4 rows name the controller as "rpmh" and a resource exactly as the
 * provider spells one, "cc3:0x<localID>", the same join DispCC uses. */
static void
rpmResource(char *buffer,unsigned size,uint32_t localID)
{
	if (localID) snprintf(buffer,size,"cc%u:0x%x",(unsigned)kIOQcomCCRPMh,localID);
	else snprintf(buffer,size,"rpmh");
}

const IOQcomRpmClock *
IOQcomRPMhCC::vendorEntry(const char *name)
{
	if (!name) return NULL;
	for (unsigned i=0;i<sizeof rpmhClocks/sizeof rpmhClocks[0];i++)
		if (!strcmp(rpmhClocks[i].name,name)) return &rpmhClocks[i];
	return NULL;
}

/* Identity first, and the resource name second: a node that names a different
 * variant is not this driver's node at all, so mapping or resolving anything
 * for it would be the wrong order. */
bool
IOQcomRPMhCC::validateProperties(IOService *provider)
{
	if (!provider) return false;
	OSData *abi=OSDynamicCast(OSData,provider->getProperty("sweet,rpmhcc-abi"));
	if (!abi||abi->getLength()!=4||memcmp(abi->getBytesNoCopy(),"\1\0\0\0",4)) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=missing-rpmhcc-abi\n",
		 kIOReturnBadArgument);
		return false;
	}
	OSData *variant=OSDynamicCast(OSData,provider->getProperty("sweet,rpmhcc-variant"));
	if (!variant||variant->getLength()!=4) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=missing-variant\n",
		 kIOReturnBadArgument);
		return false;
	}
	uint32_t observed=0;
	memcpy(&observed,variant->getBytesNoCopy(),4);
	if (observed!=kIOQcomRpmVariantSm8150) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=variant-mismatch observed=%#x required=%#x\n",
		 kIOReturnUnsupported,observed,(unsigned)kIOQcomRpmVariantSm8150);
		return false;
	}
	/* The command-DB key is exactly eight bytes of name. A node string that is
	 * empty, longer than that, or embedded with a NUL would be matched on a
	 * prefix or on a truncation, so each of those is refused by name. */
	OSData *name=OSDynamicCast(OSData,provider->getProperty("sweet,rpmhcc-clock-name"));
	if (!name||name->getLength()<2||name->getLength()>9) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=missing-clock-name\n",
		 kIOReturnBadArgument);
		return false;
	}
	const char *bytes=(const char *)name->getBytesNoCopy();
	unsigned length=name->getLength();
	if (!bytes||bytes[length-1]) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=clock-name-unterminated length=%u\n",
		 kIOReturnBadArgument,length);
		return false;
	}
	if (strlen(bytes)!=length-1) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=clock-name-embedded length=%u\n",
		 kIOReturnBadArgument,length);
		return false;
	}
	memset(fClockName,0,sizeof fClockName);
	memcpy(fClockName,bytes,length);
	OSData *clockClass=OSDynamicCast(OSData,provider->getProperty("sweet,rpmhcc-clock-class"));
	if (!clockClass||clockClass->getLength()!=4) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=missing-clock-class\n",
		 kIOReturnBadArgument);
		return false;
	}
	uint32_t classObserved=0;
	memcpy(&classObserved,clockClass->getBytesNoCopy(),4);
	/* The SM8150 command DB uses small slave IDs (ARC=3, VRM=4, BCM=5),
	 * carried above bit 15 in each command address. Keep the node's class
	 * bounded before matching it against the one supported vendor entry. */
	if (classObserved>255u) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=class-malformed observed=%#x\n",
		 kIOReturnBadArgument,classObserved);
		return false;
	}
	fClockClass=classObserved;
	return true;
}

/* The page's owner is an independent IOService and IOKit does not order the
 * two starts, so wait a bounded time for it to publish rather than refusing on
 * boot order alone. The ADT declares one sweet,rpmh node, and one owner for
 * one firmware page is the whole point of it: a second instance would be a
 * tree this driver does not describe, so the first published match is taken
 * and the DB verdict that follows is what decides whether the entry is real. */
SweetRPMh *
IOQcomRPMhCC::copyBackend(void)
{
	if (fBackend) return fBackend;
	OSDictionary *matching=IOService::serviceMatching("SweetRPMh");
	if (!matching) return NULL;
	SweetRPMh *backend=NULL;
	for (unsigned i=0;i<kIOQcomRpmBackendWaitTries&&!backend;i++) {
		IOService *service=IOService::copyMatchingService(matching);
		if (!service) { IOSleep(kIOQcomRpmBackendWaitMs); continue; }
		backend=OSDynamicCast(SweetRPMh,service);
		if (backend) fBackend=backend;
		else service->release();
	}
	matching->release();
	return backend;
}

/* The three-way agreement, in the order that keeps a refusal attributable:
 * the vendor table decides whether this image knows the name at all, the node
 * decides which class it claims, and the command DB decides whether the
 * address and the ladder it actually carries agree with both. */
IOReturn
IOQcomRPMhCC::resolveResources(void)
{
	char resource[kIOQcomLogBuf];
	rpmResource(resource,sizeof resource,kIOQcomRpmXoLocalID);
	const IOQcomRpmClock *vendor=vendorEntry(fClockName);
	if (!vendor) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=register result=%d detail=unknown-resource\n",
		 resource,fClockName,kIOReturnUnsupported);
		return kIOReturnUnsupported;
	}
	if (vendor->slave!=fClockClass) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=register result=%d detail=class-mismatch observed=%u declared=%u\n",
		 resource,fClockName,kIOReturnUnsupported,fClockClass,vendor->slave);
		return kIOReturnUnsupported;
	}
	SweetRPMh *backend=copyBackend();
	if (!backend) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=register result=%d detail=channel-absent\n",
		 resource,fClockName,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	SweetRPMhClockDesc desc;
	IOReturn result=backend->copyClockResource(vendor->name,vendor->slave,&desc);
	if (result!=kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=register result=%d detail=resource-absent\n",
		 resource,fClockName,result);
		releaseResources();
		return result;
	}
	fVendor=vendor;
	fDesc=desc;
	fResolved=true;
	/* The declaration row: what was agreed, and explicitly not what was read.
	 * offset=0 is CLK_RPMH_ARC_EN_OFFSET, the only field an ARC command
	 * carries; there is no readback to compare it against. */
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=access result=0 slave=%u address=%#x levels=%u offset=0 on=%#x off=%#x declared-hz=%llu rate-source=declared readback=none\n",
	 resource,fVendor->name,fDesc.slave,fDesc.address,fDesc.count,
	 fVendor->onValue,fVendor->offValue,(unsigned long long)fVendor->declaredHz);
	return kIOReturnSuccess;
}

void
IOQcomRPMhCC::releaseResources(void)
{
	OSSafeReleaseNULL(fBackend);
	fResolved=false;
	fVendor=NULL;
	fDesc=SweetRPMhClockDesc();
}

/* No access prerequisite is printed here because none is declared. The DB read
 * needs no controller to be up - the page was mapped by the owner before this
 * backend asked for anything - and a clock whose only interface is a command
 * array does not reach a register window that some other branch could gate. */
void
IOQcomRPMhCC::publishClocks(void)
{
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=rpmh phase=access result=0 channel=sweet-rpmh tcs=0 map=0 writes=0\n");
	char resource[kIOQcomLogBuf];
	rpmResource(resource,sizeof resource,kIOQcomRpmXoLocalID);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s consumer=rpmh phase=clock kind=%u halt=%u caps=%#x parents=0 domain=%#x access=%#x pinned=%u\n",
	 resource,(unsigned)kIOQcomClockVote,(unsigned)kIOQcomHaltNone,
	 (unsigned)kIOQcomCapQueryRate,0u,0u,1u);
}

bool
IOQcomRPMhCC::start(IOService *provider)
{
	if (fRegistered||fResolved) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=already-started\n",
		 kIOReturnBusy);
		return false;
	}
	if (!provider||!super::start(provider)) return false;
	if (!validateProperties(provider)) return false;
	IOReturn resolved=resolveResources();
	if (resolved!=kIOReturnSuccess) return false;
	IOQcomClockProvider *entry=NULL;
	for (unsigned i=0;i<kIOQcomRpmBackendWaitTries;i++) {
		entry=IOQcomClockProvider::publishedProvider();
		if (entry) break;
		IOSleep(kIOQcomRpmBackendWaitMs);
	}
	if (!entry) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=provider-absent\n",
		 kIOReturnNotReady);
		releaseResources();
		return false;
	}
	IOReturn result=entry->registerController(this);
	if (result!=kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=registration-refused\n",
		 result);
		releaseResources();
		return false;
	}
	fRegistered=true;
	publishClocks();
	/* The write count is the provider's own sum over every registered backend,
	 * not this driver's opinion of itself. */
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=0 controller=cc%u:0x0 clocks=1 writes=%llu\n",
	 (unsigned)kIOQcomCCRPMh,(unsigned long long)entry->registeredWrites());
	return true;
}

void
IOQcomRPMhCC::stop(IOService *provider)
{
	unsigned withdrawn=0;
	if (fRegistered) {
		IOQcomClockProvider *entry=IOQcomClockProvider::publishedProvider();
		if (entry&&entry->withdrawController(this)==kIOReturnSuccess) withdrawn=1;
		fRegistered=false;
	}
	unsigned released=fResolved?1:0;
	releaseResources();
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=rpmh phase=stop result=0 released=%u withdrawn=%u\n",
	 released,withdrawn);
	super::stop(provider);
}

void
IOQcomRPMhCC::free(void)
{
	releaseResources();
	super::free();
}

uint32_t
IOQcomRPMhCC::clockControllerID(void) const
{
	return kIOQcomCCRPMh;
}

IOReturn
IOQcomRPMhCC::copyClockInfo(uint32_t localID,IOQcomClockInfo *info)
{
	if (!info) return kIOReturnBadArgument;
	if (localID!=kIOQcomRpmXoLocalID||!fResolved) return kIOReturnNotFound;
	memset(info,0,sizeof *info);
	info->controller=kIOQcomCCRPMh;
	info->localID=localID;
	/* A vote: no halt bit exists, so None rather than a check class that would
	 * imply a status register; QueryRate is declared because the vendor table's
	 * rate can be answered without hardware; nothing else is claimed. */
	info->kind=kIOQcomClockVote;
	info->halt=kIOQcomHaltNone;
	info->capabilities=kIOQcomCapQueryRate;
	info->pinned=true;
	info->inheritedOn=false;
	return kIOReturnSuccess;
}

/* The declared answer. raw stays zero on purpose: this backend has no register
 * to put there, and a zero word that looked like a readback would be worse
 * than no word at all. readback=none in the row is the statement of that, and
 * rate-source=declared says where the number came from. */
IOReturn
IOQcomRPMhCC::copyClockState(uint32_t localID,IOQcomClockState *state)
{
	if (!state) return kIOReturnBadArgument;
	if (localID!=kIOQcomRpmXoLocalID||!fResolved||!fVendor) return kIOReturnNotFound;
	memset(state,0,sizeof *state);
	state->rateKnown=true;
	state->configuredHz=fVendor->declaredHz;
	char resource[kIOQcomLogBuf];
	rpmResource(resource,sizeof resource,localID);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s phase=decode result=0 detail=vote-declared clock=%s slave=%u address=%#x levels=%u offset=0 on=%#x off=%#x hz=%llu rate-source=declared readback=none\n",
	 resource,fVendor->name,fDesc.slave,fDesc.address,fDesc.count,
	 fVendor->onValue,fVendor->offValue,(unsigned long long)state->configuredHz);
	return kIOReturnSuccess;
}

bool
IOQcomRPMhCC::copyClockName(uint32_t localID,char *buffer,unsigned size)
{
	if (localID!=kIOQcomRpmXoLocalID||!fResolved||!fVendor||!buffer||!size) return false;
	snprintf(buffer,size,"%s",fVendor->name);
	return true;
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */