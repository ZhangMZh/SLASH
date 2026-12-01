// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include <cerrno>
#include <cstddef>
#include <fcntl.h>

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

    EXPECT_EQ(slash_ctldev_close(ctl), 0);
}
