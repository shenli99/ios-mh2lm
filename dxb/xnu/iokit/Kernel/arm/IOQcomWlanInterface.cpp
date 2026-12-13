/*
 * Sweet MH2LM Wi-Fi IOKit Registry Facade (IOQcomWlanInterface) — W4b/W5.
 *
 * Publishes the exact IOKit hierarchy expected by iOS 16.7.16 wifid, IO80211.framework,
 * and SystemConfiguration / configd (SCNetworkInterfaceCopyAll):
 *   IOPlatformExpertDevice
 *     └── IO80211Controller ("SweetWLANController": IOMACAddress, IOBuiltin)
 *           └── SweetWLANInterface : IONetworkInterface ("SweetWLAN":
 *                 IOInterfaceName="en0", BSD Name="en0", IOInterfaceNamePrefix="en",
 *                 IOInterfaceType=6, IOInterfaceUnit=0, IOBuiltin=true,
 *                 IOPrimaryInterface=true, IO80211InterfaceRole="Infrastructure")
 *
 * newUserClient() intentionally returns kIOReturnUnsupported so IO80211.framework / wifid
 * cleanly falls back to BSD socket SIOCGA80211/SIOCSA80211 ioctls answered by
 * bsd/dev/sweet_apple80211.c.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"
#include "../../../bsd/dev/sweet_wifi_bridge.h"

class IO80211Controller : public IOService {
	OSDeclareDefaultStructors(IO80211Controller);
};
OSDefineMetaClassAndStructors(IO80211Controller, IOService);

class IONetworkInterface : public IOService {
	OSDeclareDefaultStructors(IONetworkInterface);
};
OSDefineMetaClassAndStructors(IONetworkInterface, IOService);

class SweetWLANInterface : public IONetworkInterface {
	OSDeclareDefaultStructors(SweetWLANInterface);

public:
	virtual IOReturn newUserClient(task_t owningTask, void *securityID,
	    UInt32 type, OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(SweetWLANInterface, IONetworkInterface);

IOReturn
SweetWLANInterface::newUserClient(task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
	(void)owningTask;
	(void)securityID;
	(void)properties;
	if (handler) *handler = NULL;
	static uint32_t gUserClientProbes = 0u;
	uint32_t cnt = __atomic_fetch_add(&gUserClientProbes, 1u, __ATOMIC_RELAXED);
	if (cnt < 8u) {
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W5 phase=userclient-fallback type=%u cnt=%u -> kIOReturnUnsupported\n",
		    (unsigned)type, cnt + 1u);
	}
	return kIOReturnUnsupported;
}

static IOService *
sweetWlanPublishChild(IOService *service, IOService *provider, const char *name)
{
	if (!service || !provider || !service->attach(provider)) {
		OSSafeReleaseNULL(service);
		return NULL;
	}
	service->setName(name);
	if (!service->start(provider)) {
		service->detach(provider);
		service->release();
		return NULL;
	}
	service->registerService();
	return service;
}

static uint32_t gSweetWlanPublished = 0u;

extern "C" void
sweet_wlan_iokit_publish(const char *ifname, const uint8_t mac[6])
{
	if (!ifname || !mac) return;
	if (__atomic_exchange_n(&gSweetWlanPublished, 1u, __ATOMIC_ACQ_REL) != 0u) return;

	IOService *platform = IOService::getPlatform();
	IO80211Controller *controller = OSTypeAlloc(IO80211Controller);
	SweetWLANInterface *wlan = OSTypeAlloc(SweetWLANInterface);
	if (!platform || !controller || !wlan || !controller->init() || !wlan->init()) {
		OSSafeReleaseNULL(controller);
		OSSafeReleaseNULL(wlan);
		__atomic_store_n(&gSweetWlanPublished, 0u, __ATOMIC_RELEASE);
		SWEET_LOG_ERROR("SWEET WIFI: planID=W4b phase=iokit-publish result=%d\n", kIOReturnNoMemory);
		return;
	}

	OSData *macData = OSData::withBytes(mac, 6u);
	if (macData) {
		controller->setProperty("IOMACAddress", macData);
		macData->release();
	}
	controller->setProperty("IOBuiltin", true);

	controller = (IO80211Controller *)sweetWlanPublishChild(controller, platform, "SweetWLANController");
	if (!controller) {
		wlan->release();
		__atomic_store_n(&gSweetWlanPublished, 0u, __ATOMIC_RELEASE);
		SWEET_LOG_ERROR("SWEET WIFI: planID=W4b phase=iokit-publish result=%d\n", kIOReturnError);
		return;
	}

	uint32_t unit = 0u;
	if (ifname[0] == 'e' && ifname[1] == 'n' && ifname[2] >= '0' && ifname[2] <= '9') {
		unit = (uint32_t)(ifname[2] - '0');
	}
	wlan->setProperty("IOInterfaceName", ifname);
	wlan->setProperty("BSD Name", ifname);
	wlan->setProperty("IOInterfaceNamePrefix", "en");
	OSNumber *ifType = OSNumber::withNumber(6ULL /* IFT_ETHER */, 32u);
	if (ifType) {
		wlan->setProperty("IOInterfaceType", ifType);
		ifType->release();
	}
	OSNumber *ifUnit = OSNumber::withNumber((unsigned long long)unit, 32u);
	if (ifUnit) {
		wlan->setProperty("IOInterfaceUnit", ifUnit);
		ifUnit->release();
	}
	wlan->setProperty("IOBuiltin", true);
	wlan->setProperty("IOPrimaryInterface", true);
	wlan->setProperty("IO80211InterfaceRole", "Infrastructure");

	if (!sweetWlanPublishChild(wlan, controller, "SweetWLAN")) {
		SWEET_LOG_ERROR("SWEET WIFI: planID=W4b phase=iokit-publish result=%d detail=iface\n", kIOReturnError);
	} else {
		wlan->release();
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W4b phase=iokit-publish result=0 if=%s role=Infrastructure mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
		    ifname, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	}
	controller->release();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
