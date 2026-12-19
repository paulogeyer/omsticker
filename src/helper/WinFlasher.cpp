#include "Flasher.h"
#include "PartitionTable.h"
#include "Protocol.h"

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QThread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

namespace {

QString winErrorString(DWORD code)
{
    wchar_t *buf = nullptr;
    const DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    QString text;
    if (len > 0 && buf) {
        text = QString::fromWCharArray(buf, static_cast<int>(len)).trimmed();
        LocalFree(buf);
    }
    if (text.isEmpty())
        text = QStringLiteral("Windows error %1").arg(code);
    return text;
}

bool parsePhysicalDriveNumber(const QString &path, int *diskNumberOut)
{
    static const QRegularExpression re(
        QStringLiteral(R"(^\\\\\.\\PhysicalDrive(\d+)$)"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = re.match(path.trimmed());
    if (!match.hasMatch())
        return false;
    bool ok = false;
    const int num = match.captured(1).toInt(&ok);
    if (!ok || num < 0)
        return false;
    if (diskNumberOut)
        *diskNumberOut = num;
    return true;
}

bool readAllAt(HANDLE h, quint64 offset, char *buf, size_t len, DWORD *errOut = nullptr)
{
    LARGE_INTEGER pos;
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        if (errOut)
            *errOut = GetLastError();
        return false;
    }
    size_t done = 0;
    while (done < len) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, 16u * 1024u * 1024u));
        DWORD got = 0;
        if (!ReadFile(h, buf + done, chunk, &got, nullptr)) {
            if (errOut)
                *errOut = GetLastError();
            return false;
        }
        if (got == 0) {
            if (errOut)
                *errOut = ERROR_HANDLE_EOF;
            return false;
        }
        done += got;
    }
    return true;
}

bool writeAllAt(HANDLE h, quint64 offset, const char *buf, size_t len, DWORD *errOut = nullptr)
{
    LARGE_INTEGER pos;
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        if (errOut)
            *errOut = GetLastError();
        return false;
    }
    size_t done = 0;
    while (done < len) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, 16u * 1024u * 1024u));
        DWORD put = 0;
        if (!WriteFile(h, buf + done, chunk, &put, nullptr)) {
            if (errOut)
                *errOut = GetLastError();
            return false;
        }
        if (put == 0) {
            if (errOut)
                *errOut = ERROR_WRITE_FAULT;
            return false;
        }
        done += put;
    }
    return true;
}

bool readDiskAligned(HANDLE h, quint32 sectorSize, quint64 offset, char *buf, size_t len)
{
    if ((offset % sectorSize) == 0 && (len % sectorSize) == 0)
        return readAllAt(h, offset, buf, len);
    const quint64 alignedStart = (offset / sectorSize) * sectorSize;
    const quint64 end = offset + len;
    const quint64 alignedEnd = ((end + sectorSize - 1) / sectorSize) * sectorSize;
    QByteArray tmp(static_cast<int>(alignedEnd - alignedStart), Qt::Uninitialized);
    if (!readAllAt(h, alignedStart, tmp.data(), static_cast<size_t>(tmp.size())))
        return false;
    std::memcpy(buf, tmp.constData() + (offset - alignedStart), len);
    return true;
}

QSet<DWORD> diskNumbersForVolume(const QString &volumePathNoSlash)
{
    QSet<DWORD> disks;
    HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(volumePathNoSlash.utf16()), 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return disks;

    QByteArray buf(sizeof(VOLUME_DISK_EXTENTS) + 16 * sizeof(DISK_EXTENT), '\0');
    DWORD returned = 0;
    if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                        buf.data(), static_cast<DWORD>(buf.size()), &returned, nullptr)) {
        const auto *extents = reinterpret_cast<const VOLUME_DISK_EXTENTS *>(buf.constData());
        for (DWORD i = 0; i < extents->NumberOfDiskExtents; ++i)
            disks.insert(extents->Extents[i].DiskNumber);
    }
    CloseHandle(h);
    return disks;
}

