/* SM8150 RPMhCC backend: the C4-01 registration candidate.
 *
 * What this file does, in order: validate the node's identity and the resource
 * name it declares, match that name against the vendor table transcribed
 * below, ask the RPMh service - through its gate - what the command DB says
 * about that name, register the controller, and publish its descriptors plus
 * the declaration rows that name the DB entry they came from. From C4-04 the
 * node names a second alias over the same entry, and both names are published
 * as two demand counts over one vote.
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
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSData.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

#define super IOQcomClockController

OSDefineMetaClassAndStructors(IOQcomRPMhCC,IOQcomClockController);

enum : unsigned { kIOQcomLogBuf=40 };

/* The vendor rows: the resource this candidate registers, and, from C4-04, the
 * second name the vendor tree gives that same resource.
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
 * demand - C4-02 must not inherit a consumer from it.
 *
 * The second row is the same resource under its other vendor name, and the
 * vendor tree is why: clk-rpmh.c:96-131 emits both struct clk_rpmh from one
 * macro expansion, with identical res_name/en_offset/on/off/rsc/rate and a
 * peer pointer each way, varying only valid_state_mask and the published name.
 * xo.lvl declares wake|active|sleep (CLK_RPMH_APPS_RSC_STATE_MASK) and
 * xo.lvl.ao declares wake|active (CLK_RPMH_APPS_RSC_AO_STATE_MASK), so the
 * pair's whole difference is whether the sleep state is raised too. dbName is
 * the same string in both rows because the command DB is asked once per
 * resource, not once per name: two names for one resource must not be able to
 * disagree about the address they vote on. The fixture asserts that equality
 * rather than trusting this comment. */
static const IOQcomRpmClock rpmhClocks[] = {
	{ "xo.lvl", "xo.lvl", 3, 0x3, 0x0, kIOQcomRpmXoHz, true,
	  kIOQcomRpmStateActive|kIOQcomRpmStateWakeOnly|kIOQcomRpmStateSleep },
	{ "xo.lvl.ao", "xo.lvl", 3, 0x3, 0x0, kIOQcomRpmXoHz, true,
	  kIOQcomRpmStateActive|kIOQcomRpmStateWakeOnly },
};

/* One mask, printed in both places that describe this controller.
 *
 * The publication row says what the backend offers when it registers, and
 * copyClockInfo() says the same thing to whoever asks later; two literals that
 * were meant to agree did not, and the C4-03 ring caught the registration row
 * still advertising C4-02's pair while the handle answered with this card's
 * three bits.  A capability the kernel prints must come from the same expression
 * the query path returns, because the ring is read as one document: a row that
 * advertises less than the handle answers makes the handle's answer unaccounted
 * for, and a row that advertises more would be a promise no path backs. */
static const uint32_t kIOQcomRPMhCapabilities=
	kIOQcomCapQueryRate|kIOQcomCapEnable|kIOQcomCapDisable;

/* planID=C4 rows name the controller as "rpmh" and a resource exactly as the
 * provider spells one, "cc3:0x<localID>", the same join DispCC uses. */
static void
rpmResource(char *buffer,unsigned size,uint32_t localID)
{
	if (localID) snprintf(buffer,size,"cc%u:0x%x",(unsigned)kIOQcomCCRPMh,localID);
	else snprintf(buffer,size,"rpmh");
}

/* A declaration's state mask as the ring spells it: the vendor's own names, in
 * the vendor's own order, and "none" when nothing is declared. Only the bits
 * this backend transcribes exist here; it has no name for a state it never
 * saw in the table. */
static void
rpmStatesName(char *buffer,unsigned size,uint32_t states)
{
	struct { uint32_t bit; const char *name; } const names[] = {
		{ kIOQcomRpmStateActive, "active" },
		{ kIOQcomRpmStateWakeOnly, "wake-only" },
		{ kIOQcomRpmStateSleep, "sleep" },
	};
	char text[32];
	size_t used=0;
	text[0]=0;
	for (unsigned i=0;i<sizeof names/sizeof names[0];i++) {
		if (!(states&names[i].bit)) continue;
		int wrote=snprintf(text+used,sizeof text-used,"%s%s",used?",":"",names[i].name);
		if (wrote<0) break;
		used+=(size_t)wrote;
		if (used>=sizeof text) { used=sizeof text-1; break; }
	}
	snprintf(buffer,size,"%s",used?text:"none");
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
	if (!name||name->getLength()<2||name->getLength()>(unsigned)kIOQcomRpmNameMax) {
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
	/* C4-04's second name is validated exactly like the first: same bounds, same
	 * refusal names. A pair whose second half is silently dropped would register
	 * a tree that looks aggregated and is not, so absence is a refusal and not a
	 * quiet single-resource boot. */
	OSData *aliasName=OSDynamicCast(OSData,provider->getProperty("sweet,rpmhcc-alias-name"));
	if (!aliasName||aliasName->getLength()<2||aliasName->getLength()>(unsigned)kIOQcomRpmNameMax) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=missing-alias-name\n",
		 kIOReturnBadArgument);
		return false;
	}
	const char *aliasBytes=(const char *)aliasName->getBytesNoCopy();
	unsigned aliasLength=aliasName->getLength();
	if (!aliasBytes||aliasBytes[aliasLength-1]) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=alias-name-unterminated length=%u\n",
		 kIOReturnBadArgument,aliasLength);
		return false;
	}
	if (strlen(aliasBytes)!=aliasLength-1) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=alias-name-embedded length=%u\n",
		 kIOReturnBadArgument,aliasLength);
		return false;
	}
	memset(fAliasName,0,sizeof fAliasName);
	memcpy(fAliasName,aliasBytes,aliasLength);
	if (!strcmp(fClockName,fAliasName)) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=%d detail=alias-equals-primary clock=%s\n",
		 kIOReturnBadArgument,fClockName);
		return false;
	}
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
	/* The second name is a table fact, so it is settled before the channel is
	 * asked for anything: an alias this image does not know is refused without a
	 * service lookup and without a DB walk. */
	const IOQcomRpmClock *alias=vendorEntry(fAliasName);
	if (!alias) {
		char aliasResource[kIOQcomLogBuf];
		rpmResource(aliasResource,sizeof aliasResource,kIOQcomRpmXoAliasLocalID);
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=register result=%d detail=alias-unknown\n",
		 aliasResource,fAliasName,kIOReturnUnsupported);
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
	/* Both names are then resolved against that one answer, deliberately without
	 * asking the page twice: both rows carry one dbName, and two names for one
	 * resource must not be able to disagree about the address they vote on. The
	 * fixture asserts the dbName equality rather than trusting it. */
	fAlias[0].vendor=vendor;
	fAlias[0].localID=kIOQcomRpmXoLocalID;
	fAlias[0].held=false; fAlias[0].token=0;
	fAlias[0].resolved=true;
	fAlias[1].vendor=alias;
	fAlias[1].localID=kIOQcomRpmXoAliasLocalID;
	fAlias[1].held=false; fAlias[1].token=0;
	fAlias[1].resolved=true;
	fDesc=desc;
	resetSleepState();
	fResolved=true;
	/* The declaration row: what was agreed, and explicitly not what was read.
	 * offset=0 is CLK_RPMH_ARC_EN_OFFSET, the only field an ARC command
	 * carries; there is no readback to compare it against. */
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=access result=0 slave=%u address=%#x levels=%u offset=0 on=%#x off=%#x declared-hz=%llu rate-source=declared readback=none\n",
	 resource,vendor->name,fDesc.slave,fDesc.address,fDesc.count,
	 vendor->onValue,vendor->offValue,(unsigned long long)vendor->declaredHz);
	char aliasResource[kIOQcomLogBuf];
	rpmResource(aliasResource,sizeof aliasResource,kIOQcomRpmXoAliasLocalID);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=access result=0 role=alias alias-of=%s slave=%u address=%#x levels=%u offset=0 on=%#x off=%#x declared-hz=%llu rate-source=declared readback=none\n",
	 aliasResource,alias->name,resource,fDesc.slave,fDesc.address,fDesc.count,
	 alias->onValue,alias->offValue,(unsigned long long)alias->declaredHz);
	/* The pair row: the one place both state masks are named side by side.
	 * voted=active is this implementation's whole contribution; the sleep
	 * difference the vendor expresses through the mask is declared here and
	 * nowhere turned into a command, because this backend has no sleep state to
	 * command. What is not voted is the primary's mask minus `active`, which the
	 * two masks already say: the row names the difference in one word instead of
	 * repeating the arithmetic, so it stays inside the console budget. */
	char primaryStates[32],aliasStates[32];
	rpmStatesName(primaryStates,sizeof primaryStates,vendor->states);
	rpmStatesName(aliasStates,sizeof aliasStates,alias->states);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=pair result=0 primary=%s address=%#x voted=active primary-states=%s alias-states=%s detail=sleep-difference-declared-not-voted\n",
	 aliasResource,alias->name,resource,fDesc.address,
	 primaryStates,aliasStates);
	return kIOReturnSuccess;
}

