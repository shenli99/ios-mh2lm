/*
 * Qualcomm SM8150 QRTR (Qualcomm IPC Router) Multi-Edge IOService (H5).
 *
 * ADT-matched singleton (/arm-io/qrtr, "qcom,sm8150-qrtr"):
 *   - Attaches asynchronously to IOQcomGLINK via addMatchingNotification and
 *     registers the "IPCRTR" channel client across all 4 SM8150 edges
 *     (MPSS / ADSP / SLPI / CDSP) with 0 SMEM writes and 0 APCS rings at boot.
 *   - Speaks QRTR wire protocol v1 (32 B header, 4 B payload alignment) on TX
 *     and parses both v1 (32 B) and v2 (16 B + optlen) headers on RX.
 *   - Explicitly tracks per-edge `peerKnown` so MPSS `node 0` is routed
 *     distinctly from unknown/unassigned edges.
 *   - Maintains live service directory (NEW_SERVER / DEL_SERVER / BYE),
 *     local service publishing (for P3 RMTFS / TFTP / PD-Mapper), lookup
 *     watchers with immediate replay, and automatic RESUME_TX flow control.
 */
#ifndef IOQCOM_QRTR_H
#define IOQCOM_QRTR_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include "IOQcomGLINK.h"

enum : uint32_t {
	kIOQcomQrtrAbiVersion        = 1u,
	kIOQcomQrtrLocalNode         = 1u, /* SM8150 APPS node ID (MPSS is node 0!). */
	kIOQcomQrtrNodeBcast         = 0xffffffffu,
	kIOQcomQrtrPortCtrl          = 0xfffffffeu,
	kIOQcomQrtrPortCtrlLegacy    = 0x0000ffffu,
	kIOQcomQrtrMinEphPort        = 0x4000u,
	kIOQcomQrtrMaxEphPort        = 0x7fffu,

	kIOQcomQrtrProtoVer1         = 1u,
	kIOQcomQrtrProtoVer2         = 3u,
	kIOQcomQrtrFlagConfirmRx     = (1u << 0),

	/* QRTR packet / control types (uapi/linux/qrtr.h). */
	kIOQcomQrtrTypeData          = 1u,
	kIOQcomQrtrTypeHello         = 2u,
	kIOQcomQrtrTypeBye           = 3u,
	kIOQcomQrtrTypeNewServer     = 4u,
	kIOQcomQrtrTypeDelServer     = 5u,
	kIOQcomQrtrTypeDelClient     = 6u,
	kIOQcomQrtrTypeResumeTx      = 7u,
	kIOQcomQrtrTypeExit          = 8u,
	kIOQcomQrtrTypePing          = 9u,
	kIOQcomQrtrTypeNewLookup     = 10u,
	kIOQcomQrtrTypeDelLookup     = 11u,
	kIOQcomQrtrTypeDelProc       = 13u,

	/* Table limits (heap-allocated via IONewZero so sizeof(IOQcomQRTR) <= 16 KiB). */
	kIOQcomQrtrMaxPorts          = 192u,
	kIOQcomQrtrMaxServices       = 128u,
	kIOQcomQrtrMaxWatchers       = 32u,
	kIOQcomQrtrMaxPayload        = 16384u,
};

struct IOQcomQrtrHdrV1 {
	uint32_t version;
	uint32_t type;
	uint32_t srcNode;
	uint32_t srcPort;
	uint32_t confirmRx;
	uint32_t size;
	uint32_t dstNode;
	uint32_t dstPort;
};
static_assert(sizeof(IOQcomQrtrHdrV1) == 32u, "IOQcomQrtrHdrV1 size mismatch");

struct IOQcomQrtrHdrV2 {
	uint8_t  version;
	uint8_t  type;
	uint8_t  flags;
	uint8_t  optlen;
	uint32_t size;
	uint16_t srcNode;
	uint16_t srcPort;
	uint16_t dstNode;
	uint16_t dstPort;
};
static_assert(sizeof(IOQcomQrtrHdrV2) == 16u, "IOQcomQrtrHdrV2 size mismatch");

struct IOQcomQrtrCtrlPkt {
	uint32_t cmd;
	union {
		struct {
			uint32_t service;
			uint32_t instance;
			uint32_t node;
			uint32_t port;
		} server;
		struct {
			uint32_t node;
			uint32_t port;
		} client;
		struct {
			uint32_t rsvd;
			uint32_t node;
		} proc;
	} u;
};
static_assert(sizeof(IOQcomQrtrCtrlPkt) == 20u, "IOQcomQrtrCtrlPkt size mismatch");

struct IOQcomQrtrSnapshot {
	bool     ready;
	uint32_t localNode;
	uint32_t edgesBoundMask;
	uint32_t edgesOpenMask;
	uint32_t edgesKnownMask;
	uint32_t activePorts;
	uint32_t knownServices;
	uint32_t localServices;
	uint64_t rxPackets;
	uint64_t txPackets;
	uint64_t ctrlPackets;
	uint64_t rxErrors;
};

struct IOQcomQrtrServiceInfo {
	uint32_t service;
	uint32_t instance;
	uint32_t node;
	uint32_t port;
	uint32_t edgeIdx;
	bool     isLocal;
};

typedef void (*IOQcomQrtrRxCallback)(void *ctx, uint32_t srcNode, uint32_t srcPort,
    const void *data, uint32_t len);
typedef void (*IOQcomQrtrServerCallback)(void *ctx, bool arrived, uint32_t service,
    uint32_t instance, uint32_t node, uint32_t port);

class IONotifier;
class IOQcomQRTR;