QSet<DWORD> systemDiskNumbers()
{
    QSet<DWORD> sysDisks;
    wchar_t sysDrive[16] = {};
    if (GetEnvironmentVariableW(L"SystemDrive", sysDrive, 16) > 0) {
        QString vol = QStringLiteral("\\\\.\\%1").arg(QString::fromWCharArray(sysDrive));
        sysDisks.unite(diskNumbersForVolume(vol));
    }
    wchar_t sysDir[MAX_PATH] = {};
    if (GetSystemDirectoryW(sysDir, MAX_PATH) >= 2) {
        QString vol = QStringLiteral("\\\\.\\%1:").arg(QChar(sysDir[0]));
        sysDisks.unite(diskNumbersForVolume(vol));
    }
    if (sysDisks.isEmpty())
        sysDisks.unite(diskNumbersForVolume(QStringLiteral("\\\\.\\C:")));
    return sysDisks;
}

QString psSingleQuoted(QString value)
{
    value.replace(QLatin1Char('\''), QStringLiteral("''"));
    return QLatin1Char('\'') + value + QLatin1Char('\'');
}

QString winFsName(const QString &filesystem)
{
    if (filesystem == QLatin1String("exfat"))
        return QStringLiteral("exFAT");
    if (filesystem == QLatin1String("fat32"))
        return QStringLiteral("FAT32");
    if (filesystem == QLatin1String("ntfs"))
        return QStringLiteral("NTFS");
    return filesystem.toUpper();
}

}

Flasher::~Flasher()
{
    closeDevice(false);
}

void Flasher::closeDevice(bool syncFirst)
{
    if (m_diskHandle) {
        HANDLE h = static_cast<HANDLE>(m_diskHandle);
        if (syncFirst)
            FlushFileBuffers(h);
        CloseHandle(h);
        m_diskHandle = nullptr;
    }
    for (void *ptr : m_lockedVolumes) {
        if (ptr)
            CloseHandle(static_cast<HANDLE>(ptr));
    }
    m_lockedVolumes.clear();
}

int Flasher::run()
{
    if (!validateIso() || !validateDevice())
        return 1;
    emitMessage(proto::status(QStringLiteral("Locking drive volumes...")));
    if (!lockAndDismountVolumes()) {
        closeDevice(false);
        return 1;
    }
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
        if (m_diskHandle) {
            HANDLE h = static_cast<HANDLE>(m_diskHandle);
            FlushFileBuffers(h);
            DWORD bytes = 0;
            DeviceIoControl(h, IOCTL_DISK_UPDATE_PROPERTIES, nullptr, 0, nullptr, 0, &bytes, nullptr);
        }
        closeDevice(true);
    }
    if (!partitioned) {
        closeDevice(false);
        return 1;
    }
    if (makeDataPartition && m_dataPartno > 0) {
        emitMessage(proto::status(QStringLiteral("Formatting leftover space...")));
        if (!formatDataPartition())
            return 1;
    }
    emitMessage(proto::done(m_dataPartition, filesystem));
    return 0;
}

