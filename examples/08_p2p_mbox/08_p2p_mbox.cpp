/**
 * The MIT License (MIT)
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 *
 * Ultra-Low-Latency Bidirectional P2P Mailbox Benchmark & Verification Suite
 * (Pure CPU default, optional -DUSE_HIP or -DUSE_CUDA for peer GPU P2P).
 *
 * Verifies:
 *   1. 256 KiB URAM boundary protection (out-of-bounds rejection + clean recovery)
 *   2. 4-slot dynamic credit flow control across batch sizes N = 1, 2, 4, 8, 16
 *      with asymmetric record framing (1,280 B/item TX -> 4,096 B/item RX)
 *   3. Oversized payload (256 items, 1,040 KiB TX -> 1,024 KiB RX > 256 KiB URAM)
 *      automatic multi-chunk pipelining via slash_p2p_submit_chunks()
 *   4. Strict BRESP ordering & p50 / p95 / p99 round-trip latency (default 100,000 iters on HW)
 *   5. Optional peer GPU-initiated BAR4 Doorbell + zero-copy Host DMA Ring polling
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <slash/ctldev.h>
#include <slash/uapi/slash_interface.h>
}

#if defined(USE_HIP)
#include <hip/hip_runtime.h>
#define GPU_ENABLED 1
#define GPU_BACKEND_NAME "HIP"
#define GPU_CHECK(call)                                                        \
    do {                                                                       \
        hipError_t _e = (call);                                                \
        if (_e != hipSuccess) {                                                \
            std::fprintf(stderr, "HIP error %s:%d: %s\n", __FILE__, __LINE__,  \
                         hipGetErrorString(_e));                               \
            std::exit(1);                                                      \
        }                                                                      \
    } while (0)
#elif defined(USE_CUDA)
#include <cuda_runtime.h>
#define GPU_ENABLED 1
#define GPU_BACKEND_NAME "CUDA"
#define GPU_CHECK(call)                                                        \
    do {                                                                       \
        cudaError_t _e = (call);                                               \
        if (_e != cudaSuccess) {                                               \
            std::fprintf(stderr, "CUDA error %s:%d: %s\n", __FILE__, __LINE__, \
                         cudaGetErrorString(_e));                              \
            std::exit(1);                                                      \
        }                                                                      \
    } while (0)
#else
#define GPU_ENABLED 0
#define GPU_BACKEND_NAME "CPU-Only"
#endif

namespace {

static constexpr uint64_t kFrameMagic = 0x5032504D424F5831ULL; // "P2PMBOX1"
static constexpr uint64_t kFrameMix   = 0x5A5AA5A5C3C33C3CULL;
static constexpr uint64_t kRawXorMask = 0xA5A55A5AF0F00F0FULL;

static constexpr uint32_t kCompactTxBytesPerItem = 1280U; // 20 x 64B beats
static constexpr uint32_t kLargeTxBytesPerItem   = 4160U; // 65 x 64B beats
static constexpr uint32_t kDefaultRxBytesPerItem = 4096U; // 64 x 64B beats

static inline uint64_t rotl64_7(uint64_t x) {
    return (x << 7) | (x >> 57);
}

static void compute_expected_frame(const uint64_t *tx_words,
                                   uint32_t tx_beats,
                                   uint32_t rx_beats,
                                   uint64_t *rx_words_out) {
    if (tx_words[0] == kFrameMagic) {
        uint64_t seed = tx_words[2];
        uint64_t acc[8];
        for (int k = 0; k < 8; ++k) {
            acc[k] = tx_words[k];
        }
        for (uint32_t b = 1; b < tx_beats; ++b) {
            for (int k = 0; k < 8; ++k) {
                acc[k] = rotl64_7(acc[k]) ^ tx_words[b * 8 + k];
            }
        }
        for (uint32_t j = 0; j < rx_beats; ++j) {
            for (int k = 0; k < 8; ++k) {
                uint64_t tag = seed + (uint64_t(j) << 8) + uint64_t(k);
                rx_words_out[j * 8 + k] = acc[k] ^ tag ^ kFrameMix;
            }
        }
    } else {
        uint32_t beats = std::min(tx_beats, rx_beats);
        for (uint32_t b = 0; b < beats; ++b) {
            for (int k = 0; k < 8; ++k) {
                rx_words_out[b * 8 + k] = tx_words[b * 8 + k] ^ kRawXorMask;
            }
        }
    }
}

// Software reference model used in --self-test mode (mirrors p2p_mbox.v + p2p_mbox_loopback.cpp)
struct SwMboxModel {
    uint8_t *mbox = nullptr;
    uint8_t *ring = nullptr;
    slash_p2p_mbox_status stat{};

    void init(uint8_t *m, uint8_t *r) {
        mbox = m;
        ring = r;
        std::memset(&stat, 0, sizeof(stat));
        stat.magic_version = SLASH_P2P_MBOX_MAGIC_V1;
        std::memcpy(mbox + SLASH_P2P_MBOX_STAT_OFFSET, &stat, sizeof(stat));
    }

    void process_doorbell(const slash_p2p_doorbell &db) {
        if (db.flags & SLASH_P2P_DB_FLAG_CLEAR_ERR) {
            stat.err_param_cnt = 0;
            stat.err_overflow_cnt = 0;
        }
        if (db.seq_id == 0) {
            std::memcpy(mbox + SLASH_P2P_MBOX_STAT_OFFSET, &stat, sizeof(stat));
            return;
        }

        const bool param_ok =
            ((db.slot_byte_offset & 63U) == 0U) &&
            ((db.tx_bytes & 63U) == 0U) &&
            ((db.rx_bytes & 63U) == 0U) &&
            (db.rx_bytes < (1U << 22)) &&
            ((db.dst_byte_offset & 63ULL) == 0ULL) &&
            ((db.flag_byte_offset & 7ULL) == 0ULL) &&
            (uint64_t(db.slot_byte_offset) + uint64_t(db.tx_bytes) <= SLASH_P2P_MBOX_URAM_BYTES) &&
            (db.tx_bytes != 0U || db.rx_bytes != 0U);

        if (!param_ok) {
            stat.err_param_cnt++;
            if (db.err_flag_offset != 0 && (db.err_flag_offset & 7ULL) == 0ULL) {
                auto *err_p = reinterpret_cast<uint64_t *>(ring + db.err_flag_offset);
                __atomic_store_n(err_p, SLASH_P2P_ERR_BAD_PARAM, __ATOMIC_RELEASE);
            }
            std::memcpy(mbox + SLASH_P2P_MBOX_STAT_OFFSET, &stat, sizeof(stat));
            return;
        }

        stat.last_enqueued_seq = db.seq_id;
        const auto *tx_w = reinterpret_cast<const uint64_t *>(mbox + db.slot_byte_offset);
        auto *rx_w = reinterpret_cast<uint64_t *>(ring + db.dst_byte_offset);

        if (db.flags & SLASH_P2P_DB_FLAG_LOOPBACK_BYPASS) {
            uint32_t tx_beats = db.tx_bytes / 64U;
            uint32_t rx_beats = db.rx_bytes / 64U;
            for (uint32_t j = 0; j < rx_beats; ++j) {
                std::memcpy(rx_w + j * 8, tx_w + (j % tx_beats) * 8, 64);
            }
        } else {
            compute_expected_frame(tx_w, db.tx_bytes / 64U, db.rx_bytes / 64U, rx_w);
        }

        stat.last_consumed_seq = db.seq_id;
        if (db.flags & SLASH_P2P_DB_FLAG_WRITE_CONSUMED_SEQ) {
            auto *cons_p = reinterpret_cast<uint64_t *>(ring + db.consumed_offset);
            __atomic_store_n(cons_p, db.seq_id, __ATOMIC_RELEASE);
        }

        // Strict BRESP fence: data writes commit before completed_seq
        __atomic_thread_fence(__ATOMIC_RELEASE);
        auto *comp_p = reinterpret_cast<uint64_t *>(ring + db.flag_byte_offset);
        __atomic_store_n(comp_p, db.seq_id, __ATOMIC_RELEASE);

        stat.last_completed_seq = db.seq_id;
        stat.last_e2e_cycles = 32ULL + (db.tx_bytes / 64ULL) + (db.rx_bytes / 64ULL);
        stat.free_run_cycles += stat.last_e2e_cycles;
        std::memcpy(mbox + SLASH_P2P_MBOX_STAT_OFFSET, &stat, sizeof(stat));
    }
};

static void sw_doorbell_hook(void *ctx, void * /*mbox_base*/, void * /*ring_base*/,
                             const slash_p2p_doorbell *db) {
    static_cast<SwMboxModel *>(ctx)->process_doorbell(*db);
}