typedef bool (*IOQcomQrtrReadyCallback)(void *ctx, IOQcomQRTR *ctrl);

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomQRTR : public IOService
{
	OSDeclareDefaultStructors(IOQcomQRTR)

public:
	static IOQcomQRTR *copyController(void);
	static IONotifier *watchController(IOQcomQrtrReadyCallback cb, void *ctx);
	static IOQcomQRTR *waitForController(uint64_t timeoutNs = 5000000000ULL);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;

	/* Open a local QRTR port (ephemeral if requestedPort == 0). */
	IOReturn openPort(IOQcomQrtrRxCallback onRx, void *ctx, uint32_t *portOut,
	    uint32_t requestedPort = 0u);

	/* Close a local port and withdraw any local services published on it. */
	IOReturn closePort(uint32_t port);

	/* Send a DATA datagram from local `fromPort` to `(dstNode, dstPort)`. */
	IOReturn send(uint32_t fromPort, uint32_t dstNode, uint32_t dstPort,
	    const void *data, uint32_t len);

	/* Publish a local APPS service (e.g. RMTFS=14, PD-Mapper=42, TFTP=4096). */
	IOReturn publishLocalService(uint32_t service, uint32_t instance, uint32_t localPort);

	/* Unpublish a local APPS service and notify remote edges via DEL_SERVER. */
	IOReturn unpublishLocalService(uint32_t service, uint32_t instance, uint32_t localPort);

	/* Register a service watcher (replays existing matches & notifies future changes).
	 * instanceMask == 0 matches any instance of `service`. */
	IOReturn addServiceWatcher(uint32_t service, uint32_t instanceMask, uint32_t instanceMatch,
	    IOQcomQrtrServerCallback cb, void *ctx, uint32_t *watchIdOut = NULL);

	IOReturn removeServiceWatcher(uint32_t watchId);

	/* Synchronous lookup in the live service table. */
	IOReturn findService(uint32_t service, uint32_t instanceMask, uint32_t instanceMatch,
	    uint32_t *nodeOut, uint32_t *portOut, uint32_t *instanceOut = NULL);

	/* Directly feed a QRTR wire packet from an edge (used by GLINK callback & host tests). */
	void handleEdgePacket(uint32_t edgeIdx, const void *data, uint32_t len);

	/* Handle edge channel open/close transition (used by GLINK callback & host tests). */
	void handleEdgeState(uint32_t edgeIdx, bool open);

	IOReturn copySnapshot(IOQcomQrtrSnapshot *out);

	/* Snapshot remote services learned over a specific GLINK edge (e.g. ADSP edge 1). */
	IOReturn copyEdgeServices(uint32_t edgeIdx, IOQcomQrtrServiceInfo *out,
	    uint32_t maxOut, uint32_t *countOut, uint32_t *peerNodeOut = NULL);

	/* Virtual transport hook for host unit & mutation tests. */
	virtual IOReturn sendEdgeRaw(uint32_t edgeIdx, const void *data, uint32_t len);

protected:
	struct EdgeBinding {
		bool     clientRegistered;
		bool     channelOpen;
		bool     helloSent;
		bool     peerKnown;
		uint32_t peerNode;
	};

	struct PortEntry {
		bool                 used;
		uint32_t             port;
		IOQcomQrtrRxCallback onRx;
		void                *ctx;
	};

	struct ServiceEntry {
		bool     used;
		bool     isLocal;
		uint32_t service;
		uint32_t instance;
		uint32_t node;
		uint32_t port;
		uint32_t edgeIdx;
	};

	struct WatcherEntry {
		bool                     used;
		uint32_t                 id;
		uint32_t                 service;
		uint32_t                 instanceMask;
		uint32_t                 instanceMatch;
		IOQcomQrtrServerCallback cb;
		void                    *ctx;
	};

	static bool glinkMatchedHandler(void *ctx, IOQcomGLINK *gl);
	static void bindWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void glinkRxCallback(void *ctx, uint32_t edgeIdx,
	    const char *channelName, const void *data, uint32_t len);
	static void glinkStateCallback(void *ctx, uint32_t edgeIdx,
	    const char *channelName, bool open);

	void     tryScheduleBindWork(void);
	void     runBindWork(void);
	IOReturn sendWirePacketOnEdge(uint32_t edgeIdx, uint32_t type,
	    uint32_t srcNode, uint32_t srcPort, uint32_t dstNode, uint32_t dstPort,
	    const void *payload, uint32_t payloadLen);
	void     broadcastLocalServicesToEdge(uint32_t edgeIdx);
	void     handleControlPacket(uint32_t edgeIdx, uint32_t type,
	    uint32_t srcNode, uint32_t srcPort, const void *payload, uint32_t payloadLen);
	void     notifyWatchers(bool arrived, uint32_t service, uint32_t instance,
	    uint32_t node, uint32_t port);
	void     removeNodeServices(uint32_t node);

	void     shutdown(void);
	void     releaseResources(void);

	IOLock       *fLock;
	IOService    *fProvider;
	IOQcomGLINK  *fGlink;
	IONotifier   *fGlinkNotifier;
	thread_call_t fBindCall;

	uint32_t      fMode;
	uint32_t      fLocalNode;
	uint32_t      fNextEphPort;
	uint32_t      fNextWatchId;
	bool          fReady;
	bool          fStopping;
	bool          fSuperStarted;
	bool          fBindScheduled;
	bool          fReadyLogged;

	EdgeBinding   fEdges[kIOQcomGlinkEdgeCount];
	PortEntry    *fPorts;
	ServiceEntry *fServices;
	WatcherEntry *fWatchers;

	uint64_t      fRxPackets;
	uint64_t      fTxPackets;
	uint64_t      fCtrlPackets;
	uint64_t      fRxErrors;

private:
	static IOQcomSingletonSlot<IOQcomQRTR> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_QRTR_H */
