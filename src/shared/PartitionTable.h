#pragma once

#include <QByteArray>
#include <QRandomGenerator>
#include <QString>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>

namespace parttable {

struct DiskIO {
    quint64 totalBytes = 0;
    quint32 sectorSize = 512;
    std::function<bool(quint64 offset, char *buf, size_t len)> readAt;
    std::function<bool(quint64 offset, const char *buf, size_t len)> writeAt;
};

inline quint32 crc32(const void *data, size_t len)
{
    const auto *bytes = static_cast<const quint8 *>(data);
    quint32 crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= bytes[i];
        for (int b = 0; b < 8; ++b)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

inline quint16 readLe16(const char *p)
{
    const auto *b = reinterpret_cast<const quint8 *>(p);
    return static_cast<quint16>(b[0] | (quint16(b[1]) << 8));
}

inline quint32 readLe32(const char *p)
{
    const auto *b = reinterpret_cast<const quint8 *>(p);
    return quint32(b[0]) | (quint32(b[1]) << 8) | (quint32(b[2]) << 16) | (quint32(b[3]) << 24);
}

inline quint64 readLe64(const char *p)
{
    return quint64(readLe32(p)) | (quint64(readLe32(p + 4)) << 32);
}

inline void writeLe16(char *p, quint16 v)
{
    auto *b = reinterpret_cast<quint8 *>(p);
    b[0] = static_cast<quint8>(v & 0xFFu);
    b[1] = static_cast<quint8>((v >> 8) & 0xFFu);
}

inline void writeLe32(char *p, quint32 v)
{
    auto *b = reinterpret_cast<quint8 *>(p);
    b[0] = static_cast<quint8>(v & 0xFFu);
    b[1] = static_cast<quint8>((v >> 8) & 0xFFu);
    b[2] = static_cast<quint8>((v >> 16) & 0xFFu);
    b[3] = static_cast<quint8>((v >> 24) & 0xFFu);
}

inline void writeLe64(char *p, quint64 v)
{
    writeLe32(p, static_cast<quint32>(v & 0xFFFFFFFFull));
    writeLe32(p + 4, static_cast<quint32>(v >> 32));
}

inline bool isAllZero(const char *p, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (p[i] != 0)
            return false;
    }
    return true;
}

inline quint64 alignUp(quint64 value, quint64 alignment)
{
    if (alignment == 0)
        return value;
    const quint64 rem = value % alignment;
    return rem == 0 ? value : value + (alignment - rem);
}

inline bool isLinuxFilesystem(const QString &filesystem)
{
    return filesystem == QLatin1String("ext4") || filesystem == QLatin1String("btrfs")
        || filesystem == QLatin1String("f2fs") || filesystem == QLatin1String("xfs");
}

inline void fillGptTypeGuid(char out[16], const QString &filesystem)
{
    // GPT GUIDs are stored in mixed-endian order (first 3 fields LE, last 2 BE).
    if (isLinuxFilesystem(filesystem)) {
        // 0FC63DAF-8483-4772-8E79-3D69D8477DE4 (Linux filesystem)
        static const quint8 kLinux[16] = {
            0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
            0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4
        };
        std::memcpy(out, kLinux, 16);
    } else {
        // EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 (Microsoft basic data)
        static const quint8 kMsftData[16] = {
            0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
            0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7
        };
        std::memcpy(out, kMsftData, 16);
    }
}

inline void fillRandomGuid(char out[16])
{
    quint32 words[4];
    QRandomGenerator::system()->fillRange(words);
    std::memcpy(out, words, 16);
    auto *b = reinterpret_cast<quint8 *>(out);
    // Version 4 (mixed-endian byte 7 high nibble = 0x4), RFC 4122 variant (byte 8 top bits = 10)
    b[7] = static_cast<quint8>((b[7] & 0x0Fu) | 0x40u);
    b[8] = static_cast<quint8>((b[8] & 0x3Fu) | 0x80u);
}

inline bool wipeHead(const DiskIO &io, quint64 byteOffset, quint64 regionBytes)
{
    const size_t wipeLen = static_cast<size_t>(std::min<quint64>(1024ull * 1024ull, regionBytes));
    const QByteArray zeros(static_cast<int>(wipeLen), '\0');
    return io.writeAt(byteOffset, zeros.constData(), wipeLen);
}

inline bool partitionGpt(const DiskIO &io, const QByteArray &mbrSector, const QByteArray &hdrSector,
                         const QString &filesystem, const QString &label, qint64 isoSize,
                         bool resumingAfterWrite, int *outPartnoOneBased, quint64 *outStartBytes,
                         QString *outError)
{
    const quint32 secSize = io.sectorSize;
    const quint64 totalSectors = io.totalBytes / secSize;
    const quint32 headerSize = readLe32(hdrSector.constData() + 12);
    if (headerSize < 92 || headerSize > secSize) {
        if (outError)
            *outError = QStringLiteral("Invalid GPT header size");
        return false;
    }

    QByteArray hdrCheck = hdrSector.left(static_cast<int>(headerSize));
    const quint32 storedHdrCrc = readLe32(hdrCheck.constData() + 16);
    writeLe32(hdrCheck.data() + 16, 0);
    if (crc32(hdrCheck.constData(), static_cast<size_t>(headerSize)) != storedHdrCrc) {
        if (outError)
            *outError = QStringLiteral("Primary GPT header checksum is invalid");
        return false;
    }

    const quint64 entryLba = readLe64(hdrSector.constData() + 72);
    const quint32 numEntries = readLe32(hdrSector.constData() + 80);
    const quint32 entrySize = readLe32(hdrSector.constData() + 84);
    if (numEntries == 0 || numEntries > 4096 || entrySize < 128 || entrySize > 1024 || (entrySize % 8) != 0) {
        if (outError)
            *outError = QStringLiteral("Unsupported GPT partition entry layout");
        return false;
    }

    const quint64 arrayBytes = quint64(numEntries) * entrySize;
    const quint64 arraySectors = (arrayBytes + secSize - 1) / secSize;
    if (totalSectors <= entryLba + arraySectors + arraySectors + 2) {
        if (outError)
            *outError = QStringLiteral("Device is too small to relocate the GPT partition table");
        return false;
    }

    const quint64 firstUsable = std::max<quint64>(readLe64(hdrSector.constData() + 40), entryLba + arraySectors);
    const quint64 backupEntryLba = totalSectors - 1 - arraySectors;
    const quint64 lastUsable = backupEntryLba - 1;
    if (lastUsable <= firstUsable) {
        if (outError)
            *outError = QStringLiteral("Device has no usable sectors after GPT headers");
        return false;
    }

    QByteArray entries(static_cast<int>(arraySectors * secSize), '\0');
    if (!io.readAt(entryLba * secSize, entries.data(), static_cast<size_t>(entries.size()))) {
        if (outError)
            *outError = QStringLiteral("Failed to read GPT partition entries");
        return false;
    }

    const quint32 storedArrayCrc = readLe32(hdrSector.constData() + 88);
    if (crc32(entries.constData(), static_cast<size_t>(arrayBytes)) != storedArrayCrc) {
        if (outError)
            *outError = QStringLiteral("GPT partition array checksum is invalid");
        return false;
    }

    struct Range {
        quint64 start;
        quint64 end;
    };
    QList<Range> used;
    int freeSlot = -1;
    int existingResumePartno = 0;
    quint64 existingResumeStartBytes = 0;
    quint64 existingResumeBestSize = 0;
    constexpr quint64 kMinLeftoverBytes = 16ull * 1024ull * 1024ull;

    for (quint32 i = 0; i < numEntries; ++i) {
        const char *e = entries.constData() + quint64(i) * entrySize;
        if (isAllZero(e, 16)) {
            if (freeSlot < 0)
                freeSlot = static_cast<int>(i);
            continue;
        }
        const quint64 s = readLe64(e + 32);
        const quint64 en = readLe64(e + 40);
        if (s > 0 && en >= s) {
            used.push_back({s, en});
            if (resumingAfterWrite && isoSize > 0) {
                const quint64 pStartBytes = s * secSize;
                const quint64 pSizeBytes = (en - s + 1) * secSize;
                if (pStartBytes + pSizeBytes > static_cast<quint64>(isoSize)
                    && pSizeBytes >= kMinLeftoverBytes && pSizeBytes > existingResumeBestSize) {
                    existingResumeBestSize = pSizeBytes;
                    existingResumePartno = static_cast<int>(i) + 1;
                    existingResumeStartBytes = pStartBytes;
                }
            }
        }
    }

    std::sort(used.begin(), used.end(), [](const Range &a, const Range &b) { return a.start < b.start; });

    const quint64 grainSectors = std::max<quint64>(1, (1024ull * 1024ull) / secSize);
    quint64 cursor = firstUsable;
    quint64 bestStart = 0;
    quint64 bestEnd = 0;
    quint64 bestSectors = 0;

    auto considerGap = [&](quint64 gapStart, quint64 gapEnd) {
        if (gapStart > gapEnd)
            return;
        const quint64 alignedStart = alignUp(gapStart, grainSectors);
        if (alignedStart > gapEnd)
            return;
        const quint64 count = gapEnd - alignedStart + 1;
        if (count > bestSectors) {
            bestSectors = count;
            bestStart = alignedStart;
            bestEnd = gapEnd;
        }
    };

    for (const Range &r : used) {
        if (r.start > cursor)
            considerGap(cursor, r.start - 1);
        if (r.end + 1 > cursor)
            cursor = r.end + 1;
    }
    if (cursor <= lastUsable)
        considerGap(cursor, lastUsable);

    const quint64 freeBytes = bestSectors * secSize;
    int resultPartno = 0;
    quint64 resultStartBytes = 0;

    if (freeBytes >= kMinLeftoverBytes) {
        if (freeSlot < 0) {
            if (outError)
                *outError = QStringLiteral("No free GPT partition entry available");
            return false;
        }
        wipeHead(io, bestStart * secSize, freeBytes);

        char *slot = entries.data() + quint64(freeSlot) * entrySize;
        std::memset(slot, 0, entrySize);
        fillGptTypeGuid(slot, filesystem);
        fillRandomGuid(slot + 16);
        writeLe64(slot + 32, bestStart);
        writeLe64(slot + 40, bestEnd);
        writeLe64(slot + 48, 0);
        const int maxChars = std::min(35, static_cast<int>(label.size()));
        for (int c = 0; c < maxChars; ++c)
            writeLe16(slot + 56 + c * 2, label.at(c).unicode());

        resultPartno = freeSlot + 1;
        resultStartBytes = bestStart * secSize;
    } else if (resumingAfterWrite && existingResumePartno > 0) {
        resultPartno = existingResumePartno;
        resultStartBytes = existingResumeStartBytes;
    }

    // Update protective MBR size field if protective GPT partition (type 0xEE) is present.
    QByteArray mbr = mbrSector;
    for (int p = 0; p < 4; ++p) {
        char *pe = mbr.data() + 446 + p * 16;
        if (static_cast<quint8>(pe[4]) == 0xEEu) {
            const quint32 pmbrSectors = totalSectors - 1 > 0xFFFFFFFFull
                ? 0xFFFFFFFFu
                : static_cast<quint32>(totalSectors - 1);
            writeLe32(pe + 12, pmbrSectors);
            break;
        }
    }

    const quint32 newArrayCrc = crc32(entries.constData(), static_cast<size_t>(arrayBytes));

    QByteArray primaryHdr = hdrSector;
    writeLe64(primaryHdr.data() + 24, 1);
    writeLe64(primaryHdr.data() + 32, totalSectors - 1);
    writeLe64(primaryHdr.data() + 40, firstUsable);
    writeLe64(primaryHdr.data() + 48, lastUsable);
    writeLe64(primaryHdr.data() + 72, entryLba);
    writeLe32(primaryHdr.data() + 88, newArrayCrc);
    writeLe32(primaryHdr.data() + 16, 0);
    writeLe32(primaryHdr.data() + 16, crc32(primaryHdr.constData(), static_cast<size_t>(headerSize)));

    QByteArray backupHdr = primaryHdr;
    writeLe64(backupHdr.data() + 24, totalSectors - 1);
    writeLe64(backupHdr.data() + 32, 1);
    writeLe64(backupHdr.data() + 72, backupEntryLba);
    writeLe32(backupHdr.data() + 16, 0);
    writeLe32(backupHdr.data() + 16, crc32(backupHdr.constData(), static_cast<size_t>(headerSize)));

    if (!io.writeAt(0, mbr.constData(), static_cast<size_t>(mbr.size()))
        || !io.writeAt(entryLba * secSize, entries.constData(), static_cast<size_t>(entries.size()))
        || !io.writeAt(backupEntryLba * secSize, entries.constData(), static_cast<size_t>(entries.size()))
        || !io.writeAt(secSize, primaryHdr.constData(), static_cast<size_t>(primaryHdr.size()))
        || !io.writeAt((totalSectors - 1) * secSize, backupHdr.constData(), static_cast<size_t>(backupHdr.size()))) {
        if (outError)
            *outError = QStringLiteral("Failed to write updated GPT partition table");
        return false;
    }

    if (outPartnoOneBased)
        *outPartnoOneBased = resultPartno;
    if (outStartBytes)
        *outStartBytes = resultStartBytes;
    return true;
}

inline bool partitionMbr(const DiskIO &io, const QByteArray &mbrSector, const QString &filesystem,
                         qint64 isoSize, bool resumingAfterWrite, int *outPartnoOneBased,
                         quint64 *outStartBytes, QString *outError)
{
    const quint32 secSize = io.sectorSize;
    const quint64 totalSectors = std::min<quint64>(io.totalBytes / secSize, 0xFFFFFFFFull);
    const quint64 lastUsable = totalSectors - 1;
    const quint64 grainSectors = std::max<quint64>(1, (1024ull * 1024ull) / secSize);
    constexpr quint64 kMinLeftoverBytes = 16ull * 1024ull * 1024ull;

    struct Range {
        quint64 start;
        quint64 end;
    };
    QList<Range> used;
    int freeSlot = -1;
    int existingResumePartno = 0;
    quint64 existingResumeStartBytes = 0;
    quint64 existingResumeBestSize = 0;

    for (int i = 0; i < 4; ++i) {
        const char *e = mbrSector.constData() + 446 + i * 16;
        const quint8 type = static_cast<quint8>(e[4]);
        const quint32 start = readLe32(e + 8);
        const quint32 count = readLe32(e + 12);
        if (type == 0 || count == 0) {
            if (freeSlot < 0)
                freeSlot = i;
            continue;
        }
        const quint64 end = quint64(start) + quint64(count) - 1;
        used.push_back({start, end});
        if (resumingAfterWrite && isoSize > 0) {
            const quint64 pStartBytes = quint64(start) * secSize;
            const quint64 pSizeBytes = quint64(count) * secSize;
            if (pStartBytes + pSizeBytes > static_cast<quint64>(isoSize)
                && pSizeBytes >= kMinLeftoverBytes && pSizeBytes > existingResumeBestSize) {
                existingResumeBestSize = pSizeBytes;
                existingResumePartno = i + 1;
                existingResumeStartBytes = pStartBytes;
            }
        }
    }

    if (used.isEmpty()) {
        if (outError)
            *outError = QStringLiteral("Image does not have a recognizable partition table");
        return false;
    }

    std::sort(used.begin(), used.end(), [](const Range &a, const Range &b) { return a.start < b.start; });

    quint64 cursor = grainSectors;
    quint64 bestStart = 0;
    quint64 bestEnd = 0;
    quint64 bestSectors = 0;
    auto considerGap = [&](quint64 gapStart, quint64 gapEnd) {
        if (gapStart > gapEnd)
            return;
        const quint64 alignedStart = alignUp(gapStart, grainSectors);
        if (alignedStart > gapEnd)
            return;
        const quint64 count = gapEnd - alignedStart + 1;
        if (count > bestSectors) {
            bestSectors = count;
            bestStart = alignedStart;
            bestEnd = gapEnd;
        }
    };
    for (const Range &r : used) {
        if (r.start > cursor)
            considerGap(cursor, r.start - 1);
        if (r.end + 1 > cursor)
            cursor = r.end + 1;
    }
    if (cursor <= lastUsable)
        considerGap(cursor, lastUsable);

    const quint64 freeBytes = bestSectors * secSize;
    if (freeBytes < kMinLeftoverBytes) {
        if (resumingAfterWrite && existingResumePartno > 0) {
            if (outPartnoOneBased)
                *outPartnoOneBased = existingResumePartno;
            if (outStartBytes)
                *outStartBytes = existingResumeStartBytes;
        }
        return true;
    }

    if (freeSlot < 0) {
        if (outError)
            *outError = QStringLiteral("No free MBR partition slot available");
        return false;
    }

    wipeHead(io, bestStart * secSize, freeBytes);

    QByteArray mbr = mbrSector;
    char *slot = mbr.data() + 446 + freeSlot * 16;
    std::memset(slot, 0, 16);
    slot[0] = 0x00;
    slot[1] = static_cast<char>(0xFE);
    slot[2] = static_cast<char>(0xFF);
    slot[3] = static_cast<char>(0xFF);
    if (isLinuxFilesystem(filesystem))
        slot[4] = static_cast<char>(0x83);
    else if (filesystem == QLatin1String("fat32"))
        slot[4] = static_cast<char>(0x0C);
    else
        slot[4] = static_cast<char>(0x07);
    slot[5] = static_cast<char>(0xFE);
    slot[6] = static_cast<char>(0xFF);
    slot[7] = static_cast<char>(0xFF);
    writeLe32(slot + 8, static_cast<quint32>(bestStart));
    writeLe32(slot + 12, static_cast<quint32>(bestEnd - bestStart + 1));

    if (!io.writeAt(0, mbr.constData(), static_cast<size_t>(mbr.size()))) {
        if (outError)
            *outError = QStringLiteral("Failed to write updated MBR partition table");
        return false;
    }
    if (outPartnoOneBased)
        *outPartnoOneBased = freeSlot + 1;
    if (outStartBytes)
        *outStartBytes = bestStart * secSize;
    return true;
}

inline bool partitionDisk(const DiskIO &io, const QString &filesystem, const QString &label,
                          qint64 isoSize, bool resumingAfterWrite, int *outPartnoOneBased,
                          quint64 *outStartBytes = nullptr, QString *outError = nullptr)
{
    if (outPartnoOneBased)
        *outPartnoOneBased = 0;
    if (outStartBytes)
        *outStartBytes = 0;
    if (outError)
        outError->clear();

    if (io.sectorSize < 512 || (io.sectorSize & (io.sectorSize - 1)) != 0
        || io.totalBytes < quint64(io.sectorSize) * 64) {
        if (outError)
            *outError = QStringLiteral("Device is too small to relocate the partition table");
        return false;
    }

    QByteArray mbr(static_cast<int>(io.sectorSize), '\0');
    QByteArray lba1(static_cast<int>(io.sectorSize), '\0');
    if (!io.readAt(0, mbr.data(), static_cast<size_t>(mbr.size()))
        || !io.readAt(io.sectorSize, lba1.data(), static_cast<size_t>(lba1.size()))) {
        if (outError)
            *outError = QStringLiteral("Failed to read partition table from device");
        return false;
    }

    if (lba1.size() >= 92 && std::memcmp(lba1.constData(), "EFI PART", 8) == 0) {
        return partitionGpt(io, mbr, lba1, filesystem, label, isoSize, resumingAfterWrite,
                            outPartnoOneBased, outStartBytes, outError);
    }

    if (mbr.size() >= 512 && static_cast<quint8>(mbr[510]) == 0x55u
        && static_cast<quint8>(mbr[511]) == 0xAAu) {
        return partitionMbr(io, mbr, filesystem, isoSize, resumingAfterWrite,
                            outPartnoOneBased, outStartBytes, outError);
    }

    if (outError)
        *outError = QStringLiteral("Image does not have a recognizable partition table");
    return false;
}

}
