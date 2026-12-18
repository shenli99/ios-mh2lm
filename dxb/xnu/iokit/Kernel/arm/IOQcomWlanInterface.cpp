/*
 * Sweet MH2LM Wi-Fi IOKit Registry Facade (IOQcomWlanInterface) — W4b/W5.
 *
 * Publishes the exact IOKit hierarchy expected by iOS 16.7.16 wifid, IO80211.framework,
 * libMobileGestalt.dylib (MGCopyAnswer("WifiAddressData") / "WifiAddress"), and
 * SystemConfiguration / configd (SCNetworkInterfaceCopyAll):
 *   IODeviceTree:/arm-io/wlan (local-mac-address=<6-byte factory MAC>)
 *   IODeviceTree:/chosen      (mac-address-wifi0=<6-byte factory MAC>)
 *   IOPlatformExpertDevice
 *     └── IO80211Controller : IONetworkController ("SweetWLANController": IOMACAddress, IOBuiltin)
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

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <string.h>
#include <sys/proc.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"
#include "../../../bsd/dev/sweet_wifi_bridge.h"

/*
 * Early-boot IOResources service:
 *   1. Publishes IOService:/IOResources/IONetworkStack + IONetworkStackUserClient so configd's
 *      InterfaceNamer opens it immediately and posts Plugin:InterfaceNamer = *QUIET* (instead of
 *      stalling SCNetworkInterfaceCopyAll(), wifid, and DHCP for 5 minutes).
 *   2. Ensures IODeviceTree:/arm-io/wlan exists BEFORE launchd PID 1 evaluates
 *      com.apple.wifid.plist's _LimitLoadToDeviceTree = ["wlan", "marconi-wifi"] via
 *      is_io_device_tree_entry_exists_with_name() (IODTFindMatchingEntries).
 */
static void
sweetEnsureDeviceTreeWlanNode(void)
{
	OSCollectionIterator *existing =
	    IODTFindMatchingEntries(IORegistryEntry::getRegistryRoot(), kIODTRecursive, "wlan");
	bool found = (existing != NULL && existing->getNextObject() != NULL);
	OSSafeReleaseNULL(existing);

	if (!found) {
		IORegistryEntry *parent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
		if (!parent) {
			parent = IORegistryEntry::getRegistryRoot();
			if (parent) parent->retain();
		}
		IORegistryEntry *wlanNode = OSTypeAlloc(IORegistryEntry);
		if (parent && wlanNode && wlanNode->init()) {
			wlanNode->setName("wlan");
			wlanNode->setName("wlan", gIODTPlane);
			OSData *nameData = OSData::withBytes("wlan", 5u);
			if (nameData) {
				wlanNode->setProperty("name", nameData);
				nameData->release();
			}
			OSData *compatData = OSData::withBytes("qcom,wcn3990-wifi", 18u);
			if (compatData) {
				wlanNode->setProperty("compatible", compatData);
				compatData->release();
			}
			wlanNode->attachToParent(parent, gIODTPlane);
		}
		OSSafeReleaseNULL(wlanNode);
		OSSafeReleaseNULL(parent);

		OSCollectionIterator *verify =
		    IODTFindMatchingEntries(IORegistryEntry::getRegistryRoot(), kIODTRecursive, "wlan");
		found = (verify != NULL && verify->getNextObject() != NULL);
		OSSafeReleaseNULL(verify);
	}

	SWEET_LOG_INFO("SWEET WIFI: planID=W5 phase=dt-wlan-node result=%d exists=%u\n",
	    found ? 0 : kIOReturnNotFound, found ? 1u : 0u);
}

/*
 * Publish the 6-byte Wi-Fi factory MAC to IODeviceTree so iOS 16.7.16 libMobileGestalt.dylib
 * resolves MGCopyAnswer(CFSTR("WifiAddressData")) / CFSTR("WifiAddress") before wifid runs
 * WiFiManagerCreate() (otherwise WiFiManager->wifiAddressData == NULL and wifid aborts with
 * NSInvalidArgumentException setting PRIVATE_MAC_ADDRESS_VALUE in __WiFiManagerWillAssociateCallback).
 *
 * MobileGestalt lookup order in iOS 16.7.16 (20H392):
 *   1. IODeviceTree:/chosen          property "mac-address-wifi0" (6-byte OSData)
 *   2. IODeviceTree node "wlan"      property "local-mac-address" (6-byte OSData)
 *   3. IOService IONetworkController property "IOMACAddress"      (6-byte OSData)
 */
