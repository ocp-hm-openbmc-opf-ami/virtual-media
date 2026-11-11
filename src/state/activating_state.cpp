#include "activating_state.hpp"

#include "active_state.hpp"
#include "credentials.hpp"
#include "vm_interface.hpp"

#include <sys/mount.h>

#include <boost/asio.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/asio/spawn.hpp>
#include <boost/container/flat_map.hpp>
#include <boost/container/flat_set.hpp>
#include <boost/process.hpp>
#include <boost/system/detail/error_code.hpp>
#include <nlohmann/json.hpp>
#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/asio/object_server.hpp>

#include <filesystem>
#include <format>
#include <memory>
boost::asio::io_context ioContext[2];
std::shared_ptr<Credentials> creds[2];

ActivatingState::ActivatingState(interfaces::MountPointStateMachine& machine) :
    BasicStateT(machine)
{}

std::unique_ptr<BasicState> ActivatingState::onEnter()
{
    // Reset previous exit code
    machine.getExitCode() = -1;

    if (machine.getConfig().mode == Configuration::Mode::proxy)
    {
        return activateProxyMode();
    }
    return activateLegacyMode();
}

std::unique_ptr<BasicState> ActivatingState::handleEvent(
    UdevStateChangeEvent event)
{
    if (event.devState == StateChange::inserted)
    {
        gadget = std::make_unique<resource::Gadget>(machine, event.devState);
        const int32_t gadgetStatus = gadget->getStatus();
        if (gadgetStatus != 0)
        {
            if (gadgetStatus == -2)
            {
                LogMsg(Logger::Error,
                       "Skipping redirection: image size is below minimum "
                       "supported limit (600KB) for ",
                       machine.getName());
                return std::make_unique<ReadyState>(
                    machine, std::errc::result_out_of_range,
                    "Image size is below minimum supported limit (600KB)");
            }

            LogMsg(Logger::Error,
                   "Skipping redirection: USB gadget configuration failed for ",
                   machine.getName());
            return std::make_unique<ReadyState>(
                machine, std::errc::invalid_argument,
                "USB gadget configuration failed");
        }
        return std::make_unique<ActiveState>(machine, std::move(process),
                                             std::move(gadget));
    }

    return std::make_unique<DeactivatingState>(machine, std::move(process),
                                               std::move(gadget), event);
}

std::unique_ptr<BasicState> ActivatingState::handleEvent(
    [[maybe_unused]] SubprocessStoppedEvent event)
{
    LogMsg(Logger::Error, "Process ended prematurely");

    if (machine.getTarget() && isHttpsUrl(machine.getTarget()->imgUrl))
    {
        // HTTPS error refinement using existing nbdkit/curl exit codes.
        return std::make_unique<ReadyState>(machine, std::errc::protocol_error,
                                            "HTTPS media redirection failed");
    }

    // For NFS/CIFS, this means share mount succeeded but file lookup failed;
    // keep distinct from service-down mount failures.
    return std::make_unique<ReadyState>(
        machine, std::errc::no_such_file_or_directory,
        "Invalid image path or image does not exist");
}

std::unique_ptr<BasicState> ActivatingState::activateProxyMode()
{
    if (machine.getTarget().has_value())
    {
        LogMsg(Logger::Info, machine.getName(),
               " [Local] Mount requested on address: ",
               machine.getTarget()->imgUrl, " ; RW: ", machine.getTarget()->rw);

        if (isLocalFile(machine.getTarget()->imgUrl))
        {
            return mountLocalFile();
        }
    }

    process = std::make_unique<resource::Process>(
        machine, std::make_shared<::Process>(
                     machine.getIoc(), machine.getName(),
                     "/usr/sbin/nbd-client", machine.getConfig().nbdDevice));

    if (!process->spawn(Configuration::MountPoint::toArgs(machine.getConfig()),
                        [&machine = machine](int exitCode) {
                            LogMsg(Logger::Info, machine.getName(),
                                   " process ended.");
                            machine.getExitCode() = exitCode;
                            machine.emitSubprocessStoppedEvent();
                        }))
    {
        return std::make_unique<ReadyState>(
            machine, std::errc::operation_canceled, "Failed to spawn process");
    }

    return nullptr;
}