bool Flasher::validateDevice()
{
    if (!parsePhysicalDriveNumber(devicePath, &m_diskNumber))
        return fail(QStringLiteral("Target must be a whole physical disk (\\\\.\\PhysicalDriveN)"));

    const QSet<DWORD> sysDisks = systemDiskNumbers();
    if (sysDisks.isEmpty() || sysDisks.contains(static_cast<DWORD>(m_diskNumber)))
        return fail(QStringLiteral("Refusing to write to the Windows system disk"));

    const QStringList allowed = {QStringLiteral("exfat"), QStringLiteral("fat32"), QStringLiteral("ntfs")};
    if (!allowed.contains(filesystem))
        return fail(QStringLiteral("Unsupported filesystem on Windows: %1").arg(filesystem));

    const QString dev = QStringLiteral("\\\\.\\PhysicalDrive%1").arg(m_diskNumber);
    HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(dev.utf16()), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        return fail(QStringLiteral("Cannot open %1: %2 (run as Administrator)")
                        .arg(dev, winErrorString(err)));
    }
    struct HandleGuard {
        HANDLE h;
        ~HandleGuard() { CloseHandle(h); }
    } guard{h};

    STORAGE_PROPERTY_QUERY query {};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;
    QByteArray descBuf(4096, '\0');
    DWORD returned = 0;
    if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                         descBuf.data(), static_cast<DWORD>(descBuf.size()), &returned, nullptr)) {
        return fail(QStringLiteral("Cannot query drive properties: %1").arg(winErrorString(GetLastError())));
    }
    const auto *desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR *>(descBuf.constData());
    const bool removableOrUsb = desc->RemovableMedia || desc->BusType == BusTypeUsb
        || desc->BusType == BusTypeSd || desc->BusType == BusTypeMmc;
    if (!removableOrUsb)
        return fail(QStringLiteral("Refusing to write to a non-removable disk"));

    if (!DeviceIoControl(h, IOCTL_DISK_IS_WRITABLE, nullptr, 0, nullptr, 0, &returned, nullptr)) {
        if (GetLastError() == ERROR_WRITE_PROTECT)
            return fail(QStringLiteral("Refusing to write to a read-only device"));
    }

    GET_LENGTH_INFORMATION lenInfo {};
    if (!DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                         &lenInfo, sizeof(lenInfo), &returned, nullptr)
        || lenInfo.Length.QuadPart <= 0) {
        return fail(QStringLiteral("Cannot read device size: %1").arg(winErrorString(GetLastError())));
    }
    m_devSize = static_cast<quint64>(lenInfo.Length.QuadPart);

    DISK_GEOMETRY_EX geom {};
    if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0,
                        &geom, sizeof(geom), &returned, nullptr)
        && geom.Geometry.BytesPerSector >= 512) {
        m_sectorSize = geom.Geometry.BytesPerSector;
    } else {
        m_sectorSize = 512;
    }

    if (static_cast<quint64>(m_isoSize) > m_devSize)
        return fail(QStringLiteral("ISO is larger than the selected drive"));
    return true;
}

bool Flasher::lockAndDismountVolumes()
{
    wchar_t volName[MAX_PATH] = {};
    HANDLE find = FindFirstVolumeW(volName, MAX_PATH);
    if (find == INVALID_HANDLE_VALUE)
        return true;

    struct FindGuard {
        HANDLE h;
        ~FindGuard() { FindVolumeClose(h); }
    } findGuard{find};

    do {
        QString vol = QString::fromWCharArray(volName);
        if (vol.endsWith(QLatin1Char('\\')))
            vol.chop(1);
        const QSet<DWORD> disks = diskNumbersForVolume(vol);
        if (!disks.contains(static_cast<DWORD>(m_diskNumber)))
            continue;

        HANDLE hVol = CreateFileW(reinterpret_cast<LPCWSTR>(vol.utf16()),
                                  GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
        if (hVol == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            return fail(QStringLiteral("Could not open volume on drive to dismount: %1").arg(winErrorString(err)));
        }

        bool locked = false;
        DWORD lastErr = 0;
        for (int attempt = 0; attempt < 12; ++attempt) {
            if (abortRequested()) {
                CloseHandle(hVol);
                return fail(QStringLiteral("Write aborted."));
            }
            DWORD bytes = 0;
            if (DeviceIoControl(hVol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes, nullptr)) {
                locked = true;
                break;
            }
            lastErr = GetLastError();
            QThread::msleep(250);
        }
        if (!locked) {
            CloseHandle(hVol);
            return fail(QStringLiteral("Drive is in use by another program (%1). Close Explorer windows and try again.")
                            .arg(winErrorString(lastErr)));
        }

        DWORD bytes = 0;
        DeviceIoControl(hVol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytes, nullptr);
        m_lockedVolumes.push_back(hVol);
    } while (FindNextVolumeW(find, volName, MAX_PATH));

    return true;
}

bool Flasher::openDevice()
{
    const QString dev = QStringLiteral("\\\\.\\PhysicalDrive%1").arg(m_diskNumber);
    HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(dev.utf16()),
                           GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_WRITE_THROUGH, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        return fail(QStringLiteral("Cannot open %1 for writing: %2").arg(dev, winErrorString(err)));
    }
    m_diskHandle = h;
    return true;
}

