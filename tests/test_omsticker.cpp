#include "BlockDevice.h"
#include "DeviceScanner.h"
#include "FlashSession.h"
#include "Flasher.h"
#include "IsoDownloader.h"
#include "PartitionTable.h"
#include "Protocol.h"
#include "WriteCheckpoint.h"

#ifndef Q_OS_WIN
#include "UDisks.h"
#ifndef OMSTICKER_NO_LIBFDISK
#include <libfdisk.h>
#endif
#include <fcntl.h>
#include <unistd.h>
#endif

#include <QDir>
#include <QFile>
#include <QProcess>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

namespace {

bool runCommand(const QString &program, const QStringList &args, const QByteArray &stdinData = {},
                QByteArray *stdoutOut = nullptr)
{
    QProcess proc;
    proc.start(program, args);
    if (!proc.waitForStarted(5000))
        return false;
    if (!stdinData.isEmpty()) {
        proc.write(stdinData);
        proc.closeWriteChannel();
    }
    if (!proc.waitForFinished(10000)) {
        proc.kill();
        proc.waitForFinished(1000);
        return false;
    }
    if (stdoutOut)
        *stdoutOut = proc.readAllStandardOutput();
    return proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
}

parttable::DiskIO fileDiskIO(QFile &file, quint32 sectorSize = 512)
{
    parttable::DiskIO io;
    io.totalBytes = static_cast<quint64>(file.size());
    io.sectorSize = sectorSize;
    io.readAt = [&file](quint64 offset, char *buf, size_t len) {
        return file.seek(static_cast<qint64>(offset))
            && file.read(buf, static_cast<qint64>(len)) == static_cast<qint64>(len);
    };
    io.writeAt = [&file](quint64 offset, const char *buf, size_t len) {
        return file.seek(static_cast<qint64>(offset))
            && file.write(buf, static_cast<qint64>(len)) == static_cast<qint64>(len);
    };
    return io;
}

// Builds a minimal valid GPT disk image purely in memory/file (works on both Linux and Windows)
bool createSyntheticGptImage(const QString &path, qint64 isoSizeBytes, qint64 diskSizeBytes)
{
    constexpr quint32 kSec = 512;
    const quint64 isoSectors = static_cast<quint64>(isoSizeBytes) / kSec;
    QFile f(path);
    if (!f.open(QIODevice::ReadWrite | QIODevice::Truncate))
        return false;
    if (!f.resize(diskSizeBytes))
        return false;

    QByteArray mbr(kSec, '\0');
    mbr[446 + 4] = static_cast<char>(0xEE);
    parttable::writeLe32(mbr.data() + 446 + 8, 1);
    parttable::writeLe32(mbr.data() + 446 + 12, static_cast<quint32>(isoSectors - 1));
    mbr[510] = static_cast<char>(0x55);
    mbr[511] = static_cast<char>(0xAA);

    QByteArray entries(128 * 128, '\0');
    parttable::fillGptTypeGuid(entries.data(), QStringLiteral("ext4"));
    parttable::fillRandomGuid(entries.data() + 16);
    parttable::writeLe64(entries.data() + 32, 2048);
    parttable::writeLe64(entries.data() + 40, 2048 + 4096 - 1);

    const quint32 arrayCrc = parttable::crc32(entries.constData(), static_cast<size_t>(entries.size()));
    QByteArray hdr(kSec, '\0');
    std::memcpy(hdr.data(), "EFI PART", 8);
    parttable::writeLe32(hdr.data() + 8, 0x00010000u);
    parttable::writeLe32(hdr.data() + 12, 92);
    parttable::writeLe64(hdr.data() + 24, 1);
    parttable::writeLe64(hdr.data() + 32, isoSectors - 1);
    parttable::writeLe64(hdr.data() + 40, 34);
    parttable::writeLe64(hdr.data() + 48, isoSectors - 34);
    parttable::fillRandomGuid(hdr.data() + 56);
    parttable::writeLe64(hdr.data() + 72, 2);
    parttable::writeLe32(hdr.data() + 80, 128);
    parttable::writeLe32(hdr.data() + 84, 128);
    parttable::writeLe32(hdr.data() + 88, arrayCrc);
    parttable::writeLe32(hdr.data() + 16, parttable::crc32(hdr.constData(), 92));

    return f.seek(0) && f.write(mbr) == mbr.size()
        && f.seek(kSec) && f.write(hdr) == hdr.size()
        && f.seek(2 * kSec) && f.write(entries) == entries.size()
        && f.flush();
}

bool createSyntheticMbrImage(const QString &path, qint64 diskSizeBytes)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadWrite | QIODevice::Truncate))
        return false;
    if (!f.resize(diskSizeBytes))
        return false;
    QByteArray mbr(512, '\0');
    mbr[446 + 4] = static_cast<char>(0xEF);
    parttable::writeLe32(mbr.data() + 446 + 8, 2048);
    parttable::writeLe32(mbr.data() + 446 + 12, 4096);
    mbr[510] = static_cast<char>(0x55);
    mbr[511] = static_cast<char>(0xAA);
    return f.seek(0) && f.write(mbr) == mbr.size() && f.flush();
}

