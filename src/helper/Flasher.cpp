#include "Flasher.h"
#include "BlockDevice.h"
#include "PartitionTable.h"
#include "Protocol.h"

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QThread>

#ifndef OMSTICKER_NO_LIBFDISK
#include <libfdisk.h>
#endif

#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/fs.h>
#include <mutex>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {

bool writeAll(int fd, const char *data, size_t len)
{
    size_t off = 0;
    while (off < len) {
        const ssize_t put = ::write(fd, data + off, len - off);
        if (put < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (put == 0) {
            errno = EIO;
            return false;
        }
        off += static_cast<size_t>(put);
    }
    return true;
}

bool pwriteAll(int fd, const char *data, size_t len, off_t offset)
{
    size_t off = 0;
    while (off < len) {
        const ssize_t put = ::pwrite(fd, data + off, len - off, offset + static_cast<off_t>(off));
        if (put < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (put == 0) {
            errno = EIO;
            return false;
        }
        off += static_cast<size_t>(put);
    }
    return true;
}

bool preadAll(int fd, char *data, size_t len, off_t offset)
{
    size_t off = 0;
    while (off < len) {
        const ssize_t got = ::pread(fd, data + off, len - off, offset + static_cast<off_t>(off));
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (got == 0)
            return false;
        off += static_cast<size_t>(got);
    }
    return true;
}

ssize_t readChunk(int fd, char *data, size_t len, int *errOut)
{
    while (true) {
        const ssize_t got = ::read(fd, data, len);
        if (got < 0) {
            if (errno == EINTR) {
                if (Flasher::abortRequested()) {
                    if (errOut)
                        *errOut = EINTR;
                    return -1;
                }
                continue;
            }
            if (errOut)
                *errOut = errno;
            return -1;
        }
        if (errOut)
            *errOut = 0;
        return got;
    }
}

QString probeFs(const QString &device)
{
    QProcess process;
    process.start(QStringLiteral("lsblk"),
                  {QStringLiteral("-no"), QStringLiteral("FSTYPE"), device});
    if (!process.waitForFinished(4000)) {
        process.kill();
        process.waitForFinished(500);
        return {};
    }
    return QString::fromUtf8(process.readAllStandardOutput()).trimmed().toLower();
}

QString expectedFs(const QString &filesystem)
{
    if (filesystem == QLatin1String("fat32"))
        return QStringLiteral("vfat");
    return filesystem;
}

#ifndef OMSTICKER_NO_LIBFDISK
bool isLinuxFs(const QString &filesystem)
{
    return filesystem == QLatin1String("ext4") || filesystem == QLatin1String("btrfs")
        || filesystem == QLatin1String("f2fs") || filesystem == QLatin1String("xfs");
}
#endif

}

Flasher::~Flasher()
{
    closeDevice(false);
}

void Flasher::closeDevice(bool syncFirst)
{
    if (m_devFd >= 0) {
        if (syncFirst)
            ::fsync(m_devFd);
        ::close(m_devFd);
        m_devFd = -1;
    }
}

int Flasher::run()
{
    if (!validateIso() || !validateDevice())
        return 1;
    emitMessage(proto::status(QStringLiteral("Unmounting drive...")));
    if (!unmountDevice())
        return 1;
    emitMessage(proto::status(QStringLiteral("Writing image...")));
    if (!writeIso()) {
        closeDevice(false);
        return 1;
    }
    m_imageWritten = true;
    bool partitioned = true;
    if (makeDataPartition) {
        emitMessage(proto::status(QStringLiteral("Creating data partition...")));
        partitioned = createDataPartition();
    } else {
        closeDevice(true);
        m_udisks.rescan(m_canonicalDevice);
    }
    closeDevice(true);
    if (!partitioned)
        return 1;
    if (makeDataPartition && !m_dataPartition.isEmpty()) {
        emitMessage(proto::status(QStringLiteral("Formatting leftover space...")));
        if (!formatDataPartition())
            return 1;
    }
    emitMessage(proto::done(m_dataPartition, filesystem));
    return 0;
}

bool Flasher::validateDevice()
{
    m_canonicalDevice = QFileInfo(devicePath).canonicalFilePath();
    if (m_canonicalDevice.isEmpty())
        return fail(QStringLiteral("Block device does not exist"));

    struct stat st {};
    if (::stat(m_canonicalDevice.toUtf8().constData(), &st) != 0 || !S_ISBLK(st.st_mode))
        return fail(QStringLiteral("Target is not a block device"));

    const QString sysName = QFileInfo(m_canonicalDevice).fileName();
    if (QFile::exists(QStringLiteral("/sys/class/block/%1/partition").arg(sysName)))
        return fail(QStringLiteral("Target must be the whole disk, not a partition"));

    if (isReadOnlyBlockDevice(sysName))
        return fail(QStringLiteral("Refusing to write to a read-only device"));

    if (holdsSystemMount(m_canonicalDevice))
        return fail(QStringLiteral("Refusing to write to a disk that holds a mounted system filesystem"));

    if (!isUsbOrRemovable(sysName))
        return fail(QStringLiteral("Refusing to write to a non-removable disk"));

    const QStringList allowed = {QStringLiteral("exfat"), QStringLiteral("fat32"), QStringLiteral("ntfs"),
                                 QStringLiteral("ext4"),  QStringLiteral("btrfs"), QStringLiteral("f2fs"),
                                 QStringLiteral("xfs")};
    if (!allowed.contains(filesystem))
        return fail(QStringLiteral("Unsupported filesystem: %1").arg(filesystem));

    QFile sizeFile(QStringLiteral("/sys/class/block/%1/size").arg(sysName));
    if (!sizeFile.open(QIODevice::ReadOnly))
        return fail(QStringLiteral("Cannot read device size"));
    bool ok = false;
    const quint64 sectors = sizeFile.readAll().trimmed().toULongLong(&ok);
    const quint64 devSize = ok ? sectors * 512ull : 0;
    if (devSize == 0)
        return fail(QStringLiteral("Cannot read device size"));
    m_devSize = devSize;
    if (static_cast<quint64>(m_isoSize) > devSize)
        return fail(QStringLiteral("ISO is larger than the selected drive"));
    return true;
}

bool Flasher::isUsbOrRemovable(const QString &sysName) const
{
    QFile removable(QStringLiteral("/sys/class/block/%1/removable").arg(sysName));
    if (removable.open(QIODevice::ReadOnly) && removable.readAll().trimmed() == QByteArrayLiteral("1"))
        return true;

    const QString deviceLink = QStringLiteral("/sys/class/block/%1/device").arg(sysName);
    const QString canonical = QFileInfo(deviceLink).canonicalFilePath().toLower();
    if (canonical.contains(QLatin1String("/usb")))
        return true;

    QFile uevent(QStringLiteral("/sys/class/block/%1/device/uevent").arg(sysName));
    if (uevent.open(QIODevice::ReadOnly)) {
        const QByteArray data = uevent.readAll().toLower();
        if (data.contains("usb"))
            return true;
    }
    return false;
}

bool Flasher::unmountDevice()
{
    if (!m_udisks.unmountTree(m_canonicalDevice)) {
        return fail(m_udisks.error.isEmpty() ? QStringLiteral("Could not unmount the drive")
                                             : m_udisks.error);
    }
    return true;
}

int Flasher::openDevice()
{
    struct stat before {};
    if (::stat(m_canonicalDevice.toUtf8().constData(), &before) != 0 || !S_ISBLK(before.st_mode)) {
        m_udisks.error = QStringLiteral("Block device disappeared");
        return -1;
    }
    const int fd = m_udisks.openWriteFd(m_canonicalDevice);
    if (fd < 0)
        return -1;
    struct stat opened {};
    if (::fstat(fd, &opened) != 0 || !S_ISBLK(opened.st_mode) || opened.st_rdev != before.st_rdev) {
        ::close(fd);
        m_udisks.error = QStringLiteral("Block device changed before it could be opened");
        return -1;
    }
    return fd;
}

bool Flasher::verifyWrittenPrefix(int isoFd, int devFd, qint64 offset, bool allowModifiedPartitionTable)
{
    return verifyWrittenPrefixIO(
        [isoFd](qint64 at, char *buf, size_t len) { return preadAll(isoFd, buf, len, at); },
        [devFd](qint64 at, char *buf, size_t len) { return preadAll(devFd, buf, len, at); },
        offset, allowModifiedPartitionTable);
}

bool Flasher::writeIso()
{
    const int isoFd = ::open(QFile::encodeName(isoPath).constData(), O_RDONLY | O_CLOEXEC);
    if (isoFd < 0)
        return fail(QStringLiteral("Cannot open ISO for reading"));
    struct FdGuard {
        int fd;
        ~FdGuard()
        {
            if (fd >= 0)
                ::close(fd);
        }
    } isoGuard{isoFd};

    struct stat st {};
    if (::fstat(isoFd, &st) != 0)
        return fail(QStringLiteral("Cannot stat ISO"));
    const qint64 total = st.st_size;
    if (total < 64 * 1024)
        return fail(QStringLiteral("ISO is too small to be valid"));
    if (m_devSize > 0 && static_cast<quint64>(total) > m_devSize)
        return fail(QStringLiteral("ISO is larger than the selected drive"));
    m_isoSize = total;

    m_devFd = openDevice();
    if (m_devFd < 0)
        return fail(QStringLiteral("Cannot open device for writing: %1").arg(m_udisks.error));
    const int devFd = m_devFd;

    qint64 written = resumeOffset;
    if (written < 0 || written > total)
        written = 0;
    const bool allowModifiedPt = (written == total);
    if (written > 0 && !verifyWrittenPrefix(isoFd, devFd, written, allowModifiedPt)) {
        closeDevice(false);
        return fail(QStringLiteral("Resume data does not match this drive. Start the write again."), true);
    }
    if (written == total) {
        m_resumedFullImage = true;
        return true;
    }
    if (written > 0) {
        if (::lseek(isoFd, written, SEEK_SET) < 0 || ::lseek(devFd, written, SEEK_SET) < 0) {
            closeDevice(false);
            return fail(QStringLiteral("Cannot seek to resume offset"));
        }
        emitMessage(proto::progress(written, total, QStringLiteral("Resuming write..."), true));
    }

    posix_fadvise(isoFd, 0, 0, POSIX_FADV_SEQUENTIAL);
    posix_fadvise(isoFd, written, 0, POSIX_FADV_WILLNEED);

    const size_t bufSize = 16 * 1024 * 1024;
    QByteArray buffers[2] = {QByteArray(static_cast<int>(bufSize), Qt::Uninitialized),
                             QByteArray(static_cast<int>(bufSize), Qt::Uninitialized)};
    const qint64 syncEvery = 256ll * 1024 * 1024;
    qint64 lastSync = written;
    int lastPercent = total > 0 ? static_cast<int>((written * 100) / total) : 0;
    QElapsedTimer tick;
    tick.start();

    int readErr = 0;
    int slot = 0;
    ssize_t pending = readChunk(isoFd, buffers[0].data(),
                                static_cast<size_t>(qMin<qint64>(bufSize, total - written)), &readErr);
    if (pending < 0) {
        closeDevice(false);
        if (abortRequested())
            return fail(QStringLiteral("Write aborted."));
        return fail(QStringLiteral("ISO read failed: %1").arg(QString::fromLocal8Bit(strerror(readErr))));
    }

    std::mutex mtx;
    std::condition_variable cv;
    bool hasWork = false;
    bool stopWorker = false;
    int workSlot = 0;
    size_t workSize = 0;
    bool writeOk = true;
    int writeErrno = 0;

    std::thread writer([&] {
        std::unique_lock<std::mutex> lock(mtx);
        while (true) {
            cv.wait(lock, [&] { return hasWork || stopWorker; });
            if (!hasWork && stopWorker)
                break;
            const int activeSlot = workSlot;
            const size_t activeSize = workSize;
            lock.unlock();
            const bool ok = writeAll(devFd, buffers[activeSlot].constData(), activeSize);
            const int err = ok ? 0 : errno;
            lock.lock();
            if (!ok) {
                writeOk = false;
                writeErrno = err;
            }
            hasWork = false;
            cv.notify_one();
        }
    });

    struct WorkerJoiner {
        std::mutex &mtx;
        std::condition_variable &cv;
        bool &stop;
        std::thread &thread;
        ~WorkerJoiner()
        {
            {
                std::lock_guard<std::mutex> lock(mtx);
                stop = true;
            }
            cv.notify_one();
            if (thread.joinable())
                thread.join();
        }
    } joiner{mtx, cv, stopWorker, writer};

    while (pending > 0) {
        if (abortRequested()) {
            closeDevice(false);
            return fail(QStringLiteral("Write aborted."));
        }
        const int writeSlot = slot;
        const ssize_t writeSize = pending;
        {
            std::lock_guard<std::mutex> lock(mtx);
            workSlot = writeSlot;
            workSize = static_cast<size_t>(writeSize);
            hasWork = true;
        }
        cv.notify_one();

        slot ^= 1;
        const qint64 remaining = total - written - writeSize;
        ssize_t next = 0;
        readErr = 0;
        if (remaining > 0 && !abortRequested()) {
            next = readChunk(isoFd, buffers[slot].data(),
                             static_cast<size_t>(qMin<qint64>(bufSize, remaining)), &readErr);
        }

        {
            std::unique_lock<std::mutex> lock(mtx);
            cv.wait(lock, [&] { return !hasWork; });
        }

        if (!writeOk) {
            closeDevice(false);
            return fail(QStringLiteral("Device write failed: %1").arg(QString::fromLocal8Bit(strerror(writeErrno))));
        }
        if (abortRequested()) {
            closeDevice(false);
            return fail(QStringLiteral("Write aborted."));
        }
        if (next < 0) {
            closeDevice(false);
            return fail(QStringLiteral("ISO read failed: %1").arg(QString::fromLocal8Bit(strerror(readErr))));
        }

#ifdef __linux__
        sync_file_range(devFd, written, writeSize, SYNC_FILE_RANGE_WRITE);
#endif
        written += writeSize;
        const int percent = total > 0 ? static_cast<int>((written * 100) / total) : 100;
        const bool syncNow = (written - lastSync) >= syncEvery || written == total;
        const bool showNow = syncNow || percent != lastPercent || tick.elapsed() >= 250;
        if (syncNow) {
            if (::fdatasync(devFd) != 0) {
                const int syncErr = errno;
                closeDevice(false);
                return fail(QStringLiteral("fdatasync failed: %1").arg(QString::fromLocal8Bit(strerror(syncErr))));
            }
            lastSync = written;
        }
        if (showNow) {
            lastPercent = percent;
            tick.restart();
            emitMessage(proto::progress(written, total, QStringLiteral("Writing image..."), syncNow));
        }
        pending = next;
    }

    posix_fadvise(isoFd, 0, 0, POSIX_FADV_DONTNEED);
    if (written != total) {
        closeDevice(false);
        return fail(QStringLiteral("ISO ended early at %1 of %2 bytes").arg(written).arg(total));
    }
    return true;
}

bool Flasher::partitionDiskImage(int fd, const QString &devName, const QString &filesystem,
                                 const QString &sanitizedLabel, qint64 isoSize,
                                 bool resumingAfterWrite, int *outPartnoOneBased, QString *outError)
{
#ifdef OMSTICKER_NO_LIBFDISK
    Q_UNUSED(devName);
    quint64 totalBytes = 0;
    quint32 sectorSize = 512;
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        if (outError)
            *outError = QStringLiteral("Failed to stat device before partitioning");
        return false;
    }
    if (S_ISBLK(st.st_mode)) {
        uint64_t blkBytes = 0;
        if (::ioctl(fd, BLKGETSIZE64, &blkBytes) == 0)
            totalBytes = blkBytes;
        int ss = 0;
        if (::ioctl(fd, BLKSSZGET, &ss) == 0 && ss >= 512)
            sectorSize = static_cast<quint32>(ss);
    } else {
        totalBytes = static_cast<quint64>(st.st_size);
    }
    parttable::DiskIO io;
    io.totalBytes = totalBytes;
    io.sectorSize = sectorSize;
    io.readAt = [fd](quint64 offset, char *buf, size_t len) {
        return preadAll(fd, buf, len, static_cast<off_t>(offset));
    };
    io.writeAt = [fd](quint64 offset, const char *buf, size_t len) {
        return pwriteAll(fd, buf, len, static_cast<off_t>(offset));
    };
    if (!parttable::partitionDisk(io, filesystem, sanitizedLabel, isoSize, resumingAfterWrite,
                                  outPartnoOneBased, nullptr, outError)) {
        return false;
    }
    ::fsync(fd);
    if (S_ISBLK(st.st_mode))
        ::ioctl(fd, BLKRRPART);
    return true;
#else
    if (outPartnoOneBased)
        *outPartnoOneBased = 0;
    if (outError)
        outError->clear();

    auto setErr = [&](const QString &msg) {
        if (outError)
            *outError = msg;
        return false;
    };

    struct fdisk_context *cxt = fdisk_new_context();
    if (!cxt)
        return setErr(QStringLiteral("Failed to allocate partition context"));
    fdisk_disable_dialogs(cxt, 1);
    fdisk_enable_bootbits_protection(cxt, 1);

    ::fsync(fd);
    ::lseek(fd, 0, SEEK_SET);
    const int fdiskFd = ::dup(fd);
    if (fdiskFd < 0) {
        fdisk_unref_context(cxt);
        return setErr(QStringLiteral("Failed to duplicate device descriptor"));
    }
    fdisk_enable_listonly(cxt, 1);
    const int rc = fdisk_assign_device_by_fd(cxt, fdiskFd, devName.toUtf8().constData(), 0);
    fdisk_enable_listonly(cxt, 0);
    if (rc != 0) {
        const int err = rc < 0 ? -rc : errno;
        ::close(fdiskFd);
        fdisk_unref_context(cxt);
        return setErr(QStringLiteral("Failed to open partition table on device: %1")
                          .arg(QString::fromLocal8Bit(strerror(err))));
    }

    struct ContextGuard {
        struct fdisk_context *cxt;
        int nosync = 0;
        ~ContextGuard()
        {
            if (cxt) {
                fdisk_deassign_device(cxt, nosync);
                fdisk_unref_context(cxt);
            }
        }
    } guard{cxt, 0};

    if (!fdisk_has_label(cxt)) {
        guard.nosync = 1;
        return setErr(QStringLiteral("Image does not have a recognizable partition table"));
    }

    const fdisk_sector_t nsectors = fdisk_get_nsectors(cxt);
    if (nsectors < 64) {
        guard.nosync = 1;
        return setErr(QStringLiteral("Device is too small to relocate the partition table"));
    }

    struct fdisk_label *label = fdisk_get_label(cxt, nullptr);
    if (label)
        fdisk_label_set_changed(label, 1);
    if (fdisk_write_disklabel(cxt) != 0)
        return setErr(QStringLiteral("Failed to relocate partition table to the end of the drive"));

    const unsigned long sectorSize = fdisk_get_sector_size(cxt);
    struct fdisk_table *frees = nullptr;
    fdisk_sector_t bestStart = 0;
    fdisk_sector_t bestSize = 0;
    if (fdisk_get_freespaces(cxt, &frees) == 0 && frees) {
        struct fdisk_iter *itr = fdisk_new_iter(FDISK_ITER_FORWARD);
        struct fdisk_partition *fp = nullptr;
        while (fdisk_table_next_partition(frees, itr, &fp) == 0) {
            if (!fdisk_partition_is_freespace(fp) || !fdisk_partition_has_size(fp))
                continue;
            const fdisk_sector_t size = fdisk_partition_get_size(fp);
            if (size > bestSize) {
                bestSize = size;
                bestStart = fdisk_partition_has_start(fp) ? fdisk_partition_get_start(fp) : 0;
            }
        }
        fdisk_free_iter(itr);
        fdisk_unref_table(frees);
    }

    constexpr quint64 kMinLeftoverBytes = 16ull * 1024ull * 1024ull;
    const quint64 freeBytes = static_cast<quint64>(bestSize) * sectorSize;
    if (freeBytes < kMinLeftoverBytes) {
        if (resumingAfterWrite && isoSize > 0) {
            struct fdisk_table *parts = nullptr;
            if (fdisk_get_partitions(cxt, &parts) == 0 && parts) {
                struct fdisk_iter *itr = fdisk_new_iter(FDISK_ITER_FORWARD);
                struct fdisk_partition *p = nullptr;
                int existingPartno = 0;
                quint64 existingBestSize = 0;
                while (fdisk_table_next_partition(parts, itr, &p) == 0) {
                    if (!fdisk_partition_has_start(p) || !fdisk_partition_has_size(p)
                        || !fdisk_partition_has_partno(p))
                        continue;
                    const quint64 pStartBytes = static_cast<quint64>(fdisk_partition_get_start(p)) * sectorSize;
                    const quint64 pSizeBytes = static_cast<quint64>(fdisk_partition_get_size(p)) * sectorSize;
                    const quint64 pEndBytes = pStartBytes + pSizeBytes;
                    if (pEndBytes > static_cast<quint64>(isoSize) && pSizeBytes >= kMinLeftoverBytes
                        && pSizeBytes > existingBestSize) {
                        existingBestSize = pSizeBytes;
                        existingPartno = static_cast<int>(fdisk_partition_get_partno(p)) + 1;
                    }
                }
                fdisk_free_iter(itr);
                fdisk_unref_table(parts);
                if (existingPartno > 0) {
                    fdisk_reread_partition_table(cxt);
                    if (outPartnoOneBased)
                        *outPartnoOneBased = existingPartno;
                    return true;
                }
            }
        }
        return true;
    }

    // Zero the start of the new partition so stale superblocks from prior flashes do not trigger automount.
    const size_t wipeLen = static_cast<size_t>(qMin<quint64>(1024ull * 1024ull, freeBytes));
    const QByteArray zeros(static_cast<int>(wipeLen), '\0');
    pwriteAll(fd, zeros.constData(), wipeLen, static_cast<off_t>(bestStart) * static_cast<off_t>(sectorSize));

    struct fdisk_partition *pa = fdisk_new_partition();
    if (!pa)
        return setErr(QStringLiteral("Failed to allocate partition descriptor"));
    fdisk_partition_set_start(pa, bestStart);
    fdisk_partition_partno_follow_default(pa, 1);
    fdisk_partition_end_follow_default(pa, 1);

    label = fdisk_get_label(cxt, nullptr);
    const bool isGpt = fdisk_is_label(cxt, GPT);
    const bool isDos = fdisk_is_label(cxt, DOS);
    if (isGpt && !sanitizedLabel.isEmpty())
        fdisk_partition_set_name(pa, sanitizedLabel.toUtf8().constData());

    const char *typeSpec = nullptr;
    if (isGpt) {
        typeSpec = isLinuxFs(filesystem) ? "0FC63DAF-8483-4772-8E79-3D69D8477DE4"
                                         : "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7";
    } else if (isDos) {
        if (isLinuxFs(filesystem))
            typeSpec = "83";
        else if (filesystem == QLatin1String("fat32"))
            typeSpec = "0c";
        else
            typeSpec = "07";
    }
    if (typeSpec && label) {
        struct fdisk_parttype *type = fdisk_label_parse_parttype(label, typeSpec);
        if (type) {
            fdisk_partition_set_type(pa, type);
            fdisk_unref_parttype(type);
        }
    }

    size_t partno = 0;
    const int addRc = fdisk_add_partition(cxt, pa, &partno);
    fdisk_unref_partition(pa);
    if (addRc != 0)
        return setErr(QStringLiteral("Failed to add a data partition in leftover space"));

    if (fdisk_write_disklabel(cxt) != 0)
        return setErr(QStringLiteral("Failed to write updated partition table"));

    fdisk_reread_partition_table(cxt);
    if (outPartnoOneBased)
        *outPartnoOneBased = static_cast<int>(partno) + 1;
    return true;
#endif
}

