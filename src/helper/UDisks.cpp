#include "UDisks.h"
#include "BlockDevice.h"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCall>
#include <QDBusUnixFileDescriptor>
#include <QDBusVariant>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QThread>
#include <QVariant>
#include <QXmlStreamReader>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>

namespace {

QString udisksFsType(const QString &filesystem)
{
    if (filesystem == QLatin1String("fat32"))
        return QStringLiteral("vfat");
    return filesystem;
}

struct MountEntry {
    QString source;
    QString target;
};

struct BusyNodes {
    QList<MountEntry> mounts;
    QStringList swaps;
};

BusyNodes busyNodes(const QString &device)
{
    const QString canonical = QFileInfo(device).canonicalFilePath();
    const QStringList related = deviceAndHolders(device);
    BusyNodes busy;

    auto relatedTo = [&](const QString &node) {
        const QString source = QFileInfo(unescapeMountField(node)).canonicalFilePath();
        if (source.isEmpty())
            return QString();
        if (related.contains(source) || isChildBlockDevice(canonical, source))
            return source;
        return QString();
    };

    QFile mounts(QStringLiteral("/proc/mounts"));
    if (mounts.open(QIODevice::ReadOnly)) {
        while (!mounts.atEnd()) {
            const QString line = QString::fromUtf8(mounts.readLine()).trimmed();
            if (line.isEmpty())
                continue;
            const QStringList parts = line.split(QLatin1Char(' '));
            if (parts.size() < 2)
                continue;
            const QString source = relatedTo(parts[0]);
            if (source.isEmpty())
                continue;
            const QString target = unescapeMountField(parts[1]);
            const bool exists = std::any_of(busy.mounts.cbegin(), busy.mounts.cend(),
                                            [&](const MountEntry &entry) {
                                                return entry.source == source && entry.target == target;
                                            });
            if (!exists)
                busy.mounts.push_back({source, target});
        }
    }

    QFile swaps(QStringLiteral("/proc/swaps"));
    if (swaps.open(QIODevice::ReadOnly)) {
        swaps.readLine();
        while (!swaps.atEnd()) {
            const QString line = QString::fromUtf8(swaps.readLine()).simplified();
            if (line.isEmpty())
                continue;
            const QString source = relatedTo(line.section(QLatin1Char(' '), 0, 0));
            if (!source.isEmpty() && !busy.swaps.contains(source))
                busy.swaps << source;
        }
    }
    return busy;
}

bool hasBlockHolders(const QString &device)
{
    const QString name = QFileInfo(device).fileName();
    if (name.isEmpty())
        return false;
    const QDir holders(QStringLiteral("/sys/class/block/%1/holders").arg(name));
    return !holders.entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty();
}

}

QString UDisks::encodeBlockObjectName(const QString &name)
{
    const QByteArray bytes = name.toUtf8();
    QString encoded;
    encoded.reserve(bytes.size());
    for (const char ch : bytes) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_') {
            encoded.append(QLatin1Char(ch));
        } else {
            encoded.append(QStringLiteral("_%1").arg(c, 2, 16, QLatin1Char('0')));
        }
    }
    return encoded;
}

QString UDisks::blockPath(const QString &device) const
{
    const QString canonical = QFileInfo(device).canonicalFilePath();
    const QString name = QFileInfo(canonical.isEmpty() ? device : canonical).fileName();
    return QStringLiteral("/org/freedesktop/UDisks2/block_devices/%1").arg(encodeBlockObjectName(name));
}

bool UDisks::call(const QString &path, const QString &interface, const QString &method,
                  const QList<QVariant> &args, QList<QVariant> *replyOut, int timeoutMs)
{
    error.clear();
    QDBusMessage message = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.UDisks2"), path,
                                                          interface, method);
    message.setArguments(args);
    const QDBusMessage reply = QDBusConnection::systemBus().call(message, QDBus::Block, timeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage) {
        error = reply.errorMessage();
        if (error.isEmpty())
            error = reply.errorName();
        if (error.isEmpty())
            error = QStringLiteral("D-Bus call to UDisks2 failed");
        return false;
    }
    if (replyOut)
        *replyOut = reply.arguments();
    return true;
}