#if !defined(Q_OS_WIN) && !defined(OMSTICKER_NO_LIBFDISK)
bool createDiskImage(const QString &path, qint64 isoSizeBytes, qint64 diskSizeBytes,
                     const QByteArray &sfdiskScript)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    if (!f.resize(isoSizeBytes))
        return false;
    f.close();
    if (!runCommand(QStringLiteral("sfdisk"), {path}, sfdiskScript))
        return false;
    QFile grow(path);
    if (!grow.open(QIODevice::ReadWrite))
        return false;
    return grow.resize(diskSizeBytes);
}

QString gptPartitionTypeGuid(const QString &imagePath, int partnoOneBased)
{
    const int fd = ::open(QFile::encodeName(imagePath).constData(), O_RDONLY);
    if (fd < 0)
        return {};
    struct fdisk_context *cxt = fdisk_new_context();
    fdisk_disable_dialogs(cxt, 1);
    QString guid;
    if (fdisk_assign_device_by_fd(cxt, fd, imagePath.toUtf8().constData(), 1) == 0) {
        struct fdisk_table *tb = nullptr;
        if (fdisk_get_partitions(cxt, &tb) == 0 && tb) {
            struct fdisk_partition *pa = fdisk_table_get_partition_by_partno(
                tb, static_cast<size_t>(partnoOneBased - 1));
            if (pa) {
                struct fdisk_parttype *pt = fdisk_partition_get_type(pa);
                if (pt && fdisk_parttype_get_string(pt))
                    guid = QString::fromUtf8(fdisk_parttype_get_string(pt)).toUpper();
            }
            fdisk_unref_table(tb);
        }
        fdisk_deassign_device(cxt, 1);
    } else {
        ::close(fd);
    }
    fdisk_unref_context(cxt);
    return guid;
}

unsigned int dosPartitionTypeCode(const QString &imagePath, int partnoOneBased)
{
    const int fd = ::open(QFile::encodeName(imagePath).constData(), O_RDONLY);
    if (fd < 0)
        return 0xffff;
    struct fdisk_context *cxt = fdisk_new_context();
    fdisk_disable_dialogs(cxt, 1);
    unsigned int code = 0xffff;
    if (fdisk_assign_device_by_fd(cxt, fd, imagePath.toUtf8().constData(), 1) == 0) {
        struct fdisk_table *tb = nullptr;
        if (fdisk_get_partitions(cxt, &tb) == 0 && tb) {
            struct fdisk_partition *pa = fdisk_table_get_partition_by_partno(
                tb, static_cast<size_t>(partnoOneBased - 1));
            if (pa) {
                struct fdisk_parttype *pt = fdisk_partition_get_type(pa);
                if (pt)
                    code = fdisk_parttype_get_code(pt);
            }
            fdisk_unref_table(tb);
        }
        fdisk_deassign_device(cxt, 1);
    } else {
        ::close(fd);
    }
    fdisk_unref_context(cxt);
    return code;
}
#endif

}