void
IOQcomRPMhCC::releaseResources(void)
{
	OSSafeReleaseNULL(fBackend);
	fResolved=false;
	for (unsigned i=0;i<kIOQcomRpmClockCount;i++) {
		fAlias[i].vendor=NULL;
		fAlias[i].localID=0;
		fAlias[i].held=false;
		fAlias[i].token=0;
		fAlias[i].resolved=false;
	}
	fDesc=SweetRPMhClockDesc();
	/* The channel identity and the applied record do not outlive the mapping
	 * they were taken through: a backend that comes back starts with neither. */
	fVoteClient=fVoteToken=fVoteGeneration=0;
	fAppliedLevel=0;
	fApplied=false;
	resetSleepState();
	resetWakeState();
	OSSafeReleaseNULL(fCornerBridge);
}

/* C5-11: concrete asynchronous power-corner bridge over SweetRPMh's C4-08 ARC
 * display corner chain (CX/MX/MMCX). Lazily queries metadata and attaches its
 * own SweetRPMh consumer on first corner request so read-only/default boots
 * and unit fixtures without ARC tables incur zero extra channel calls. */
class IOQcomRPMhCornerBridge : public IOQcomPowerCornerProvider {
	OSDeclareDefaultStructors(IOQcomRPMhCornerBridge);
	SweetRPMh *fBackend;
	uint64_t fClient;
	bool fVoted;
	uint64_t fPeerClient;
	bool fPeerVoted;
	uint64_t fLastToken;
	uint32_t fLastOwnCorner;
	bool fLastIsLower;
	/* The display ARC graph pins CX at its minimum floor (on SM8150 cmd-DB,
	 * selector 2 = 64 = LOW_SVS) and never raises CX to SVS/Nominal/Turbo.
	 * Advertise only LOW_SVS here, and still verify appliedLevels[CX] >= 64
	 * on completion so a cmd-DB with a 48 rung is never rounded up to LOW_SVS. */
	static bool mapCorner(uint32_t corner,SweetDisplayCorner *out) {
		if (corner!=kIOQcomCornerLowSVS) return false;
		*out=SweetDisplayLowSVS;
		return true;
	}
	static uint32_t mapFromDisplayCorner(SweetDisplayCorner sc) {
		switch (sc) {
		case SweetDisplayLowSVS: return kIOQcomCornerLowSVS;
		case SweetDisplaySVS: return kIOQcomCornerSVS;
		case SweetDisplayNominal: return kIOQcomCornerNominal;
		case SweetDisplayTurbo: return kIOQcomCornerTurbo;
		default: return kIOQcomCornerOff;
		}
	}
public:
	static IOQcomRPMhCornerBridge *withBackend(SweetRPMh *backend) {
		if (!backend) return NULL;
		IOQcomRPMhCornerBridge *b=OSTypeAlloc(IOQcomRPMhCornerBridge);
		if (!b||!b->init()) { OSSafeReleaseNULL(b); return NULL; }
		b->fBackend=backend;
		backend->retain();
		b->fClient=0;
		b->fVoted=false;
		b->fPeerClient=0;
		b->fPeerVoted=false;
		b->fLastToken=0;
		b->fLastOwnCorner=kIOQcomCornerOff;
		b->fLastIsLower=false;
		return b;
	}
	void detachBackend(void) {
		if (fClient&&fBackend&&!fVoted) (void)fBackend->detachConsumer(fClient);
		if (fPeerClient&&fBackend&&!fPeerVoted) (void)fBackend->detachConsumer(fPeerClient);
		fClient=0;
		fPeerClient=0;
		OSSafeReleaseNULL(fBackend);
	}
	void free(void) APPLE_KEXT_OVERRIDE {
		detachBackend();
		OSObject::free();
	}
	uint32_t powerDomainID(void) const APPLE_KEXT_OVERRIDE { return kIOQcomDomainCX; }
	bool supportsCorner(uint32_t corner) const APPLE_KEXT_OVERRIDE {
		SweetDisplayCorner sc=SweetDisplayOff;
		if (!fBackend||!mapCorner(corner,&sc)) return false;
		SweetDisplayPowerInfo info;
		memset(&info,0,sizeof info);
		return fBackend->displayPowerInfo(&info)==kIOReturnSuccess&&
		 info.available&&info.supported[sc];
	}
	IOReturn requestCorner(uint32_t corner,uint64_t *token) APPLE_KEXT_OVERRIDE {
		if (token) *token=0;
		SweetDisplayCorner sc=SweetDisplayOff;
		if (!token||!mapCorner(corner,&sc)) return kIOReturnBadArgument;
		if (!fBackend) return kIOReturnNotReady;
		if (!fClient) {
			uint64_t id=0;
			IOReturn rc=fBackend->attachConsumer(&id);
			if (rc!=kIOReturnSuccess) return rc;
			fClient=id;
		}
		IOReturn rc=fBackend->requestDisplayPower(fClient,sc,token);
		if (rc==kIOReturnSuccess) {
			fVoted=true;
			fLastToken=*token;
			fLastOwnCorner=corner;
			fLastIsLower=false;
		}
		return rc;
	}
	bool supportsLowerCorner(uint32_t corner) const APPLE_KEXT_OVERRIDE {
		return fBackend&&fVoted&&(corner==kIOQcomCornerMinSVS||corner==kIOQcomCornerOff);
	}
	IOReturn lowerCorner(uint32_t corner,uint64_t *token) APPLE_KEXT_OVERRIDE {
		if (token) *token=0;
		if (!token||(corner!=kIOQcomCornerMinSVS&&corner!=kIOQcomCornerOff))
			return kIOReturnBadArgument;
		if (!fBackend) return kIOReturnNotReady;
		if (!fClient||!fVoted) return kIOReturnNotFound;
		IOReturn rc=fBackend->requestDisplayPower(fClient,SweetDisplayOff,token);
		if (rc==kIOReturnSuccess) {
			fLastToken=*token;
			fLastOwnCorner=corner;
			fLastIsLower=true;
		}
		return rc;
	}
	IOReturn retainSharedPeerCorner(uint32_t corner,uint64_t *token) APPLE_KEXT_OVERRIDE {
		if (token) *token=0;
		SweetDisplayCorner sc=SweetDisplayOff;
		if (!token||!mapCorner(corner,&sc)) return kIOReturnBadArgument;
		if (!fBackend) return kIOReturnNotReady;
		if (!fPeerClient) {
			uint64_t id=0;
			IOReturn rc=fBackend->attachConsumer(&id);
			if (rc!=kIOReturnSuccess) return rc;
			fPeerClient=id;
		}
		IOReturn rc=fBackend->requestDisplayPower(fPeerClient,sc,token);
		if (rc==kIOReturnSuccess) fPeerVoted=true;
		return rc;
	}
	IOReturn copyCornerStatus(uint64_t token,IOQcomPowerCornerStatus *status) APPLE_KEXT_OVERRIDE {
		if (!status||!token) return kIOReturnBadArgument;
		memset(status,0,sizeof *status);
		if (!fBackend||!fClient) return kIOReturnNotReady;
		SweetDisplayPowerStatus dst;
		memset(&dst,0,sizeof dst);
		IOReturn rc=fBackend->copyDisplayPowerStatus(fClient,token,&dst);
		if (rc!=kIOReturnSuccess) return rc;
		status->token=dst.token;
		status->domain=kIOQcomDomainCX;
		status->result=dst.result;
		status->appliedLevel=dst.appliedLevels[SweetDisplayCX];
		status->uncertain=dst.uncertain;
		status->ownCorner=(token==fLastToken)?fLastOwnCorner:kIOQcomCornerOff;
		status->aggregateCorner=mapFromDisplayCorner(dst.corner);
		status->corner=status->aggregateCorner;
		status->aggregateRetained=(status->aggregateCorner>status->ownCorner);
		const bool isLower=(token==fLastToken&&fLastIsLower);
		if (dst.uncertain) {
			status->state=kIOQcomPowerUncertain;
			status->confirmed=false;
		} else if (dst.state==SweetRPMhPending) {
			status->state=kIOQcomPowerPending;
			status->confirmed=false;
		} else if (dst.state==SweetRPMhComplete&&dst.result==kIOReturnSuccess&&
		 (isLower||((dst.known&(1u<<SweetDisplayCX))&&dst.appliedLevels[SweetDisplayCX]>=64u))) {
			status->state=kIOQcomPowerComplete;
			status->confirmed=true;
			if (isLower) fVoted=false;
		} else {
			status->state=kIOQcomPowerFailed;
			status->confirmed=false;
		}
		return kIOReturnSuccess;
	}
};
OSDefineMetaClassAndStructors(IOQcomRPMhCornerBridge,IOQcomPowerCornerProvider);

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
	 (unsigned)kIOQcomRPMhCapabilities,0u,0u,1u);
	/* The alias is published as a clock in its own right, with the same
	 * capabilities: the difference between the two names is which state mask
	 * the vendor declares for them, and no capability bit describes that. Both
	 * answer Enable/Disable because either one can carry the resource's single
	 * vote - the demand is per name, the command is not. */
	for (unsigned i=1;i<kIOQcomRpmClockCount;i++) {
		if (!fAlias[i].resolved) continue;
		char aliasResource[kIOQcomLogBuf];
		rpmResource(aliasResource,sizeof aliasResource,fAlias[i].localID);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s consumer=rpmh phase=clock kind=%u halt=%u caps=%#x parents=0 domain=%#x access=%#x pinned=%u alias-of=%s\n",
		 aliasResource,(unsigned)kIOQcomClockVote,(unsigned)kIOQcomHaltNone,
		 (unsigned)kIOQcomRPMhCapabilities,0u,0u,1u,resource);
	}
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
	fCornerBridge=IOQcomRPMhCornerBridge::withBackend(fBackend);
	if (fCornerBridge) (void)entry->registerPowerProvider(fCornerBridge);
	publishClocks();
	/* The write count is the provider's own sum over every registered backend,
	 * not this driver's opinion of itself. */
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=rpmh phase=register result=0 controller=cc%u:0x0 clocks=%u writes=%llu\n",
	 (unsigned)kIOQcomCCRPMh,(unsigned)kIOQcomRpmClockCount,(unsigned long long)entry->registeredWrites());
	/* C8-04: attach this single controller to IOKit's Power Plane after C4
	 * registration completes so boot log ordering and resource-level ledgers
	 * stay intact; defers cleanly if IOPMrootDomain is not yet live. */
	(void)attachPowerPlane(provider);
	return true;
}

