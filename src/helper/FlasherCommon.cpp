#include "Flasher.h"
#include "Protocol.h"

#include <QFile>

#include <cstdio>
#include <mutex>

namespace {

volatile sig_atomic_t g_abortRequested = 0;
std::mutex g_outputMutex;
std::function<void(const QByteArray &)> g_outputWriter;

QString truncateUtf8(const QString &text, int maxBytes)
{
    QString out;
    int usedBytes = 0;
    for (int i = 0; i < text.size(); ++i) {
        QString piece;
        if (text.at(i).isHighSurrogate() && i + 1 < text.size() && text.at(i + 1).isLowSurrogate()) {
            piece = text.mid(i, 2);
            ++i;
        } else {
            piece = text.mid(i, 1);
        }
        const int pieceBytes = piece.toUtf8().size();
        if (usedBytes + pieceBytes > maxBytes)
            break;
        out += piece;
        usedBytes += pieceBytes;
    }
    return out;
}

QString truncateUtf16(const QString &text, int maxUnits)
{
    if (text.size() <= maxUnits)
        return text;
    int len = maxUnits;
    if (len > 0 && text.at(len - 1).isHighSurrogate())
        --len;
    return text.left(len);
}

}

void Flasher::requestAbort()
{
    g_abortRequested = 1;
}

bool Flasher::abortRequested()
{
    return g_abortRequested != 0;
}

const volatile sig_atomic_t *Flasher::abortFlagPtr()
{
    return &g_abortRequested;
}

void Flasher::setOutputWriter(std::function<void(const QByteArray &)> writer)
{
    std::lock_guard<std::mutex> lock(g_outputMutex);
    g_outputWriter = std::move(writer);
}

void Flasher::emitMessage(const QByteArray &bytes)
{
    std::lock_guard<std::mutex> lock(g_outputMutex);
    if (g_outputWriter) {
        g_outputWriter(bytes);
        return;
    }
    fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), stdout);
    fflush(stdout);
}

bool Flasher::fail(const QString &message, bool clearCheckpoint)
{
    QString text = message;
    if (m_imageWritten && !text.contains(QStringLiteral("Image written"))) {
        text = QStringLiteral("Image written, but the stick is not fully finished: %1. "
                              "Flash again and choose Resume to finish leftover space.")
                   .arg(message);
    }
    emitMessage(proto::error(text, m_imageWritten, clearCheckpoint));
    return false;
}

bool Flasher::validateIso()
{
    QFile iso(isoPath);
    if (!iso.open(QIODevice::ReadOnly))
        return fail(QStringLiteral("Cannot open ISO: %1").arg(iso.errorString()));
    if (iso.size() < 64 * 1024)
        return fail(QStringLiteral("ISO is too small to be valid"));
    if (!iso.seek(32769))
        return fail(QStringLiteral("Cannot read ISO volume descriptor"));
    const QByteArray magic = iso.read(5);
    if (magic != QByteArrayLiteral("CD001"))
        return fail(QStringLiteral("File is not a valid ISO 9660 image"));
    m_isoSize = iso.size();
    return true;
}

bool Flasher::verifyWrittenPrefixIO(const std::function<bool(qint64, char *, size_t)> &readIso,
                                    const std::function<bool(qint64, char *, size_t)> &readDev,
                                    qint64 offset, bool allowModifiedPartitionTable)
{
    if (offset <= 0)
        return true;
    constexpr qint64 kWindow = 1 * 1024 * 1024;
    // ISO 9660 system area is [0, 32768); both 512B and 4Kn primary GPT headers/tables fit below 32768.
    constexpr qint64 kPartitionTableSafeEnd = 32768;

    auto same = [&](qint64 at, qint64 len) {
        if (len <= 0)
            return true;
        QByteArray fromIso(static_cast<int>(len), Qt::Uninitialized);
        QByteArray fromDev(static_cast<int>(len), Qt::Uninitialized);
        if (!readIso(at, fromIso.data(), static_cast<size_t>(len)))
            return false;
        if (!readDev(at, fromDev.data(), static_cast<size_t>(len)))
            return false;
        return fromIso == fromDev;
    };

    const qint64 headStart = (allowModifiedPartitionTable && offset > kPartitionTableSafeEnd)
        ? kPartitionTableSafeEnd
        : 0;
    const qint64 headEnd = qMin(kWindow, offset);
    if (!same(headStart, headEnd - headStart))
        return false;
    if (offset > kWindow && !same(offset - kWindow, kWindow))
        return false;
    return true;
}

QString Flasher::sanitizeVolumeLabel(const QString &rawLabel, const QString &filesystem)
{
    QString value = rawLabel.trimmed();
    if (value.isEmpty())
        return {};

    if (filesystem == QLatin1String("fat32")) {
        static const QString forbidden = QStringLiteral("*?/\\|.,;:+=<>\"^[]");
        QString clean;
        for (const QChar c : value.toUpper()) {
            const ushort u = c.unicode();
            if (u < 0x20 || u > 0x7e || forbidden.contains(c))
                continue;
            clean.append(c);
        }
        return truncateUtf8(clean.trimmed(), 11).trimmed();
    }
    if (filesystem == QLatin1String("exfat")) {
        static const QString forbidden = QStringLiteral("*?/\\|:<>\"");
        QString clean;
        for (const QChar c : value) {
            if (c.unicode() < 0x20 || forbidden.contains(c))
                continue;
            clean.append(c);
        }
        return truncateUtf16(clean.trimmed(), 11).trimmed();
    }
    if (filesystem == QLatin1String("xfs"))
        return truncateUtf8(value, 12);
    if (filesystem == QLatin1String("ext4"))
        return truncateUtf8(value, 16);
    return truncateUtf8(value, 32);
}

QString Flasher::sanitizedLabel() const
{
    return sanitizeVolumeLabel(label, filesystem);
}
