/*
 * Qualcomm SM8150 V2 Adreno 640 (0x06040001) GMU, RSCC, PDC & HFI v2 Codec/Builders (G1).
 */
#include "IOQcomAdrenoGmu.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <string.h>

namespace {

static inline uint32_t
gmuQueueType(uint32_t id, uint32_t prio)
{
	return (id & 0xFFu) | ((prio & 0xFFu) << 8);
}

static inline uint32_t *
gmuQueueWords(void *hfiMemVa, uint32_t queueIdx)
{
	uint8_t *base = (uint8_t *)hfiMemVa;
	return (uint32_t *)(base + kHfiQueue0Offset + queueIdx * kHfiQueueSizeBytes);
}

static uint64_t
msmBusDiv64(uint64_t num, uint64_t base)
{
	if (base == 0ULL || num == 0ULL) return 0ULL;
	if (num < base) return 1ULL;
	return num / base;
}

} /* namespace */

uint32_t
ioQcomGmuBuildChipIdSfr(uint32_t chipId)
{
	uint32_t minor = (chipId >> 8) & 0xFFu;
	uint32_t patch = chipId & 0xFFu;
	return (chipId & 0xFFFF0000u) | ((minor & 0xFu) << 12) | ((patch & 0xFu) << 8);
}

void
ioQcomGmuInitHfiQueueTable(void *hfiMemVa, uint32_t hfiGmuVa)
{
	if (!hfiMemVa) return;
	memset(hfiMemVa, 0, kGmuSizeHfiMem);

	IOQcomHfiQueueTable *tbl = (IOQcomHfiQueueTable *)hfiMemVa;
	tbl->qtblHdr.version     = 0u;
	tbl->qtblHdr.size        = (uint32_t)(sizeof(IOQcomHfiQueueTable) >> 2);
	tbl->qtblHdr.qhdr0Offset = (uint32_t)(sizeof(IOQcomHfiQueueTableHeader) >> 2);
	tbl->qtblHdr.qhdrSize    = (uint32_t)(sizeof(IOQcomHfiQueueHeader) >> 2);
	tbl->qtblHdr.numQ        = kHfiQueueMax;
	tbl->qtblHdr.numActiveQ  = kHfiQueueMax;

	static const uint32_t kPrio[kHfiQueueMax]   = { 10u, 10u, 40u, 20u };
	static const uint32_t kStatus[kHfiQueueMax] = { 1u,  1u,  1u,  0u  };
	for (uint32_t i = 0u; i < kHfiQueueMax; ++i) {
		IOQcomHfiQueueHeader &q = tbl->qhdr[i];
		q.status     = kStatus[i];
		q.startAddr  = hfiGmuVa + kHfiQueue0Offset + i * kHfiQueueSizeBytes;
		q.type       = gmuQueueType(i, kPrio[i]);
		q.queueSize  = kHfiQueueSizeDwords;
		q.msgSize    = 0u;
		q.dropCnt    = 0u;
		q.rxWm       = 1u;
		q.txWm       = 1u;
		q.rxReq      = 1u;
		q.txReq      = 0u;
		q.readIndex  = 0u;
		q.writeIndex = 0u;
	}
}

uint32_t
ioQcomGmuEncodeArcVote(const IOQcomAdrenoArcInfo &pri,
    const IOQcomAdrenoArcInfo &mx, uint32_t reqVlvl)
{
	if (!pri.valid || pri.count == 0u || !mx.valid || mx.count == 0u) return 0u;

	uint32_t priIdx = pri.count - 1u;
	for (uint32_t i = 0u; i < pri.count; ++i) {
		if (pri.levels[i] >= reqVlvl) {
			priIdx = i;
			break;
		}
	}
	uint32_t vlvl = pri.levels[priIdx];

	uint32_t secIdx = mx.count - 1u;
	for (uint32_t j = 0u; j < mx.count; ++j) {
		if (mx.levels[j] >= vlvl) {
			secIdx = j;
			break;
		}
	}
	return ((vlvl & 0xFFFFu) << 16) | ((secIdx & 0xFFu) << 8) | (priIdx & 0xFFu);
}