bool
IOQcomRPMhCC::willTerminate(IOService *provider,IOOptionBits options)
{
	detachPowerPlane();
	return super::willTerminate(provider,options);
}

void
IOQcomRPMhCC::stop(IOService *provider)
{
	detachPowerPlane();
	unsigned withdrawn=0;
	if (fRegistered) {
		IOQcomClockProvider *entry=IOQcomClockProvider::publishedProvider();
		if (entry&&fCornerBridge) (void)entry->withdrawPowerProvider(fCornerBridge);
		if (entry&&entry->withdrawController(this)==kIOReturnSuccess) withdrawn=1;
		fRegistered=false;
	}
	if (fCornerBridge) {
		((IOQcomRPMhCornerBridge *)fCornerBridge)->detachBackend();
		OSSafeReleaseNULL(fCornerBridge);
	}
	/* The vote identity is handed back before the channel mapping goes away, so
	 * a consumer slot is not left behind for a boot that never returns. A refusal
	 * is not retried here: stop cannot wait longer than the page allows. */
	unsigned detached=0;
	if (fVoteClient) {
		if (fBackend&&fBackend->detachConsumer(fVoteClient)==kIOReturnSuccess) detached=1;
		fVoteClient=0;
	}
	unsigned released=fResolved?1:0;
	releaseResources();
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=rpmh phase=stop result=0 released=%u withdrawn=%u detached=%u applied=%u\n",
	 released,withdrawn,detached,fApplied?1:0);
	super::stop(provider);
}

void
IOQcomRPMhCC::free(void)
{
	detachPowerPlane();
	if (fPmLock) {
		IOLockFree(fPmLock);
		fPmLock=NULL;
	}
	releaseResources();
	super::free();
}

uint32_t
IOQcomRPMhCC::clockControllerID(void) const
{
	return kIOQcomCCRPMh;
}

/* Which published name a localID denotes, or -1 before resolution and for an id
 * this backend never published. Both names are over one resource, so the only
 * thing that differs is which demand count a call is booked against. */
int
IOQcomRPMhCC::aliasIndex(uint32_t localID) const
{
	for (unsigned i=0;i<kIOQcomRpmClockCount;i++)
		if (fAlias[i].resolved&&fAlias[i].localID==localID) return (int)i;
	return -1;
}

/* A name records one demand at a time. That is the shape the vendor tree gives
 * it too - one state bit per clk, with the counting above it in the framework -
 * and it is what makes a name's record self-healing: the next vote through this
 * name replaces whatever the name was last recorded as holding, so a demand the
 * consumer above forgot to give back cannot wedge the resource permanently. The
 * price is that a second live handle on the same name is not counted; the
 * provider above is where per-handle counting belongs, and this backend only
 * answers what the resource is holding, never how many consumers asked. */

/* True when some other name still demands the same resource: the one condition
 * under which this call may not send a command. */
bool
IOQcomRPMhCC::otherHeld(int index) const
{
	for (unsigned i=0;i<kIOQcomRpmClockCount;i++)
		if (fAlias[i].held&&(int)i!=index) return true;
	return false;
}

/* The resource's demand count, summed over its names: the number that decides
 * whether a call has to reach the channel at all. */
uint32_t
IOQcomRPMhCC::activeHolders(void) const
{
	uint32_t total=0;
	for (unsigned i=0;i<kIOQcomRpmClockCount;i++) if (fAlias[i].held) total++;
	return total;
}

/* One row per enable/disable that moved the resource's demand. holders is the
 * number of names standing after the move and alias-held whether the calling
 * name is one of them, so a shared demand and a deferred withdrawal each show
 * who else is still there. cast names the command this call was entitled to
 * issue - the neighbouring submit and ack rows say whether it landed - and
 * every row here has result=0 because a failed move is rolled back and reported
 * by the chain instead. */
void
IOQcomRPMhCC::aggregateRow(unsigned alias,const char *action,const char *cast,
 const char *detail) const
{
	char resource[kIOQcomLogBuf],line[256];
	rpmResource(resource,sizeof resource,fAlias[alias].localID);
	int length=snprintf(line,sizeof line,"SWEET CLOCK: planID=C4 resource=%s clock=%s phase=aggregate result=0 action=%s address=%#x holders=%u alias-held=%u cast=%s detail=%s",
	 resource,fAlias[alias].vendor->name,action,fDesc.address,activeHolders(),
	 fAlias[alias].held ? 1u : 0u,cast,detail);
	if (length>0) SWEET_LOG_INFO("%s\n",line);
}

IOReturn
IOQcomRPMhCC::copyClockInfo(uint32_t localID,IOQcomClockInfo *info)
{
	if (!info) return kIOReturnBadArgument;
	int index=aliasIndex(localID);
	if (index<0||!fResolved) return kIOReturnNotFound;
	memset(info,0,sizeof *info);
	info->controller=kIOQcomCCRPMh;
	info->localID=localID;
	/* A vote: no halt bit exists, so None rather than a check class that would
	 * imply a status register; QueryRate is declared because the vendor table's
	 * rate can be answered without hardware; Enable and Disable are claimed from
	 * C4-02/C4-03 on because one resource's on-state and its retirement can both
	 * be submitted through the channel. SetRate and Reset stay unclaimed: they
	 * would each need a lever this backend does not have. */
	info->kind=kIOQcomClockVote;
	info->halt=kIOQcomHaltNone;
	info->capabilities=kIOQcomRPMhCapabilities;
	info->pinned=true;
	info->inheritedOn=false;
	/* From C4-04: the name this one shares its conversion with, or zero. It is
	 * filled from the dbName equality rather than from the table's order, so a
	 * diagnostic can pair two names without knowing this backend's row layout. */
	for (unsigned i=0;i<kIOQcomRpmClockCount;i++)
		if (i!=(unsigned)index&&fAlias[i].resolved&&
		 !strcmp(fAlias[i].vendor->dbName,fAlias[index].vendor->dbName))
			info->sharedWith=fAlias[i].localID;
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
	int index=aliasIndex(localID);
	if (index<0||!fResolved) return kIOReturnNotFound;
	const IOQcomRpmClock *vendor=fAlias[index].vendor;
	memset(state,0,sizeof *state);
	state->rateKnown=true;
	state->configuredHz=vendor->declaredHz;
	char resource[kIOQcomLogBuf];
	rpmResource(resource,sizeof resource,localID);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s phase=decode result=0 detail=vote-declared clock=%s slave=%u address=%#x levels=%u offset=0 on=%#x off=%#x hz=%llu rate-source=declared readback=none\n",
	 resource,vendor->name,fDesc.slave,fDesc.address,fDesc.count,
	 vendor->onValue,vendor->offValue,(unsigned long long)state->configuredHz);
	return kIOReturnSuccess;
}

