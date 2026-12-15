// SPDX-License-Identifier: Apache-2.0
#include "sd_card.hpp"

#include <sys/mount.h>

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace
{

struct MountCall
{
    std::string device;
    std::string fsType;
    unsigned long flags;
};

class SdCardMountTable : public ::testing::Test
{
  protected:
    std::string tablePath;

    void SetUp() override
    {
        tablePath =
            (std::filesystem::temp_directory_path() / "vmedia-sd-mounts-XXXXXX")
                .string();
        int descriptor = ::mkstemp(tablePath.data());
        ASSERT_GE(descriptor, 0);
        ::close(descriptor);
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove(tablePath, ec);
    }

    void writeTable(const std::string& contents)
    {
        std::ofstream table(tablePath);
        ASSERT_TRUE(table.is_open());
        table << contents;
        ASSERT_TRUE(table.good());
    }
};

} // namespace

TEST(SdCardIdentification, RejectsEmmcAndOtherMmcTypes)
{
    EXPECT_TRUE(sdcard::isSdCardType("SD"));
    EXPECT_FALSE(sdcard::isSdCardType("MMC"));
    EXPECT_FALSE(sdcard::isSdCardType("SDIO"));
    EXPECT_FALSE(sdcard::isSdCardType(""));
}

TEST_F(SdCardMountTable, FindsExistingMountWithoutChangingIt)
{
    writeTable("/dev/mmcblk2p1 /tmp/sdmedia vfat rw 0 0\n");

    const auto source =
        sdcard::mountedSource(sdcard::mountDir, tablePath.c_str());

    ASSERT_TRUE(source.has_value());
    EXPECT_EQ(*source, "/dev/mmcblk2p1");
}

TEST_F(SdCardMountTable, DoesNotConfuseParentOrSimilarDirectoryWithMountPoint)
{
    writeTable("tmpfs /tmp tmpfs rw 0 0\n"
               "/dev/mmcblk0p1 /tmp/sdmedia-backup ext4 rw 0 0\n");

    EXPECT_FALSE(sdcard::mountedSource(sdcard::mountDir, tablePath.c_str()));
}

TEST_F(SdCardMountTable, DetectsAnOverlaidForeignMount)
{
    writeTable("/dev/mmcblk2p1 /tmp/sdmedia vfat rw 0 0\n"
               "tmpfs /tmp/sdmedia tmpfs rw 0 0\n");

    const auto source =
        sdcard::mountedSource(sdcard::mountDir, tablePath.c_str());

    ASSERT_TRUE(source.has_value());
    EXPECT_EQ(*source, "tmpfs");
}

TEST_F(SdCardMountTable, RefusesToDetachForeignDescendantMounts)
{
    writeTable("/dev/mmcblk2p1 /tmp/sdmedia vfat rw 0 0\n"
               "tmpfs /tmp/sdmedia/images tmpfs rw 0 0\n");

    EXPECT_THROW(sdcard::mountedSource(sdcard::mountDir, tablePath.c_str()),
                 std::system_error);
}

TEST_F(SdCardMountTable, HandlesEscapedMountPointNames)
{
    writeTable("/dev/mmcblk2p1 /tmp/sd\\040media vfat rw 0 0\n");

    const auto source =
        sdcard::mountedSource("/tmp/sd media", tablePath.c_str());

    ASSERT_TRUE(source.has_value());
    EXPECT_EQ(*source, "/dev/mmcblk2p1");
}

TEST_F(SdCardMountTable, FailsClosedWhenMountTableCannotBeRead)
{
    std::filesystem::remove(tablePath);

    EXPECT_THROW(sdcard::mountedSource(sdcard::mountDir, tablePath.c_str()),
                 std::system_error);
}

TEST_F(SdCardMountTable, MountIdentityMatchesTheContainingFilesystem)
{
    const auto directory = std::filesystem::path(tablePath).parent_path();

    EXPECT_EQ(sdcard::mountIdentity(tablePath.c_str()),
              sdcard::mountIdentity(directory.c_str()));
}

TEST_F(SdCardMountTable, MissingMountIdentityFailsClosed)
{
    std::filesystem::remove(tablePath);

    EXPECT_THROW(sdcard::mountIdentity(tablePath.c_str()), std::system_error);
}

