// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

extern "C" {
#include <slash/ctldev.h>
#include <slash/uapi/slash_interface.h>
}

TEST(P2pAbiTest, IngressRangeUsesUnifiedCommand) {
    EXPECT_EQ(sizeof(slash_ioctl_p2p_range), 32u);
    EXPECT_EQ(SLASH_CTLDEV_IOCTL_GET_P2P_RANGE_FD, 0xc0207633UL);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_range, size), 0u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_range, flags), 4u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_range, hbm_addr), 8u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_range, length), 16u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_range, ingress), 24u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_range, reserved), 28u);
    EXPECT_EQ(SLASH_IOCTL_P2P_RANGE_MIN_SIZE, 32u);
}

TEST(P2pAbiTest, P2pInfoStructLayoutAndCommand) {
    EXPECT_EQ(SLASH_P2P_MAX_INGRESS, 2);
    EXPECT_EQ(sizeof(slash_ioctl_p2p_info), 64u);
    EXPECT_EQ(SLASH_CTLDEV_IOCTL_GET_P2P_INFO, 0xc0407634UL);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_info, size), 0u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_info, ingress_mask), 4u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_info, hbm_base), 8u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_info, hbm_size), 16u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_info, bank_size), 24u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_info, bar_len), 32u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_info, active_exports), 48u);
    EXPECT_EQ(offsetof(slash_ioctl_p2p_info, active_mmaps), 56u);
    EXPECT_EQ(SLASH_IOCTL_P2P_INFO_MIN_SIZE, 4u);
}

TEST(P2pWrapperTest, ValidatesNullAndInvalidArguments) {
    slash_ioctl_p2p_info info{};

    errno = 0;
    EXPECT_EQ(slash_p2p_info_read(nullptr, &info), -1);
    EXPECT_EQ(errno, EINVAL);

    auto *mock = slash_ctldev_open("@mock");
    ASSERT_NE(mock, nullptr);

    errno = 0;
    EXPECT_EQ(slash_p2p_info_read(mock, nullptr), -1);
    EXPECT_EQ(errno, EINVAL);

    errno = 0;
    EXPECT_EQ(slash_p2p_info_read(mock, &info), -1);
    EXPECT_EQ(errno, ENOTSUP);

    errno = 0;
    EXPECT_EQ(slash_p2p_range_fd_open(mock, 0x4000000000ULL, 0, 0, O_CLOEXEC), -1);
    EXPECT_EQ(errno, EINVAL);

    errno = 0;
    EXPECT_EQ(slash_p2p_range_fd_open(mock, 0x4000000000ULL, 4096, 0, O_CLOEXEC), -1);
    EXPECT_EQ(errno, ENOTSUP);

    errno = 0;
    EXPECT_EQ(slash_p2p_file_open(mock, 0x4000000000ULL, 4096, 0, O_CLOEXEC), nullptr);
    EXPECT_EQ(errno, ENOTSUP);

    EXPECT_EQ(slash_ctldev_close(mock), 0);
}

TEST(P2pWrapperTest, IoctlTransportRejectsBadFlagsAndPreservesEnotty) {
    auto *ctl = slash_ctldev_open("/dev/null");
    ASSERT_NE(ctl, nullptr);

    errno = 0;
    EXPECT_EQ(slash_p2p_range_fd_open(ctl, 0x4000000000ULL, 4096, 0, O_NONBLOCK), -1);
    EXPECT_EQ(errno, EINVAL);

    slash_ioctl_p2p_info info{};
    errno = 0;
    EXPECT_EQ(slash_p2p_info_read(ctl, &info), -1);
    EXPECT_EQ(errno, ENOTTY);

    errno = 0;
    EXPECT_EQ(slash_p2p_range_fd_open(ctl, 0x4000000000ULL, 4096, 0, O_CLOEXEC), -1);
    EXPECT_EQ(errno, ENOTTY);

    errno = 0;
    EXPECT_EQ(slash_p2p_open_mbox(ctl, O_CLOEXEC), nullptr);
    EXPECT_EQ(errno, ENOTTY);

    errno = 0;
    EXPECT_EQ(slash_p2p_alloc_host_ring(ctl, 0, O_NONBLOCK), nullptr);
    EXPECT_EQ(errno, EINVAL);

    errno = 0;
    EXPECT_EQ(slash_p2p_alloc_host_ring(ctl, 0, O_CLOEXEC), nullptr);
    EXPECT_EQ(errno, ENOTTY);

    uint64_t bus_addr = 0;
    uint64_t win_bytes = 0;
    errno = 0;
    EXPECT_EQ(slash_p2p_bind_slave_bridge(ctl, SLASH_SLAVE_BRIDGE_TARGET_HOST_RING,
                                          0, 0, &bus_addr, &win_bytes), -1);
    EXPECT_EQ(errno, ENOTTY);

    EXPECT_EQ(slash_ctldev_close(ctl), 0);
}