struct FramePrepCtx {
    uint64_t base_seed = 0x770000ULL;
};

static void prep_frame_chunk(void *ctx,
                             uint8_t *uram_slot_dst,
                             const uint8_t *chunk_src,
                             uint32_t chunk_items,
                             uint32_t tx_bytes_per_item,
                             uint32_t rx_bytes_per_item,
                             uint64_t seq_id) {
    const auto *pctx = static_cast<const FramePrepCtx *>(ctx);
    const uint32_t tx_bytes = chunk_items * tx_bytes_per_item;
    const uint32_t rx_beats = (chunk_items * rx_bytes_per_item) / 64U;

    std::memcpy(uram_slot_dst, chunk_src, tx_bytes);
    auto *w = reinterpret_cast<uint64_t *>(uram_slot_dst);
    w[0] = kFrameMagic;
    w[1] = uint64_t(rx_beats); // [79:64] = out_beats
    w[2] = pctx->base_seed + seq_id;
}

#if GPU_ENABLED
__global__ void gpu_p2p_roundtrip_kernel(uint8_t *d_mbox,
                                         uint8_t *d_ring,
                                         const uint64_t *d_payload,
                                         uint32_t slot_byte_off,
                                         uint32_t tx_bytes,
                                         uint32_t rx_bytes,
                                         uint32_t item_count,
                                         uint64_t dst_off,
                                         uint64_t comp_off,
                                         uint64_t cons_off,
                                         uint64_t err_off,
                                         uint64_t seq_id) {
    uint64_t *slot_w = reinterpret_cast<uint64_t *>(d_mbox + slot_byte_off);
    const uint32_t n_u64 = tx_bytes / 8U;
    for (uint32_t i = threadIdx.x; i < n_u64; i += blockDim.x) {
        slot_w[i] = d_payload[i];
    }
    __syncthreads();

    if (threadIdx.x == 0) {
        // Flush GPU L2 / PCIe write-combining payload before ringing Doorbell
        __threadfence_system();

        slash_p2p_doorbell db{};
        db.slot_byte_offset = slot_byte_off;
        db.tx_bytes = tx_bytes;
        db.rx_bytes = rx_bytes;
        db.item_count = item_count;
        db.dst_byte_offset = dst_off;
        db.flag_byte_offset = comp_off;
        db.flags = SLASH_P2P_DB_FLAG_WRITE_CONSUMED_SEQ;
        db.consumed_offset = cons_off;
        db.err_flag_offset = err_off;
        db.seq_id = seq_id;

        volatile uint64_t *db_mmio =
            reinterpret_cast<volatile uint64_t *>(d_mbox + SLASH_P2P_MBOX_DB_OFFSET);
        const uint64_t *src_w = reinterpret_cast<const uint64_t *>(&db);
        for (int k = 0; k < 7; ++k) {
            db_mmio[k] = src_w[k];
        }
        __threadfence_system();
        db_mmio[7] = src_w[7];
        __threadfence_system();

        // Zero-PCIe-Read poll on GPU-mapped Host DMA Ring completion flag
        volatile const uint64_t *comp_ptr =
            reinterpret_cast<volatile const uint64_t *>(d_ring + comp_off);
        volatile const uint64_t *err_ptr =
            reinterpret_cast<volatile const uint64_t *>(d_ring + err_off);
        while (*comp_ptr < seq_id) {
            if (*err_ptr != 0ULL) {
                break;
            }
        }
        __threadfence_system();
    }
}