bool Flasher::writeIso()
{
    HANDLE isoHandle = CreateFileW(reinterpret_cast<LPCWSTR>(isoPath.utf16()), GENERIC_READ,
                                   FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (isoHandle == INVALID_HANDLE_VALUE)
        return fail(QStringLiteral("Cannot open ISO for reading: %1").arg(winErrorString(GetLastError())));

    struct HandleGuard {
        HANDLE h;
        ~HandleGuard() { CloseHandle(h); }
    } isoGuard{isoHandle};

    LARGE_INTEGER isoLen {};
    if (!GetFileSizeEx(isoHandle, &isoLen) || isoLen.QuadPart < 64 * 1024)
        return fail(QStringLiteral("Cannot stat ISO or ISO is too small"));
    const qint64 total = isoLen.QuadPart;
    if (static_cast<quint64>(total) > m_devSize)
        return fail(QStringLiteral("ISO is larger than the selected drive"));
    m_isoSize = total;

    if (!openDevice())
        return false;
    HANDLE devHandle = static_cast<HANDLE>(m_diskHandle);

    qint64 written = resumeOffset;
    if (written < 0 || written > total)
        written = 0;
    // Ensure resume offset is sector-aligned for Windows raw disk writes.
    if (written > 0 && written < total)
        written = (written / m_sectorSize) * m_sectorSize;

    const bool allowModifiedPt = (written == total);
    if (written > 0) {
        const auto readIso = [&](qint64 at, char *buf, size_t len) {
            return readAllAt(isoHandle, static_cast<quint64>(at), buf, len);
        };
        const auto readDev = [&](qint64 at, char *buf, size_t len) {
            return readDiskAligned(devHandle, m_sectorSize, static_cast<quint64>(at), buf, len);
        };
        if (!verifyWrittenPrefixIO(readIso, readDev, written, allowModifiedPt)) {
            closeDevice(false);
            return fail(QStringLiteral("Resume data does not match this drive. Start the write again."), true);
        }
    }
    if (written == total) {
        m_resumedFullImage = true;
        return true;
    }

    LARGE_INTEGER seekPos;
    seekPos.QuadPart = written;
    if (!SetFilePointerEx(isoHandle, seekPos, nullptr, FILE_BEGIN)) {
        closeDevice(false);
        return fail(QStringLiteral("Cannot seek ISO to resume offset"));
    }
    if (written > 0)
        emitMessage(proto::progress(written, total, QStringLiteral("Resuming write..."), true));

    constexpr size_t kBufSize = 16 * 1024 * 1024;
    QByteArray buffers[2] = {QByteArray(static_cast<int>(kBufSize), Qt::Uninitialized),
                             QByteArray(static_cast<int>(kBufSize), Qt::Uninitialized)};
    const qint64 syncEvery = 256ll * 1024 * 1024;
    qint64 lastSync = written;
    int lastPercent = total > 0 ? static_cast<int>((written * 100) / total) : 0;
    QElapsedTimer tick;
    tick.start();

    auto readIsoNext = [&](char *dst, qint64 want, DWORD *errOut) -> qint64 {
        const DWORD toRead = static_cast<DWORD>(std::min<qint64>(want, kBufSize));
        DWORD got = 0;
        if (!ReadFile(isoHandle, dst, toRead, &got, nullptr)) {
            if (errOut)
                *errOut = GetLastError();
            return -1;
        }
        return static_cast<qint64>(got);
    };

    DWORD readErr = 0;
    int slot = 0;
    qint64 pending = readIsoNext(buffers[0].data(), total - written, &readErr);
    if (pending < 0) {
        closeDevice(false);
        return fail(QStringLiteral("ISO read failed: %1").arg(winErrorString(readErr)));
    }

    std::mutex mtx;
    std::condition_variable cv;
    bool hasWork = false;
    bool stopWorker = false;
    int workSlot = 0;
    quint64 workOffset = 0;
    size_t workPaddedSize = 0;
    bool writeOk = true;
    DWORD writeErr = 0;

    std::thread writer([&] {
        std::unique_lock<std::mutex> lock(mtx);
        while (true) {
            cv.wait(lock, [&] { return hasWork || stopWorker; });
            if (!hasWork && stopWorker)
                break;
            const int activeSlot = workSlot;
            const quint64 activeOff = workOffset;
            const size_t activeLen = workPaddedSize;
            lock.unlock();
            DWORD err = 0;
            const bool ok = writeAllAt(devHandle, activeOff, buffers[activeSlot].constData(), activeLen, &err);
            lock.lock();
            if (!ok) {
                writeOk = false;
                writeErr = err;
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
        const qint64 writeSize = pending;
        size_t paddedSize = static_cast<size_t>(writeSize);
        const size_t rem = paddedSize % m_sectorSize;
        if (rem != 0) {
            const size_t pad = m_sectorSize - rem;
            if (paddedSize + pad <= kBufSize) {
                std::memset(buffers[writeSlot].data() + paddedSize, 0, pad);
                paddedSize += pad;
            }
        }
        {
            std::lock_guard<std::mutex> lock(mtx);
            workSlot = writeSlot;
            workOffset = static_cast<quint64>(written);
            workPaddedSize = paddedSize;
            hasWork = true;
        }
        cv.notify_one();

        slot ^= 1;
        const qint64 remaining = total - written - writeSize;
        qint64 next = 0;
        readErr = 0;
        if (remaining > 0 && !abortRequested())
            next = readIsoNext(buffers[slot].data(), remaining, &readErr);

        {
            std::unique_lock<std::mutex> lock(mtx);
            cv.wait(lock, [&] { return !hasWork; });
        }

        if (!writeOk) {
            closeDevice(false);
            return fail(QStringLiteral("Device write failed: %1").arg(winErrorString(writeErr)));
        }
        if (abortRequested()) {
            closeDevice(false);
            return fail(QStringLiteral("Write aborted."));
        }
        if (next < 0) {
            closeDevice(false);
            return fail(QStringLiteral("ISO read failed: %1").arg(winErrorString(readErr)));
        }

        written += writeSize;
        const int percent = total > 0 ? static_cast<int>((written * 100) / total) : 100;
        const bool syncNow = (written - lastSync) >= syncEvery || written == total;
        const bool showNow = syncNow || percent != lastPercent || tick.elapsed() >= 250;
        if (syncNow) {
            if (!FlushFileBuffers(devHandle)) {
                const DWORD err = GetLastError();
                closeDevice(false);
                return fail(QStringLiteral("Flush failed: %1").arg(winErrorString(err)));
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

    if (written != total) {
        closeDevice(false);
        return fail(QStringLiteral("ISO ended early at %1 of %2 bytes").arg(written).arg(total));
    }
    return true;
}

bool Flasher::createDataPartition()
{
    if (!m_diskHandle && !openDevice())
        return false;
    HANDLE devHandle = static_cast<HANDLE>(m_diskHandle);

    parttable::DiskIO io;
    io.totalBytes = m_devSize;
    io.sectorSize = m_sectorSize;
    io.readAt = [&](quint64 offset, char *buf, size_t len) {
        return readAllAt(devHandle, offset, buf, len);
    };
    io.writeAt = [&](quint64 offset, const char *buf, size_t len) {
        return writeAllAt(devHandle, offset, buf, len);
    };

    int partno = 0;
    quint64 startBytes = 0;
    QString err;
    if (!parttable::partitionDisk(io, filesystem, sanitizedLabel(), m_isoSize,
                                  m_resumedFullImage, &partno, &startBytes, &err)) {
        return fail(err);
    }

    FlushFileBuffers(devHandle);
    DWORD bytes = 0;
    DeviceIoControl(devHandle, IOCTL_DISK_UPDATE_PROPERTIES, nullptr, 0, nullptr, 0, &bytes, nullptr);
    closeDevice(true);

    m_dataPartno = partno;
    m_dataPartStartBytes = startBytes;
    if (m_dataPartno <= 0)
        m_dataPartition.clear();
    else
        m_dataPartition = QStringLiteral("Disk %1 Partition %2").arg(m_diskNumber).arg(m_dataPartno);
    return true;
}

bool Flasher::formatDataPartition()
{
    if (abortRequested())
        return fail(QStringLiteral("Write aborted."));

    const QString label = sanitizedLabel();
    const QString labelArg = label.isEmpty()
        ? QString()
        : QStringLiteral(" -NewFileSystemLabel %1").arg(psSingleQuoted(label));

    const QString script = QStringLiteral(
        "$ErrorActionPreference = 'Stop'; "
        "Update-Disk -Number %1 -ErrorAction SilentlyContinue; "
        "$p = $null; "
        "for ($i = 0; $i -lt 40; $i++) { "
        "  $p = Get-Partition -DiskNumber %1 -ErrorAction SilentlyContinue | "
        "    Where-Object { $_.Offset -eq %2 } | Select-Object -First 1; "
        "  if ($p) { break }; "
        "  Start-Sleep -Milliseconds 500; "
        "  Update-Disk -Number %1 -ErrorAction SilentlyContinue; "
        "}; "
        "if (-not $p) { $p = Get-Partition -DiskNumber %1 -PartitionNumber %3 -ErrorAction Stop }; "
        "Format-Volume -Partition $p -FileSystem %4%5 -Confirm:$false -Force | Out-Null; "
        "$p = Get-Partition -DiskNumber %1 | Where-Object { $_.Offset -eq $p.Offset } | Select-Object -First 1; "
        "if (-not $p.DriveLetter) { "
        "  Add-PartitionAccessPath -InputObject $p -AssignDriveLetter -ErrorAction SilentlyContinue; "
        "  $p = Get-Partition -DiskNumber %1 | Where-Object { $_.Offset -eq $p.Offset } | Select-Object -First 1; "
        "}; "
        "if ($p.DriveLetter) { Write-Output ($p.DriveLetter + ':') } "
        "else { Write-Output ('Disk %1 Partition ' + $p.PartitionNumber) }")
                               .arg(m_diskNumber)
                               .arg(m_dataPartStartBytes)
                               .arg(m_dataPartno)
                               .arg(winFsName(filesystem), labelArg);

    QProcess proc;
    proc.start(QStringLiteral("powershell.exe"),
               {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
                QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                QStringLiteral("-Command"), script});
    if (!proc.waitForStarted(10000))
        return fail(QStringLiteral("Could not launch PowerShell to format leftover space"));

    QElapsedTimer timer;
    timer.start();
    while (!proc.waitForFinished(100)) {
        if (abortRequested()) {
            proc.kill();
            proc.waitForFinished(1000);
            return fail(QStringLiteral("Write aborted."));
        }
        if (timer.elapsed() > 600000) {
            proc.kill();
            proc.waitForFinished(1000);
            return fail(QStringLiteral("Timed out while formatting leftover space"));
        }
    }

    const QString out = QString::fromLocal8Bit(proc.readAllStandardOutput()).trimmed();
    const QString err = QString::fromLocal8Bit(proc.readAllStandardError()).trimmed();
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
        return fail(QStringLiteral("Image written, but formatting leftover space failed: %1")
                        .arg(err.isEmpty() ? out : err));
    }
    if (!out.isEmpty())
        m_dataPartition = out.section(QLatin1Char('\n'), -1).trimmed();
    return true;
}