TEST(SdCardMountData, RestrictsFatAndExfatToRoot)
{
    EXPECT_STREQ(sdcard::mountData("vfat"), "umask=077");
    EXPECT_STREQ(sdcard::mountData("exfat"), "umask=077");
    EXPECT_EQ(sdcard::mountData("ext4"), nullptr);
}

TEST(SdCardMountFirst, MountsFirstPartitionWithSupportedFilesystem)
{
    std::vector<MountCall> calls;
    auto fakeMount =
        [&calls](const char* device, const char*, const char* fsType,
                 unsigned long flags, const void*) {
            calls.push_back({device, fsType, flags});
            if (std::string(device) == "/dev/mmcblk2p2" &&
                std::string(fsType) == "exfat")
            {
                return 0;
            }
            errno = EINVAL;
            return -1;
        };

    const auto mounted = sdcard::mountFirst(
        {"/dev/mmcblk2p1", "/dev/mmcblk2p2", "/dev/mmcblk2p3"},
        sdcard::mountDir, fakeMount);

    ASSERT_TRUE(mounted.has_value());
    EXPECT_EQ(*mounted, "/dev/mmcblk2p2");
    ASSERT_FALSE(calls.empty());
    EXPECT_EQ(calls.back().device, "/dev/mmcblk2p2");
    for (const auto& call : calls)
    {
        EXPECT_NE(call.device, "/dev/mmcblk2p3");
    }
}

TEST(SdCardMountFirst, UsesSafeMountFlags)
{
    unsigned long usedFlags = 0;
    auto fakeMount = [&usedFlags](const char*, const char*, const char*,
                                  unsigned long flags, const void*) {
        usedFlags = flags;
        return 0;
    };

    ASSERT_TRUE(
        sdcard::mountFirst({"/dev/mmcblk2p1"}, sdcard::mountDir, fakeMount));

    EXPECT_NE(usedFlags & MS_NOSUID, 0UL);
    EXPECT_NE(usedFlags & MS_NODEV, 0UL);
    EXPECT_NE(usedFlags & MS_NOEXEC, 0UL);
    EXPECT_EQ(usedFlags & MS_RDONLY, 0UL);
}

TEST(SdCardMountFirst, FallsBackToReadOnlyForWriteProtectedCard)
{
    std::vector<MountCall> calls;
    auto fakeMount =
        [&calls](const char* device, const char*, const char* fsType,
                 unsigned long flags, const void*) {
            calls.push_back({device, fsType, flags});
            if ((flags & MS_RDONLY) != 0)
            {
                return 0;
            }
            errno = EROFS;
            return -1;
        };

    const auto mounted =
        sdcard::mountFirst({"/dev/mmcblk2p1"}, sdcard::mountDir, fakeMount);

    ASSERT_TRUE(mounted.has_value());
    ASSERT_EQ(calls.size(), 2U);
    EXPECT_EQ(calls[0].flags & MS_RDONLY, 0UL);
    EXPECT_NE(calls[1].flags & MS_RDONLY, 0UL);
}

TEST(SdCardMountFirst, ReturnsNothingWhenNoFilesystemIsMountable)
{
    size_t attempts = 0;
    auto fakeMount = [&attempts](const char*, const char*, const char*,
                                 unsigned long, const void*) {
        ++attempts;
        errno = EINVAL;
        return -1;
    };

    EXPECT_FALSE(sdcard::mountFirst({"/dev/mmcblk2p1", "/dev/mmcblk2p2"},
                                    sdcard::mountDir, fakeMount));
    EXPECT_EQ(attempts, 2 * sdcard::fileSystems.size());
}

TEST(SdCardMountFirst, ReturnsNothingForNoDevices)
{
    auto fakeMount = [](const char*, const char*, const char*, unsigned long,
                        const void*) { return 0; };

    EXPECT_FALSE(sdcard::mountFirst({}, sdcard::mountDir, fakeMount));
}

TEST(SdCardMountFirst, SupportsFilesystemOnUnpartitionedCard)
{
    auto fakeMount = [](const char*, const char*, const char* fsType,
                        unsigned long, const void*) {
        if (std::string_view(fsType) == "ext4")
        {
            return 0;
        }
        errno = EINVAL;
        return -1;
    };

    const auto mounted =
        sdcard::mountFirst({"/dev/mmcblk2"}, sdcard::mountDir, fakeMount);

    ASSERT_TRUE(mounted.has_value());
    EXPECT_EQ(*mounted, "/dev/mmcblk2");
}