static void run_gpu_benchmark(uint8_t *mbox_ptr, size_t mbox_len,
                              uint8_t *ring_ptr, size_t ring_len,
                              bool is_self_test, uint32_t gpu_iters) {
    int dev_count = 0;
#if defined(USE_HIP)
    if (hipGetDeviceCount(&dev_count) != hipSuccess || dev_count <= 0) {
        std::printf("[GPU-%s] No GPU runtime device detected; skipping GPU test.\n",
                    GPU_BACKEND_NAME);
        return;
    }
    GPU_CHECK(hipSetDevice(0));
    hipDeviceProp_t prop{};
    GPU_CHECK(hipGetDeviceProperties(&prop, 0));
    std::printf("[GPU-%s] Using GPU 0: %s\n", GPU_BACKEND_NAME, prop.name);

    GPU_CHECK(hipHostRegister(ring_ptr, ring_len, hipHostRegisterMapped));
    hipError_t mbox_reg = hipHostRegister(
        mbox_ptr, mbox_len, is_self_test ? hipHostRegisterMapped : hipHostRegisterIoMemory);
    if (mbox_reg != hipSuccess && !is_self_test) {
        mbox_reg = hipHostRegister(mbox_ptr, mbox_len, hipHostRegisterMapped);
    }
    GPU_CHECK(mbox_reg);

    uint8_t *d_mbox = nullptr;
    uint8_t *d_ring = nullptr;
    GPU_CHECK(hipHostGetDevicePointer(reinterpret_cast<void **>(&d_mbox), mbox_ptr, 0));
    GPU_CHECK(hipHostGetDevicePointer(reinterpret_cast<void **>(&d_ring), ring_ptr, 0));
#elif defined(USE_CUDA)
    if (cudaGetDeviceCount(&dev_count) != cudaSuccess || dev_count <= 0) {
        std::printf("[GPU-%s] No GPU runtime device detected; skipping GPU test.\n",
                    GPU_BACKEND_NAME);
        return;
    }
    GPU_CHECK(cudaSetDevice(0));
    cudaDeviceProp prop{};
    GPU_CHECK(cudaGetDeviceProperties(&prop, 0));
    std::printf("[GPU-%s] Using GPU 0: %s\n", GPU_BACKEND_NAME, prop.name);

    GPU_CHECK(cudaHostRegister(ring_ptr, ring_len, cudaHostRegisterMapped));
    cudaError_t mbox_reg = cudaHostRegister(
        mbox_ptr, mbox_len,
        is_self_test ? cudaHostRegisterMapped
                     : (cudaHostRegisterIoMemory | cudaHostRegisterMapped));
    if (mbox_reg != cudaSuccess && !is_self_test) {
        mbox_reg = cudaHostRegister(mbox_ptr, mbox_len, cudaHostRegisterMapped);
    }
    GPU_CHECK(mbox_reg);

    uint8_t *d_mbox = nullptr;
    uint8_t *d_ring = nullptr;
    GPU_CHECK(cudaHostGetDevicePointer(reinterpret_cast<void **>(&d_mbox), mbox_ptr, 0));
    GPU_CHECK(cudaHostGetDevicePointer(reinterpret_cast<void **>(&d_ring), ring_ptr, 0));
#endif

    // Clear ring completion counters before GPU test
    const uint64_t cons_off = ring_len - 0x1000ULL;
    const uint64_t comp_off = ring_len - 0x0FC0ULL;
    const uint64_t err_off  = ring_len - 0x0F80ULL;
    std::memset(ring_ptr + cons_off, 0, 0x100U);
    std::memset(mbox_ptr + SLASH_P2P_MBOX_DB_OFFSET, 0, 64U);

    const uint32_t tx_bytes = kCompactTxBytesPerItem; // 1,280 B
    const uint32_t rx_bytes = kDefaultRxBytesPerItem; // 4,096 B
    std::vector<uint64_t> h_payload(tx_bytes / 8U, 0);
    h_payload[0] = kFrameMagic;
    h_payload[1] = rx_bytes / 64U;
    h_payload[2] = 0xCAFEBEEF1234ULL;
    for (size_t i = 3; i < h_payload.size(); ++i) {
        h_payload[i] = 0x778899AABB000000ULL + i;
    }

    uint64_t *d_payload = nullptr;
#if defined(USE_HIP)
    GPU_CHECK(hipMalloc(&d_payload, tx_bytes));
    GPU_CHECK(hipMemcpy(d_payload, h_payload.data(), tx_bytes, hipMemcpyHostToDevice));
#elif defined(USE_CUDA)
    GPU_CHECK(cudaMalloc(&d_payload, tx_bytes));
    GPU_CHECK(cudaMemcpy(d_payload, h_payload.data(), tx_bytes, cudaMemcpyHostToDevice));
#endif

    // In --self-test mode, run a host responder watching mbox Doorbell seq_id
    std::atomic<bool> stop_resp{false};
    SwMboxModel gpu_sw_model;
    std::thread resp_thread;
    if (is_self_test) {
        gpu_sw_model.init(mbox_ptr, ring_ptr);
        resp_thread = std::thread([&]() {
            uint64_t last_seen = 0;
            auto *db_seq_ptr = reinterpret_cast<uint64_t *>(
                mbox_ptr + SLASH_P2P_MBOX_DB_OFFSET + 56);
            while (!stop_resp.load(std::memory_order_acquire)) {
                uint64_t cur = __atomic_load_n(db_seq_ptr, __ATOMIC_ACQUIRE);
                if (cur > last_seen) {
                    slash_p2p_doorbell snap{};
                    std::memcpy(&snap, mbox_ptr + SLASH_P2P_MBOX_DB_OFFSET, sizeof(snap));
                    gpu_sw_model.process_doorbell(snap);
                    last_seen = cur;
                }
            }
        });
    }

    std::vector<double> lat_us;
    lat_us.reserve(gpu_iters);

    for (uint32_t it = 1; it <= gpu_iters; ++it) {
        uint32_t slot_off = ((it - 1U) % 4U) * 65536U;
        uint64_t dst_off = ((it - 1U) % 16U) * 4096ULL;
        auto t0 = std::chrono::steady_clock::now();
        gpu_p2p_roundtrip_kernel<<<1, 256>>>(
            d_mbox, d_ring, d_payload, slot_off, tx_bytes, rx_bytes, 1U,
            dst_off, comp_off, cons_off, err_off, uint64_t(it));
#if defined(USE_HIP)
        GPU_CHECK(hipDeviceSynchronize());
#elif defined(USE_CUDA)
        GPU_CHECK(cudaDeviceSynchronize());
#endif
        auto t1 = std::chrono::steady_clock::now();
        lat_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }

    if (is_self_test) {
        stop_resp.store(true, std::memory_order_release);
        resp_thread.join();
    }

    // Verify last GPU-initiated round-trip payload bit-exactness
    std::vector<uint64_t> exp_rx(rx_bytes / 8U, 0);
    compute_expected_frame(h_payload.data(), tx_bytes / 64U, rx_bytes / 64U, exp_rx.data());
    uint64_t last_dst_off = ((gpu_iters - 1U) % 16U) * 4096ULL;
    const auto *got_rx = reinterpret_cast<const uint64_t *>(ring_ptr + last_dst_off);
    for (size_t i = 0; i < exp_rx.size(); ++i) {
        if (got_rx[i] != exp_rx[i]) {
            std::fprintf(stderr, "FAIL: GPU round-trip word %zu mismatch (got 0x%" PRIx64
                         ", exp 0x%" PRIx64 ")\n", i, got_rx[i], exp_rx[i]);
            std::exit(1);
        }
    }

    std::sort(lat_us.begin(), lat_us.end());
    double p50 = lat_us[lat_us.size() * 50 / 100];
    double p95 = lat_us[lat_us.size() * 95 / 100];
    double p99 = lat_us[lat_us.size() * 99 / 100];
    std::printf("[GPU-%s] %u iters (%u B TX -> %u B RX) bit-exact PASSED | p50=%.2f us  p95=%.2f us  p99=%.2f us\n",
                GPU_BACKEND_NAME, gpu_iters, tx_bytes, rx_bytes, p50, p95, p99);

#if defined(USE_HIP)
    GPU_CHECK(hipFree(d_payload));
    GPU_CHECK(hipHostUnregister(mbox_ptr));
    GPU_CHECK(hipHostUnregister(ring_ptr));
#elif defined(USE_CUDA)
    GPU_CHECK(cudaFree(d_payload));
    GPU_CHECK(cudaHostUnregister(mbox_ptr));
    GPU_CHECK(cudaHostUnregister(ring_ptr));
#endif
}
#endif // GPU_ENABLED

} // namespace