bool UDisks::unmountTree(const QString &device)
{
    const BusyNodes busy = busyNodes(device);
    QStringList failures;
    for (const QString &source : busy.swaps) {
        const QVariantMap options;
        if (!call(blockPath(source), QStringLiteral("org.freedesktop.UDisks2.Swapspace"),
                  QStringLiteral("Stop"), {QVariant::fromValue(options)}))
            failures << QStringLiteral("%1 (%2)").arg(source, error);
    }
    const QString canonical = QFileInfo(device).canonicalFilePath();
    QList<MountEntry> mounts = busy.mounts;
    std::sort(mounts.begin(), mounts.end(), [&](const MountEntry &a, const MountEntry &b) {
        const bool aDirect = isChildBlockDevice(canonical, a.source);
        const bool bDirect = isChildBlockDevice(canonical, b.source);
        if (aDirect != bDirect)
            return !aDirect;
        return a.target.size() > b.target.size();
    });
    QStringList unmounted;
    for (const MountEntry &entry : mounts) {
        if (unmounted.contains(entry.source))
            continue;
        const QVariantMap options{{QStringLiteral("force"), true}};
        if (!call(blockPath(entry.source), QStringLiteral("org.freedesktop.UDisks2.Filesystem"),
                  QStringLiteral("Unmount"), {QVariant::fromValue(options)}))
            failures << QStringLiteral("%1 (%2)").arg(entry.source, error);
        else
            unmounted << entry.source;
    }
    if (!failures.isEmpty()) {
        error = QStringLiteral("Could not unmount the drive: %1").arg(failures.join(QStringLiteral("; ")));
        return false;
    }

    // Lock any unlocked LUKS containers backed by this device or its partitions so O_EXCL can succeed.
    const QStringList related = deviceAndHolders(device);
    for (auto it = related.crbegin(); it != related.crend(); ++it) {
        if (!hasBlockHolders(*it))
            continue;
        const QVariantMap options;
        call(blockPath(*it), QStringLiteral("org.freedesktop.UDisks2.Encrypted"),
             QStringLiteral("Lock"), {QVariant::fromValue(options)}, nullptr, 30000);
    }
    error.clear();

    const BusyNodes stillBusy = busyNodes(device);
    if (!stillBusy.mounts.isEmpty() || !stillBusy.swaps.isEmpty()) {
        QStringList items;
        for (const MountEntry &entry : stillBusy.mounts) {
            if (!items.contains(entry.source))
                items << entry.source;
        }
        for (const QString &swap : stillBusy.swaps) {
            if (!items.contains(swap))
                items << swap;
        }
        error = QStringLiteral("Drive is still mounted or in use as swap: %1")
                    .arg(items.join(QStringLiteral(", ")));
        return false;
    }
    return true;
}

int UDisks::openWriteFd(const QString &device)
{
    QList<QVariant> reply;
    QVariantMap options;
    options.insert(QStringLiteral("flags"), static_cast<int>(O_EXCL | O_CLOEXEC));
    if (!call(blockPath(device), QStringLiteral("org.freedesktop.UDisks2.Block"), QStringLiteral("OpenDevice"),
              {QStringLiteral("rw"), QVariant::fromValue(options)}, &reply))
        return -1;
    if (reply.isEmpty()) {
        error = QStringLiteral("UDisks2 returned no file descriptor");
        return -1;
    }
    const auto fd = qvariant_cast<QDBusUnixFileDescriptor>(reply.first());
    if (!fd.isValid()) {
        error = QStringLiteral("Invalid file descriptor from UDisks2");
        return -1;
    }
    const int duped = ::fcntl(fd.fileDescriptor(), F_DUPFD_CLOEXEC, 0);
    if (duped < 0) {
        error = QStringLiteral("Failed to duplicate device descriptor");
        return -1;
    }
    return duped;
}