class OmStickerTests : public QObject
{
    Q_OBJECT

private slots:
    void testBlockDeviceHelpers()
    {
        QVERIFY(isChildBlockDevice(QStringLiteral("/dev/sda"), QStringLiteral("/dev/sda")));
        QVERIFY(isChildBlockDevice(QStringLiteral("/dev/sda"), QStringLiteral("/dev/sda1")));
        QVERIFY(isChildBlockDevice(QStringLiteral("/dev/sda"), QStringLiteral("/dev/sda12")));
        QVERIFY(!isChildBlockDevice(QStringLiteral("/dev/sda"), QStringLiteral("/dev/sda0")));
        QVERIFY(!isChildBlockDevice(QStringLiteral("/dev/sda"), QStringLiteral("/dev/sdb1")));
        QVERIFY(!isChildBlockDevice(QStringLiteral("/dev/sda"), QStringLiteral("/dev/sdaa1")));
        QVERIFY(!isChildBlockDevice(QStringLiteral("/dev/sda"), QStringLiteral("/dev/sda1foo")));
        QVERIFY(!isChildBlockDevice(QStringLiteral("/dev/sda"), QString()));

        QVERIFY(isChildBlockDevice(QStringLiteral("/dev/nvme0n1"), QStringLiteral("/dev/nvme0n1p1")));
        QVERIFY(isChildBlockDevice(QStringLiteral("/dev/nvme0n1"), QStringLiteral("/dev/nvme0n1p15")));
        QVERIFY(!isChildBlockDevice(QStringLiteral("/dev/nvme0n1"), QStringLiteral("/dev/nvme0n11")));
        QVERIFY(!isChildBlockDevice(QStringLiteral("/dev/nvme0n1"), QStringLiteral("/dev/nvme0n1p0")));
        QVERIFY(!isChildBlockDevice(QStringLiteral("/dev/nvme0n1"), QStringLiteral("/dev/nvme0n1p")));
        QVERIFY(isChildBlockDevice(QStringLiteral("/dev/mmcblk0"), QStringLiteral("/dev/mmcblk0p2")));

        QCOMPARE(unescapeMountField(QStringLiteral("/mnt/my\\040usb\\011tab\\012nl\\134slash")),
                 QStringLiteral("/mnt/my usb\ttab\nnl\\slash"));
        QCOMPARE(unescapeMountField(QStringLiteral("/mnt/\\134040")), QStringLiteral("/mnt/\\040"));
    }

    void testWindowsDriveJsonParsing()
    {
        const QByteArray multi = R"([
            {"path":"\\\\.\\PHYSICALDRIVE1","model":"SanDisk Ultra","vendor":"SanDisk","serial":"ABC123","size":31914983424,"usb":true,"removable":true},
            {"path":"\\\\.\\PHYSICALDRIVE2","model":"Empty Card","vendor":"","serial":"","size":0,"usb":true,"removable":true}
        ])";
        const auto drives = DeviceScanner::parseWindowsJson(multi);
        QCOMPARE(drives.size(), 1);
        QCOMPARE(drives.first().path, QStringLiteral("\\\\.\\PHYSICALDRIVE1"));
        QCOMPARE(drives.first().model, QStringLiteral("SanDisk Ultra"));
        QCOMPARE(drives.first().serial, QStringLiteral("ABC123"));
        QCOMPARE(drives.first().sizeBytes, 31914983424ll);

        const QByteArray single = R"({"path":"\\\\.\\PHYSICALDRIVE3","model":"Samsung T7","vendor":"","serial":"S7","size":500000000000,"usb":true,"removable":false})";
        const auto singleList = DeviceScanner::parseWindowsJson(single);
        QCOMPARE(singleList.size(), 1);
        QCOMPARE(singleList.first().path, QStringLiteral("\\\\.\\PHYSICALDRIVE3"));

        QCOMPARE(DeviceScanner::parseWindowsJson("[]").size(), 0);
    }

    void testSanitizeVolumeLabel()
    {
        QCOMPARE(Flasher::sanitizeVolumeLabel(QStringLiteral("   "), QStringLiteral("exfat")), QString());
        QCOMPARE(Flasher::sanitizeVolumeLabel(QStringLiteral("OMARCHY_DATA_EXTRA"), QStringLiteral("exfat")),
                 QStringLiteral("OMARCHY_DAT"));
        QCOMPARE(Flasher::sanitizeVolumeLabel(QStringLiteral("a*b?c/d:e"), QStringLiteral("exfat")),
                 QStringLiteral("abcde"));

        QCOMPARE(Flasher::sanitizeVolumeLabel(QStringLiteral("my*label.12345"), QStringLiteral("fat32")),
                 QStringLiteral("MYLABEL1234"));
        QVERIFY(Flasher::sanitizeVolumeLabel(QStringLiteral("OMARCHY_DATA"), QStringLiteral("fat32")).toUtf8().size() <= 11);

        const QString xfsLabel = Flasher::sanitizeVolumeLabel(QStringLiteral("café_omarchy_usb"), QStringLiteral("xfs"));
        QVERIFY(xfsLabel.toUtf8().size() <= 12);
        QCOMPARE(QString::fromUtf8(xfsLabel.toUtf8()), xfsLabel);

        const QString ext4Emoji = Flasher::sanitizeVolumeLabel(
            QString::fromUtf8("\xF0\x9F\x94\xA5\xF0\x9F\x94\xA5\xF0\x9F\x94\xA5\xF0\x9F\x94\xA5\xF0\x9F\x94\xA5"),
            QStringLiteral("ext4"));
        QCOMPARE(ext4Emoji.toUtf8().size(), 16);

#ifndef Q_OS_WIN
        if (!QStandardPaths::findExecutable(QStringLiteral("mkfs.exfat")).isEmpty()) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const QString img = dir.filePath(QStringLiteral("exfat.img"));
            QFile f(img);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QVERIFY(f.resize(16 * 1024 * 1024));
            f.close();
            const QString sanitized = Flasher::sanitizeVolumeLabel(
                QStringLiteral("OMARCHY_DATA_2026"), QStringLiteral("exfat"));
            QCOMPARE(sanitized.size(), 11);
            QVERIFY(runCommand(QStringLiteral("mkfs.exfat"), {QStringLiteral("-L"), sanitized, img}));
        }