bool
ioQcomGmuBuildPerfTable(const IOQcomAdrenoArcInfo &gfx,
    const IOQcomAdrenoArcInfo &cx, const IOQcomAdrenoArcInfo &mx,
    uint32_t speedBin, IOQcomHfiDcvsTableCmd *out)
{
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!gfx.valid || gfx.count == 0u || !cx.valid || cx.count == 0u || !mx.valid || mx.count == 0u) {
		return false;
	}

	/* SM8150 V2 OPP table ordered LOWEST -> HIGHEST (sm8150-v2.dtsi:630-684, sm8150-gpu-v2.dtsi). */
	static const uint32_t kGxFreqKhz[7] = { 0u, 257000u, 345000u, 427000u, 499200u, 585000u, 675000u };
	static const uint32_t kGxReqVlvl[7] = { 0u, 64u,     128u,    192u,    224u,    256u,    320u    };
	uint32_t gpuLevels = (speedBin == 1u) ? 7u : 6u;

	out->hdr         = ioQcomHfiMakeHdr(kH2fMsgPerfTbl, (uint32_t)sizeof(*out), kHfiMsgTypeCmd, 0u);
	out->gpuLevelNum = gpuLevels;
	out->gmuLevelNum = 2u;

	for (uint32_t i = 0u; i < gpuLevels; ++i) {
		out->gxVotes[i].vote = ioQcomGmuEncodeArcVote(gfx, mx, kGxReqVlvl[i]);
		out->gxVotes[i].acd  = 0xFFFFFFFFu;
		out->gxVotes[i].freq = kGxFreqKhz[i];
	}

	/* SM8150 GMU CX OPPs: 0 kHz (OFF=0), 200000 kHz (MIN_SVS=48). */
	out->cxVotes[0].vote = ioQcomGmuEncodeArcVote(cx, mx, 0u);
	out->cxVotes[0].freq = 0u;
	out->cxVotes[1].vote = ioQcomGmuEncodeArcVote(cx, mx, 48u);
	out->cxVotes[1].freq = 200000u;
	return true;
}

uint32_t
ioQcomGmuEncodeBcmCmd(const IOQcomAdrenoBcmInfo &bcm,
    uint64_t ibBps, uint32_t busWidth, bool isAcv, bool commit)
{
	uint32_t voteX = 0u;
	uint32_t voteY = 0u;
	if (isAcv) {
		/* BCM_TCS_CMD_ACV_APPS = 0x8 when active, 0 when idle. */
		voteY = (ibBps > 0ULL) ? 0x8u : 0u;
	} else {
		if (ibBps > 0ULL && bcm.unit > 0u && bcm.width > 0u && busWidth > 0u) {
			uint64_t tmp = msmBusDiv64(ibBps * (uint64_t)bcm.width, (uint64_t)busWidth);
			uint64_t y   = msmBusDiv64(tmp, (uint64_t)bcm.unit);
			if (y > 0x3FFFull) y = 0x3FFFull;
			voteY = (uint32_t)y;
		}
	}
	uint32_t valid = (voteX != 0u || voteY != 0u) ? 1u : 0u;
	uint32_t cbit  = commit ? 1u : 0u;
	return (cbit << 30) | (valid << 29) | ((voteX & 0x3FFFu) << 14) | (voteY & 0x3FFFu);
}

