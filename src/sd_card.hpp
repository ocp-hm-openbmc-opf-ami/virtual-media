#pragma once

#include "logger.hpp"
#include "system.hpp"

#include <mntent.h>
#include <sys/mount.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sdcard
{

inline constexpr const char* mountDir = "/tmp/sdmedia";
inline constexpr std::array<const char*, 3> fileSystems{
    "vfat", "exfat", "ext4"};

using MountFn = std::function<int(const char*, const char*, const char*,
                                  unsigned long, const void*)>;

bool isSdCardType(std::string_view type);

inline std::optional<std::string> mountedSource(
    const char* target, const char* tablePath = "/proc/self/mounts")
{
    std::unique_ptr<FILE, decltype(&::endmntent)> table(
        ::setmntent(tablePath, "r"), &::endmntent);
    if (!table)
    {
        throw std::system_error(errno, std::generic_category(),
                                "Unable to read mounted filesystems.");
    }
    std::optional<std::string> source;
    const std::string descendantPrefix = std::string(target) + "/";
    while (const auto* entry = ::getmntent(table.get()))
    {
        if (std::string_view(entry->mnt_dir).starts_with(descendantPrefix))
        {
            throw std::system_error(EBUSY, std::generic_category(),
                                    "SD directory contains another mount.");
        }
        if (std::strcmp(entry->mnt_dir, target) == 0)
        {
            source = entry->mnt_fsname;
        }
    }
    if (::ferror(table.get()) != 0)
    {
        throw std::system_error(EIO, std::generic_category(),
                                "Unable to read mounted filesystems.");
    }
    return source;
}

inline uint64_t mountIdentity(const char* path)
{
    struct statx status = {};
    if (::statx(AT_FDCWD, path, 0, STATX_MNT_ID, &status) != 0)
    {
        throw std::system_error(errno, std::generic_category(),
                                "Unable to identify filesystem mount.");
    }
    if ((status.stx_mask & STATX_MNT_ID) == 0)
    {
        throw std::system_error(ENOTSUP, std::generic_category(),
                                "Filesystem mount identity is unavailable.");
    }
    return status.stx_mnt_id;
}

/* FAT and exFAT have no file ownership, so restrict the files to root */
inline const char* mountData(std::string_view fsType)
{
    return fsType == "ext4" ? nullptr : "umask=077";
}

/* Mounts the first device holding a supported filesystem and returns it */
inline std::optional<std::string> mountFirst(
    const std::vector<std::string>& devices, const char* target,
    const MountFn& mountFn)
{
    constexpr unsigned long flags = MS_NOSUID | MS_NODEV | MS_NOEXEC;
    for (const auto& device : devices)
    {
        for (const char* fsType : fileSystems)
        {
            if (mountFn(device.c_str(), target, fsType, flags,
                        mountData(fsType)) == 0)
            {
                return device;
            }
            if ((errno == EROFS || errno == EACCES) &&
                mountFn(device.c_str(), target, fsType, flags | MS_RDONLY,
                        mountData(fsType)) == 0)
            {
                LogMsg(Logger::Warning, "[SdCard]: ", device,
                       " is write-protected, mounted read-only");
                return device;
            }
        }
    }
    return std::nullopt;
}

struct enumerateDeleter
{
    void operator()(udev::udev_enumerate* e) const
    {
        udev::udev_enumerate_unref(e);
    }
};

class SdCardMonitor
{
  public:
    explicit SdCardMonitor(boost::asio::io_context& ioc) :
        ioc(ioc), mountParentSd(ioc), mountedRootSd(ioc)
    {
        udevCtx.reset(udev::udev_new());
        if (!udevCtx)
        {
            throw std::system_error(EFAULT, std::generic_category(),
                                    "Unable to create uDev handler.");
        }
    }

    ~SdCardMonitor()
    {
        releaseMount(MNT_DETACH);
    }

    SdCardMonitor(const SdCardMonitor&) = delete;
    SdCardMonitor(SdCardMonitor&&) = delete;
    SdCardMonitor& operator=(const SdCardMonitor&) = delete;
    SdCardMonitor& operator=(SdCardMonitor&&) = delete;

    void run()
    {
        mountPath = mountDir;
        scanExisting();
        if (!mountedDisk)
        {
            ::rmdir(mountDir);
        }
    }

  private:
    using DevicePtr = std::unique_ptr<udev::udev_device, udev::deviceDeleter>;

    static bool isSdCard(udev::udev_device* device)
    {
        udev::udev_device* mmc =
            udev::udev_device_get_parent_with_subsystem_devtype(device, "mmc",
                                                                nullptr);
        if (mmc == nullptr)
        {
            return false;
        }
        const char* type = udev::udev_device_get_sysattr_value(mmc, "type");
        return type != nullptr && isSdCardType(type);
    }

    static bool isDisk(udev::udev_device* device)
    {
        const char* devtype = udev::udev_device_get_devtype(device);
        return devtype != nullptr && std::strcmp(devtype, "disk") == 0;
    }

    /* Partitions in partition-number order, or the whole card if none */
    std::vector<std::string> candidates(udev::udev_device* disk)
    {
        std::vector<std::pair<int, std::string>> partitions;
        std::unique_ptr<udev::udev_enumerate, enumerateDeleter> enumerate(
            udev::udev_enumerate_new(udevCtx.get()));
        if (!enumerate ||
            udev::udev_enumerate_add_match_parent(enumerate.get(), disk) != 0 ||
            udev::udev_enumerate_add_match_subsystem(enumerate.get(),
                                                     "block") != 0 ||
            udev::udev_enumerate_scan_devices(enumerate.get()) != 0)
        {
            LogMsg(Logger::Error, "[SdCard]: Unable to enumerate partitions");
            return {};
        }
        for (udev::udev_list_entry* entry =
                 udev::udev_enumerate_get_list_entry(enumerate.get());
             entry != nullptr; entry = udev::udev_list_entry_get_next(entry))
        {
            DevicePtr part(udev::udev_device_new_from_syspath(
                udevCtx.get(), udev::udev_list_entry_get_name(entry)));
            if (!part)
            {
                LogMsg(Logger::Error, "[SdCard]: Unable to inspect partition");
                return {};
            }
            if (isDisk(part.get()))
            {
                continue;
            }
            const char* node = udev::udev_device_get_devnode(part.get());
            const char* number =
                udev::udev_device_get_sysattr_value(part.get(), "partition");
            if (node == nullptr || number == nullptr)
            {
                LogMsg(Logger::Error,
                       "[SdCard]: Partition metadata unavailable");
                return {};
            }
            int value = 0;
            const char* end = number + std::strlen(number);
            const auto parsed = std::from_chars(number, end, value);
            if (parsed.ec != std::errc{} || parsed.ptr != end || value <= 0)
            {
                LogMsg(Logger::Error, "[SdCard]: Invalid partition number");
                return {};
            }
            partitions.emplace_back(value, node);
        }

        std::vector<std::string> result;
        if (partitions.empty())
        {
            const char* node = udev::udev_device_get_devnode(disk);
            if (node != nullptr)
            {
                result.emplace_back(node);
            }
            return result;
        }
        std::ranges::sort(partitions);
        for (auto& partition : partitions)
        {
            result.push_back(std::move(partition.second));
        }
        return result;
    }

    void tryMount(udev::udev_device* device)
    {
        if (mountedDisk || !isDisk(device) || !isSdCard(device))
        {
            return;
        }
        const char* diskName = udev::udev_device_get_sysname(device);
        const char* diskNode = udev::udev_device_get_devnode(device);
        if (diskName == nullptr || diskNode == nullptr)
        {
            return;
        }

        std::error_code ec;
        if (std::filesystem::is_symlink(
                std::filesystem::symlink_status(mountDir, ec)))
        {
            LogMsg(Logger::Error,
                   "[SdCard]: Refusing symlink mount directory: ", mountDir);
            return;
        }
        std::filesystem::create_directories(mountDir, ec);
        if (ec)
        {
            LogMsg(Logger::Error, "[SdCard]: Cannot create ", mountDir, ": ",
                   ec.message());
            return;
        }
        bool mountSucceeded = false;
        struct DirGuard
        {
            const bool& mounted;
            ~DirGuard()
            {
                if (!mounted)
                {
                    ::rmdir(mountDir);
                }
            }
        } dirGuard{mountSucceeded};

        const auto parentPath = std::filesystem::path(mountPath).parent_path();
        constexpr int directoryFlags =
            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        int parentDescriptor = ::open(parentPath.c_str(), directoryFlags);
        if (parentDescriptor < 0)
        {
            throw std::system_error(errno, std::generic_category(),
                                    "Unable to open SD mount parent.");
        }
        boost::asio::posix::stream_descriptor parent(ioc, parentDescriptor);
        int directoryDescriptor =
            ::openat(parent.native_handle(), "sdmedia", directoryFlags);
        if (directoryDescriptor < 0)
        {
            throw std::system_error(errno, std::generic_category(),
                                    "Unable to open SD mount directory.");
        }
        boost::asio::posix::stream_descriptor directory(ioc,
                                                        directoryDescriptor);
        const std::string pinnedTarget =
            "/proc/self/fd/" + std::to_string(directory.native_handle());
        const std::string pinnedParent =
            "/proc/self/fd/" + std::to_string(parent.native_handle());
        if (mountedSource(mountPath.c_str()) ||
            mountIdentity(pinnedTarget.c_str()) !=
                mountIdentity(pinnedParent.c_str()))
        {
            LogMsg(Logger::Warning,
                   "[SdCard]: Mount directory already in use: ", mountDir);
            return;
        }
        int descriptor =
            ::open(diskNode, O_RDONLY | O_EXCL | O_CLOEXEC | O_NOFOLLOW);
        if (descriptor < 0)
        {
            LogMsg(Logger::Warning, "[SdCard]: Cannot claim ", diskNode,
                   "; refusing in-use storage: ", std::strerror(errno));
            return;
        }
        ::close(descriptor);

        const auto mounted =
            mountFirst(candidates(device), pinnedTarget.c_str(), ::mount);
        if (!mounted)
        {
            LogMsg(Logger::Info, "[SdCard]: No mountable filesystem on ",
                   diskName);
            return;
        }
        mountSucceeded = true;
        mountedDisk = diskName;
        mountedDevice = *mounted;
        mountParentSd = std::move(parent);
        int mountedDescriptor =
            ::openat(mountParentSd.native_handle(), "sdmedia", directoryFlags);
        if (mountedDescriptor < 0)
        {
            throw std::system_error(errno, std::generic_category(),
                                    "Unable to pin mounted SD filesystem.");
        }
        boost::asio::posix::stream_descriptor mountedRoot(ioc,
                                                          mountedDescriptor);
        mountedId = mountIdentity(
            ("/proc/self/fd/" + std::to_string(mountedRoot.native_handle()))
                .c_str());
        mountedRootSd = std::move(mountedRoot);
        LogMsg(Logger::Info, "[SdCard]: Mounted ", *mounted, " at ", mountDir);
    }

    void releaseMount(int flags)
    {
        if (!mountedDisk)
        {
            return;
        }
        try
        {
            const auto source = mountedSource(mountPath.c_str());
            if (!source)
            {
                mountedDisk.reset();
                mountedDevice.clear();
                return;
            }
            if (*source != mountedDevice)
            {
                LogMsg(Logger::Error,
                       "[SdCard]: Mount source changed; refusing to unmount ",
                       mountDir);
                mountedDisk.reset();
                mountedDevice.clear();
                return;
            }
            int descriptor =
                ::openat(mountParentSd.native_handle(), "sdmedia",
                         O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (descriptor < 0)
            {
                throw std::system_error(errno, std::generic_category(),
                                        "Unable to open mounted SD directory.");
            }
            boost::asio::posix::stream_descriptor directory(ioc, descriptor);
            const std::string pinnedTarget =
                "/proc/self/fd/" + std::to_string(directory.native_handle());
            if (mountedId == 0 ||
                mountIdentity(pinnedTarget.c_str()) != mountedId)
            {
                LogMsg(Logger::Error,
                       "[SdCard]: Mount identity changed; refusing to unmount ",
                       mountDir);
                mountedDisk.reset();
                mountedDevice.clear();
                return;
            }
            if (::umount2(pinnedTarget.c_str(), flags) == 0)
            {
                mountedDisk.reset();
                mountedDevice.clear();
                /* Remove the empty mountpoint after unmount */
                ::rmdir(mountDir);
                LogMsg(Logger::Info, "[SdCard]: Unmounted ", mountDir);
            }
            else
            {
                LogMsg(Logger::Error, "[SdCard]: Unable to unmount ", mountDir,
                       ": ", std::strerror(errno));
            }
        }
        catch (const std::exception& e)
        {
            LogMsg(Logger::Error, "[SdCard]: Mount cleanup failed: ", e.what());
        }
    }

    void scanExisting()
    {
        std::unique_ptr<udev::udev_enumerate, enumerateDeleter> enumerate(
            udev::udev_enumerate_new(udevCtx.get()));
        if (!enumerate ||
            udev::udev_enumerate_add_match_subsystem(enumerate.get(),
                                                     "block") != 0 ||
            udev::udev_enumerate_scan_devices(enumerate.get()) != 0)
        {
            return;
        }
        for (udev::udev_list_entry* entry =
                 udev::udev_enumerate_get_list_entry(enumerate.get());
             entry != nullptr && !mountedDisk;
             entry = udev::udev_list_entry_get_next(entry))
        {
            DevicePtr device(udev::udev_device_new_from_syspath(
                udevCtx.get(), udev::udev_list_entry_get_name(entry)));
            if (device)
            {
                tryMount(device.get());
            }
        }
    }

    boost::asio::io_context& ioc;
    boost::asio::posix::stream_descriptor mountParentSd;
    boost::asio::posix::stream_descriptor mountedRootSd;
    std::unique_ptr<udev::udev, udev::udevDeleter> udevCtx;
    std::optional<std::string> mountedDisk;
    std::string mountedDevice;
    std::string mountPath;
    uint64_t mountedId = 0;
};

} // namespace sdcard
