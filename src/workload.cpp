/*
 * workload.cpp - continuous multi-queue I/O workload with integrity checking.
 *
 * Each worker thread owns one I/O queue pair, keeps `depth` commands outstanding and has its own
 * part of the namespace. Every write stores a new version of its blocks, and the worker remembers
 * the version, so a read also notices a write that was lost or applied late.
 *
 * The workload also records the longest interval with zero completions across
 * all queues, which is the metric that exposes a controller quiesce window.
 */
#include "nvme/workload.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <thread>

namespace nvme {

namespace {

uint64_t mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

/*
 * A block holds its LBA, its version, and a sequence that depends on both and on the seed.
 * Checking costs one add and compare per 8 bytes. tools/check_image.py reads the same layout.
 */
constexpr uint64_t kStride = 0x9E3779B97F4A7C15ull;
constexpr size_t kWordsPerBlock = NVME_LBA_SIZE / 8;

uint64_t block_word(size_t i, uint64_t lba, uint32_t version, uint64_t base) {
    return i == 0 ? lba : i == 1 ? version : base + i * kStride;
}

void fill_block(uint8_t* p, uint64_t lba, uint32_t version, uint32_t seed) {
    const uint64_t base = mix64(mix64(lba) ^ (static_cast<uint64_t>(seed) << 32) ^ version);
    for (size_t i = 0; i < kWordsPerBlock; ++i) {
        const uint64_t v = block_word(i, lba, version, base);
        std::memcpy(p + i * 8, &v, 8);
    }
}

bool check_block(const uint8_t* p, uint64_t lba, uint32_t version, uint32_t seed) {
    const uint64_t base = mix64(mix64(lba) ^ (static_cast<uint64_t>(seed) << 32) ^ version);
    for (size_t i = 0; i < kWordsPerBlock; ++i) {
        uint64_t got;
        std::memcpy(&got, p + i * 8, 8);
        if (got != block_word(i, lba, version, base)) {
            return false;
        }
    }
    return true;
}

} // namespace

struct Workload::Worker {
    Workload* w = nullptr;
    unsigned qidx = 0;
    unsigned depth = 0;
    std::unique_ptr<DmaBufferPool> pool;
    std::vector<DmaBuffer*> bufs;
    std::vector<unsigned> free_slots;
    std::vector<uint64_t> slba;
    std::vector<uint64_t> submit_ns;
    std::vector<uint8_t> is_write;
    std::vector<int16_t> cid_slot;
    std::atomic<uint64_t> inflight{0};
    std::atomic<bool> parked{false};
    std::thread thread;
    uint32_t rng = 1;
    uint64_t submitted_local = 0;