TEST(P2pAbiTest, MailboxAndSlaveBridgeStructLayouts) {
    EXPECT_EQ(sizeof(slash_p2p_doorbell), 64u);
    EXPECT_EQ(alignof(slash_p2p_doorbell), 64u);
    EXPECT_EQ(offsetof(slash_p2p_doorbell, slot_byte_offset), 0u);
    EXPECT_EQ(offsetof(slash_p2p_doorbell, tx_bytes), 4u);
    EXPECT_EQ(offsetof(slash_p2p_doorbell, rx_bytes), 8u);
    EXPECT_EQ(offsetof(slash_p2p_doorbell, item_count), 12u);
    EXPECT_EQ(offsetof(slash_p2p_doorbell, dst_byte_offset), 16u);
    EXPECT_EQ(offsetof(slash_p2p_doorbell, flag_byte_offset), 24u);
    EXPECT_EQ(offsetof(slash_p2p_doorbell, flags), 32u);
    EXPECT_EQ(offsetof(slash_p2p_doorbell, consumed_offset), 40u);
    EXPECT_EQ(offsetof(slash_p2p_doorbell, err_flag_offset), 48u);
    EXPECT_EQ(offsetof(slash_p2p_doorbell, seq_id), 56u);

    EXPECT_EQ(sizeof(slash_p2p_mbox_status), 64u);
    EXPECT_EQ(offsetof(slash_p2p_mbox_status, magic_version), 0u);
    EXPECT_EQ(offsetof(slash_p2p_mbox_status, last_completed_seq), 24u);
    EXPECT_EQ(offsetof(slash_p2p_mbox_status, err_param_cnt), 32u);
    EXPECT_EQ(offsetof(slash_p2p_mbox_status, err_overflow_cnt), 36u);
    EXPECT_EQ(offsetof(slash_p2p_mbox_status, last_e2e_cycles), 48u);

    EXPECT_EQ(sizeof(slash_ioctl_host_ring), 24u);
    EXPECT_EQ(SLASH_CTLDEV_IOCTL_ALLOC_HOST_RING, 0xc0187635UL);

    EXPECT_EQ(sizeof(slash_ioctl_bind_slave_bridge), 32u);
    EXPECT_EQ(SLASH_CTLDEV_IOCTL_BIND_SLAVE_BRIDGE, 0xc0207636UL);
}

namespace {

struct AsyncSimWorker {
    std::mutex mu;
    std::queue<slash_p2p_doorbell> q;
    std::atomic<bool> stop{false};
    std::atomic<bool> slot_busy[4];
    uint8_t *mbox = nullptr;
    uint8_t *ring = nullptr;

    AsyncSimWorker() {
        for (auto &b : slot_busy) b.store(false);
    }
};

static void async_doorbell_hook(void *user_ctx, void * /*mbox_base*/,
                                void * /*ring_base*/,
                                const slash_p2p_doorbell *db) {
    auto *w = static_cast<AsyncSimWorker *>(user_ctx);
    uint32_t slot = db->slot_byte_offset / 65536u;
    ASSERT_LT(slot, 4u);
    // Producer must NEVER overwrite a slot whose previous payload has not been consumed!
    bool prev = w->slot_busy[slot].exchange(true, std::memory_order_acq_rel);
    EXPECT_FALSE(prev) << "Credit flow control violated on slot " << slot;

    std::lock_guard<std::mutex> lk(w->mu);
    w->q.push(*db);
}

} // namespace