/* C4-02: one resource, one on-state, one vote. The encode step is done here
 * against the descriptor the DB already answered with, so the address and the
 * ladder index that reach the channel are this backend's own statement; the
 * channel then echoes both back in the completion, and the agreement between
 * what was asked and what was written is checked rather than assumed. Applied
 * is refreshed only from that answer: it means the AP's command was triggered
 * and acknowledged, never that the clock physically runs at the declared rate.
 * The stores are the channel's, so this backend's own write count stays zero -
 * it still owns no clock register to count.
 *
 * C4-04 adds a demand count above that: two names, one resource, one vote
 * between them. The first name to ask casts it; the second only counts. That is
 * not an optimisation of the second call but the reference semantics -
 * clk-rpmh.c keeps one aggregate per resource behind one command target, so two
 * holders cannot each own a private last-write-wins vote. The counting lives in
 * this backend and not in the C1-05 provider ledger because that ledger is keyed
 * by (controller, localID): to it these are two unrelated clocks, and the fact
 * that would have to be shared is exactly the one it cannot see from there. */
IOReturn
IOQcomRPMhCC::enableClock(uint32_t localID,uint64_t token)
{
	int index=aliasIndex(localID);
	if (index<0||!fResolved) return kIOReturnNotFound;
	IOQcomRpmAlias &alias=fAlias[index];
	const IOQcomRpmClock *vendor=alias.vendor;
	char resource[kIOQcomLogBuf];
	rpmResource(resource,sizeof resource,localID);
	if (!fBackend||!fDesc.address||!fDesc.count) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=encode result=%d detail=channel-absent\n",
		 resource,vendor->name,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	unsigned level=(unsigned)vendor->onValue;
	if (!level||level>=fDesc.count) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=encode result=%d detail=encoding-absent level=%u levels=%u\n",
		 resource,vendor->name,kIOReturnUnsupported,level,fDesc.count);
		return kIOReturnUnsupported;
	}
	/* C4-04: a second name over a resource that is already voted for has nothing
	 * to encode, and says so by not touching the channel at all. The reference
	 * implementation reaches the same place one level lower - clk-rpmh.c:176-237
	 * writes only the state bits whose aggregate changed, and this resource's
	 * active bit is already set - so this is that rule stated where both names
	 * are visible. It is a success and not a shortcut: the demand is real, it is
	 * now counted, and the vote the first holder cast serves it. */
	/* Sharing is the whole point of this card: another name already standing
	 * means the resource is voted, this call adds a demand and sends nothing -
	 * and the row says cast=none rather than pretending a command went out. */
	if (fApplied&&otherHeld(index)) {
		bool wasHeld=alias.held;
		alias.held=true; alias.token=token;
		recomputeWakeAggregate(vendor->onValue,vendor->offValue);
		if (!wasHeld) aggregateRow((unsigned)index,"enable","none","shares-held-vote");
		return kIOReturnSuccess;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=encode result=0 kind=vote halt=0 slave=%u address=%#x offset=0 level=%u levels=%u hz=%llu rate-source=declared readback=none handle=%llu\n",
	 resource,vendor->name,fDesc.slave,fDesc.address,level,fDesc.count,
	 (unsigned long long)vendor->declaredHz,(unsigned long long)token);
	/* One channel consumer for every vote this backend will ever cast. Attached
	 * on first use so a boot that never enables a clock never takes an identity
	 * it does not need, and kept until stop so a second vote is not a second
	 * consumer with its own ledger slot. */
	if (!fVoteClient) {
		uint64_t id=0;
		IOReturn attached=fBackend->attachConsumer(&id);
		if (attached!=kIOReturnSuccess) {
			SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=attach result=%d detail=client-refused\n",
			 resource,vendor->name,attached);
			return attached;
		}
		fVoteClient=id;
		SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=attach result=0 client=%llu; one channel consumer for this backend's votes\n",
		 resource,vendor->name,(unsigned long long)id);
	}
	uint64_t vote=0;
	/* C4-05: the channel answers synchronously when it already confirmed this
	 * exact state, so the caller knows before it prints anything whether a
	 * command exists. A hit prints no submit row: nothing was admitted, and a
	 * row saying it was would be the one false statement this card exists to
	 * prevent. */
	bool cached=false;
	IOReturn submitted=fBackend->requestClockVote(fVoteClient,localID,fDesc,level,&vote,&cached);
	if (submitted!=kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=submit result=%d detail=not-accepted token=%llu\n",
		 resource,vendor->name,submitted,(unsigned long long)vote);
		return submitted;
	}
	if (!cached)
		SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=submit result=0 token=%llu kind=clock-vote address=%#x level=%u; admitted, not yet triggered\n",
		 resource,vendor->name,(unsigned long long)vote,fDesc.address,level);
	/* Poll the channel's own record. Pending is waited out, never converted into
	 * success by elapsed time, and a Failed answer is reported with the channel's
	 * result rather than retried. */
	SweetClockVoteStatus status;
	memset(&status,0,sizeof status);
	IOReturn polled=kIOReturnNotReady;
	for (unsigned i=0;i<kIOQcomRpmVoteWaitTries;i++) {
		polled=fBackend->copyClockVoteStatus(fVoteClient,vote,&status);
		if (polled!=kIOReturnSuccess) break;
		if (status.state!=SweetRPMhPending) break;
		IOSleep(kIOQcomRpmVoteWaitMs);
	}
	if (polled!=kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=%d detail=status-absent token=%llu\n",
		 resource,vendor->name,polled,(unsigned long long)vote);
		return polled;
	}
	if (status.state==SweetRPMhPending) {
		/* The channel may still finish this vote; this side simply stopped
		 * waiting, so nothing is recorded as applied and the next attempt asks
		 * again instead of reusing a token this backend cannot vouch for. */
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=%d detail=ack-timeout state=%u token=%llu; no local applied\n",
		 resource,vendor->name,kIOReturnTimeout,status.state,(unsigned long long)vote);
		return kIOReturnTimeout;
	}
	if (status.state!=SweetRPMhComplete||!status.applied) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=%d detail=ack-failed state=%u rc=%#x uncertain=%u token=%llu\n",
		 resource,vendor->name,(unsigned)status.result,status.state,
		 (unsigned)status.result,status.uncertain?1u:0u,(unsigned long long)vote);
		return status.result!=kIOReturnSuccess ? status.result : kIOReturnIOError;
	}
	/* Independent comparison of the encoding: the completion carries the address
	 * and level it wrote, and they must be the ones this backend asked for. */
	if (status.address!=fDesc.address||status.level!=level) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=%d detail=encoding-mismatch asked=%#x/%u wrote=%#x/%u token=%llu\n",
		 resource,vendor->name,kIOReturnIOError,fDesc.address,level,
		 status.address,status.level,(unsigned long long)vote);
		return kIOReturnIOError;
	}
	fApplied=true;
	fAppliedLevel=status.level;
	fVoteToken=status.token;
	fVoteGeneration=status.generation;
	/* C4-05: the answer came from a state this channel had already confirmed,
	 * so the record this name holds is the state, not a new command: the vote
	 * token it keeps is its own handle token, and the row names the command that
	 * supplied the confirmation instead of inventing one. The encoding check
	 * above ran for this answer too - a cached reply still has to say which
	 * address and which rung it is standing for. */
	if (status.cached) {
		SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=0 token=%llu source-token=%llu applied=1 address=%#x level=%u verdict=cache-hit; confirmed state reused, no command sent\n",
		 resource,vendor->name,(unsigned long long)status.token,
		 (unsigned long long)status.sourceToken,status.address,status.level);
		{bool wasHeld=alias.held;
		 alias.held=true; alias.token=token;
		 recomputeWakeAggregate(vendor->onValue,vendor->offValue);
		 if (!wasHeld) aggregateRow((unsigned)index,"enable","none","confirmed-state");}
		return kIOReturnSuccess;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=0 token=%llu generation=%llu applied=1 address=%#x level=%u verdict=complete; own command complete, remote aggregate and physical rate unverified\n",
	 resource,vendor->name,(unsigned long long)status.token,
	 (unsigned long long)status.generation,status.address,status.level);
	/* This name now owns the vote that was just cast. A repeat enable from the
	 * same name re-votes and replaces the record; a vote path taken while the
	 * name was recorded as held means the record was stale, and this assignment
	 * is the repair - either way the count did not move, so no aggregate row. */
	{bool wasHeld=alias.held;
	 alias.held=true; alias.token=token;
	 recomputeWakeAggregate(vendor->onValue,vendor->offValue);
	 if (!wasHeld) aggregateRow((unsigned)index,"enable","vote","first-holder");}
	return kIOReturnSuccess;
}

