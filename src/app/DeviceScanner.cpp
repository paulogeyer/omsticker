#include "DeviceScanner.h"
#include "BlockDevice.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

bool jsonFlag(const QJsonValue &value)
{
    if (value.isBool())
        return value.toBool();
    if (value.isDouble())
        return value.toInt() != 0;
    const QString text = value.toString().trimmed();
    return text == QLatin1String("1") || text.compare(QLatin1String("true"), Qt::CaseInsensitive) == 0;
}

}

QString UsbDrive::displayName() const
{
    QString name = QStringLiteral("%1 %2")
                       .arg(vendor.trimmed(), model.trimmed())
                       .simplified();
    if (name.isEmpty())
        name = QFileInfo(path).fileName();
    const QString size = QLocale().formattedDataSize(sizeBytes);
    return QStringLiteral("%1 — %2 (%3)").arg(name, size, path);
}

DeviceScanner::DeviceScanner(QObject *parent)
    : QObject(parent)
{
#ifdef Q_OS_WIN
    m_process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#endif
    m_timeoutTimer.setSingleShot(true);
    connect(&m_timeoutTimer, &QTimer::timeout, this, [this] {
        if (m_process.state() != QProcess::NotRunning)
            m_process.kill();
    });
    connect(&m_process, &QProcess::finished, this, [this](int exitCode, QProcess::ExitStatus status) {
        m_timeoutTimer.stop();
        if (status != QProcess::NormalExit || exitCode != 0)
            return;
        parseOutput(m_process.readAllStandardOutput());
    });
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            m_timeoutTimer.stop();
    });
}

DeviceScanner::~DeviceScanner()
{
    m_timeoutTimer.stop();
    m_process.disconnect();
    if (m_process.state() != QProcess::NotRunning) {
        m_process.kill();
        m_process.waitForFinished(500);
    }
}

void DeviceScanner::refresh()
{
    if (m_process.state() != QProcess::NotRunning)
        return;
#ifdef Q_OS_WIN
    static const QString script = QStringLiteral(
        "$sysDisks = @(); "
        "$sysLetter = if ($env:SystemDrive) { $env:SystemDrive } else { 'C:' }; "
        "$ld = Get-CimInstance -ClassName Win32_LogicalDisk -Filter (\"DeviceID='\" + $sysLetter + \"'\") -ErrorAction SilentlyContinue; "
        "if ($ld) { "
        "  foreach ($p in (Get-CimAssociatedInstance -InputObject $ld -ResultClassName Win32_DiskPartition -ErrorAction SilentlyContinue)) { "
        "    foreach ($d in (Get-CimAssociatedInstance -InputObject $p -ResultClassName Win32_DiskDrive -ErrorAction SilentlyContinue)) { "
        "      $sysDisks += $d.Index "
        "    } "
        "  } "
        "}; "
        "$drives = @(Get-CimInstance -ClassName Win32_DiskDrive -ErrorAction SilentlyContinue | Where-Object { "
        "  ($_.InterfaceType -eq 'USB' -or $_.MediaType -match 'Removable|External') -and "
        "  ($sysDisks -notcontains $_.Index) -and "
        "  ($_.Size -gt 0) "
        "} | ForEach-Object { "
        "  [PSCustomObject]@{ "
        "    path = $_.DeviceID; "
        "    model = if ($_.Model) { $_.Model.Trim() } else { '' }; "
        "    vendor = if ($_.Manufacturer -and $_.Manufacturer -ne '(Standard disk drives)') { $_.Manufacturer.Trim() } else { '' }; "
        "    serial = if ($_.SerialNumber) { $_.SerialNumber.Trim() } else { '' }; "
        "    size = [int64]$_.Size; "
        "    usb = ($_.InterfaceType -eq 'USB'); "
        "    removable = ($_.MediaType -match 'Removable') "
        "  } "
        "}); "
        "ConvertTo-Json -InputObject $drives -Compress");
    m_timeoutTimer.start(8000);
    m_process.start(QStringLiteral("powershell.exe"),
                    {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
                     QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                     QStringLiteral("-Command"), script});
#else
    m_timeoutTimer.start(4000);
    m_process.start(QStringLiteral("lsblk"),
                    {QStringLiteral("-J"), QStringLiteral("-b"), QStringLiteral("-d"),
                     QStringLiteral("-o"),
                     QStringLiteral("NAME,PATH,SIZE,TYPE,TRAN,RM,RO,MODEL,VENDOR,HOTPLUG,SERIAL")});
#endif
}