std::unique_ptr<BasicState> ActivatingState::activateLegacyMode()
{
    LogMsg(Logger::Info, machine.getName(),
           " Mount requested on address: ", machine.getTarget()->imgUrl,
           " ; RW: ", machine.getTarget()->rw);
    LogMsg(Logger::Debug,
           "Additional Info [from Client]: ", machine.getAdditionalInfo());
    // Save the image URL to JSON configuration
    vm::Interface::saveImageURLToJson(machine.getTarget()->imgUrl,
                                      std::string(machine.getName()));

    std::filesystem::path socketPath(machine.getConfig().unixSocket);
    if (!std::filesystem::exists(socketPath.parent_path()))
    {
        LogMsg(Logger::Info, machine.getName(),
               " Parent path for the socket does not exist, ",
               socketPath.parent_path());

        std::error_code errc;
        std::filesystem::create_directories(socketPath.parent_path(), errc);
        if (errc)
        {
            LogMsg(Logger::Error, machine.getName(),
                   " Failed to create parent directory for socket", errc);
            return std::make_unique<ReadyState>(
                machine, static_cast<std::errc>(errc.value()),
                "Failed to create parent directory for socket");
        }
        std::filesystem::permissions(socketPath.parent_path(),
                                     std::filesystem::perms::owner_all, errc);
        if (errc)
        {
            LogMsg(Logger::Info, machine.getName(),
                   " Failed to set parent directory permissions for socket",
                   errc);
            return std::make_unique<ReadyState>(
                machine, static_cast<std::errc>(errc.value()),
                "Failed to set parent permissions directory for socket");
        }
    }

    int slotNumber = extractSlotNumber(std::string(machine.getName()));
    // To fix the Coverity issue: Negative Array Index Read
    if (slotNumber < 0)
    {
        LogMsg(Logger::Error,
               "Unable to process further because slotNumber is Inavlid");
        return std::make_unique<ReadyState>(
            machine, std::errc::connection_refused,
            "Unable to process further because slotNumber is Inavlid");
    }

    if (isLocalFile(machine.getTarget()->imgUrl))
    {
        return mountLocalFile();
    }

    if (isCifsUrl(machine.getTarget()->imgUrl))
    {
        if (!machine.getTarget()->credentials ||
            machine.getTarget()->credentials->user().empty() ||
            machine.getTarget()->credentials->password().empty())
        {
            LogMsg(Logger::Error, machine.getName(),
                   " The action InsertMedia requires the parameter "
                   "Username/password to be present in the request body");
            return std::make_unique<ReadyState>(
                machine, std::errc::connection_refused,
                "The action InsertMedia requires the parameter "
                "Username/password to be present in the request body");
        }
        std::string user = machine.getTarget()->credentials->user();
        std::string pass = machine.getTarget()->credentials->password();
        creds[slotNumber] = std::make_shared<Credentials>(
            ioContext[slotNumber], machine.getTarget()->imgUrl,
            machine.getTarget()->rw, std::string(machine.getAdditionalInfo()));
        creds[slotNumber]->asyncWrite(
            std::move(user), std::move(pass),
            [](const boost::system::error_code& ec, std::size_t) {
                if (ec)
                {
                    LogMsg(Logger::Error, " Unable to write the credentials");
                }
            });
        return mountSmbShare();
    }
    else if (isHttpsUrl(machine.getTarget()->imgUrl))
    {
        if (!machine.getTarget()->credentials ||
            machine.getTarget()->credentials->user().empty() ||
            machine.getTarget()->credentials->password().empty())
        {
            LogMsg(Logger::Error, machine.getName(),
                   " The action InsertMedia requires the parameter "
                   "Username/password to be present in the request body");
            return std::make_unique<ReadyState>(
                machine, std::errc::connection_refused,
                "The action InsertMedia requires the parameter "
                "Username/password to be present in the request body");
        }
        return mountHttpsShare();
    }
    else if (isNfsUrl(machine.getTarget()->imgUrl))
    {
        creds[slotNumber] = std::make_shared<Credentials>(
            ioContext[slotNumber], machine.getTarget()->imgUrl,
            machine.getTarget()->rw, std::string(machine.getAdditionalInfo()));
        return mountNfsShare();
    }
    return std::make_unique<ReadyState>(machine, std::errc::invalid_argument,
                                        "URL not recognized");
}