/* C4-03: give back the ACTIVE vote this backend took. The word being written is
 * the vendor table's own off value - the descriptor's first rung - because that
 * is what "this master no longer asks for the resource" looks like in an ARC
 * class command; it is not a request for the clock to stop, and this backend
 * never says it was one. The withdrawal is checked against the state this
 * backend actually holds rather than against the caller's intent: a disable with
 * no applied vote is refused before it touches the channel, because there is
 * nothing to retire and a write would be a vote wearing the opposite name.
 * Applied is cleared only from a completion that proved the command landed, so
 * every other exit leaves the ledger exactly as it was and the next attempt
 * asks the same question again. The stores are still the channel's: this
 * backend owns no clock register and its write count stays zero.
 *
 * C4-04: a withdrawal is per name, but a command is per resource. While another
 * name still demands the resource the aggregate does not change, so this call
 * writes nothing and returns success after dropping only its own count - the
 * vote the resource holds belongs to whoever is left, and calling that a failure
 * would deny the caller the demand it really did withdraw. The last holder is
 * the only one that retires, and it retires once. */
IOReturn
IOQcomRPMhCC::disableClock(uint32_t localID,uint64_t token)
{
	int index=aliasIndex(localID);
	if (index<0||!fResolved) return kIOReturnNotFound;
	IOQcomRpmAlias &alias=fAlias[index];
	const IOQcomRpmClock *vendor=alias.vendor;
	char resource[kIOQcomLogBuf];
	rpmResource(resource,sizeof resource,localID);
	/* Nothing to retire: either this name demands nothing, or the resource holds
	 * no vote this backend could withdraw. Both refuse before the channel, and
	 * neither is a hardware answer. */
	if (!alias.held||alias.token!=token||!fApplied) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=encode result=%d detail=no-held-vote handle=%llu\n",
		 resource,vendor->name,kIOReturnNotPermitted,(unsigned long long)token);
		return kIOReturnNotPermitted;
	}
	if (!fBackend||!fDesc.address||!fDesc.count||!fVoteClient) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=encode result=%d detail=channel-absent\n",
		 resource,vendor->name,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	unsigned level=(unsigned)vendor->offValue;
	if (level>=fDesc.count) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=encode result=%d detail=encoding-absent level=%u levels=%u\n",
		 resource,vendor->name,kIOReturnUnsupported,level,fDesc.count);
		return kIOReturnUnsupported;
	}
	/* C4-04: another name still demands this resource, so the aggregate does not
	 * change and this call must not write anything. Its own demand is dropped
	 * here - deferring the work is not deferring the bookkeeping - and the
	 * success is honest: what this caller asked to withdraw is withdrawn, while
	 * the clock's vote, which is the resource's and not this name's, stays. */
	if (activeHolders()>1) {
		alias.held=false; alias.token=0;
		recomputeWakeAggregate(vendor->onValue,vendor->offValue);
		aggregateRow((unsigned)index,"disable","none","still-held");
		return kIOReturnSuccess;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=encode result=0 kind=withdraw halt=0 slave=%u address=%#x offset=0 level=%u levels=%u hz=%llu rate-source=declared readback=none handle=%llu\n",
	 resource,vendor->name,fDesc.slave,fDesc.address,level,fDesc.count,
	 (unsigned long long)vendor->declaredHz,(unsigned long long)token);
	uint64_t withdraw=0;
	bool cached=false;
	IOReturn submitted=fBackend->requestClockWithdrawal(fVoteClient,localID,fDesc,level,&withdraw,
		&cached);
	if (submitted!=kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=submit result=%d detail=not-accepted token=%llu\n",
		 resource,vendor->name,submitted,(unsigned long long)withdraw);
		return submitted;
	}
	if (!cached)
		SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=submit result=0 token=%llu kind=clock-withdraw address=%#x level=%u; admitted, not yet triggered\n",
		 resource,vendor->name,(unsigned long long)withdraw,fDesc.address,level);
	SweetClockVoteStatus status;
	memset(&status,0,sizeof status);
	IOReturn polled=kIOReturnNotReady;
	for (unsigned i=0;i<kIOQcomRpmVoteWaitTries;i++) {
		polled=fBackend->copyClockVoteStatus(fVoteClient,withdraw,&status);
		if (polled!=kIOReturnSuccess) break;
		if (status.state!=SweetRPMhPending) break;
		IOSleep(kIOQcomRpmVoteWaitMs);
	}
	if (polled!=kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=%d detail=status-absent token=%llu\n",
		 resource,vendor->name,polled,(unsigned long long)withdraw);
		return polled;
	}
	if (status.state==SweetRPMhPending) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=%d detail=ack-timeout state=%u token=%llu; no local withdrawal\n",
		 resource,vendor->name,kIOReturnTimeout,status.state,(unsigned long long)withdraw);
		return kIOReturnTimeout;
	}
	if (status.state!=SweetRPMhComplete||!status.applied) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=%d detail=ack-failed state=%u rc=%#x uncertain=%u token=%llu\n",
		 resource,vendor->name,(unsigned)status.result,status.state,
		 (unsigned)status.result,status.uncertain?1u:0u,(unsigned long long)withdraw);
		return status.result!=kIOReturnSuccess ? status.result : kIOReturnIOError;
	}
	if (status.address!=fDesc.address||status.level!=level) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=%d detail=encoding-mismatch asked=%#x/%u wrote=%#x/%u token=%llu\n",
		 resource,vendor->name,kIOReturnIOError,fDesc.address,level,
		 status.address,status.level,(unsigned long long)withdraw);
		return kIOReturnIOError;
	}
	/* Cleared only here: the ledger now says this backend holds nothing, and the
	 * token/generation kept are the ones that proved it. */
	fApplied=false;
	alias.held=false; alias.token=0;
	fAppliedLevel=0;
	fVoteToken=status.token;
	fVoteGeneration=status.generation;
	recomputeWakeAggregate(vendor->onValue,vendor->offValue);
	/* C4-05: a withdrawal can only be answered from the cache while the page
	 * still holds the vote it retires - and the completion that confirmed the
	 * off rung is the same completion that cleared that record, so the ordinary
	 * path is the only one reachable today. The branch exists so the two
	 * directions stay defined the same way, and so a future card that keeps a
	 * demand across a withdrawal cannot inherit a submit row it did not send. */
	if (status.cached) {
		SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=0 token=%llu source-token=%llu withdrawn=1 address=%#x level=%u verdict=cache-hit; confirmed state reused, no retire command sent\n",
		 resource,vendor->name,(unsigned long long)status.token,
		 (unsigned long long)status.sourceToken,status.address,status.level);
		return kIOReturnSuccess;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C4 resource=%s clock=%s phase=ack result=0 token=%llu generation=%llu withdrawn=1 address=%#x level=%u verdict=complete; own retire command complete, remote aggregate and physical rate unverified\n",
	 resource,vendor->name,(unsigned long long)status.token,
	 (unsigned long long)status.generation,status.address,status.level);
	aggregateRow((unsigned)index,"disable","withdraw","last-holder");
	return kIOReturnSuccess;
}