static void
sweetPublishDeviceTreeWlanMac(const uint8_t mac[6])
{
	OSData *macData = OSData::withBytes(mac, 6u);
	if (!macData) {
		SWEET_LOG_ERROR("SWEET WIFI: planID=W5 phase=dt-wlan-mac result=%d\n", kIOReturnNoMemory);
		return;
	}

	bool dtWlan = false;
	OSCollectionIterator *iter =
	    IODTFindMatchingEntries(IORegistryEntry::getRegistryRoot(), kIODTRecursive, "wlan");
	IORegistryEntry *wlanNode = iter ? OSDynamicCast(IORegistryEntry, iter->getNextObject()) : NULL;
	if (!wlanNode) {
		OSSafeReleaseNULL(iter);
		sweetEnsureDeviceTreeWlanNode();
		iter = IODTFindMatchingEntries(IORegistryEntry::getRegistryRoot(), kIODTRecursive, "wlan");
		wlanNode = iter ? OSDynamicCast(IORegistryEntry, iter->getNextObject()) : NULL;
	}
	if (wlanNode) {
		dtWlan = wlanNode->setProperty("local-mac-address", macData);
	}
	OSSafeReleaseNULL(iter);

	bool dtChosen = false;
	IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	if (chosen) {
		dtChosen = chosen->setProperty("mac-address-wifi0", macData);
		OSSafeReleaseNULL(chosen);
	}

	OSSafeReleaseNULL(macData);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W5 phase=dt-wlan-mac result=%d dt-wlan=%u dt-chosen=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    (dtWlan || dtChosen) ? 0 : kIOReturnNotFound, dtWlan ? 1u : 0u, dtChosen ? 1u : 0u,
	    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

class IONetworkStack : public IOService {
	OSDeclareDefaultStructors(IONetworkStack);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(IONetworkStack, IOService);

bool
IONetworkStack::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	sweetEnsureDeviceTreeWlanNode();
	sweet_wifi_schedule_early_attach();
	setProperty(kIOUserClientClassKey, "IONetworkStackUserClient");
	setName("IONetworkStack");
	registerService();
	SWEET_LOG_INFO("SWEET WIFI: planID=W5 phase=netstack-ready result=0\n");
	return true;
}

class IONetworkStackUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IONetworkStackUserClient);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);

bool
IONetworkStackUserClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	char who[32];
	memset(who, 0, sizeof(who));
	proc_selfname(who, (int)sizeof(who));
	SWEET_LOG_INFO("SWEET WIFI: planID=W5 phase=netstack-open proc=%s busy=%u\n",
	    who, (unsigned)IOService::getServiceRoot()->getBusyState());
	return true;
}

IOReturn
IONetworkStackUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
IONetworkStackUserClient::setProperties(OSObject *properties)
{
	(void)properties;
	return kIOReturnUnsupported;
}

class IONetworkController : public IOService {
	OSDeclareDefaultStructors(IONetworkController);
};
OSDefineMetaClassAndStructors(IONetworkController, IOService);

class IO80211Controller : public IONetworkController {
	OSDeclareDefaultStructors(IO80211Controller);
};
OSDefineMetaClassAndStructors(IO80211Controller, IONetworkController);

class IONetworkInterface : public IOService {
	OSDeclareDefaultStructors(IONetworkInterface);
};
OSDefineMetaClassAndStructors(IONetworkInterface, IOService);

class SweetWLANInterface : public IONetworkInterface {
	OSDeclareDefaultStructors(SweetWLANInterface);

public:
	static void publish(const char *ifname, const uint8_t mac[6]);
	virtual IOReturn newUserClient(task_t owningTask, void *securityID,
	    UInt32 type, OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;

private:
	static uint32_t sPublished;
	static IO80211Controller *sController;
};
OSDefineMetaClassAndStructors(SweetWLANInterface, IONetworkInterface);
uint32_t SweetWLANInterface::sPublished = 0u;
IO80211Controller *SweetWLANInterface::sController = NULL;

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

void
SweetWLANInterface::publish(const char *ifname, const uint8_t mac[6])
{
	if (!ifname || !mac) return;
	sweetPublishDeviceTreeWlanMac(mac);
	if (__atomic_exchange_n(&sPublished, 1u, __ATOMIC_ACQ_REL) != 0u) {
		IO80211Controller *existing = __atomic_load_n(&sController, __ATOMIC_ACQUIRE);
		if (existing) {
			OSData *macData = OSData::withBytes(mac, 6u);
			if (macData) {
				existing->setProperty("IOMACAddress", macData);
				macData->release();
			}
		}
		return;
	}

	IOService *platform = IOService::getPlatform();
	IO80211Controller *controller = OSTypeAlloc(IO80211Controller);
	SweetWLANInterface *wlan = OSTypeAlloc(SweetWLANInterface);
	if (!platform || !controller || !wlan || !controller->init() || !wlan->init()) {
		OSSafeReleaseNULL(controller);
		OSSafeReleaseNULL(wlan);
		__atomic_store_n(&sPublished, 0u, __ATOMIC_RELEASE);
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
		__atomic_store_n(&sPublished, 0u, __ATOMIC_RELEASE);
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
		controller->retain();
		__atomic_store_n(&sController, controller, __ATOMIC_RELEASE);
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W4b phase=iokit-publish result=0 if=%s role=Infrastructure mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
		    ifname, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	}
	controller->release();
}

extern "C" void
sweet_wlan_iokit_publish(const char *ifname, const uint8_t mac[6])
{
	SweetWLANInterface::publish(ifname, mac);
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