#endif
    }

    void testVerifyWrittenPrefix()
    {
        constexpr qint64 kSize = 3 * 1024 * 1024;
        QByteArray isoData(kSize, '\0');
        for (int i = 0; i < kSize; ++i)
            isoData[i] = static_cast<char>((i * 31 + 7) & 0xff);
        isoData.replace(32769, 5, "CD001");
        QByteArray devData = isoData;

        auto readBuf = [](const QByteArray &src) {
            return [&src](qint64 at, char *dst, size_t len) {
                if (at < 0 || at + static_cast<qint64>(len) > src.size())
                    return false;
                std::memcpy(dst, src.constData() + at, len);
                return true;
            };
        };

        QVERIFY(Flasher::verifyWrittenPrefixIO(readBuf(isoData), readBuf(devData), 512 * 1024, false));
        QVERIFY(Flasher::verifyWrittenPrefixIO(readBuf(isoData), readBuf(devData), kSize, false));

        // Simulate partition table rewrite in LBA 1..33 (bytes 512..17407)
        for (int i = 512; i < 512 + 16384; ++i)
            devData[i] = '\x5A';

        QVERIFY(!Flasher::verifyWrittenPrefixIO(readBuf(isoData), readBuf(devData), kSize, false));
        QVERIFY(Flasher::verifyWrittenPrefixIO(readBuf(isoData), readBuf(devData), kSize, true));

        // Corruption past 32 KiB must fail even when allowModifiedPartitionTable is true
        devData[32769] = 'X';
        QVERIFY(!Flasher::verifyWrittenPrefixIO(readBuf(isoData), readBuf(devData), kSize, true));
    }

    void testCrossPlatformPartitionTableGptAndMbr()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        constexpr qint64 kIsoSize = 32ll * 1024 * 1024;

        // 1. Aligned GPT + resume detection
        {
            const QString img = dir.filePath(QStringLiteral("pt_gpt_aligned.img"));
            QVERIFY(createSyntheticGptImage(img, kIsoSize, 64ll * 1024 * 1024));
            QFile f(img);
            QVERIFY(f.open(QIODevice::ReadWrite));
            int partno = 0;
            quint64 startBytes = 0;
            QString err;
            QVERIFY2(parttable::partitionDisk(fileDiskIO(f), QStringLiteral("exfat"),
                                              QStringLiteral("OMARCHY"), kIsoSize, false,
                                              &partno, &startBytes, &err),
                     qPrintable(err));
            QCOMPARE(partno, 2);
            QVERIFY(startBytes >= 6144ull * 512ull);
            f.flush();

            // Resume after partition was already added must find partition #2
            int resumePartno = 0;
            quint64 resumeStart = 0;
            QVERIFY2(parttable::partitionDisk(fileDiskIO(f), QStringLiteral("exfat"),
                                              QStringLiteral("OMARCHY"), kIsoSize, true,
                                              &resumePartno, &resumeStart, &err),
                     qPrintable(err));
            QCOMPARE(resumePartno, 2);
            QCOMPARE(resumeStart, startBytes);
            f.close();

#if !defined(Q_OS_WIN) && !defined(OMSTICKER_NO_LIBFDISK)
            if (!QStandardPaths::findExecutable(QStringLiteral("sfdisk")).isEmpty()) {
                QVERIFY(runCommand(QStringLiteral("sfdisk"), {QStringLiteral("-V"), img}));
                QCOMPARE(gptPartitionTypeGuid(img, 2),
                         QStringLiteral("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"));
            }
#elif !defined(Q_OS_WIN)
            if (!QStandardPaths::findExecutable(QStringLiteral("sfdisk")).isEmpty())
                QVERIFY(runCommand(QStringLiteral("sfdisk"), {QStringLiteral("-V"), img}));
#endif
        }

        // 2. Odd-sector GPT (131072 + 10 sectors)
        {
            const QString img = dir.filePath(QStringLiteral("pt_gpt_odd.img"));
            QVERIFY(createSyntheticGptImage(img, kIsoSize, (131072ll + 10) * 512));
            QFile f(img);
            QVERIFY(f.open(QIODevice::ReadWrite));
            int partno = 0;
            QString err;
            QVERIFY2(parttable::partitionDisk(fileDiskIO(f), QStringLiteral("ext4"),
                                              QStringLiteral("OMARCHY"), kIsoSize, false,
                                              &partno, nullptr, &err),
                     qPrintable(err));
            QCOMPARE(partno, 2);
            f.close();
#if !defined(Q_OS_WIN) && !defined(OMSTICKER_NO_LIBFDISK)
            if (!QStandardPaths::findExecutable(QStringLiteral("sfdisk")).isEmpty()) {
                QVERIFY(runCommand(QStringLiteral("sfdisk"), {QStringLiteral("-V"), img}));
                QCOMPARE(gptPartitionTypeGuid(img, 2),
                         QStringLiteral("0FC63DAF-8483-4772-8E79-3D69D8477DE4"));
            }
#elif !defined(Q_OS_WIN)
            if (!QStandardPaths::findExecutable(QStringLiteral("sfdisk")).isEmpty())
                QVERIFY(runCommand(QStringLiteral("sfdisk"), {QStringLiteral("-V"), img}));
#endif
        }

        // 3. MBR/DOS exfat, fat32, ext4
        struct MbrCase {
            QString fs;
            quint8 code;
        };
        for (const MbrCase &c : QList<MbrCase>{
                 {QStringLiteral("exfat"), 0x07u},
                 {QStringLiteral("fat32"), 0x0Cu},
                 {QStringLiteral("ext4"), 0x83u}}) {
            const QString img = dir.filePath(QStringLiteral("pt_mbr_%1.img").arg(c.fs));
            QVERIFY(createSyntheticMbrImage(img, 64ll * 1024 * 1024));
            QFile f(img);
            QVERIFY(f.open(QIODevice::ReadWrite));
            int partno = 0;
            QString err;
            QVERIFY2(parttable::partitionDisk(fileDiskIO(f), c.fs, QStringLiteral("OMARCHY"),
                                              kIsoSize, false, &partno, nullptr, &err),
                     qPrintable(err));
            QCOMPARE(partno, 2);
            QVERIFY(f.seek(446 + 16 + 4));
            char typeByte = 0;
            QCOMPARE(f.read(&typeByte, 1), qint64(1));
            QCOMPARE(static_cast<quint8>(typeByte), c.code);
            f.close();
#ifndef Q_OS_WIN
            if (!QStandardPaths::findExecutable(QStringLiteral("sfdisk")).isEmpty())
                QVERIFY(runCommand(QStringLiteral("sfdisk"), {QStringLiteral("-V"), img}));
#endif
        }

        // 4. Blank disk with no partition table must fail cleanly
        {
            const QString img = dir.filePath(QStringLiteral("pt_blank.img"));
            QFile f(img);
            QVERIFY(f.open(QIODevice::ReadWrite));
            QVERIFY(f.resize(64ll * 1024 * 1024));
            int partno = -1;
            QString err;
            QVERIFY(!parttable::partitionDisk(fileDiskIO(f), QStringLiteral("exfat"),
                                              QStringLiteral("OMARCHY"), kIsoSize, false,
                                              &partno, nullptr, &err));
            QVERIFY(err.contains(QStringLiteral("partition table")));
        }
    }