/* C4-06: one explicit invalidation, forwarded to the channel that holds the
 * confirmed state.
 *
 * The whole point of putting this here rather than in the channel's public
 * surface is the word "controlled": the caller has to be bound to this resource
 * through a handle, and what it reaches is exactly the one channel this backend
 * votes on. Nothing else is reachable - not another controller's cache, not the
 * PMIC's, not a resource this backend never resolved - because the call carries
 * no address at all and asks the channel to forget what it confirmed as a
 * whole.
 *
 * The holder counts stay untouched. They are demand, the channel's record is
 * transport, and an invalidation that also dropped a holder would be a
 * withdrawal in disguise - the one thing this card says it is not. */
IOReturn
IOQcomRPMhCC::invalidateCache(unsigned *epoch)
{
	if (epoch) *epoch=0;
	if (!fBackend||!fResolved) return kIOReturnNotReady;
	unsigned now=0;
	IOReturn result=fBackend->invalidateClockCache("explicit",&now);
	if (result!=kIOReturnSuccess) return result;
	if (epoch) *epoch=now;
	return kIOReturnSuccess;
}

/* C8-01: software-only SLEEP state-set demand ledger. Strictly decoupled from
 * ACTIVE votes, transport cache invalidation, and hardware TCS writes. */
void
IOQcomRPMhCC::resetSleepState(void)
{
	memset(fSleepHolders,0,sizeof fSleepHolders);
	fSleepDesiredLevel=0;
	fSleepConfirmedValid=false;
	fSleepConfirmedLevel=0;
	fSleepDirty=false;
	fSleepRevisions=0;
}

uint32_t
IOQcomRPMhCC::sleepHolderCount(void) const
{
	uint32_t total=0;
	for (unsigned i=0;i<kIOQcomRpmSleepSlots;i++)
		if (fSleepHolders[i].active) total++;
	return total;
}

int
IOQcomRPMhCC::findSleepHolder(uint32_t localID,uint64_t token) const
{
	if (!token) return -1;
	for (unsigned i=0;i<kIOQcomRpmSleepSlots;i++)
		if (fSleepHolders[i].active&&fSleepHolders[i].localID==localID&&
		    fSleepHolders[i].token==token)
			return (int)i;
	return -1;
}

void
IOQcomRPMhCC::recomputeSleepAggregate(uint32_t offValue)
{
	uint32_t desired=offValue;
	for (unsigned i=0;i<kIOQcomRpmSleepSlots;i++)
		if (fSleepHolders[i].active&&fSleepHolders[i].level>desired)
			desired=fSleepHolders[i].level;
	fSleepDesiredLevel=desired;
	fSleepDirty=fSleepConfirmedValid
	    ? (fSleepDesiredLevel!=fSleepConfirmedLevel)
	    : (fSleepDesiredLevel!=offValue);
}

void
IOQcomRPMhCC::fillSleepState(int aliasIdx,uint64_t token,
 IOQcomClockSleepState *out) const
{
	if (!out) return;
	memset(out,0,sizeof *out);
	if (aliasIdx<0||aliasIdx>=(int)kIOQcomRpmClockCount||!fAlias[aliasIdx].resolved)
		return;
	const IOQcomRpmAlias &alias=fAlias[aliasIdx];
	const IOQcomRpmClock *vendor=alias.vendor;
	out->controller=kIOQcomCCRPMh;
	out->localID=alias.localID;
	out->address=fDesc.address;
	out->stateMask=vendor->states;
	out->supported=(vendor->states&kIOQcomRpmStateSleep)!=0;
	if (token) {
		out->aliasHeld=findSleepHolder(alias.localID,token)>=0;
	} else {
		bool any=false;
		for (unsigned i=0;i<kIOQcomRpmSleepSlots;i++)
			if (fSleepHolders[i].active&&fSleepHolders[i].localID==alias.localID) {
				any=true; break;
			}
		out->aliasHeld=any;
	}
	out->sleepHolders=sleepHolderCount();
	out->desiredLevel=fSleepDesiredLevel;
	out->confirmedValid=fSleepConfirmedValid;
	out->confirmedLevel=fSleepConfirmedLevel;
	out->dirty=fSleepDirty;
	out->activeHolders=activeHolders();
	out->activeLevel=fAppliedLevel;
	out->activeApplied=fApplied;
	out->activeToken=fVoteToken;
	out->activeGeneration=fVoteGeneration;
	out->revisions=fSleepRevisions;
}

IOReturn
IOQcomRPMhCC::setSleepDemand(uint32_t localID,uint64_t token,bool demand,
 IOQcomClockSleepState *state)
{
	if (state) memset(state,0,sizeof *state);
	int index=aliasIndex(localID);
	if (index<0||!fResolved) return kIOReturnNotFound;
	const IOQcomRpmClock *vendor=fAlias[index].vendor;
	char resource[kIOQcomLogBuf];
	rpmResource(resource,sizeof resource,localID);
	if (!(vendor->states&kIOQcomRpmStateSleep)) {
		char statesBuf[32];
		rpmStatesName(statesBuf,sizeof statesBuf,vendor->states);
		fillSleepState(index,token,state);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=%s clock=%s phase=sleep-set result=%d detail=sleep-unsupported states=%s dirty=%u; software-only, no TCS write\n",
		 resource,vendor->name,kIOReturnUnsupported,statesBuf,fSleepDirty?1u:0u);
		return kIOReturnUnsupported;
	}
	if (!token) {
		fillSleepState(index,token,state);
		return kIOReturnBadArgument;
	}
	int slot=findSleepHolder(localID,token);
	if (demand) {
		if (slot<0) {
			unsigned freeSlot=kIOQcomRpmSleepSlots;
			for (unsigned i=0;i<kIOQcomRpmSleepSlots;i++)
				if (!fSleepHolders[i].active) { freeSlot=i; break; }
			if (freeSlot>=kIOQcomRpmSleepSlots) {
				fillSleepState(index,token,state);
				return kIOReturnNoResources;
			}
			fSleepHolders[freeSlot].active=true;
			fSleepHolders[freeSlot].localID=localID;
			fSleepHolders[freeSlot].token=token;
			fSleepHolders[freeSlot].level=vendor->onValue;
			fSleepRevisions++;
			recomputeSleepAggregate(vendor->offValue);
		}
		fillSleepState(index,token,state);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=%s clock=%s phase=sleep-set result=0 action=demand handle=%llu holders=%u desired=%#x confirmed=%u/%#x dirty=%u active-holders=%u active-level=%#x rev=%u; software-only, no TCS write\n",
		 resource,vendor->name,(unsigned long long)token,sleepHolderCount(),
		 fSleepDesiredLevel,fSleepConfirmedValid?1u:0u,fSleepConfirmedLevel,
		 fSleepDirty?1u:0u,activeHolders(),fAppliedLevel,fSleepRevisions);
		return kIOReturnSuccess;
	}
	if (slot<0) {
		fillSleepState(index,token,state);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=%s clock=%s phase=sleep-set result=%d detail=no-sleep-demand handle=%llu dirty=%u; software-only, no TCS write\n",
		 resource,vendor->name,kIOReturnNotPermitted,(unsigned long long)token,
		 fSleepDirty?1u:0u);
		return kIOReturnNotPermitted;
	}
	fSleepHolders[slot].active=false;
	fSleepHolders[slot].localID=0;
	fSleepHolders[slot].token=0;
	fSleepHolders[slot].level=0;
	fSleepRevisions++;
	recomputeSleepAggregate(vendor->offValue);
	fillSleepState(index,token,state);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=%s clock=%s phase=sleep-set result=0 action=withdraw handle=%llu holders=%u desired=%#x confirmed=%u/%#x dirty=%u active-holders=%u active-level=%#x rev=%u; software-only, no TCS write\n",
	 resource,vendor->name,(unsigned long long)token,sleepHolderCount(),
	 fSleepDesiredLevel,fSleepConfirmedValid?1u:0u,fSleepConfirmedLevel,
	 fSleepDirty?1u:0u,activeHolders(),fAppliedLevel,fSleepRevisions);
	return kIOReturnSuccess;
}

IOReturn
IOQcomRPMhCC::copySleepState(uint32_t localID,uint64_t token,
 IOQcomClockSleepState *state)
{
	if (!state) return kIOReturnBadArgument;
	int index=aliasIndex(localID);
	if (index<0||!fResolved) {
		memset(state,0,sizeof *state);
		return kIOReturnNotFound;
	}
	fillSleepState(index,token,state);
	return kIOReturnSuccess;
}