bool
ioQcomGmuBuildBwTable(const IOQcomAdrenoBcmInfo ddrBcms[3],
    const IOQcomAdrenoBcmInfo cnocBcms[3], IOQcomHfiBwTableCmd *out)
{
	if (!ddrBcms || !cnocBcms || !out) return false;
	memset(out, 0, sizeof(*out));
	for (uint32_t i = 0u; i < 3u; ++i) {
		if (!ddrBcms[i].valid || ddrBcms[i].address == 0u) return false;
		if (!cnocBcms[i].valid || cnocBcms[i].address == 0u) return false;
	}

	/* Sort DDR BCMs [0:SH0(bw=16), 1:MC0(bw=4), 2:ACV(acv)] by vcd (msm_bus_fabric_rpmh.c:401-416). */
	struct BcmEntry {
		IOQcomAdrenoBcmInfo info;
		uint32_t            busWidth;
		bool                isAcv;
	};
	BcmEntry ddr[3] = {
		{ ddrBcms[0], 16u, false },
		{ ddrBcms[1],  4u, false },
		{ ddrBcms[2],  4u, true  },
	};
	BcmEntry cnoc[3] = {
		{ cnocBcms[0], 8u, false },
		{ cnocBcms[1], 8u, false },
		{ cnocBcms[2], 8u, false },
	};

	auto sortByVcd = [](BcmEntry arr[3]) {
		for (uint32_t i = 0u; i < 3u; ++i) {
			for (uint32_t j = i + 1u; j < 3u; ++j) {
				if (arr[j].info.vcd < arr[i].info.vcd) {
					BcmEntry tmp = arr[i];
					arr[i] = arr[j];
					arr[j] = tmp;
				}
			}
		}
	};
	sortByVcd(ddr);
	sortByVcd(cnoc);

	/* SM8150 V2 DDR vectors-KBps (12 levels, sm8150-v2.dtsi:604-616). */
	static const uint64_t kDdrIbKbps[kGmuDdrBwLevelsV2] = {
		0ULL, 795000ULL, 1195000ULL, 1799000ULL,
		2183000ULL, 2719000ULL, 3067000ULL, 4063000ULL,
		5407000ULL, 6215000ULL, 7211000ULL, 8363000ULL,
	};
	static const uint64_t kCnocIbKbps[kHfiMaxCnocLevels] = { 0ULL, 100ULL };

	out->hdr         = ioQcomHfiMakeHdr(kH2fMsgBwVoteTbl, (uint32_t)sizeof(*out), kHfiMsgTypeCmd, 0u);
	out->bwLevelNum  = kGmuDdrBwLevelsV2;
	out->cnocCmdsNum = 3u;
	out->ddrCmdsNum  = 3u;

	uint32_t cnocWait = 0u;
	for (uint32_t c = 0u; c < 3u; ++c) {
		out->cnocCmdAddrs[c] = cnoc[c].info.address;
		bool commit = (c == 2u) || (cnoc[c + 1u].info.vcd != cnoc[c].info.vcd);
		if (commit) cnocWait |= (1u << c);
		for (uint32_t lvl = 0u; lvl < kHfiMaxCnocLevels; ++lvl) {
			out->cnocCmdData[lvl][c] = ioQcomGmuEncodeBcmCmd(
			    cnoc[c].info, kCnocIbKbps[lvl] * 1000ULL, cnoc[c].busWidth, false, commit);
		}
	}
	out->cnocWaitBitmask = cnocWait;

	uint32_t ddrWait = 0u;
	for (uint32_t c = 0u; c < 3u; ++c) {
		out->ddrCmdAddrs[c] = ddr[c].info.address;
		bool commit = (c == 2u) || (ddr[c + 1u].info.vcd != ddr[c].info.vcd);
		if (commit) ddrWait |= (1u << c);
		for (uint32_t lvl = 0u; lvl < kGmuDdrBwLevelsV2; ++lvl) {
			out->ddrCmdData[lvl][c] = ioQcomGmuEncodeBcmCmd(
			    ddr[c].info, kDdrIbKbps[lvl] * 1000ULL, ddr[c].busWidth, ddr[c].isAcv, commit);
		}
	}
	out->ddrWaitBitmask = ddrWait;
	return true;
}