#ifndef Q_OS_WIN
    void testUDisksObjectPathEncoding()
    {
        QCOMPARE(UDisks::encodeBlockObjectName(QStringLiteral("sda")), QStringLiteral("sda"));
        QCOMPARE(UDisks::encodeBlockObjectName(QStringLiteral("nvme0n1p2")), QStringLiteral("nvme0n1p2"));
        QCOMPARE(UDisks::encodeBlockObjectName(QStringLiteral("dm-0")), QStringLiteral("dm_2d0"));
        QCOMPARE(UDisks::encodeBlockObjectName(QStringLiteral("disk.1")), QStringLiteral("disk_2e1"));

        UDisks udisks;
        QCOMPARE(udisks.blockPath(QStringLiteral("/dev/dm-0")),
                 QStringLiteral("/org/freedesktop/UDisks2/block_devices/dm_2d0"));
    }

#if !defined(Q_OS_WIN) && !defined(OMSTICKER_NO_LIBFDISK)
    void testLibfdiskPartitionDiskImage()
    {
        if (QStandardPaths::findExecutable(QStringLiteral("sfdisk")).isEmpty())
            QSKIP("sfdisk not installed");

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        constexpr qint64 kIsoSize = 32ll * 1024 * 1024;

        // Aligned GPT + resume
        const QString img = dir.filePath(QStringLiteral("gpt_aligned.img"));
        QVERIFY(createDiskImage(img, kIsoSize, 64ll * 1024 * 1024,
                                "label: gpt\nstart=2048, size=4096, type=linux\n"));
        int fd = ::open(QFile::encodeName(img).constData(), O_RDWR);
        QVERIFY(fd >= 0);
        int partno = 0;
        QString err;
        QVERIFY2(Flasher::partitionDiskImage(fd, img, QStringLiteral("exfat"),
                                             QStringLiteral("OMARCHY"), kIsoSize, false, &partno, &err),
                 qPrintable(err));
        QCOMPARE(partno, 2);
        ::close(fd);
        QCOMPARE(gptPartitionTypeGuid(img, partno), QStringLiteral("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"));
        QVERIFY(runCommand(QStringLiteral("sfdisk"), {QStringLiteral("-V"), img}));

        fd = ::open(QFile::encodeName(img).constData(), O_RDWR);
        QVERIFY(fd >= 0);
        partno = 0;
        QVERIFY2(Flasher::partitionDiskImage(fd, img, QStringLiteral("exfat"),
                                             QStringLiteral("OMARCHY"), kIsoSize, true, &partno, &err),
                 qPrintable(err));
        QCOMPARE(partno, 2);
        ::close(fd);

        // Odd-sector GPT (131072 + 10 sectors)
        const QString oddImg = dir.filePath(QStringLiteral("gpt_odd.img"));
        QVERIFY(createDiskImage(oddImg, kIsoSize, (131072ll + 10) * 512,
                                "label: gpt\nstart=2048, size=4096, type=linux\n"));
        fd = ::open(QFile::encodeName(oddImg).constData(), O_RDWR);
        QVERIFY(fd >= 0);
        partno = 0;
        QVERIFY2(Flasher::partitionDiskImage(fd, oddImg, QStringLiteral("ext4"),
                                             QStringLiteral("OMARCHY"), kIsoSize, false, &partno, &err),
                 qPrintable(err));
        QCOMPARE(partno, 2);
        ::close(fd);
        QCOMPARE(gptPartitionTypeGuid(oddImg, partno), QStringLiteral("0FC63DAF-8483-4772-8E79-3D69D8477DE4"));
        QVERIFY(runCommand(QStringLiteral("sfdisk"), {QStringLiteral("-V"), oddImg}));

        // DOS/MBR types
        for (const auto &pair : QList<QPair<QString, unsigned int>>{
                 {QStringLiteral("exfat"), 0x07u},
                 {QStringLiteral("fat32"), 0x0cu},
                 {QStringLiteral("ext4"), 0x83u}}) {
            const QString dosImg = dir.filePath(QStringLiteral("dos_%1.img").arg(pair.first));
            QVERIFY(createDiskImage(dosImg, kIsoSize, 64ll * 1024 * 1024,
                                    "label: dos\nstart=2048, size=4096, type=ef\n"));
            fd = ::open(QFile::encodeName(dosImg).constData(), O_RDWR);
            QVERIFY(fd >= 0);
            partno = 0;
            QVERIFY2(Flasher::partitionDiskImage(fd, dosImg, pair.first, QStringLiteral("OMARCHY"),
                                                 kIsoSize, false, &partno, &err),
                     qPrintable(err));
            QCOMPARE(partno, 2);
            ::close(fd);
            QCOMPARE(dosPartitionTypeCode(dosImg, partno), pair.second);
            QVERIFY(runCommand(QStringLiteral("sfdisk"), {QStringLiteral("-V"), dosImg}));
        }

        // Tight disk (< 16 MiB leftover) returns partno == 0
        const QString tightImg = dir.filePath(QStringLiteral("tight.img"));
        QVERIFY(createDiskImage(tightImg, kIsoSize, 34ll * 1024 * 1024,
                                "label: gpt\nstart=2048, size=60000, type=linux\n"));
        fd = ::open(QFile::encodeName(tightImg).constData(), O_RDWR);
        QVERIFY(fd >= 0);
        partno = -1;
        QVERIFY2(Flasher::partitionDiskImage(fd, tightImg, QStringLiteral("exfat"),
                                             QStringLiteral("OMARCHY"), kIsoSize, false, &partno, &err),
                 qPrintable(err));
        QCOMPARE(partno, 0);
        ::close(fd);
    }