std::unique_ptr<BasicState> ActivatingState::mountSmbShare()
{
    try
    {
        auto mountDir =
            std::make_unique<resource::Directory>(machine.getName());

        SmbShare smb(mountDir->getPath());
        fs::path remote = getImagePath(machine.getTarget()->imgUrl);
        auto remoteParent = "//" + remote.parent_path().string();
        auto localFile = mountDir->getPath() / remote.filename();

        LogMsg(Logger::Info, machine.getName(), " Remote name: ", remote,
               "\n Remote parent: ", remoteParent,
               "\n Local file: ", localFile);

        machine.getTarget()->mountPoint = std::make_unique<resource::Mount>(
            std::move(mountDir), smb, remoteParent, machine.getTarget()->rw,
            machine.getTarget()->credentials);

        process = spawnNbdKit(machine, localFile);
        if (!process)
        {
            return std::make_unique<ReadyState>(machine,
                                                std::errc::operation_canceled,
                                                "Unable to setup NbdKit");
        }

        return nullptr;
    }
    catch (const resource::Error& e)
    {
        return std::make_unique<ReadyState>(machine, e.errorCode, e.what());
    }
}

std::unique_ptr<BasicState> ActivatingState::mountHttpsShare()
{
    process = spawnNbdKit(machine, machine.getTarget()->imgUrl);
    if (!process)
    {
        return std::make_unique<ReadyState>(machine,
                                            std::errc::invalid_argument,
                                            "Failed to mount HTTPS share");
    }

    return nullptr;
}
std::unique_ptr<BasicState> ActivatingState::mountNfsShare()
{
    try
    {
        auto mountDir =
            std::make_unique<resource::Directory>(machine.getName());

        NfsShare nfs(mountDir->getPath());
        fs::path remote = getImagePath(machine.getTarget()->imgUrl);
        auto remoteParent = remote.parent_path().string();
        auto localFile = mountDir->getPath() / remote.filename();

        LogMsg(Logger::Debug, machine.getName(), " Remote name: ", remote,
               "\n Remote parent: ", remoteParent,
               "\n Local file: ", localFile);

        machine.getTarget()->mountPointNfs =
            std::make_unique<resource::NfsMount>(
                std::move(mountDir), nfs, remoteParent,
                machine.getTarget()->rw);

        process = spawnNbdKit(machine, localFile);
        if (!process)
        {
            return std::make_unique<ReadyState>(machine,
                                                std::errc::operation_canceled,
                                                "Unable to setup NbdKit");
        }

        return nullptr;
    }
    catch (const resource::Error& e)
    {
        return std::make_unique<ReadyState>(machine, e.errorCode, e.what());
    }
}