/* C8-02: software-only WAKE state-set demand ledger with explicit
 * kIOQcomWakePolicyActiveFloor policy owned strictly by IOQcomRPMhCC.
 * Never writes TCS hardware, never triggers ACTIVE doorbells, and never
 * mutates SLEEP or ACTIVE ledgers. */
void
IOQcomRPMhCC::resetWakeState(void)
{
	memset(fWakeHolders,0,sizeof fWakeHolders);
	fWakeExplicitDesiredLevel=0;
	fWakeDesiredLevel=0;
	fWakeConfirmedValid=false;
	fWakeConfirmedLevel=0;
	fWakeDirty=false;
	fWakeRevisions=0;
}

uint32_t
IOQcomRPMhCC::wakeHolderCount(void) const
{
	uint32_t total=0;
	for (unsigned i=0;i<kIOQcomRpmWakeSlots;i++)
		if (fWakeHolders[i].active) total++;
	return total;
}

int
IOQcomRPMhCC::findWakeHolder(uint32_t localID,uint64_t token) const
{
	if (!token) return -1;
	for (unsigned i=0;i<kIOQcomRpmWakeSlots;i++)
		if (fWakeHolders[i].active&&fWakeHolders[i].localID==localID&&
		    fWakeHolders[i].token==token)
			return (int)i;
	return -1;
}

int
IOQcomRPMhCC::findWakeTokenConflict(uint32_t localID,uint64_t token) const
{
	if (!token) return -1;
	for (unsigned i=0;i<kIOQcomRpmWakeSlots;i++)
		if (fWakeHolders[i].active&&fWakeHolders[i].token==token&&
		    fWakeHolders[i].localID!=localID)
			return (int)i;
	return -1;
}

void
IOQcomRPMhCC::recomputeWakeAggregate(uint32_t onValue,uint32_t offValue)
{
	uint32_t expDesired=offValue;
	for (unsigned i=0;i<kIOQcomRpmWakeSlots;i++)
		if (fWakeHolders[i].active&&fWakeHolders[i].level>expDesired)
			expDesired=fWakeHolders[i].level;
	fWakeExplicitDesiredLevel=expDesired;
	uint32_t activeFloor=activeHolders()>0u?onValue:offValue;
	fWakeDesiredLevel=expDesired>activeFloor?expDesired:activeFloor;
	fWakeDirty=fWakeConfirmedValid
	    ? (fWakeDesiredLevel!=fWakeConfirmedLevel)
	    : (fWakeDesiredLevel!=offValue);
}

void
IOQcomRPMhCC::fillWakeState(int aliasIdx,uint64_t token,
 IOQcomClockWakeState *out) const
{
	if (!out) return;
	memset(out,0,sizeof *out);
	if (aliasIdx<0||aliasIdx>=(int)kIOQcomRpmClockCount||!fAlias[aliasIdx].resolved)
		return;
	const IOQcomRpmAlias &alias=fAlias[aliasIdx];
	const IOQcomRpmClock *vendor=alias.vendor;
	out->controller=kIOQcomCCRPMh;
	out->localID=alias.localID;
	out->address=fDesc.address;
	out->stateMask=vendor->states;
	out->policy=kIOQcomWakePolicyActiveFloor;
	out->supported=(vendor->states&kIOQcomRpmStateWakeOnly)!=0;
	if (token) {
		out->aliasHeld=findWakeHolder(alias.localID,token)>=0;
	} else {
		bool any=false;
		for (unsigned i=0;i<kIOQcomRpmWakeSlots;i++)
			if (fWakeHolders[i].active&&fWakeHolders[i].localID==alias.localID) {
				any=true; break;
			}
		out->aliasHeld=any;
	}
	out->explicitHolders=wakeHolderCount();
	out->explicitDesiredLevel=fWakeExplicitDesiredLevel;
	out->activeLinked=activeHolders()>0u;
	out->desiredLevel=fWakeDesiredLevel;
	out->confirmedValid=fWakeConfirmedValid;
	out->confirmedLevel=fWakeConfirmedLevel;
	out->dirty=fWakeDirty;
	out->sleepHolders=sleepHolderCount();
	out->sleepDesiredLevel=fSleepDesiredLevel;
	out->sleepDirty=fSleepDirty;
	out->activeHolders=activeHolders();
	out->activeLevel=fAppliedLevel;
	out->activeApplied=fApplied;
	out->activeToken=fVoteToken;
	out->activeGeneration=fVoteGeneration;
	out->revisions=fWakeRevisions;
}

IOReturn
IOQcomRPMhCC::setWakeDemand(uint32_t localID,uint64_t token,bool demand,
 uint32_t requestedLevel,IOQcomClockWakeState *state)
{
	if (state) memset(state,0,sizeof *state);
	int index=aliasIndex(localID);
	if (index<0||!fResolved) return kIOReturnNotFound;
	const IOQcomRpmClock *vendor=fAlias[index].vendor;
	char resource[kIOQcomLogBuf];
	rpmResource(resource,sizeof resource,localID);
	if (!(vendor->states&kIOQcomRpmStateWakeOnly)) {
		char statesBuf[32];
		rpmStatesName(statesBuf,sizeof statesBuf,vendor->states);
		fillWakeState(index,token,state);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=%s clock=%s phase=wake-set result=%d detail=wake-unsupported states=%s dirty=%u; software-only, no TCS write\n",
		 resource,vendor->name,kIOReturnUnsupported,statesBuf,fWakeDirty?1u:0u);
		return kIOReturnUnsupported;
	}
	if (!token) {
		fillWakeState(index,token,state);
		return kIOReturnBadArgument;
	}
	/* Refuse unintended cross-alias overwrite: a token already bound under one
	 * alias cannot be silently overwritten or withdrawn under the peer alias. */
	int conflict=findWakeTokenConflict(localID,token);
	if (conflict>=0) {
		fillWakeState(index,token,state);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=%s clock=%s phase=wake-set result=%d detail=cross-alias-overwrite handle=%llu owner-id=%u holders=%u rev=%u; software-only, no TCS write\n",
		 resource,vendor->name,kIOReturnNotPermitted,(unsigned long long)token,
		 fWakeHolders[conflict].localID,wakeHolderCount(),fWakeRevisions);
		return kIOReturnNotPermitted;
	}
	if (demand&&requestedLevel!=0u&&requestedLevel!=vendor->onValue) {
		fillWakeState(index,token,state);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=%s clock=%s phase=wake-set result=%d detail=unsupported-level handle=%llu level=%#x want=%#x rev=%u; software-only, no TCS write\n",
		 resource,vendor->name,kIOReturnBadArgument,(unsigned long long)token,
		 requestedLevel,vendor->onValue,fWakeRevisions);
		return kIOReturnBadArgument;
	}
	int slot=findWakeHolder(localID,token);
	if (demand) {
		uint32_t level=requestedLevel?requestedLevel:vendor->onValue;
		if (slot<0) {
			unsigned freeSlot=kIOQcomRpmWakeSlots;
			for (unsigned i=0;i<kIOQcomRpmWakeSlots;i++)
				if (!fWakeHolders[i].active) { freeSlot=i; break; }
			if (freeSlot>=kIOQcomRpmWakeSlots) {
				fillWakeState(index,token,state);
				return kIOReturnNoResources;
			}
			fWakeHolders[freeSlot].active=true;
			fWakeHolders[freeSlot].localID=localID;
			fWakeHolders[freeSlot].token=token;
			fWakeHolders[freeSlot].level=level;
			fWakeRevisions++;
			recomputeWakeAggregate(vendor->onValue,vendor->offValue);
		}
		fillWakeState(index,token,state);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=%s clock=%s phase=wake-set result=0 action=demand handle=%llu holders=%u exp=%#x desired=%#x linked=%u confirmed=%u/%#x dirty=%u sleep=%#x rev=%u; software-only, no TCS write\n",
		 resource,vendor->name,(unsigned long long)token,wakeHolderCount(),
		 fWakeExplicitDesiredLevel,fWakeDesiredLevel,
		 activeHolders()>0u?1u:0u,fWakeConfirmedValid?1u:0u,
		 fWakeConfirmedLevel,fWakeDirty?1u:0u,fSleepDesiredLevel,fWakeRevisions);
		return kIOReturnSuccess;
	}
	if (slot<0) {
		fillWakeState(index,token,state);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=%s clock=%s phase=wake-set result=%d detail=no-wake-demand handle=%llu desired=%#x linked=%u dirty=%u; software-only, no TCS write\n",
		 resource,vendor->name,kIOReturnNotPermitted,(unsigned long long)token,
		 fWakeDesiredLevel,activeHolders()>0u?1u:0u,fWakeDirty?1u:0u);
		return kIOReturnNotPermitted;
	}
	fWakeHolders[slot].active=false;
	fWakeHolders[slot].localID=0;
	fWakeHolders[slot].token=0;
	fWakeHolders[slot].level=0;
	fWakeRevisions++;
	recomputeWakeAggregate(vendor->onValue,vendor->offValue);
	fillWakeState(index,token,state);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C8 resource=%s clock=%s phase=wake-set result=0 action=withdraw handle=%llu holders=%u exp=%#x desired=%#x linked=%u confirmed=%u/%#x dirty=%u sleep=%#x rev=%u; software-only, no TCS write\n",
	 resource,vendor->name,(unsigned long long)token,wakeHolderCount(),
	 fWakeExplicitDesiredLevel,fWakeDesiredLevel,
	 activeHolders()>0u?1u:0u,fWakeConfirmedValid?1u:0u,
	 fWakeConfirmedLevel,fWakeDirty?1u:0u,fSleepDesiredLevel,fWakeRevisions);
	return kIOReturnSuccess;
}