    void run();
    bool submit_one();
    void complete(const Completion& c, uint64_t now);
};

void Workload::Worker::complete(const Completion& c, uint64_t now) {
    if (c.cid >= cid_slot.size()) {
        return;
    }
    int slot = cid_slot[c.cid];
    cid_slot[c.cid] = -1;
    if (slot < 0 || static_cast<unsigned>(slot) >= depth) {
        return;
    }
    const unsigned s = static_cast<unsigned>(slot);
    uint64_t lat = (submit_ns[s] != 0 && now > submit_ns[s]) ? now - submit_ns[s] : 1;

    if (c.ok()) {
        w->completed_.fetch_add(1, std::memory_order_relaxed);
        if (is_write[s]) {
            w->writes_completed_.fetch_add(1, std::memory_order_relaxed);
        } else if (!w->verify_buffer(bufs[s], slba[s])) {
            w->integrity_errors_.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        w->failed_.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(w->status_mutex_);
        w->failed_by_status_[c.status]++;
    }

    uint64_t prev_completion = w->latency_.last_completion_ns();
    w->latency_.record_completion(lat, now);
    uint64_t t_act = w->activation_ns_.load(std::memory_order_acquire);
    if (t_act != 0) {
        uint64_t half = static_cast<uint64_t>(w->cfg_.window_half_ms * 1000000.0);
        if (now + half >= t_act && now <= t_act + half) {
            w->window_latency_.record_completion(lat, now);
        }
        if (now >= t_act && now <= t_act + 20000000ull && prev_completion != 0 &&
            now > prev_completion) {
            uint64_t gap = now - prev_completion;
            uint64_t best = w->activation_gap_ns_.load(std::memory_order_relaxed);
            while (gap > best && !w->activation_gap_ns_.compare_exchange_weak(best, gap)) {
            }
        }
    }

    w->busy_[slba[s] / w->io_blocks_] = 0;
    free_slots.push_back(s);
    inflight.fetch_sub(1, std::memory_order_relaxed);
}

bool Workload::Worker::submit_one() {
    if (free_slots.empty() && !bufs.empty()) {
        return false;
    }
    if (free_slots.empty()) {
        return false;
    }
    const unsigned slot = free_slots.back();
    free_slots.pop_back();

    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    bool write = (rng % 100u) >= static_cast<uint32_t>(w->cfg_.read_ratio * 100.0);

    /* This worker's extents are qidx, qidx + queues, ... Skip those with a command in flight, so
     * that the expected version is always known. */
    const uint64_t queues = w->cfg_.queues;
    const uint64_t own = w->versions_.size() / queues;
    uint64_t pick = rng % own;
    uint64_t tried = 0;
    while (w->busy_[pick * queues + qidx] != 0) {
        pick = (pick + 1) % own;
        if (++tried == own) {
            free_slots.push_back(slot);
            return false;
        }
    }
    const uint64_t extent = pick * queues + qidx;
    const uint64_t lba = extent * w->io_blocks_;

    DmaBuffer* buf = bufs[slot];
    if (write) {
        w->versions_[extent]++;
        w->fill_buffer(buf, lba);
    }

    CmdHandle h =
        write ? w->driver_.submit_write(qidx, lba, static_cast<uint16_t>(w->io_blocks_), *buf)
              : w->driver_.submit_read(qidx, lba, static_cast<uint16_t>(w->io_blocks_), *buf);
    if (!h.ok) {
        w->eagain_.fetch_add(1, std::memory_order_relaxed);
        if (write) {
            w->versions_[extent]--;
        }
        free_slots.push_back(slot);
        return false;
    }
    w->busy_[extent] = 1;
    cid_slot[h.cid] = static_cast<int16_t>(slot);
    slba[slot] = lba;
    submit_ns[slot] = h.submit_ns;
    is_write[slot] = write ? 1 : 0;
    inflight.fetch_add(1, std::memory_order_relaxed);
    w->submitted_.fetch_add(1, std::memory_order_relaxed);
    submitted_local++;
    return true;
}

void Workload::Worker::run() {
    const uint64_t deadline =
        w->started_ns_ + static_cast<uint64_t>(w->cfg_.seconds) * 1000000000ull;
    unsigned idle = 0;
    uint64_t last_progress = now_ns();

    for (;;) {
        bool paused = w->paused_.load(std::memory_order_acquire);
        if (paused && inflight.load(std::memory_order_relaxed) == 0) {
            /* Do not touch the rings while the controller is being reset. */
            parked.store(true, std::memory_order_release);
            while (w->paused_.load(std::memory_order_acquire) &&
                   !w->stop_.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            parked.store(false, std::memory_order_release);
            if (w->stop_.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }
        parked.store(false, std::memory_order_release);

        Completion cqe[32];
        int n = w->driver_.poll_batch(qidx, cqe, 32);
        uint64_t now = now_ns();
        for (int i = 0; i < n; ++i) {
            complete(cqe[i], now);
        }
        if (n > 0) {
            last_progress = now;
        }

        bool stop = w->stop_.load(std::memory_order_acquire) || now >= deadline;
        paused = w->paused_.load(std::memory_order_acquire);

        if (!stop && !paused && inflight.load(std::memory_order_relaxed) < depth) {
            while (!free_slots.empty()) {
                if (!submit_one()) {
                    break;
                }
                if (inflight.load(std::memory_order_relaxed) >= depth) {
                    break;
                }
            }
        } else if (stop && (inflight.load(std::memory_order_relaxed) == 0 ||
                            now > last_progress + w->cfg_.drain_timeout_ms * 1000000ull)) {
            break; /* what is still in flight by now was lost */
        }

        if (n == 0) {
            if (++idle < 64) {
                /* short spin */
            } else {
                idle = 0;
                std::this_thread::yield();
            }
        } else {
            idle = 0;
        }
    }

    /* Anything still outstanding when the run ends is reported as dropped. */
    w->left_in_flight_.fetch_add(inflight.load(std::memory_order_relaxed));
}

Workload::Workload(NvmeDriver& driver, const WorkloadConfig& cfg)
    : driver_(driver), cfg_(cfg), latency_(cfg.seed), window_latency_(cfg.seed ^ 0xA5A5u) {
    IdentifyNs ns = driver_.identify_ns(1);
    if (ns.nsze < 4) {
        throw std::runtime_error("namespace is too small for a workload");
    }
    if (ns.lba_size != NVME_LBA_SIZE) {
        throw std::runtime_error("this tool needs a namespace with 4096-byte blocks");
    }
    ns_lbas_ = ns.nsze;
    io_blocks_ = static_cast<uint16_t>(std::max(1u, std::min(cfg_.io_blocks, 2u)));
    versions_.assign(ns_lbas_ / io_blocks_, 0);
    busy_.assign(versions_.size(), 0);
    if (ns_lbas_ < static_cast<uint64_t>(io_blocks_) + 2u) {
        throw std::runtime_error("namespace is too small for the requested I/O size");
    }
    if (cfg_.queues == 0 || cfg_.queues > driver_.io_queue_count()) {
        throw std::invalid_argument("workload queues exceed the created I/O queues");
    }
    if (cfg_.depth < 2 || cfg_.depth > 4096) {
        throw std::invalid_argument("workload depth must be 2..4096");
    }
}

Workload::~Workload() {
    try {
        stop();
    } catch (...) {
    }
}

void Workload::fill_buffer(DmaBuffer* buf, uint64_t slba) const {
    for (unsigned b = 0; b < io_blocks_; ++b) {
        fill_block(static_cast<uint8_t*>(buf->ptr) + b * NVME_LBA_SIZE, slba + b,
                   versions_[slba / io_blocks_], cfg_.seed);
    }
}

bool Workload::verify_buffer(const DmaBuffer* buf, uint64_t slba) const {
    for (unsigned b = 0; b < io_blocks_; ++b) {
        if (!check_block(static_cast<const uint8_t*>(buf->ptr) + b * NVME_LBA_SIZE, slba + b,
                         versions_[slba / io_blocks_], cfg_.seed)) {
            return false;
        }
    }
    return true;
}

/* Writes or reads every extent once, on the first queue. Returns how many reads were wrong. */
uint64_t Workload::pass_over_namespace(bool write) {
    const size_t batch = std::min<size_t>(16, driver_.io_depth());
    DmaBufferPool pool(driver_.backend(), 2 * NVME_LBA_SIZE, batch);
    std::vector<DmaBuffer*> idle;
    for (size_t i = 0; i < batch; ++i) {
        if (DmaBuffer* b = pool.acquire()) {
            idle.push_back(b);
        }
    }
    if (idle.empty()) {
        throw std::runtime_error("unable to allocate buffers");
    }

    /* Commands may complete in any order. */
    std::map<uint16_t, std::pair<DmaBuffer*, uint64_t>> pending;
    uint64_t wrong = 0;
    uint64_t next = 0;
    uint64_t last_progress = now_ns();
    while (next < versions_.size() || !pending.empty()) {
        while (!idle.empty() && next < versions_.size()) {
            const uint64_t lba = next * io_blocks_;
            DmaBuffer* buf = idle.back();
            if (write) {
                versions_[next] = 1;
                fill_buffer(buf, lba);
            }
            CmdHandle h = write ? driver_.submit_write(0, lba, io_blocks_, *buf)
                                : driver_.submit_read(0, lba, io_blocks_, *buf);
            if (!h.ok) {
                break;
            }
            idle.pop_back();
            pending[h.cid] = {buf, lba};
            ++next;
        }
        auto c = driver_.poll(0);
        if (!c) {
            if (now_ns() > last_progress + cfg_.drain_timeout_ms * 1000000ull) {
                throw std::runtime_error("no completion while reading or writing the namespace");
            }
            std::this_thread::yield();
            continue;
        }
        last_progress = now_ns();
        auto it = pending.find(c->cid);
        if (it == pending.end()) {
            throw std::runtime_error("completion for an unknown command");
        }
        if (!c->ok()) {
            throw std::runtime_error("I/O failed while reading or writing the namespace");
        }
        if (!write && !verify_buffer(it->second.first, it->second.second)) {
            ++wrong;
        }
        idle.push_back(it->second.first);
        pending.erase(it);
    }
    for (auto* b : idle) {
        pool.release(b);
    }
    return wrong;
}

void Workload::prefill() {
    pass_over_namespace(true);
    integrity_errors_.fetch_add(pass_over_namespace(false), std::memory_order_relaxed);
}

uint64_t Workload::read_back() {
    return pass_over_namespace(false);
}

void Workload::start() {
    if (!workers_.empty()) {
        return;
    }
    stopped_ns_ = 0;
    stop_.store(false);
    paused_.store(false);
    latency_.reset();
    window_latency_.reset();
    started_ns_ = now_ns();

    for (unsigned i = 0; i < cfg_.queues; ++i) {
        auto worker = std::make_unique<Worker>();
        worker->w = this;
        worker->qidx = i;
        worker->depth = cfg_.depth;
        worker->rng = 0x9E3779B9u * (i + 1u) + cfg_.seed;
        worker->pool =
            std::make_unique<DmaBufferPool>(driver_.backend(), 2 * NVME_LBA_SIZE, cfg_.depth);
        worker->bufs.reserve(cfg_.depth);
        for (unsigned s = 0; s < cfg_.depth; ++s) {
            DmaBuffer* buf = worker->pool->acquire();
            if (buf == nullptr) {
                throw std::runtime_error("unable to allocate workload buffers");
            }
            worker->bufs.push_back(buf);
            worker->free_slots.push_back(s);
        }
        std::reverse(worker->free_slots.begin(), worker->free_slots.end());
        worker->slba.assign(cfg_.depth, 0);
        worker->submit_ns.assign(cfg_.depth, 0);
        worker->is_write.assign(cfg_.depth, 0);
        worker->cid_slot.assign(65536, -1);
        workers_.push_back(std::move(worker));
    }

    for (auto& w : workers_) {
        Worker* raw = w.get();
        raw->thread = std::thread([raw] { raw->run(); });
    }
}

void Workload::pause() {
    paused_.store(true, std::memory_order_release);
    const uint64_t deadline = now_ns() + 10000000000ull;
    for (;;) {
        uint64_t total = 0;
        bool all_parked = true;
        for (auto& w : workers_) {
            total += w->inflight.load(std::memory_order_relaxed);
            if (!w->parked.load(std::memory_order_acquire)) {
                all_parked = false;
            }
        }
        if (total == 0 && all_parked) {
            return;
        }
        if (now_ns() > deadline) {
            throw std::runtime_error("timed out draining in-flight I/O for pause");
        }
        std::this_thread::yield();
    }
}

void Workload::resume() {
    paused_.store(false, std::memory_order_release);
}

void Workload::stop() {
    if (workers_.empty()) {
        return;
    }
    stop_.store(true, std::memory_order_release);
    for (auto& w : workers_) {
        if (w->thread.joinable()) {
            w->thread.join();
        }
    }
    stopped_ns_ = now_ns();
}

void Workload::set_activation_time(uint64_t ns) {
    uint64_t half = static_cast<uint64_t>(cfg_.window_half_ms * 1000000.0);
    activation_ns_.store(ns, std::memory_order_release);
    window_start_ns_ = ns > half ? ns - half : 0;
    window_end_ns_ = ns + half;
}

WorkloadStats Workload::stats() const {
    WorkloadStats s;
    s.submitted = submitted_.load();
    s.completed = completed_.load();
    s.writes_completed = writes_completed_.load();
    s.failed = failed_.load();
    s.eagain_stalls = eagain_.load();
    s.integrity_errors = integrity_errors_.load();
    s.dropped = left_in_flight_.load();
    uint64_t end = stopped_ns_ != 0 ? stopped_ns_ : now_ns();
    s.duration_s = started_ns_ != 0 ? static_cast<double>(end - started_ns_) / 1e9 : 0.0;
    s.iops = s.duration_s > 0 ? static_cast<double>(s.completed) / s.duration_s : 0.0;
    s.max_gap_us = latency_.max_gap_us();
    s.activation_gap_us =
        static_cast<double>(activation_gap_ns_.load(std::memory_order_relaxed)) / 1000.0;
    s.steady = summarize(latency_);
    s.window = summarize(window_latency_);
    s.window_start_ns = window_start_ns_;
    s.window_end_ns = window_end_ns_;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        s.failed_by_status = failed_by_status_;
    }
    return s;
}

bool Workload::integrity_ok() const {
    return integrity_errors_.load(std::memory_order_relaxed) == 0;
}

std::vector<double> Workload::latency_samples_us() const {
    std::vector<uint64_t> raw = latency_.reservoir();
    std::vector<double> out;
    out.reserve(raw.size());
    for (uint64_t v : raw) {
        out.push_back(static_cast<double>(v) / 1000.0);
    }
    return out;
}

std::vector<double> Workload::window_samples_us() const {
    std::vector<uint64_t> raw = window_latency_.reservoir();
    std::vector<double> out;
    out.reserve(raw.size());
    for (uint64_t v : raw) {
        out.push_back(static_cast<double>(v) / 1000.0);
    }
    return out;
}

} // namespace nvme