std::unique_ptr<resource::Process> ActivatingState::spawnNbdKit(
    interfaces::MountPointStateMachine& machine,
    std::unique_ptr<utils::VolatileFile>&& secret,
    const std::vector<std::string>& params)
{
    // Investigate
    auto process = std::make_unique<resource::Process>(
        machine, std::make_shared<::Process>(
                     machine.getIoc(), std::string(machine.getName()),
                     "/usr/sbin/nbdkit", machine.getConfig().nbdDevice));

    // Cleanup of previous socket
    if (fs::exists(machine.getConfig().unixSocket))
    {
        LogMsg(Logger::Debug, machine.getName(),
               " Removing previously mounted socket: ",
               machine.getConfig().unixSocket);
        if (!fs::remove(machine.getConfig().unixSocket))
        {
            LogMsg(Logger::Error, machine.getName(),
                   " Unable to remove pre-existing socket :",
                   machine.getConfig().unixSocket);
            return {};
        }
    }

    std::string nbdClient =
        "/usr/sbin/nbd-client " +
        boost::algorithm::join(
            Configuration::MountPoint::toArgs(machine.getConfig()), " ");

    std::vector<std::string> args = {
        // Listen for client on this unix socket...
        "--unix", machine.getConfig().unixSocket,

        // ... then connect nbd-client to served image
        "--run", nbdClient,

#if VM_VERBOSE_NBDKIT_LOGS
        "--verbose", // swarm of debug logs - only for brave souls
#endif
    };

    if (!machine.getTarget()->rw)
    {
        args.emplace_back("--readonly");
    }

    // Insert extra params
    args.insert(args.end(), params.begin(), params.end());

    if (!process->spawn(args, [&machine = machine,
                               secret = std::move(secret)](int exitCode) {
            LogMsg(Logger::Info, machine.getName(), " process ended.");
            machine.getExitCode() = exitCode;
            machine.emitSubprocessStoppedEvent();
        }))
    {
        LogMsg(Logger::Error, machine.getName(),
               " Failed to spawn Process for: ", machine.getName());
        return {};
    }

    return process;
}

std::unique_ptr<resource::Process> ActivatingState::spawnNbdKit(
    interfaces::MountPointStateMachine& machine, const fs::path& file)
{
    return spawnNbdKit(machine, {},
                       {// Use file plugin ...
                        "file",
                        // ... to mount file at this location
                        "file=" + file.string()});
}

std::unique_ptr<resource::Process> ActivatingState::spawnNbdKit(
    interfaces::MountPointStateMachine& machine, const std::string& url)
{
    std::unique_ptr<utils::VolatileFile> secret;
    std::vector<std::string> params = {
        // Use curl plugin ...
        "curl",
        // ... to mount http resource at url
        "sslverify=false", "url=" + url,
        // custom OpenBMC path for CA
        "cainfo=", "capath=/etc/ssl/certs/authority", "ssl-version=tlsv1.2",
        "followlocation=false",
        "ssl-cipher-list="
        "ECDHE-RSA-AES256-GCM-SHA384:"
        "ECDHE-ECDSA-AES256-GCM-SHA384",
        "tls13-ciphers="
        "TLS_AES_256_GCM_SHA384"};

    // Authenticate if needed
    if (machine.getTarget()->credentials)
    {
        // Pack password into buffer
        utils::CredentialsProvider::SecureBuffer buff =
            machine.getTarget()->credentials->pack(
                []([[maybe_unused]] const std::string& user,
                   const std::string& pass, std::vector<char>& buff) {
                    std::copy(pass.begin(), pass.end(),
                              std::back_inserter(buff));
                });

        // Prepare file to provide the password with
        secret = std::make_unique<utils::VolatileFile>(std::move(buff));

        params.push_back("user=" + machine.getTarget()->credentials->user());
        params.push_back("password=+" + secret->path());
    }

    return spawnNbdKit(machine, std::move(secret), params);
}

bool ActivatingState::checkUrl(const std::string& urlScheme,
                               const std::string& imageUrl)
{
    return (urlScheme.compare(imageUrl.substr(0, urlScheme.size())) == 0);
}

bool ActivatingState::getImagePathFromUrl(const std::string& urlScheme,
                                          const std::string& imageUrl,
                                          std::string* imagePath)
{
    if (checkUrl(urlScheme, imageUrl))
    {
        if (imagePath != nullptr)
        {
            *imagePath = imageUrl.substr(urlScheme.size());
            return true;
        }

        LogMsg(Logger::Error, "Invalid parameter provied");
        return false;
    }

    LogMsg(Logger::Error, "Provided url does not match scheme");
    return false;
}

bool ActivatingState::isNfsUrl(const std::string& imageUrl)
{
    return checkUrl("nfs://", imageUrl);
}