bool
ioQcomGmuHfiRingWrite(void *hfiMemVa, uint32_t queueIdx,
    const uint32_t *msg, uint32_t dwords)
{
	if (!hfiMemVa || !msg || queueIdx >= kHfiQueueMax || dwords == 0u || dwords > 256u) {
		return false;
	}
	IOQcomHfiQueueTable *tbl = (IOQcomHfiQueueTable *)hfiMemVa;
	IOQcomHfiQueueHeader &hdr = tbl->qhdr[queueIdx];
	if (hdr.status == 0u || hdr.queueSize == 0u || hdr.queueSize > kHfiQueueSizeDwords) {
		return false;
	}

	uint32_t r = hdr.readIndex;
	uint32_t w = hdr.writeIndex;
	if (r >= hdr.queueSize || w >= hdr.queueSize) return false;

	uint32_t padded = (dwords + 3u) & ~3u;
	uint32_t avail = (w >= r) ? (hdr.queueSize - (w - r)) : (r - w);
	if (avail <= padded) {
		hdr.dropCnt++;
		return false;
	}

	uint32_t *q = gmuQueueWords(hfiMemVa, queueIdx);
	for (uint32_t i = 0u; i < dwords; ++i) {
		q[w] = msg[i];
		w = (w + 1u) % hdr.queueSize;
	}
	while ((w & 3u) != 0u) {
		q[w] = kHfiCookifyWord;
		w = (w + 1u) % hdr.queueSize;
	}
	hdr.writeIndex = w;
	return true;
}

int32_t
ioQcomGmuHfiRingRead(void *hfiMemVa, uint32_t queueIdx,
    uint32_t *out, uint32_t maxDwords)
{
	if (!hfiMemVa || !out || queueIdx >= kHfiQueueMax || maxDwords == 0u) {
		return -1;
	}
	IOQcomHfiQueueTable *tbl = (IOQcomHfiQueueTable *)hfiMemVa;
	IOQcomHfiQueueHeader &hdr = tbl->qhdr[queueIdx];
	if (hdr.status == 0u || hdr.queueSize == 0u || hdr.queueSize > kHfiQueueSizeDwords) {
		return -1;
	}
	if (hdr.readIndex >= hdr.queueSize || hdr.writeIndex >= hdr.queueSize) {
		return -1;
	}
	if (hdr.readIndex == hdr.writeIndex) {
		hdr.rxReq = 1u;
		return 0; /* Empty */
	}

	uint32_t *q = gmuQueueWords(hfiMemVa, queueIdx);
	uint32_t msgHdr = q[hdr.readIndex];
	uint32_t sz = (msgHdr >> 8) & 0xFFu;
	if (sz == 0u || sz > maxDwords) return -2;

	uint32_t r = hdr.readIndex;
	for (uint32_t i = 0u; i < sz; ++i) {
		out[i] = q[r];
		r = (r + 1u) % hdr.queueSize;
	}
	r = ((r + 3u) & ~3u) % hdr.queueSize;
	hdr.readIndex = r;
	return (int32_t)sz;
}

IOQcomAdrenoDvfsLevel
ioQcomAdrenoDvfsLevelForTier(uint32_t tier, uint32_t maxFreqIdx)
{
	if (maxFreqIdx < kGmuDefaultFreqIdxBin0) maxFreqIdx = kGmuDefaultFreqIdxBin0;
	if (maxFreqIdx > 6u) maxFreqIdx = 6u;

	/* SM8150 V2 Bin 0 (maxFreqIdx=5) / Bin 1 (maxFreqIdx=6) paired GX OPP + DDR BW ladder. */
	static const IOQcomAdrenoDvfsLevel kTiers[kGmuDvfsTierCount] = {
		{ 1u,  3u, 257u }, /* kGmuDvfsTierLow:  257 MHz / 1.8 GB/s */
		{ 2u,  5u, 345u }, /* kGmuDvfsTierMid:  345 MHz / 2.7 GB/s */
		{ 4u,  9u, 499u }, /* kGmuDvfsTierHigh: 499 MHz / 6.2 GB/s */
		{ 5u, 10u, 585u }, /* kGmuDvfsTierPeak: 585 MHz / 7.2 GB/s */
	};
	static const uint32_t kFreqMhzByIdx[7] = { 0u, 257u, 345u, 427u, 499u, 585u, 675u };

	if (tier >= kGmuDvfsTierCount) tier = kGmuDvfsTierPeak;
	IOQcomAdrenoDvfsLevel lvl = kTiers[tier];
	if (lvl.freqIdx > maxFreqIdx) {
		lvl.freqIdx = maxFreqIdx;
		lvl.freqMhz = kFreqMhzByIdx[lvl.freqIdx];
	}
	return lvl;
}