QVector<UsbDrive> DeviceScanner::parseWindowsJson(const QByteArray &data)
{
    QVector<UsbDrive> found;
    const QJsonDocument doc = QJsonDocument::fromJson(data.trimmed());
    QJsonArray array;
    if (doc.isArray())
        array = doc.array();
    else if (doc.isObject())
        array.append(doc.object());
    for (const QJsonValue &value : array) {
        const QJsonObject obj = value.toObject();
        UsbDrive drive;
        drive.path = obj.value(QStringLiteral("path")).toString().trimmed();
        drive.model = obj.value(QStringLiteral("model")).toString().trimmed();
        drive.vendor = obj.value(QStringLiteral("vendor")).toString().trimmed();
        drive.serial = obj.value(QStringLiteral("serial")).toString().trimmed();
        drive.sizeBytes = obj.value(QStringLiteral("size")).toVariant().toLongLong();
        drive.usb = jsonFlag(obj.value(QStringLiteral("usb")));
        drive.removable = jsonFlag(obj.value(QStringLiteral("removable")));
        if (drive.path.isEmpty() || drive.sizeBytes <= 0)
            continue;
        found.push_back(drive);
    }
    return found;
}

void DeviceScanner::parseOutput(const QByteArray &data)
{
#ifdef Q_OS_WIN
    const QVector<UsbDrive> found = parseWindowsJson(data);
#else
    const QJsonDocument doc = QJsonDocument::fromJson(data);
    const QJsonArray devices = doc.object().value(QStringLiteral("blockdevices")).toArray();
    QVector<UsbDrive> found;
    for (const QJsonValue &value : devices) {
        const QJsonObject obj = value.toObject();
        if (obj.value(QStringLiteral("type")).toString() != QLatin1String("disk"))
            continue;
        if (jsonFlag(obj.value(QStringLiteral("ro"))))
            continue;
        const QString tran = obj.value(QStringLiteral("tran")).toString();
        const bool removable = jsonFlag(obj.value(QStringLiteral("rm")));
        const bool usb = tran == QLatin1String("usb");
        if (!usb && !removable)
            continue;
        UsbDrive drive;
        drive.path = obj.value(QStringLiteral("path")).toString();
        drive.model = obj.value(QStringLiteral("model")).toString();
        drive.vendor = obj.value(QStringLiteral("vendor")).toString();
        drive.serial = obj.value(QStringLiteral("serial")).toString();
        drive.sizeBytes = obj.value(QStringLiteral("size")).toVariant().toLongLong();
        drive.usb = usb;
        drive.removable = removable;
        if (drive.path.isEmpty() || drive.sizeBytes <= 0)
            continue;
        if (holdsSystemMount(drive.path))
            continue;
        found.push_back(drive);
    }
    lookupById(found);
#endif
    if (!m_initialized || found != m_drives) {
        m_initialized = true;
        m_drives = found;
        emit updated();
    }
}

#ifndef Q_OS_WIN
void DeviceScanner::lookupById(QVector<UsbDrive> &drives)
{
    const QDir dir(QStringLiteral("/dev/disk/by-id"));
    const QFileInfoList entries = dir.entryInfoList(QStringList{QStringLiteral("usb-*")}, QDir::Files);
    for (UsbDrive &drive : drives) {
        const QString canonical = QFileInfo(drive.path).canonicalFilePath();
        for (const QFileInfo &entry : entries) {
            if (entry.fileName().contains(QLatin1String("-part")))
                continue;
            if (entry.canonicalFilePath() == canonical) {
                drive.byId = entry.absoluteFilePath();
                break;
            }
        }
    }
}
#endif