int main(int argc, char **argv) {
    std::string dev_path = "/dev/slash_ctl0";
    bool self_test = false;
    uint32_t iters = 100000U;
    bool iters_set = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--self-test") {
            self_test = true;
        } else if (arg == "--dev" && i + 1 < argc) {
            dev_path = argv[++i];
        } else if (arg == "--iters" && i + 1 < argc) {
            iters = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
            iters_set = true;
        } else if (arg == "-h" || arg == "--help") {
            std::printf("Usage: %s [--dev /dev/slash_ctl0] [--iters N] [--self-test]\n", argv[0]);
            return 0;
        }
    }
    if (self_test && !iters_set) {
        iters = 2000U;
    }

    slash_ctldev *ctl = nullptr;
    slash_bar_file *mbox_file = nullptr;
    slash_host_ring_file *ring_file = nullptr;
    std::vector<uint8_t> sim_mbox;
    std::vector<uint8_t> sim_ring;
    uint8_t *mbox_ptr = nullptr;
    uint8_t *ring_ptr = nullptr;
    size_t mbox_len = SLASH_P2P_MBOX_MAP_BYTES;
    size_t ring_len = SLASH_P2P_RING_DEFAULT_BYTES;

    SwMboxModel sw_model;

    if (self_test) {
        sim_mbox.assign(mbox_len, 0);
        sim_ring.assign(ring_len, 0);
        mbox_ptr = sim_mbox.data();
        ring_ptr = sim_ring.data();
        sw_model.init(mbox_ptr, ring_ptr);
        std::printf("[08_p2p_mbox] Running in --self-test mode (backend=%s, iters=%u)\n",
                    GPU_BACKEND_NAME, iters);
    } else {
        ctl = slash_ctldev_open(dev_path.c_str());
        if (!ctl) {
            std::perror("slash_ctldev_open");
            return 1;
        }
        ring_file = slash_p2p_alloc_host_ring(ctl, SLASH_P2P_RING_DEFAULT_BYTES, O_CLOEXEC);
        if (!ring_file) {
            std::perror("slash_p2p_alloc_host_ring");
            slash_ctldev_close(ctl);
            return 1;
        }
        if (slash_p2p_bind_host_ring(ctl, ring_file, 0U) != 0) {
            std::perror("slash_p2p_bind_host_ring");
            slash_p2p_free_host_ring(ring_file);
            slash_ctldev_close(ctl);
            return 1;
        }
        mbox_file = slash_p2p_open_mbox(ctl, O_CLOEXEC);
        if (!mbox_file) {
            std::perror("slash_p2p_open_mbox");
            slash_p2p_free_host_ring(ring_file);
            slash_ctldev_close(ctl);
            return 1;
        }
        mbox_ptr = static_cast<uint8_t *>(mbox_file->map);
        mbox_len = mbox_file->len;
        ring_ptr = static_cast<uint8_t *>(ring_file->map);
        ring_len = ring_file->len;
        std::printf("[08_p2p_mbox] Connected to %s | Host Ring DMA=0x%" PRIx64 " (%zu KiB)\n",
                    dev_path.c_str(), ring_file->dma_addr, ring_len >> 10);
    }

    // Verify p2p_mbox telemetry magic ("SLASH_M1")
    slash_p2p_mbox_status st{};
    std::memcpy(&st, mbox_ptr + SLASH_P2P_MBOX_STAT_OFFSET, sizeof(st));
    if (st.magic_version != SLASH_P2P_MBOX_MAGIC_V1) {
        std::fprintf(stderr, "FAIL: unexpected p2p_mbox magic 0x%016" PRIx64 " (expected 0x%016" PRIx64 ")\n",
                     uint64_t(st.magic_version), uint64_t(SLASH_P2P_MBOX_MAGIC_V1));
        return 1;
    }
    std::printf("[Suite 0] p2p_mbox magic verified: SLASH_M1\n");

    slash_p2p_channel ch{};
    if (slash_p2p_channel_init(&ch, mbox_ptr, ring_ptr, ring_len, 4U) != 0) {
        std::perror("slash_p2p_channel_init");
        return 1;
    }
    if (self_test) {
        ch.doorbell_hook = sw_doorbell_hook;
        ch.hook_ctx = &sw_model;
    }

    // =========================================================================
    // Suite 1: 256 KiB URAM Boundary Protection & Clean Recovery
    // =========================================================================
    {
        slash_p2p_doorbell bad_db{};
        bad_db.slot_byte_offset = 0x3F000U; // 252 KiB
        bad_db.tx_bytes = 8192U;            // 252 + 8 = 260 KiB > 256 KiB!
        bad_db.rx_bytes = 4096U;
        bad_db.item_count = 1U;
        bad_db.dst_byte_offset = 0ULL;
        bad_db.flag_byte_offset = ch.completed_seq_off;
        bad_db.err_flag_offset = ch.err_status_off;
        bad_db.seq_id = 999999ULL;

        volatile uint64_t *mmio =
            reinterpret_cast<volatile uint64_t *>(mbox_ptr + SLASH_P2P_MBOX_DB_OFFSET);
        const auto *src = reinterpret_cast<const uint64_t *>(&bad_db);
        for (int k = 0; k < 8; ++k) mmio[k] = src[k];
        if (self_test) {
            sw_model.process_doorbell(bad_db);
        }

        const auto *err_ptr = reinterpret_cast<const uint64_t *>(ring_ptr + ch.err_status_off);
        while (__atomic_load_n(err_ptr, __ATOMIC_ACQUIRE) == 0ULL) {
        }
        uint64_t got_err = __atomic_load_n(err_ptr, __ATOMIC_ACQUIRE);
        if (got_err != SLASH_P2P_ERR_BAD_PARAM) {
            std::fprintf(stderr, "FAIL: expected BAD_PARAM 0x%" PRIx64 ", got 0x%" PRIx64 "\n",
                         uint64_t(SLASH_P2P_ERR_BAD_PARAM), got_err);
            return 1;
        }
        // Clear host err_status and hardware err_param_cnt via CLEAR_ERR Doorbell (seq_id=0)
        __atomic_store_n(const_cast<uint64_t *>(err_ptr), 0ULL, __ATOMIC_RELEASE);
        slash_p2p_doorbell clr_db{};
        clr_db.flags = SLASH_P2P_DB_FLAG_CLEAR_ERR;
        clr_db.seq_id = 0ULL;
        const auto *csrc = reinterpret_cast<const uint64_t *>(&clr_db);
        for (int k = 0; k < 8; ++k) mmio[k] = csrc[k];
        if (self_test) {
            sw_model.process_doorbell(clr_db);
        }
        std::printf("[Suite 1] 256 KiB URAM out-of-bounds interception & recovery PASSED\n");
    }

    // =========================================================================
    // Suite 2: Batch Sizes N = {1, 2, 4, 8, 16} Asymmetric (1,280 B -> 4,096 B)
    // =========================================================================
    const uint32_t batch_list[] = {1U, 2U, 4U, 8U, 16U};
    FramePrepCtx pctx{};
    std::vector<uint64_t> exp_buf;

    for (uint32_t batch_n : batch_list) {
        const uint32_t run_iters = (batch_n == 1U) ? iters : std::min<uint32_t>(iters, 1000U);
        const uint32_t tx_bytes = batch_n * kCompactTxBytesPerItem;
        const uint32_t rx_bytes = batch_n * kDefaultRxBytesPerItem;
        std::vector<uint64_t> tx_data(tx_bytes / 8U, 0);
        for (size_t i = 0; i < tx_data.size(); ++i) {
            tx_data[i] = 0x3344556600000000ULL ^ (uint64_t(batch_n) << 40) ^ i;
        }
        exp_buf.resize(rx_bytes / 8U);

        std::vector<double> lat_us;
        lat_us.reserve(run_iters);

        for (uint32_t it = 0; it < run_iters; ++it) {
            uint64_t dst_off = uint64_t(it % 16U) * 65536ULL;
            uint64_t seq = 0;
            auto t0 = std::chrono::steady_clock::now();
            if (slash_p2p_submit_chunks(&ch, tx_data.data(), batch_n,
                                        kCompactTxBytesPerItem, kDefaultRxBytesPerItem,
                                        dst_off, SLASH_P2P_DB_FLAG_WRITE_CONSUMED_SEQ,
                                        prep_frame_chunk, &pctx, &seq) != 0) {
                std::perror("slash_p2p_submit_chunks");
                return 1;
            }
            if (slash_p2p_wait_seq(&ch, seq, 5000000000ULL) != 0) {
                std::perror("slash_p2p_wait_seq");
                return 1;
            }
            auto t1 = std::chrono::steady_clock::now();
            lat_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());

            // Verify BRESP ordering & bit-exactness on first, periodic, and final iterations
            if (it == 0U || it + 1U == run_iters || (it & 0x3FFU) == 0U) {
                tx_data[0] = kFrameMagic;
                tx_data[1] = rx_bytes / 64U;
                tx_data[2] = pctx.base_seed + seq;
                compute_expected_frame(tx_data.data(), tx_bytes / 64U,
                                       rx_bytes / 64U, exp_buf.data());
                const auto *got = reinterpret_cast<const uint64_t *>(ring_ptr + dst_off);
                if (std::memcmp(got, exp_buf.data(), rx_bytes) != 0) {
                    std::fprintf(stderr, "FAIL: N=%u iter=%u payload mismatch after seq=%" PRIu64 "!\n",
                                 batch_n, it, seq);
                    return 1;
                }
            }
        }

        std::sort(lat_us.begin(), lat_us.end());
        double p50 = lat_us[lat_us.size() * 50 / 100];
        double p95 = lat_us[lat_us.size() * 95 / 100];
        double p99 = lat_us[lat_us.size() * 99 / 100];
        std::memcpy(&st, mbox_ptr + SLASH_P2P_MBOX_STAT_OFFSET, sizeof(st));
        std::printf("[Suite 2] N=%2u (%5u B TX -> %5u B RX) %6u iters PASSED | "
                    "p50=%6.2f us  p95=%6.2f us  p99=%6.2f us  (hw_e2e=%" PRIu64 " cyc)\n",
                    batch_n, tx_bytes, rx_bytes, run_iters, p50, p95, p99,
                    uint64_t(st.last_e2e_cycles));
    }

    // =========================================================================
    // Suite 3: Oversized Batch (256 items = 1,064,960 B > 256 KiB URAM)
    // =========================================================================
    {
        constexpr uint32_t kLargeItems = 256U;
        const size_t total_tx = size_t(kLargeItems) * kLargeTxBytesPerItem;
        const size_t total_rx = size_t(kLargeItems) * kDefaultRxBytesPerItem;
        std::vector<uint64_t> big_tx(total_tx / 8U, 0);
        for (size_t i = 0; i < big_tx.size(); ++i) {
            big_tx[i] = 0x55AA000000000000ULL + i;
        }

        uint64_t start_seq = ch.next_seq;
        uint64_t end_seq = 0;
        auto t0 = std::chrono::steady_clock::now();
        if (slash_p2p_submit_chunks(&ch, big_tx.data(), kLargeItems,
                                    kLargeTxBytesPerItem, kDefaultRxBytesPerItem,
                                    0ULL, SLASH_P2P_DB_FLAG_WRITE_CONSUMED_SEQ,
                                    prep_frame_chunk, &pctx, &end_seq) != 0) {
            std::perror("slash_p2p_submit_chunks(N=256)");
            return 1;
        }
        if (slash_p2p_wait_seq(&ch, end_seq, 5000000000ULL) != 0) {
            std::perror("slash_p2p_wait_seq(N=256)");
            return 1;
        }
        auto t1 = std::chrono::steady_clock::now();
        double elapsed_us = std::chrono::duration<double, std::micro>(t1 - t0).count();

        // Verify all 18 pipelined sub-chunks (15 items/chunk * 17 + 1 = 256 items)
        const uint32_t max_items_per_slot = ch.slot_bytes / kLargeTxBytesPerItem;
        uint64_t cur_seq = start_seq;
        for (uint32_t item_off = 0; item_off < kLargeItems; item_off += max_items_per_slot, ++cur_seq) {
            uint32_t citems = std::min(max_items_per_slot, kLargeItems - item_off);
            uint32_t ctx_b = citems * kLargeTxBytesPerItem;
            uint32_t crx_b = citems * kDefaultRxBytesPerItem;
            std::vector<uint64_t> tmp_tx(ctx_b / 8U);
            std::memcpy(tmp_tx.data(),
                        reinterpret_cast<const uint8_t *>(big_tx.data()) + size_t(item_off) * kLargeTxBytesPerItem,
                        ctx_b);
            tmp_tx[0] = kFrameMagic;
            tmp_tx[1] = crx_b / 64U;
            tmp_tx[2] = pctx.base_seed + cur_seq;

            std::vector<uint64_t> exp_chunk(crx_b / 8U);
            compute_expected_frame(tmp_tx.data(), ctx_b / 64U, crx_b / 64U, exp_chunk.data());
            const auto *got_chunk = reinterpret_cast<const uint64_t *>(
                ring_ptr + size_t(item_off) * kDefaultRxBytesPerItem);
            if (std::memcmp(got_chunk, exp_chunk.data(), crx_b) != 0) {
                std::fprintf(stderr, "FAIL: Oversized N=256 sub-chunk at item_off=%u mismatch!\n", item_off);
                return 1;
            }
        }
        std::printf("[Suite 3] Oversized N=%u (%zu KiB TX -> %zu KiB RX across %" PRIu64
                    " pipelined chunks) bit-exact PASSED in %.2f us\n",
                    kLargeItems, total_tx >> 10, total_rx >> 10,
                    uint64_t(end_seq - start_seq + 1U), elapsed_us);
    }

#if GPU_ENABLED
    run_gpu_benchmark(mbox_ptr, mbox_len, ring_ptr, ring_len, self_test,
                      self_test ? 200U : std::min<uint32_t>(iters, 10000U));
#endif

    if (!self_test) {
        slash_bar_file_close(mbox_file);
        slash_p2p_free_host_ring(ring_file);
        slash_ctldev_close(ctl);
    }
    std::printf("P2P_MBOX_EXAMPLE_ALL_PASSED\n");
    return 0;
}