bool UDisks::rescan(const QString &device)
{
    const QVariantMap options;
    return call(blockPath(device), QStringLiteral("org.freedesktop.UDisks2.Block"), QStringLiteral("Rescan"),
                {QVariant::fromValue(options)});
}

bool UDisks::waitForBlock(const QString &device, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QList<QVariant> reply;
        if (call(blockPath(device), QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"),
                 {QStringLiteral("org.freedesktop.UDisks2.Block"), QStringLiteral("Device")}, &reply, 2000))
            return true;
        QThread::msleep(250);
    }
    error = QStringLiteral("Timed out waiting for %1").arg(device);
    return false;
}

bool UDisks::formatPartition(const QString &partition, const QString &filesystem, const QString &label,
                             const volatile sig_atomic_t *abortFlag)
{
    QVariantMap options;
    if (!label.isEmpty())
        options.insert(QStringLiteral("label"), label);
    options.insert(QStringLiteral("update-partition-type"), true);
    if (!abortFlag) {
        return call(blockPath(partition), QStringLiteral("org.freedesktop.UDisks2.Block"), QStringLiteral("Format"),
                    {udisksFsType(filesystem), QVariant::fromValue(options)}, nullptr, 600000);
    }

    error.clear();
    QDBusMessage message = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.UDisks2"), blockPath(partition),
        QStringLiteral("org.freedesktop.UDisks2.Block"), QStringLiteral("Format"));
    message.setArguments({udisksFsType(filesystem), QVariant::fromValue(options)});
    QDBusPendingCall pending = QDBusConnection::systemBus().asyncCall(message, 600000);
    while (!pending.isFinished()) {
        if (*abortFlag) {
            cancelJobs(partition);
            error = QStringLiteral("Write aborted");
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
        if (!pending.isFinished())
            QThread::msleep(50);
    }
    const QDBusMessage reply = pending.reply();
    if (reply.type() != QDBusMessage::ReplyMessage) {
        error = reply.errorMessage();
        if (error.isEmpty())
            error = reply.errorName();
        if (error.isEmpty())
            error = QStringLiteral("D-Bus call to UDisks2 failed");
        return false;
    }
    return true;
}

void UDisks::cancelJobs(const QString &device)
{
    if (device.isEmpty())
        return;
    const QString targetPath = blockPath(device);
    QList<QVariant> introspectReply;
    if (!call(QStringLiteral("/org/freedesktop/UDisks2/jobs"),
              QStringLiteral("org.freedesktop.DBus.Introspectable"),
              QStringLiteral("Introspect"), {}, &introspectReply, 2000)
        || introspectReply.isEmpty()) {
        return;
    }
    QStringList jobPaths;
    QXmlStreamReader xml(introspectReply.first().toString());
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isStartElement() && xml.name() == QLatin1String("node")) {
            const QString name = xml.attributes().value(QStringLiteral("name")).toString();
            if (!name.isEmpty())
                jobPaths << QStringLiteral("/org/freedesktop/UDisks2/jobs/%1").arg(name);
        }
    }
    for (const QString &jobPath : jobPaths) {
        QList<QVariant> objectsReply;
        if (!call(jobPath, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"),
                  {QStringLiteral("org.freedesktop.UDisks2.Job"), QStringLiteral("Objects")},
                  &objectsReply, 2000)
            || objectsReply.isEmpty()) {
            continue;
        }
        const QVariant inner = objectsReply.first().value<QDBusVariant>().variant();
        const auto arg = inner.value<QDBusArgument>();
        bool matches = false;
        arg.beginArray();
        while (!arg.atEnd()) {
            QDBusObjectPath objPath;
            arg >> objPath;
            if (objPath.path() == targetPath) {
                matches = true;
                break;
            }
        }
        arg.endArray();
        if (matches) {
            const QVariantMap options;
            call(jobPath, QStringLiteral("org.freedesktop.UDisks2.Job"), QStringLiteral("Cancel"),
                 {QVariant::fromValue(options)}, nullptr, 2000);
        }
    }
    error.clear();
}