bool Flasher::createDataPartition()
{
    if (!m_udisks.unmountTree(m_canonicalDevice)) {
        return fail(m_udisks.error.isEmpty() ? QStringLiteral("Could not unmount the drive before partitioning")
                                             : m_udisks.error);
    }
    if (m_devFd < 0)
        m_devFd = openDevice();
    if (m_devFd < 0)
        return fail(QStringLiteral("Cannot reopen device to partition leftover space: %1").arg(m_udisks.error));

    int partnoOneBased = 0;
    QString err;
    if (!partitionDiskImage(m_devFd, m_canonicalDevice, filesystem, sanitizedLabel(), m_isoSize,
                            m_resumedFullImage, &partnoOneBased, &err)) {
        return fail(err);
    }

    closeDevice(true);
    ::sync();

    if (partnoOneBased <= 0) {
        m_dataPartition.clear();
        m_udisks.rescan(m_canonicalDevice);
        return true;
    }

    m_dataPartition = partitionNode(partnoOneBased);
    m_udisks.rescan(m_canonicalDevice);
    QProcess::execute(QStringLiteral("udevadm"), {QStringLiteral("settle"), QStringLiteral("--timeout=10")});
    for (int i = 0; i < 50 && !QFile::exists(m_dataPartition); ++i) {
        if (abortRequested())
            return fail(QStringLiteral("Write aborted."));
        QThread::msleep(200);
    }
    if (!QFile::exists(m_dataPartition))
        return fail(QStringLiteral("Data partition did not appear after partitioning"));
    m_udisks.waitForBlock(m_dataPartition, 20000);
    return true;
}