void
ioQcomAdrenoDvfsInit(IOQcomAdrenoDvfsState *st, uint32_t speedBin, uint64_t nowMs)
{
	if (!st) return;
	memset(st, 0, sizeof(*st));
	st->maxFreqIdx      = (speedBin == 1u) ? 6u : kGmuActiveFreqIdxBin0;
	IOQcomAdrenoDvfsLevel peak = ioQcomAdrenoDvfsLevelForTier(kGmuDvfsTierPeak, st->maxFreqIdx);
	st->currentTier     = kGmuDvfsTierPeak;
	st->currentFreqIdx  = peak.freqIdx;
	st->currentBwIdx    = peak.bwIdx;
	st->lastSubmitMs    = nowMs;
	st->windowStartMs   = nowMs;
	st->submitsInWindow = 0u;
}

bool
ioQcomAdrenoDvfsOnSubmit(IOQcomAdrenoDvfsState *st, uint64_t nowMs,
    uint32_t *newFreqIdxOut, uint32_t *newBwIdxOut)
{
	if (!st) return false;
	if (nowMs < st->windowStartMs || (nowMs - st->windowStartMs) >= kGmuDvfsBurstWindowMs) {
		st->windowStartMs   = nowMs;
		st->submitsInWindow = 1u;
	} else if (st->submitsInWindow < 0xFFFFFFFFu) {
		st->submitsInWindow++;
	}
	if (nowMs >= st->lastSubmitMs) {
		st->lastSubmitMs = nowMs;
	}

	uint32_t targetTier = st->currentTier;
	if (st->submitsInWindow >= 2u || st->currentTier >= kGmuDvfsTierMid) {
		targetTier = kGmuDvfsTierPeak;
	} else if (st->currentTier < kGmuDvfsTierHigh) {
		targetTier = kGmuDvfsTierHigh;
	}

	IOQcomAdrenoDvfsLevel lvl = ioQcomAdrenoDvfsLevelForTier(targetTier, st->maxFreqIdx);
	if (lvl.freqIdx == st->currentFreqIdx && lvl.bwIdx == st->currentBwIdx) {
		st->currentTier = targetTier;
		return false;
	}
	st->currentTier    = targetTier;
	st->currentFreqIdx = lvl.freqIdx;
	st->currentBwIdx   = lvl.bwIdx;
	st->transitions++;
	st->rampUps++;
	if (newFreqIdxOut) *newFreqIdxOut = lvl.freqIdx;
	if (newBwIdxOut)   *newBwIdxOut   = lvl.bwIdx;
	return true;
}

bool
ioQcomAdrenoDvfsOnTick(IOQcomAdrenoDvfsState *st, uint64_t nowMs, bool gpuBusy,
    uint32_t *newFreqIdxOut, uint32_t *newBwIdxOut)
{
	if (!st) return false;
	if (gpuBusy) {
		if (nowMs >= st->lastSubmitMs) {
			st->lastSubmitMs = nowMs;
		}
		return false;
	}
	if (nowMs <= st->lastSubmitMs) return false;

	uint64_t idleMs = nowMs - st->lastSubmitMs;
	uint32_t targetTier = st->currentTier;
	if (idleMs >= kGmuDvfsDownToLowMs) {
		targetTier = kGmuDvfsTierLow;
	} else if (idleMs >= kGmuDvfsDownToMidMs && st->currentTier > kGmuDvfsTierMid) {
		targetTier = kGmuDvfsTierMid;
	} else {
		return false;
	}

	IOQcomAdrenoDvfsLevel lvl = ioQcomAdrenoDvfsLevelForTier(targetTier, st->maxFreqIdx);
	if (lvl.freqIdx == st->currentFreqIdx && lvl.bwIdx == st->currentBwIdx) {
		st->currentTier = targetTier;
		return false;
	}
	st->currentTier    = targetTier;
	st->currentFreqIdx = lvl.freqIdx;
	st->currentBwIdx   = lvl.bwIdx;
	st->transitions++;
	st->stepDowns++;
	if (newFreqIdxOut) *newFreqIdxOut = lvl.freqIdx;
	if (newBwIdxOut)   *newBwIdxOut   = lvl.bwIdx;
	return true;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