#endif
#endif

    void testWriteCheckpoint()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("checkpoints.json"));

        WriteCheckpoint cp;
        cp.isoPath = QStringLiteral("/tmp/omarchy-4.0.6.iso");
        cp.isoSize = 1000000;
        cp.isoMtime = 1700000000;
        cp.devicePath = QStringLiteral("/dev/sdb");
        cp.deviceSerial = QStringLiteral("SERIAL123");
        cp.deviceSize = 32000000000;
        cp.offset = 500000;

        saveWriteCheckpoint(cp, path);
        const auto loaded = loadWriteCheckpoints(path);
        QCOMPARE(loaded.size(), 1);
        QVERIFY(loaded.first().matches(cp.isoPath, cp.isoSize, cp.isoMtime,
                                       QStringLiteral("/dev/sdc"), QStringLiteral("SERIAL123"),
                                       cp.deviceSize));
        QVERIFY(!loaded.first().matches(cp.isoPath, cp.isoSize, cp.isoMtime,
                                        QStringLiteral("/dev/sdb"), QStringLiteral("DIFFERENT"),
                                        cp.deviceSize));
        QVERIFY(!loaded.first().matches(cp.isoPath, cp.isoSize + 1, cp.isoMtime,
                                        QStringLiteral("/dev/sdb"), QStringLiteral("SERIAL123"),
                                        cp.deviceSize));

        for (int i = 0; i < 10; ++i) {
            WriteCheckpoint extra = cp;
            extra.devicePath = QStringLiteral("/dev/sd%1").arg(QLatin1Char('a' + i));
            extra.deviceSerial = QStringLiteral("SER_%1").arg(i);
            saveWriteCheckpoint(extra, path);
        }
        QCOMPARE(loadWriteCheckpoints(path).size(), 8);

        for (const WriteCheckpoint &item : loadWriteCheckpoints(path))
            clearWriteCheckpoint(item, path);
        QVERIFY(!QFile::exists(path));
    }

    void testIsoDownloaderParsing()
    {
        QCOMPARE(IsoDownloader::versionFromFileName(QStringLiteral("omarchy-4.10.2.iso")),
                 QStringLiteral("4.10.2"));
        QVERIFY(IsoDownloader::trustedIsoUrl(QStringLiteral("https://iso.omarchy.org/omarchy-4.0.6.iso")));
        QVERIFY(!IsoDownloader::trustedIsoUrl(QStringLiteral("http://iso.omarchy.org/omarchy-4.0.6.iso")));
        QVERIFY(!IsoDownloader::trustedIsoUrl(QStringLiteral("https://evil.example/omarchy-4.0.6.iso")));
        QVERIFY(!IsoDownloader::trustedIsoUrl(QStringLiteral("https://iso.omarchy.org/omarchy-4.0.6.iso?x=1")));

        QVERIFY(IsoDownloader::newerVersion(QStringLiteral("4.10.0"), QStringLiteral("4.2.9")));
        QVERIFY(IsoDownloader::newerVersion(QStringLiteral("4.0.6.1"), QStringLiteral("4.0.6")));
        QVERIFY(!IsoDownloader::newerVersion(QStringLiteral("4.0.6"), QStringLiteral("4.0.6")));

        const QString html = QStringLiteral(
            "<a href=\"https://iso.omarchy.org/omarchy-4.0.5.iso\">old</a>"
            "<a href=\"https://evil.org/omarchy-9.9.9.iso\">evil</a>"
            "<a href=\"https://iso.omarchy.org/omarchy-4.10.1.iso\">new</a>"
            "<a href=\"https://iso.omarchy.org/omarchy-4.2.0.iso\">mid</a>");
        QCOMPARE(IsoDownloader::newestIsoUrl(html),
                 QStringLiteral("https://iso.omarchy.org/omarchy-4.10.1.iso"));

        const QByteArray validHash = QByteArray(64, 'A') + "  omarchy-4.10.1.iso\n";
        QCOMPARE(IsoDownloader::parseSha256(validHash), QString(64, QLatin1Char('a')));
        QCOMPARE(IsoDownloader::parseSha256("not-a-hash"), QString());
        QCOMPARE(IsoDownloader::parseSha256(QByteArray(63, 'a')), QString());
        QCOMPARE(IsoDownloader::parseSha256(QByteArray(64, 'g')), QString());
    }

    void testFlashSessionFramingAndErrors()
    {
        FlashSession session;
        QSignalSpy statusSpy(&session, &FlashSession::statusChanged);
        QSignalSpy progressSpy(&session, &FlashSession::progressChanged);
        QSignalSpy finishedSpy(&session, &FlashSession::finished);

        const QByteArray msg1 = proto::status(QStringLiteral("Writing image..."));
        const QByteArray msg2 = proto::progress(150, 100, QStringLiteral("Writing..."), true);
        const QByteArray msg3 = proto::done(QStringLiteral("/dev/sdb3"), QStringLiteral("exfat")).trimmed();

        session.processOutputBytes(msg1 + msg2.left(10), false);
        QCOMPARE(statusSpy.count(), 1);
        QCOMPARE(progressSpy.count(), 0);

        session.processOutputBytes(msg2.mid(10) + msg3, true);
        QCOMPARE(progressSpy.count(), 1);
        QCOMPARE(progressSpy.first().at(0).toInt(), 100);
        QCOMPARE(progressSpy.first().at(3).toBool(), true);
        QCOMPARE(finishedSpy.count(), 1);
        QCOMPARE(finishedSpy.first().at(0).toBool(), true);
        QVERIFY(finishedSpy.first().at(1).toString().contains(QStringLiteral("/dev/sdb3")));

#ifndef Q_OS_WIN
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString nonExec = dir.filePath(QStringLiteral("not-executable"));
        QFile f(nonExec);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("not a binary");
        f.close();
        QFile::setPermissions(nonExec, QFileDevice::ReadOwner | QFileDevice::WriteOwner);

        const QByteArray prevEnv = qgetenv("OMSTICKER_HELPER");
        qputenv("OMSTICKER_HELPER", nonExec.toUtf8());
        FlashSession failSession;
        QSignalSpy failSpy(&failSession, &FlashSession::finished);
        failSession.start(QStringLiteral("/tmp/a.iso"), QStringLiteral("/dev/sdb"),
                          QStringLiteral("exfat"), QStringLiteral("OMARCHY"), true, 0);
        QVERIFY(failSpy.wait(2000));
        QCOMPARE(failSpy.first().at(0).toBool(), false);
        if (prevEnv.isEmpty())
            qunsetenv("OMSTICKER_HELPER");
        else
            qputenv("OMSTICKER_HELPER", prevEnv);
#endif
    }

    void testHelperRejectsBadOffset()
    {
#ifdef Q_OS_WIN
        const QString helperName = QStringLiteral("omsticker-helper.exe");
#else
        const QString helperName = QStringLiteral("omsticker-helper");
#endif
        const QString helper = QDir(QCoreApplication::applicationDirPath()).filePath(helperName);
        if (!QFile::exists(helper))
            QSKIP("omsticker-helper binary not found next to test binary");

        QProcess proc;
        proc.start(helper, {QStringLiteral("flash"), QStringLiteral("--offset"), QStringLiteral("abc")});
        QVERIFY(proc.waitForFinished(5000));
        QCOMPARE(proc.exitCode(), 1);
        const QJsonDocument doc = QJsonDocument::fromJson(proc.readAllStandardOutput().trimmed());
        QVERIFY(doc.isObject());
        QCOMPARE(doc.object().value(QStringLiteral("type")).toString(), QStringLiteral("error"));
        QVERIFY(doc.object().value(QStringLiteral("message")).toString().contains(QStringLiteral("offset")));
    }
};

QTEST_GUILESS_MAIN(OmStickerTests)
#include "test_omsticker.moc"