TEST(P2pFlowControlTest, FourSlotCreditPreventsOverwriteAndPipelinesOversizedBatch) {
    alignas(64) std::vector<uint8_t> mbox(SLASH_P2P_MBOX_MAP_BYTES, 0);
    alignas(64) std::vector<uint8_t> ring(SLASH_P2P_RING_DEFAULT_BYTES, 0);

    slash_p2p_channel ch{};
    ASSERT_EQ(slash_p2p_channel_init(&ch, mbox.data(), ring.data(), ring.size(), 4), 0);

    AsyncSimWorker worker;
    worker.mbox = mbox.data();
    worker.ring = ring.data();
    ch.doorbell_hook = async_doorbell_hook;
    ch.hook_ctx = &worker;

    // Background FPGA consumer thread with deliberate delay to force credit backpressure
    std::thread fpga_thread([&]() {
        while (!worker.stop.load(std::memory_order_acquire) || true) {
            slash_p2p_doorbell db{};
            bool has = false;
            {
                std::lock_guard<std::mutex> lk(worker.mu);
                if (!worker.q.empty()) {
                    db = worker.q.front();
                    worker.q.pop();
                    has = true;
                } else if (worker.stop.load(std::memory_order_acquire)) {
                    break;
                }
            }
            if (!has) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
                continue;
            }

            // Simulate long-tail operator latency every 4th chunk
            if ((db.seq_id & 3ULL) == 0ULL) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }

            // Transform each item's first 4,096 B from its 4,160 B input record
            const uint32_t tx_stride = db.tx_bytes / db.item_count;
            const uint32_t rx_stride = db.rx_bytes / db.item_count;
            for (uint32_t t = 0; t < db.item_count; ++t) {
                const uint64_t *src = reinterpret_cast<const uint64_t *>(
                    worker.mbox + db.slot_byte_offset + t * tx_stride);
                uint64_t *dst = reinterpret_cast<uint64_t *>(
                    worker.ring + db.dst_byte_offset + t * rx_stride);
                for (size_t k = 0; k < rx_stride / 8; ++k) {
                    dst[k] = src[k] ^ 0xA5A55A5AF0F00F0FULL;
                }
            }

            uint32_t slot = db.slot_byte_offset / 65536u;
            worker.slot_busy[slot].store(false, std::memory_order_release);

            if (db.flags & SLASH_P2P_DB_FLAG_WRITE_CONSUMED_SEQ) {
                auto *cons = reinterpret_cast<uint64_t *>(worker.ring + db.consumed_offset);
                __atomic_store_n(cons, db.seq_id, __ATOMIC_RELEASE);
            }
            auto *comp = reinterpret_cast<uint64_t *>(worker.ring + db.flag_byte_offset);
            __atomic_store_n(comp, db.seq_id, __ATOMIC_RELEASE);
        }
    });

    // Oversized batch: 256 items (256 * 4,160 B = 1,064,960 B > 256 KiB URAM!)
    constexpr uint32_t kItems = 256;
    constexpr uint32_t kTxPerItem = 4160;
    constexpr uint32_t kRxPerItem = 4096;
    std::vector<uint64_t> tx_data((kItems * kTxPerItem) / 8);
    for (size_t i = 0; i < tx_data.size(); ++i) {
        tx_data[i] = 0xCAFE000000000000ULL + i;
    }

    uint64_t final_seq = 0;
    ASSERT_EQ(slash_p2p_submit_chunks(&ch, tx_data.data(), kItems,
                                      kTxPerItem, kRxPerItem, 0ULL,
                                      SLASH_P2P_DB_FLAG_WRITE_CONSUMED_SEQ,
                                      nullptr, nullptr, &final_seq), 0);
    // 65536 / 4160 = 15 items/slot -> ceil(256 / 15) = 18 sub-chunks!
    EXPECT_EQ(final_seq, 18u);
    ASSERT_EQ(slash_p2p_wait_seq(&ch, final_seq, 5000000000ULL), 0);

    worker.stop.store(true, std::memory_order_release);
    fpga_thread.join();

    // Verify 100% bit-exact output across all 256 items (1 MiB RX)
    for (uint32_t t = 0; t < kItems; ++t) {
        const uint64_t *src = tx_data.data() + (t * kTxPerItem) / 8;
        const uint64_t *dst = reinterpret_cast<const uint64_t *>(ring.data() + t * kRxPerItem);
        for (size_t k = 0; k < kRxPerItem / 8; ++k) {
            ASSERT_EQ(dst[k], src[k] ^ 0xA5A55A5AF0F00F0FULL)
                << "Mismatch at item " << t << " word " << k;
        }
    }
}