bool ActivatingState::getImagePathFromNfsUrl(const std::string& imageUrl,
                                             std::string* imagePath)
{
    return getImagePathFromUrl("nfs://", imageUrl, imagePath);
}

bool ActivatingState::isHttpsUrl(const std::string& imageUrl)
{
    return checkUrl("https://", imageUrl);
}

bool ActivatingState::getImagePathFromHttpsUrl(const std::string& imageUrl,
                                               std::string* imagePath)
{
    return getImagePathFromUrl("https://", imageUrl, imagePath);
}

bool ActivatingState::isCifsUrl(const std::string& imageUrl)
{
    return checkUrl("smb://", imageUrl);
}

bool ActivatingState::getImagePathFromCifsUrl(const std::string& imageUrl,
                                              std::string* imagePath)
{
    return getImagePathFromUrl("smb://", imageUrl, imagePath);
}

fs::path ActivatingState::getImagePath(const std::string& imageUrl)
{
    std::string imagePath;

    if (isHttpsUrl(imageUrl) && getImagePathFromHttpsUrl(imageUrl, &imagePath))
    {
        return {imagePath};
    }
    if (isCifsUrl(imageUrl) && getImagePathFromCifsUrl(imageUrl, &imagePath))
    {
        return {imagePath};
    }
    if (isNfsUrl(imageUrl) && getImagePathFromNfsUrl(imageUrl, &imagePath))
    {
        return {imagePath};
    }

    LogMsg(Logger::Error, "Unrecognized url's scheme encountered");
    return {""};
}

bool ActivatingState::isLocalFile(const std::string& imagePath)
{
    return isLocalMediaPath(imagePath);
}

std::unique_ptr<BasicState> ActivatingState::mountLocalFile()
{
    LogMsg(Logger::Info, machine.getName(),
           " Mounting local file: ", machine.getTarget()->imgUrl);

    // Validate local file exists and is readable
    std::filesystem::path localFilePath(machine.getTarget()->imgUrl);

    if (!std::filesystem::exists(localFilePath))
    {
        LogMsg(Logger::Error,
               "Local file does not exist: ", machine.getTarget()->imgUrl);
        return std::make_unique<ReadyState>(
            machine, std::errc::no_such_file_or_directory,
            "Local file does not exist");
    }

    if (!std::filesystem::is_regular_file(localFilePath))
    {
        LogMsg(Logger::Error,
               "Path is not a regular file: ", machine.getTarget()->imgUrl);
        return std::make_unique<ReadyState>(machine,
                                            std::errc::invalid_argument,
                                            "Path must be a regular file");
    }

    if (!isInsideLocalMediaStore(machine.getTarget()->imgUrl))
    {
        LogMsg(Logger::Error, "Local file resolves outside its media store: ",
               machine.getTarget()->imgUrl);
        return std::make_unique<ReadyState>(
            machine, std::errc::permission_denied,
            "Local file must stay inside its media store");
    }

    // Check file permissions
    std::error_code ec;
    auto perms = std::filesystem::status(localFilePath, ec).permissions();
    if (ec)
    {
        LogMsg(Logger::Error,
               "Unable to check file permissions: ", ec.message());
        return std::make_unique<ReadyState>(machine,
                                            static_cast<std::errc>(ec.value()),
                                            "Unable to check file permissions");
    }

    // For read-write mode, ensure file is writable
    if (machine.getTarget()->rw &&
        (perms & std::filesystem::perms::owner_write) ==
            std::filesystem::perms::none)
    {
        LogMsg(Logger::Error, "File is not writable but RW mode requested");
        return std::make_unique<ReadyState>(
            machine, std::errc::permission_denied, "File is not writable");
    }

    // Spawn NBD kit with local file
    process = spawnNbdKit(machine, localFilePath);
    if (!process)
    {
        return std::make_unique<ReadyState>(
            machine, std::errc::operation_canceled,
            "Unable to setup NBDKit for local file");
    }

    return nullptr;
}