IOReturn
IOQcomRPMhCC::copyWakeState(uint32_t localID,uint64_t token,
 IOQcomClockWakeState *state)
{
	if (!state) return kIOReturnBadArgument;
	int index=aliasIndex(localID);
	if (index<0||!fResolved) {
		memset(state,0,sizeof *state);
		return kIOReturnNotFound;
	}
	fillWakeState(index,token,state);
	return kIOReturnSuccess;
}

/* C8-04: IOKit Power Plane lifecycle & state declaration for IOQcomRPMhCC.
 * Two states satisfy registerPowerDriver()'s minimum:
 *   0 = OFF (declared, NOT hardware-supported yet -> explicitly refused)
 *   1 = ON  (kIOPMPowerOn | kIOPMDeviceUsable)
 * Leaf lock fPmLock is never held across PMinit/joinPMtree/registerPowerDriver/
 * PMstop or external provider calls; PM callbacks never call back into
 * IOQcomClockProvider or SweetRPMh. */
enum : unsigned long {
	kIOQcomRpmPowerStateOff=0,
	kIOQcomRpmPowerStateOn=1,
	kIOQcomRpmPowerStateCount=2
};

static IOPMPowerState kIOQcomRpmPowerStates[kIOQcomRpmPowerStateCount]={
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn|kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

bool
IOQcomRPMhCC::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) fPmLock=IOLockAlloc();
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	if (fPmRegistered&&!fPmStopping) {
		IOLockUnlock(fPmLock);
		return true;
	}
	fPmProvider=provider;
	fPmStopping=false;
	if (!provider||!IOService::getPMRootDomain()) {
		fPmAttachState=kIOQcomPmDeferred;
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

	IOReturn rc=registerPowerDriver(this,kIOQcomRpmPowerStates,kIOQcomRpmPowerStateCount);
	if (rc!=kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmInitialized=false;
		fPmJoined=false;
		fPmRegistered=false;
		fPmAttachState=kIOQcomPmFailed;
		fPmLastRefusal=rc;
		IOLockUnlock(fPmLock);
		return false;
	}
	IOLockLock(fPmLock);
	fPmRegistered=true;
	fPmCurrentState=(uint32_t)kIOQcomRpmPowerStateOn;
	fPmAttachState=kIOQcomPmAttached;
	IOLockUnlock(fPmLock);
	return true;
}

bool
IOQcomRPMhCC::retryPowerPlaneAttach(void)
{
	IOService *provider=NULL;
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	bool canRetry=(fPmAttachState==kIOQcomPmDeferred)&&!fPmStopping&&
	              !fPmRegistered&&(fPmProvider!=NULL);
	if (canRetry) provider=fPmProvider;
	IOLockUnlock(fPmLock);
	if (!canRetry) return false;
	return attachPowerPlane(provider);
}

void
IOQcomRPMhCC::detachPowerPlane(void)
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
		if (needStop||fPmAttachState!=kIOQcomPmDetached)
			fPmAttachState=kIOQcomPmStopped;
		IOLockUnlock(fPmLock);
	} else {
		needStop=fPmInitialized;
		fPmStopping=true;
		fPmProvider=NULL;
		fPmInitialized=false;
		fPmJoined=false;
		fPmRegistered=false;
		if (needStop) fPmAttachState=kIOQcomPmStopped;
	}
	if (needStop) PMstop();
}

bool
IOQcomRPMhCC::probePowerParent(char *nameBuf,unsigned nameSize) const
{
	if (nameBuf&&nameSize) nameBuf[0]='\0';
	if (!gIOPowerPlane) return false;
	IORegistryEntry *hop1=copyParentEntry(gIOPowerPlane);
	if (!hop1) return false;
	IORegistryEntry *hop2=hop1->copyParentEntry(gIOPowerPlane);
	IORegistryEntry *target=hop2?hop2:hop1;
	IORegistryEntry *root=(IORegistryEntry *)IOService::getPMRootDomain();
	const char *nm=target->getName();
	bool matched=(root&&target==root)||(nm&&strcmp(nm,"IOPMrootDomain")==0);
	if (nameBuf&&nameSize&&nm) snprintf(nameBuf,nameSize,"%s",nm);
	if (hop2) hop2->release();
	hop1->release();
	return matched;
}

void
IOQcomRPMhCC::fillPmState(IOQcomClockPmState *out) const
{
	if (!out) return;
	memset(out,0,sizeof *out);
	out->controller=kIOQcomCCRPMh;
	out->powerStates=(uint32_t)kIOQcomRpmPowerStateCount;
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
	bool live=fPmRegistered&&!fPmStopping;
	if (fPmLock) IOLockUnlock(fPmLock);
	if (live)
		out->registryConnected=probePowerParent(out->parentName,sizeof out->parentName);
}

IOReturn
IOQcomRPMhCC::copyPmState(IOQcomClockPmState *state)
{
	if (!state) return kIOReturnBadArgument;
	fillPmState(state);
	return kIOReturnSuccess;
}

IOReturn
IOQcomRPMhCC::requestPmTransition(uint32_t targetState,IOQcomClockPmState *state)
{
	if (state) memset(state,0,sizeof *state);
	bool live=false;
	if (fPmLock) {
		IOLockLock(fPmLock);
		live=fPmRegistered&&!fPmStopping;
		IOLockUnlock(fPmLock);
	}
	if (!live) {
		fillPmState(state);
		return kIOReturnNotReady;
	}
	IOReturn rc=setPowerState((unsigned long)targetState,this);
	fillPmState(state);
	return rc;
}

IOReturn
IOQcomRPMhCC::setPowerState(unsigned long powerStateOrdinal,IOService *whatDevice)
{
	if (whatDevice!=this) return kIOPMAckImplied;
	if (!fPmLock) return kIOReturnNotReady;
	IOLockLock(fPmLock);
	if (fPmStopping||!fPmInitialized) {
		IOLockUnlock(fPmLock);
		return kIOPMAckImplied;
	}
	if (powerStateOrdinal==kIOQcomRpmPowerStateOn) {
		fPmCurrentState=(uint32_t)kIOQcomRpmPowerStateOn;
		fPmOnCallbacks++;
		IOLockUnlock(fPmLock);
		return kIOPMAckImplied;
	}
	fPmRefusedTransitions++;
	fPmLastRefusal=kIOReturnUnsupported;
	IOLockUnlock(fPmLock);
	return kIOReturnUnsupported;
}

IOReturn
IOQcomRPMhCC::powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *)
{
	return kIOPMAckImplied;
}

IOReturn
IOQcomRPMhCC::powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *)
{
	return kIOPMAckImplied;
}

bool
IOQcomRPMhCC::copyClockName(uint32_t localID,char *buffer,unsigned size)
{
	int index=aliasIndex(localID);
	if (index<0||!fResolved||!buffer||!size) return false;
	snprintf(buffer,size,"%s",fAlias[index].vendor->name);
	return true;
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */