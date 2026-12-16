#include "hakios-metal/gpu.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace hakios::metal {

namespace {
constexpr uint64_t kPage = 0x4000;  // Darwin's page; the driver rounds to its own (4 KB) inside it
constexpr uint64_t kMaxPooledEntryBytes = 16ull << 20;

// Size-class bucketing for pooled GPU BOs: keep <=64 KB exact (16 KB pages), and above 64 KB use 4 sub-buckets
// per power-of-two (max +25% step) so variable-height WebKit textures reuse the same BO instead of churning SMMU.
uint64_t poolBucketSize(uint64_t aligned) {
    if (aligned <= 64ull * 1024) {
        return aligned;
    }
    uint64_t pow2 = 64ull * 1024;
    while (pow2 * 2 <= aligned && pow2 < kMaxPooledEntryBytes) {
        pow2 *= 2;
    }
    const uint64_t step = pow2 / 4;
    const uint64_t rounded = (aligned + step - 1) & ~(step - 1);
    return rounded <= kMaxPooledEntryBytes ? rounded : kMaxPooledEntryBytes;
}

MsmTimespec deadline(Transport& t, int64_t ns) {
    // the driver takes a deadline, not a length: a time of the clock that goes on while the machine sleeps
    // (mach_continuous_time, which is Darwin's CLOCK_MONOTONIC), as Linux's msm takes one of CLOCK_MONOTONIC
    if (ns < 0) {
        ns = 0;
    }
    int64_t at = t.nowNs() + ns;
    return MsmTimespec{at / 1000000000, at % 1000000000};
}
}  // namespace

int Gpu::param(uint32_t which, uint64_t* value) {
    MsmParam p{};
    p.pipe = kPipe3D;
    p.param = which;
    int e = t_->call(kGetParam, &p, sizeof(p));
    if (e == 0) {
        *value = p.value;
    }
    return e;
}

uint32_t Gpu::chipId() {
    uint64_t v = 0;
    return param(kParamChipId, &v) == 0 ? uint32_t(v) : 0;
}

uint64_t Gpu::faults() {
    uint64_t v = 0;
    return param(kParamFaults, &v) == 0 ? v : 0;
}

void Gpu::closePooled(const std::vector<PooledEntry>& entries) {
    for (const PooledEntry& e : entries) {
        if (e.cpu != nullptr) {
            t_->unmap(e.handle, e.cpu);
        }
        DrmGemClose c{e.handle, 0};
        t_->call(kGemClose, &c, sizeof(c));
    }
}

size_t Gpu::drainBoPool() {
    std::vector<PooledEntry> drain;
    {
        std::lock_guard<std::mutex> g(poolLock_);
        drain.assign(lru_.begin(), lru_.end());
        lru_.clear();
        pool_.clear();
        poolBytes_ = 0;
    }
    closePooled(drain);
    return drain.size();
}

Gpu::~Gpu() {
    std::vector<PooledEntry> drain;
    {
        std::lock_guard<std::mutex> g(poolLock_);
        destroying_ = true;
        drain.assign(lru_.begin(), lru_.end());
        lru_.clear();
        pool_.clear();
        poolBytes_ = 0;
    }
    closePooled(drain);
}

std::unique_ptr<Bo> Gpu::newBo(uint64_t size, uint32_t flags, int* error) {
    *error = 0;
    if (size == 0) {
        *error = EINVAL;
        return nullptr;
    }
    const uint64_t alignedSize = (size + kPage - 1) & ~(kPage - 1);
    for (int attempt = 0; attempt < 2; ++attempt) {
        MsmGemNew n{};
        n.size = alignedSize;
        n.flags = flags;
        if ((*error = t_->call(kGemNew, &n, sizeof(n))) != 0) {
            if (attempt == 0 && (*error == ENOMEM || *error == ENOSPC) && drainBoPool() > 0) {
                continue;
            }
            return nullptr;
        }
        MsmGemInfo info{};
        info.handle = n.handle;
        info.info = kInfoGetIova;
        if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
            DrmGemClose c{n.handle, 0};
            t_->call(kGemClose, &c, sizeof(c));
            if (attempt == 0 && (*error == ENOMEM || *error == ENOSPC) && drainBoPool() > 0) {
                continue;
            }
            return nullptr;
        }
        void* cpu = t_->map(n.handle, n.size);
        if (cpu == nullptr) {
            DrmGemClose c{n.handle, 0};
            t_->call(kGemClose, &c, sizeof(c));
            *error = ENOMEM;
            if (attempt == 0 && drainBoPool() > 0) {
                continue;
            }
            return nullptr;
        }
        std::unique_ptr<Bo> bo(new Bo(*this, n.handle, n.size, info.value, cpu));
        bo->counted_ = true;
        allocated_ += n.size;
        return bo;
    }
    return nullptr;
}

void Gpu::setBoPoolBytes(uint64_t maxBytes) {
    std::vector<PooledEntry> evicted;
    {
        std::lock_guard<std::mutex> g(poolLock_);
        poolCapBytes_ = maxBytes;
        while ((poolBytes_ > poolCapBytes_ || lru_.size() > poolCapEntries_) && !lru_.empty()) {
            auto oldIt = std::prev(lru_.end());
            PooledEntry e = *oldIt;
            auto pit = pool_.find(e.size);
            if (pit != pool_.end()) {
                auto& vec = pit->second;
                auto vit = std::find(vec.begin(), vec.end(), oldIt);
                if (vit != vec.end()) vec.erase(vit);
                if (vec.empty()) pool_.erase(pit);
            }
            lru_.erase(oldIt);
            poolBytes_ -= e.size;
            evicted.push_back(e);
        }
    }
    closePooled(evicted);
}

void Gpu::setBoPoolMaxEntries(size_t maxEntries) {
    std::vector<PooledEntry> evicted;
    {
        std::lock_guard<std::mutex> g(poolLock_);
        poolCapEntries_ = maxEntries;
        while (lru_.size() > poolCapEntries_ && !lru_.empty()) {
            auto oldIt = std::prev(lru_.end());
            PooledEntry e = *oldIt;
            auto pit = pool_.find(e.size);
            if (pit != pool_.end()) {
                auto& vec = pit->second;
                auto vit = std::find(vec.begin(), vec.end(), oldIt);
                if (vit != vec.end()) vec.erase(vit);
                if (vec.empty()) pool_.erase(pit);
            }
            lru_.erase(oldIt);
            poolBytes_ -= e.size;
            evicted.push_back(e);
        }
    }
    closePooled(evicted);
}

std::unique_ptr<Bo> Gpu::newPooledBo(uint64_t size, uint32_t flags, bool zeroOnReuse, bool* reused, int* error) {
    if (reused != nullptr) *reused = false;
    *error = 0;
    if (size == 0) {
        *error = EINVAL;
        return nullptr;
    }
    const uint64_t aligned = (size + kPage - 1) & ~(kPage - 1);
    bool allowPool = false;
    uint64_t allocSize = size;
    if (flags == kBoWriteCombined && aligned <= kMaxPooledEntryBytes) {
        const uint64_t bucket = poolBucketSize(aligned);
        const uint64_t maxReuse = std::min(kMaxPooledEntryBytes,
                                           std::max(bucket, aligned + aligned / 2));
        PooledEntry hit{};
        bool found = false;
        {
            std::lock_guard<std::mutex> g(poolLock_);
            allowPool = (poolCapBytes_ > 0);
            if (allowPool) {
                auto it = pool_.lower_bound(aligned);
                while (it != pool_.end() && it->first <= maxReuse) {
                    if (!it->second.empty()) {
                        auto lruIt = it->second.back();
                        it->second.pop_back();
                        hit = *lruIt;
                        lru_.erase(lruIt);
                        if (it->second.empty()) pool_.erase(it);
                        poolBytes_ -= hit.size;
                        found = true;
                        break;
                    }
                    it = pool_.erase(it);
                }
            }
        }
        if (found) {
            if (zeroOnReuse && hit.cpu != nullptr) {
                memset(hit.cpu, 0, aligned);
            }
            std::unique_ptr<Bo> bo(new Bo(*this, hit.handle, hit.size, hit.iova, hit.cpu));
            bo->counted_ = true;
            bo->pooled_ = true;
            allocated_ += hit.size;
            if (reused != nullptr) *reused = true;
            return bo;
        }
        if (allowPool) {
            allocSize = bucket;
        }
    }
    std::unique_ptr<Bo> bo = newBo(allocSize, flags, error);
    if (bo != nullptr && allowPool && bo->size_ <= kMaxPooledEntryBytes) {
        bo->pooled_ = true;
    }
    return bo;
}

std::unique_ptr<Bo> Gpu::surfaceBo(uint32_t surfaceId, SurfaceInfo* out, int* error) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        HakiosSurface s{};
        s.surface = surfaceId;
        if ((*error = t_->call(kHakiosSurface, &s, sizeof(s))) != 0) {
            if (attempt == 0 && (*error == ENOMEM || *error == ENOSPC) && drainBoPool() > 0) {
                continue;
            }
            return nullptr;
        }
        MsmGemInfo info{};
        info.handle = s.handle;
        info.info = kInfoGetIova;
        if ((*error = t_->call(kGemInfo, &info, sizeof(info))) != 0) {
            DrmGemClose c{s.handle, 0};
            t_->call(kGemClose, &c, sizeof(c));
            if (attempt == 0 && (*error == ENOMEM || *error == ENOSPC) && drainBoPool() > 0) {
                continue;
            }
            return nullptr;
        }
        *out = SurfaceInfo{s.size, s.offset, s.rowBytes, s.width, s.height, s.pixelFormat, s.planes};
        return std::unique_ptr<Bo>(new Bo(*this, s.handle, s.size, info.value, t_->map(s.handle, s.size)));
    }
    return nullptr;
}

void Gpu::disown(std::unique_ptr<Bo> bo) {
    if (bo == nullptr) return;
    if (bo->cpu_ != nullptr) {
        t_->unmap(bo->handle_, bo->cpu_);
        bo->cpu_ = nullptr;
    }
    bo->owned_ = false;
    if (bo->counted_) {
        allocated_ -= bo->size_;
        bo->counted_ = false;
    }
}