bool Flasher::formatDataPartition()
{
    if (abortRequested())
        return fail(QStringLiteral("Write aborted."));

    QProcess::execute(QStringLiteral("udevadm"), {QStringLiteral("settle"), QStringLiteral("--timeout=10")});
    m_udisks.waitForBlock(m_dataPartition, 20000);
    if (!m_udisks.unmountTree(m_canonicalDevice)) {
        return fail(m_udisks.error.isEmpty()
                        ? QStringLiteral("Image written, but the drive was still mounted")
                        : QStringLiteral("Image written, but the drive was still mounted: %1").arg(m_udisks.error));
    }

    const QString want = expectedFs(filesystem);
    const bool formatted = m_udisks.formatPartition(m_dataPartition, filesystem, sanitizedLabel(),
                                                    Flasher::abortFlagPtr());
    const QString formatError = m_udisks.error;
    if (abortRequested())
        return fail(QStringLiteral("Write aborted."));
    if (formatted)
        return true;

    const bool timedOut = formatError.contains(QStringLiteral("Timed out"), Qt::CaseInsensitive);
    if (timedOut) {
        if (probeFs(m_dataPartition) == want)
            return true;
        for (int i = 0; i < 30; ++i) {
            if (abortRequested()) {
                m_udisks.cancelJobs(m_dataPartition);
                return fail(QStringLiteral("Write aborted."));
            }
            QThread::msleep(2000);
            m_udisks.rescan(m_canonicalDevice);
            if (probeFs(m_dataPartition) == want)
                return true;
        }
    }
    return fail(QStringLiteral("Image written, but formatting leftover space failed: %1").arg(formatError));
}

QString Flasher::partitionNode(int partnoOneBased) const
{
    const QString name = QFileInfo(m_canonicalDevice).fileName();
    if (!name.isEmpty() && name.back().isDigit())
        return m_canonicalDevice + QLatin1Char('p') + QString::number(partnoOneBased);
    return m_canonicalDevice + QString::number(partnoOneBased);
}
