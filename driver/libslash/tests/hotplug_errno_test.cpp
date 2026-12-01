// SPDX-License-Identifier: MIT
// No PCI access: /dev/null and an ioctl substitute exercise errno propagation.
#include <gtest/gtest.h>

#include <cerrno>

extern "C" {
#include <slash/hotplug.h>
int __real_ioctl(int, unsigned long, ...);
}

namespace {
int injected_errno = 0;
bool inject = false;
}

extern "C" int __wrap_ioctl(int fd, unsigned long op, ...) {
    if (!inject)
        return __real_ioctl(fd, op, nullptr);
    if (!injected_errno)
        return 0;
    errno = injected_errno;
    return -1;
}

TEST(HotplugErrnoTest, RealIoctlPreservesEnotty) {
    auto *hp = slash_hotplug_open("/dev/null");
    ASSERT_NE(hp, nullptr);
    inject = false;
    EXPECT_EQ(slash_hotplug_remove(hp, "0000:25:00.3"), -1);
    EXPECT_EQ(errno, ENOTTY);
    EXPECT_EQ(slash_hotplug_rescan(hp), -1);
    EXPECT_EQ(errno, ENOTTY);
    slash_hotplug_close(hp);
}

TEST(HotplugErrnoTest, IoctlPreservesMissingAndBusyErrors) {
    auto *hp = slash_hotplug_open("/dev/null");
    ASSERT_NE(hp, nullptr);
    inject = true;
    for (int error : {ENODEV, EBUSY, EACCES, EIO}) {
        injected_errno = error;
        EXPECT_EQ(slash_hotplug_remove(hp, "0000:25:00.3"), -1);
        EXPECT_EQ(errno, error);
        EXPECT_EQ(slash_hotplug_rescan(hp), -1);
        EXPECT_EQ(errno, error);
    }
    injected_errno = 0;
    EXPECT_EQ(slash_hotplug_remove(hp, "0000:25:00.3"), 0);
    inject = false;
    slash_hotplug_close(hp);
}

extern "C" int32_t __wrap_slash_sock_request(int, uint32_t, void *, size_t,
                                             const int *, size_t, int *, size_t,
                                             size_t *, uint32_t *) {
    return -injected_errno;
}

TEST(HotplugErrnoTest, SocketNegativeErrnoStillConverted) {
    slash_hotplug hp{};
    hp.fd = -1;
    hp.transport = SLASH_TRANSPORT_SOCKET;
    for (int error : {ENODEV, EBUSY, EIO}) {
        injected_errno = error;
        EXPECT_EQ(slash_hotplug_remove(&hp, "0000:25:00.3"), -1);
        EXPECT_EQ(errno, error);
    }
    injected_errno = 0;
    EXPECT_EQ(slash_hotplug_rescan(&hp), 0);
}