Bo::~Bo() { gpu_.release(*this); }

void Gpu::release(Bo& bo) {
    if (!bo.owned_) {
        return;
    }
    if (bo.counted_) {
        allocated_ -= bo.size_;
        bo.counted_ = false;
    }
    if (bo.pooled_ && bo.cpu_ != nullptr) {
        std::vector<PooledEntry> evicted;
        bool kept = false;
        {
            std::lock_guard<std::mutex> g(poolLock_);
            if (!destroying_ && poolCapBytes_ > 0 && poolCapEntries_ > 0 && bo.size_ <= poolCapBytes_) {
                while ((poolBytes_ + bo.size_ > poolCapBytes_ || lru_.size() >= poolCapEntries_) && !lru_.empty()) {
                    auto oldIt = std::prev(lru_.end());
                    PooledEntry e = *oldIt;
                    auto pit = pool_.find(e.size);
                    if (pit != pool_.end()) {
                        auto& vec = pit->second;
                        auto vit = std::find(vec.begin(), vec.end(), oldIt);
                        if (vit != vec.end()) vec.erase(vit);
                        if (vec.empty()) pool_.erase(pit);
                    }
                    lru_.erase(oldIt);
                    poolBytes_ -= e.size;
                    evicted.push_back(e);
                }
                lru_.push_front(PooledEntry{bo.handle_, bo.size_, bo.iova_, bo.cpu_});
                pool_[bo.size_].push_back(lru_.begin());
                poolBytes_ += bo.size_;
                bo.owned_ = false;
                kept = true;
            }
        }
        closePooled(evicted);
        if (kept) {
            return;
        }
    }
    if (bo.cpu_ != nullptr) {
        t_->unmap(bo.handle_, bo.cpu_);
    }
    DrmGemClose c{bo.handle_, 0};
    t_->call(kGemClose, &c, sizeof(c));
}

int Gpu::newQueue(uint32_t priority, uint32_t* id) {
    MsmSubmitQueue q{0, priority, 0};
    int e = t_->call(kSubmitQueueNew, &q, sizeof(q));
    if (e == 0) {
        *id = q.id;
    }
    return e;
}

void Gpu::closeQueue(uint32_t id) {
    if (id != 0) {
        uint32_t q = id;
        t_->call(kSubmitQueueClose, &q, sizeof(q));
    }
}

int Gpu::submit(uint32_t queue, const Bo& commands, uint32_t offsetBytes, uint32_t words, const std::vector<BoUse>& uses,
                uint32_t* fence) {
    if (words == 0 || offsetBytes % 4 != 0 || offsetBytes + 4ull * words > commands.size()) {
        return EINVAL;
    }
    // the command buffer is the first of the buffers; the others follow it once each, read or written
    std::vector<MsmSubmitBo> bos;
    bos.push_back(MsmSubmitBo{kSubmitBoRead, commands.handle(), commands.gpuAddress()});
    for (const BoUse& u : uses) {
        if (u.bo == &commands) {
            continue;
        }
        bool seen = false;
        for (MsmSubmitBo& b : bos) {
            if (b.handle == u.bo->handle()) {
                b.flags |= u.write ? kSubmitBoWrite : kSubmitBoRead;
                seen = true;
            }
        }
        if (!seen) {
            bos.push_back(MsmSubmitBo{u.write ? kSubmitBoWrite : kSubmitBoRead, u.bo->handle(), u.bo->gpuAddress()});
        }
    }
    MsmSubmitCmd cmd{};
    cmd.type = kSubmitCmdBuf;
    cmd.submit_idx = 0;
    cmd.submit_offset = offsetBytes;
    cmd.size = words * 4;
    MsmGemSubmit s{};
    s.flags = kPipe3D;
    s.nr_bos = uint32_t(bos.size());
    s.nr_cmds = 1;
    s.bos = uint64_t(uintptr_t(bos.data()));
    s.cmds = uint64_t(uintptr_t(&cmd));
    s.fence_fd = -1;
    s.queueid = queue;
    int e = t_->call(kGemSubmit, &s, sizeof(s));
    if (e == 0) {
        *fence = s.fence;
    }
    return e;
}

int Gpu::wait(uint32_t queue, uint32_t fence, int64_t timeoutNs) {
    MsmWaitFence w{};
    w.fence = fence;
    w.timeout = deadline(*t_, timeoutNs);
    w.queueid = queue;
    return t_->call(kWaitFence, &w, sizeof(w));
}

int Gpu::cpuPrep(const Bo& bo, uint32_t op, int64_t timeoutNs) {
    MsmGemCpuPrep p{bo.handle(), op, deadline(*t_, timeoutNs)};
    return t_->call(kGemCpuPrep, &p, sizeof(p));
}

void Gpu::cpuFini(const Bo& bo) {
    MsmGemCpuFini f{bo.handle()};
    t_->call(kGemCpuFini, &f, sizeof(f));
}

}  // namespace hakios::metal
