#include "MainWindow.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QMimeData>
#include <QProgressBar>
#include <QPushButton>
#include <QStandardPaths>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>

namespace {

QString isoDownloadDir()
{
    const QString path = QDir(QStandardPaths::writableLocation(QStandardPaths::DownloadLocation))
                             .filePath(QStringLiteral("omsticker"));
    QDir().mkpath(path);
    return path;
}

QString formatSpeed(qint64 bytes, qint64 elapsedMs)
{
    if (elapsedMs < 200 || bytes <= 0)
        return QStringLiteral("…");
    const qint64 bps = (bytes * 1000) / elapsedMs;
    return QLocale().formattedDataSize(bps) + QStringLiteral("/s");
}

QString formatEta(qint64 bytes, qint64 total, qint64 elapsedMs)
{
    if (total <= 0 || bytes <= 0 || elapsedMs < 500)
        return QStringLiteral("…");
    if (bytes >= total)
        return QStringLiteral("0s");
    const qint64 bps = (bytes * 1000) / elapsedMs;
    if (bps <= 0)
        return QStringLiteral("…");
    qint64 secs = (total - bytes) / bps;
    const qint64 hours = secs / 3600;
    secs %= 3600;
    const qint64 mins = secs / 60;
    secs %= 60;
    if (hours > 0)
        return QStringLiteral("%1h %2m").arg(hours).arg(mins, 2, 10, QLatin1Char('0'));
    if (mins > 0)
        return QStringLiteral("%1m %2s").arg(mins).arg(secs, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1s").arg(secs);
}

QFrame *makeCard()
{
    auto *card = new QFrame;
    card->setObjectName(QStringLiteral("card"));
    return card;
}

struct FsChoice {
    const char *id;
    const char *label;
    const char *mkfs;
    const char *note;
};

const FsChoice kFilesystems[] = {
    {"exfat", "exFAT", "mkfs.exfat", "Best for Windows, macOS, and Linux"},
    {"fat32", "FAT32", "mkfs.fat", "Maximum compatibility · 4 GB file limit"},
    {"ntfs", "NTFS", "mkfs.ntfs", "Windows-friendly"},
    {"ext4", "ext4", "mkfs.ext4", "Linux native"},
    {"btrfs", "Btrfs", "mkfs.btrfs", "Linux with snapshots"},
    {"f2fs", "F2FS", "mkfs.f2fs", "Optimized for flash storage"},
    {"xfs", "XFS", "mkfs.xfs", "Linux high-performance"},
};

bool hasMkfs(const char *binary)
{
#ifdef Q_OS_WIN
    const QLatin1String bin(binary);
    return bin == QLatin1String("mkfs.exfat") || bin == QLatin1String("mkfs.fat")
        || bin == QLatin1String("mkfs.ntfs");
#else
    const QString name = QString::fromUtf8(binary);
    if (!QStandardPaths::findExecutable(name).isEmpty())
        return true;
    return !QStandardPaths::findExecutable(
                name, {QStringLiteral("/usr/sbin"), QStringLiteral("/sbin")})
                .isEmpty();
#endif
}

constexpr int kScanIntervalMs =
#ifdef Q_OS_WIN
    4000;
#else
    2500;
#endif

}

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
{
    setWindowTitle(QStringLiteral("OmSticker"));
    setMinimumSize(480, 640);
    resize(520, 700);
    setAcceptDrops(true);

    auto *root = new QWidget;
    auto *layout = new QVBoxLayout(root);
    layout->setContentsMargins(24, 24, 24, 24);
    layout->setSpacing(16);

    auto *header = new QHBoxLayout;
    auto *icon = new QLabel;
    icon->setPixmap(QIcon(QStringLiteral(":/icons/omsticker.svg")).pixmap(48, 48));
    auto *titles = new QVBoxLayout;
    titles->setSpacing(2);
    auto *title = new QLabel(QStringLiteral("OmSticker"));
    title->setObjectName(QStringLiteral("title"));
    auto *subtitle = new QLabel(QStringLiteral("Create a bootable Omarchy USB stick"));
    subtitle->setObjectName(QStringLiteral("subtitle"));
    titles->addWidget(title);
    titles->addWidget(subtitle);
    header->addWidget(icon);
    header->addSpacing(12);
    header->addLayout(titles);
    header->addStretch();
    layout->addLayout(header);

    auto *isoCard = makeCard();
    auto *isoLayout = new QVBoxLayout(isoCard);
    isoLayout->setContentsMargins(16, 16, 16, 16);
    isoLayout->setSpacing(10);
    auto *isoSection = new QLabel(QStringLiteral("IMAGE"));
    isoSection->setObjectName(QStringLiteral("section"));
    isoLayout->addWidget(isoSection);
    m_isoEdit = new QLineEdit;
    m_isoEdit->setPlaceholderText(QStringLiteral("Path to Omarchy ISO"));
    m_browseButton = new QPushButton(QStringLiteral("Browse"));
    auto *isoRow = new QHBoxLayout;
    isoRow->addWidget(m_isoEdit, 1);
    isoRow->addWidget(m_browseButton);
    isoLayout->addLayout(isoRow);
    m_downloadButton = new QPushButton(QStringLiteral("Download latest Omarchy ISO"));
    isoLayout->addWidget(m_downloadButton);
    m_isoHint = new QLabel(QStringLiteral("Drop an .iso here, browse, or download."));
    m_isoHint->setObjectName(QStringLiteral("hint"));
    isoLayout->addWidget(m_isoHint);
    layout->addWidget(isoCard);

    auto *driveCard = makeCard();
    auto *driveLayout = new QVBoxLayout(driveCard);
    driveLayout->setContentsMargins(16, 16, 16, 16);
    driveLayout->setSpacing(10);
    auto *driveSection = new QLabel(QStringLiteral("USB DRIVE"));
    driveSection->setObjectName(QStringLiteral("section"));
    driveLayout->addWidget(driveSection);
    auto *driveRow = new QHBoxLayout;
    m_driveCombo = new QComboBox;
    m_refreshButton = new QPushButton(QStringLiteral("Refresh"));
    driveRow->addWidget(m_driveCombo, 1);
    driveRow->addWidget(m_refreshButton);
    driveLayout->addLayout(driveRow);
    layout->addWidget(driveCard);

    auto *spaceCard = makeCard();
    auto *spaceLayout = new QVBoxLayout(spaceCard);
    spaceLayout->setContentsMargins(16, 16, 16, 16);
    spaceLayout->setSpacing(10);
    auto *spaceSection = new QLabel(QStringLiteral("LEFTOVER SPACE"));
    spaceSection->setObjectName(QStringLiteral("section"));
    spaceLayout->addWidget(spaceSection);
    m_dataCheck = new QCheckBox(QStringLiteral("Make leftover space usable"));
    m_dataCheck->setChecked(true);
    spaceLayout->addWidget(m_dataCheck);
    auto *fsRow = new QHBoxLayout;
    m_fsCombo = new QComboBox;
    for (const FsChoice &choice : kFilesystems) {
        if (!hasMkfs(choice.mkfs))
            continue;
        m_fsCombo->addItem(QString::fromUtf8(choice.label), QString::fromUtf8(choice.id));
        m_fsCombo->setItemData(m_fsCombo->count() - 1, QString::fromUtf8(choice.note), Qt::ToolTipRole);
    }
    m_labelEdit = new QLineEdit(QStringLiteral("OMARCHY"));
    m_labelEdit->setPlaceholderText(QStringLiteral("Volume label"));
    fsRow->addWidget(m_fsCombo, 1);
    fsRow->addWidget(m_labelEdit, 1);
    spaceLayout->addLayout(fsRow);
    m_spaceHint = new QLabel;
    m_spaceHint->setObjectName(QStringLiteral("hint"));
    m_spaceHint->setWordWrap(true);
    spaceLayout->addWidget(m_spaceHint);
    layout->addWidget(spaceCard);

    auto *warning = new QLabel(QStringLiteral("Writing will erase all data on the selected drive."));
    warning->setObjectName(QStringLiteral("warning"));
    warning->setWordWrap(true);
    layout->addWidget(warning);

    m_flashButton = new QPushButton(QStringLiteral("Flash USB Stick"));
    m_flashButton->setObjectName(QStringLiteral("flash"));
    layout->addWidget(m_flashButton);

    m_progress = new QProgressBar;
    m_progress->setRange(0, 100);
    m_progress->setValue(0);
    m_progress->setTextVisible(false);
    layout->addWidget(m_progress);
    m_status = new QLabel(QStringLiteral("Ready"));
    m_status->setObjectName(QStringLiteral("hint"));
    m_status->setWordWrap(true);
    layout->addWidget(m_status);
    layout->addStretch();
    setCentralWidget(root);

    connect(m_browseButton, &QPushButton::clicked, this, [this] {
        const QString path = QFileDialog::getOpenFileName(
            this, QStringLiteral("Select ISO"),
            isoDownloadDir(),
            QStringLiteral("ISO images (*.iso)"));
        if (!path.isEmpty())
            setIsoPath(path);
    });
    connect(m_isoEdit, &QLineEdit::textChanged, this, [this](const QString &) { updateSpaceHint(); });
    connect(m_downloadButton, &QPushButton::clicked, this, [this] {
        if (m_downloader.running()) {
            m_downloader.cancel();
            return;
        }
        m_downloadClock.invalidate();
        m_downloader.start(isoDownloadDir());
        setBusy(true);
        m_downloadButton->setEnabled(true);
        m_downloadButton->setText(QStringLiteral("Cancel download"));
        setStatus(QStringLiteral("Finding latest Omarchy ISO..."));
    });
    connect(&m_downloader, &IsoDownloader::resolved, this,
            [this](const QString &version, const QString &fileName, bool fallback) {
                const QString text = fallback
                    ? QStringLiteral("Could not find the latest ISO. Downloading Omarchy %1 (%2)...")
                    : QStringLiteral("Downloading Omarchy %1 (%2)...");
                setStatus(text.arg(version, fileName));
            });
    connect(&m_downloader, &IsoDownloader::statusChanged, this, [this](const QString &message) {
        setStatus(message);
    });
    connect(&m_downloader, &IsoDownloader::progressChanged, this,
            [this](qint64 received, qint64 total) {
                if (!m_downloadClock.isValid())
                    m_downloadClock.start();
                if (total > 0) {
                    m_progress->setRange(0, 100);
                    m_progress->setValue(qBound(0, static_cast<int>((received * 100) / total), 100));
                } else {
                    m_progress->setRange(0, 0);
                }
                const QString ver = m_downloader.version();
                setStatus(QStringLiteral("Downloading Omarchy %1… %2 / %3 · %4 · %5 left")
                              .arg(ver.isEmpty() ? QStringLiteral("ISO") : ver,
                                   QLocale().formattedDataSize(received),
                                   total > 0 ? QLocale().formattedDataSize(total)
                                             : QStringLiteral("?"),
                                   formatSpeed(received, m_downloadClock.elapsed()),
                                   formatEta(received, total, m_downloadClock.elapsed())));
            });
    connect(&m_downloader, &IsoDownloader::finished, this, [this](bool ok, const QString &value) {
        m_downloadButton->setText(QStringLiteral("Download latest Omarchy ISO"));
        setBusy(false);
        m_progress->setRange(0, 100);
        if (ok) {
            setIsoPath(value);
            setStatus(QStringLiteral("Saved Omarchy %1 to %2").arg(m_downloader.version(), value),
                      QStringLiteral("ok"));
            m_progress->setValue(100);
        } else {
            setStatus(value, QStringLiteral("warning"));
            m_progress->setValue(0);
        }
    });
    connect(m_refreshButton, &QPushButton::clicked, &m_scanner, &DeviceScanner::refresh);
    connect(&m_scanner, &DeviceScanner::updated, this, &MainWindow::rebuildDriveList);
    connect(m_driveCombo, &QComboBox::currentIndexChanged, this, [this](int) { updateSpaceHint(); });
    connect(m_fsCombo, &QComboBox::currentIndexChanged, this, [this](int) { updateSpaceHint(); });
    connect(m_dataCheck, &QCheckBox::toggled, this, [this](bool checked) {
        m_fsCombo->setEnabled(checked);
        m_labelEdit->setEnabled(checked);
        updateSpaceHint();
    });
    connect(m_flashButton, &QPushButton::clicked, this, [this] {
        if (m_flash.running())
            abortWrite();
        else
            flash();
    });
    connect(&m_flash, &FlashSession::statusChanged, this, [this](const QString &message) {
        setStatus(message);
    });
    connect(&m_flash, &FlashSession::progressChanged, this,
            [this](int percent, qint64 current, qint64 total, bool synced) {
                if (!m_writeClock.isValid())
                    m_writeClock.start();
                m_progress->setRange(0, 100);
                m_progress->setValue(percent);
                const qint64 session = qMax(qint64(0), current - m_writeOffsetStart);
                const qint64 remainTotal = qMax(qint64(0), total - m_writeOffsetStart);
                setStatus(QStringLiteral("Writing image… %1 / %2 · %3 · %4 left")
                              .arg(QLocale().formattedDataSize(current),
                                   total > 0 ? QLocale().formattedDataSize(total)
                                             : QStringLiteral("?"),
                                   formatSpeed(session, m_writeClock.elapsed()),
                                   formatEta(session, remainTotal, m_writeClock.elapsed())));
                if (synced) {
                    m_writeCheckpoint.offset = current;
                    saveWriteCheckpoint(m_writeCheckpoint);
                }
            });
    connect(&m_flash, &FlashSession::finished, this, [this](bool ok, const QString &message) {
        m_flashButton->setText(QStringLiteral("Flash USB Stick"));
        setBusy(false);
        if (m_scanTimer)
            m_scanTimer->start(kScanIntervalMs);
        QString text = message;
        if (!ok && m_flash.cancelled()) {
            if (m_writeCheckpoint.isoSize > 0 && m_writeCheckpoint.offset >= m_writeCheckpoint.isoSize) {
                text = QStringLiteral("Write aborted after the image was fully written. The stick may already boot. "
                                      "Flash again and choose Resume to finish leftover space.");
            } else {
                text = QStringLiteral("Write aborted. The USB stick is incomplete and not bootable until you resume or flash it again.");
            }
        } else if (!ok && m_flash.imageWritten() && !text.contains(QStringLiteral("Resume"))) {
            text += QStringLiteral("\n\nFlash again and choose Resume to finish leftover space.");
        }
        setStatus(text, ok ? QStringLiteral("ok") : QStringLiteral("warning"));
        if (ok || m_flash.clearCheckpoint())
            clearWriteCheckpoint(m_writeCheckpoint);
        QMessageBox box(this);
        box.setWindowTitle(ok ? QStringLiteral("Done")
                              : m_flash.cancelled() ? QStringLiteral("Aborted")
                                                    : QStringLiteral("Flash failed"));
        box.setText(text);
        if (ok)
            m_progress->setValue(100);
        box.setIcon(ok ? QMessageBox::Information
                       : m_flash.cancelled() ? QMessageBox::Warning : QMessageBox::Critical);
        box.exec();
        m_scanner.refresh();
    });

    m_scanTimer = new QTimer(this);
    connect(m_scanTimer, &QTimer::timeout, &m_scanner, &DeviceScanner::refresh);
    m_scanTimer->start(kScanIntervalMs);
    m_scanner.refresh();
    detectExistingIso();
    updateSpaceHint();
}

void MainWindow::rebuildDriveList()
{
    const QString previous = selectedDevice();
    m_driveCombo->clear();
    for (const UsbDrive &drive : m_scanner.drives()) {
        m_driveCombo->addItem(drive.displayName(), drive.byId.isEmpty() ? drive.path : drive.byId);
        m_driveCombo->setItemData(m_driveCombo->count() - 1, drive.sizeBytes, Qt::UserRole + 1);
        m_driveCombo->setItemData(m_driveCombo->count() - 1, drive.serial, Qt::UserRole + 3);
    }
    if (m_driveCombo->count() == 0)
        m_driveCombo->addItem(QStringLiteral("No USB stick found"));
    const int index = m_driveCombo->findData(previous);
    if (index >= 0)
        m_driveCombo->setCurrentIndex(index);
    updateSpaceHint();
}

void MainWindow::detectExistingIso()
{
    const QDir dir(isoDownloadDir());
    QFileInfoList matches = dir.entryInfoList({QStringLiteral("omarchy*.iso")}, QDir::Files, QDir::Time);
    if (matches.isEmpty())
        matches = dir.entryInfoList({QStringLiteral("*.iso")}, QDir::Files, QDir::Time);
    if (!matches.isEmpty())
        setIsoPath(matches.first().absoluteFilePath());
}

void MainWindow::setStatus(const QString &text, const QString &role)
{
    m_status->setText(text);
    if (m_status->objectName() == role)
        return;
    m_status->setObjectName(role);
    m_status->style()->unpolish(m_status);
    m_status->style()->polish(m_status);
}

void MainWindow::setBusy(bool busy)
{
    m_isoEdit->setEnabled(!busy);
    m_browseButton->setEnabled(!busy);
    m_driveCombo->setEnabled(!busy);
    m_refreshButton->setEnabled(!busy);
    const bool canFormat = m_fsCombo->count() > 0;
    m_dataCheck->setEnabled(!busy && canFormat);
    m_fsCombo->setEnabled(!busy && canFormat && m_dataCheck->isChecked());
    m_labelEdit->setEnabled(!busy && canFormat && m_dataCheck->isChecked());
    m_flashButton->setEnabled(!busy);
    m_downloadButton->setEnabled(!busy || m_downloader.running());
}

void MainWindow::updateSpaceHint()
{
    auto setLabelRole = [](QLabel *label, const QString &role) {
        if (label->objectName() == role)
            return;
        label->setObjectName(role);
        label->style()->unpolish(label);
        label->style()->polish(label);
    };

    const QString isoText = m_isoEdit->text().trimmed();
    const QFileInfo iso(isoText);
    const bool validIso = !isoText.isEmpty() && iso.exists() && iso.isFile();
    if (isoText.isEmpty()) {
        m_isoHint->setText(QStringLiteral("Drop an .iso here, browse, or download."));
        setLabelRole(m_isoHint, QStringLiteral("hint"));
    } else if (validIso) {
        m_isoHint->setText(QStringLiteral("%1 · %2")
                               .arg(iso.fileName(), QLocale().formattedDataSize(iso.size())));
        setLabelRole(m_isoHint, QStringLiteral("hint"));
    } else {
        m_isoHint->setText(QStringLiteral("ISO file not found."));
        setLabelRole(m_isoHint, QStringLiteral("warning"));
    }

    const qint64 driveSize = selectedDriveSize();
    const qint64 isoSize = validIso ? iso.size() : 0;
    const bool canFormat = m_fsCombo->count() > 0;
    if (!canFormat) {
        m_dataCheck->setChecked(false);
        m_dataCheck->setEnabled(false);
    }
    m_fsCombo->setEnabled(canFormat && m_dataCheck->isChecked() && !m_flash.running() && !m_downloader.running());
    m_labelEdit->setEnabled(canFormat && m_dataCheck->isChecked() && !m_flash.running() && !m_downloader.running());
    if (!canFormat) {
        m_spaceHint->setText(QStringLiteral("No mkfs tool is installed, so leftover space cannot be formatted."));
        setLabelRole(m_spaceHint, QStringLiteral("hint"));
        return;
    }

    if (driveSize <= 0) {
        m_spaceHint->setText(QStringLiteral("Plug in a USB stick to continue."));
        setLabelRole(m_spaceHint, QStringLiteral("hint"));
        return;
    }
    if (isoSize <= 0) {
        m_spaceHint->setText(QStringLiteral("Select an ISO to estimate leftover space."));
        setLabelRole(m_spaceHint, QStringLiteral("hint"));
        return;
    }
    const qint64 leftover = driveSize - isoSize;
    if (leftover < 0) {
        m_spaceHint->setText(QStringLiteral("ISO is larger than the selected drive."));
        setLabelRole(m_spaceHint, QStringLiteral("warning"));
        return;
    }
    setLabelRole(m_spaceHint, QStringLiteral("hint"));
    if (leftover < 16ll * 1024 * 1024) {
        m_spaceHint->setText(QStringLiteral("This drive is barely larger than the ISO. Leftover space may be too small."));
        return;
    }
    if (!m_dataCheck->isChecked()) {
        m_spaceHint->setText(QStringLiteral("%1 will be left unused.")
                                 .arg(QLocale().formattedDataSize(leftover)));
        return;
    }
    const QString note = m_fsCombo->currentData(Qt::ToolTipRole).toString();
    m_spaceHint->setText(QStringLiteral("%1 will be formatted as %2. %3")
                             .arg(QLocale().formattedDataSize(leftover), m_fsCombo->currentText(), note));
}

void MainWindow::flash()
{
    const QString iso = m_isoEdit->text().trimmed();
    const QFileInfo isoInfo(iso);
    if (iso.isEmpty() || !isoInfo.exists() || !isoInfo.isFile()) {
        QMessageBox::warning(this, QStringLiteral("Missing ISO"), QStringLiteral("Choose a valid ISO image first."));
        return;
    }
    const QString device = selectedDevice();
    if (device.isEmpty() || m_scanner.drives().isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("No drive"), QStringLiteral("Select a USB drive."));
        return;
    }
    if (m_dataCheck->isChecked() && selectedFilesystem().isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("No filesystem tool"),
                             QStringLiteral("Install an mkfs tool, or turn off leftover space."));
        return;
    }
    const QString isoAbs = isoInfo.absoluteFilePath();
    const qint64 isoSize = isoInfo.size();
    const qint64 isoMtime = isoInfo.lastModified().toSecsSinceEpoch();
    const QString serial = selectedDriveSerial();
    const qint64 driveSize = selectedDriveSize();
    const qint64 leftover = driveSize - isoSize;
    if (leftover < 0) {
        QMessageBox::warning(this, QStringLiteral("Drive too small"),
                             QStringLiteral("The selected ISO is larger than this USB drive."));
        return;
    }

    if (m_scanTimer)
        m_scanTimer->stop();
    bool started = false;
    struct TimerRestarter {
        QTimer *timer;
        bool &started;
        ~TimerRestarter()
        {
            if (!started && timer)
                timer->start(kScanIntervalMs);
        }
    } restarter{m_scanTimer, started};

    const QString volumeLabel = m_labelEdit->text().trimmed();

    qint64 offset = 0;
    WriteCheckpoint previous;
    for (const WriteCheckpoint &candidate : loadWriteCheckpoints()) {
        if (candidate.matches(isoAbs, isoSize, isoMtime, device, serial, driveSize)) {
            previous = candidate;
            break;
        }
    }
    if (previous.offset > 0) {
        QMessageBox box(this);
        box.setIcon(QMessageBox::Question);
        box.setWindowTitle(QStringLiteral("Resume write?"));
        if (previous.offset >= isoSize) {
            box.setText(QStringLiteral("The ISO was already written to this drive.\nFinish leftover space, or start again from scratch?"));
        } else {
            const int pct = isoSize > 0 ? static_cast<int>((previous.offset * 100) / isoSize) : 0;
            box.setText(QStringLiteral("A previous write can be resumed at %1 of %2 (%3%).")
                            .arg(QLocale().formattedDataSize(previous.offset),
                                 QLocale().formattedDataSize(isoSize), QString::number(pct)));
        }
        auto *resumeBtn = box.addButton(QStringLiteral("Resume"), QMessageBox::AcceptRole);
        box.addButton(QStringLiteral("Start again"), QMessageBox::DestructiveRole);
        box.addButton(QMessageBox::Cancel);
        box.exec();
        if (box.clickedButton() == resumeBtn)
            offset = qMin(previous.offset, isoSize);
        else if (box.clickedButton() == box.button(QMessageBox::Cancel) || !box.clickedButton())
            return;
    }

    if (offset == 0) {
        QString extra;
        if (m_dataCheck->isChecked() && leftover >= 16ll * 1024 * 1024) {
            extra = QStringLiteral("\n\nLeftover %1 will be formatted as %2 (%3).")
                        .arg(QLocale().formattedDataSize(leftover), m_fsCombo->currentText(),
                             volumeLabel.isEmpty() ? QStringLiteral("unlabeled") : volumeLabel);
        }
        const auto answer = QMessageBox::warning(
            this, QStringLiteral("Erase USB drive?"),
            QStringLiteral("This will erase all data on:\n\n%1\n\nand write:\n%2%3\n\nThis cannot be undone.")
                .arg(m_driveCombo->currentText(), isoAbs, extra),
            QMessageBox::Cancel | QMessageBox::Ok, QMessageBox::Cancel);
        if (answer != QMessageBox::Ok)
            return;
    }

    m_writeCheckpoint.isoPath = isoAbs;
    m_writeCheckpoint.isoSize = isoSize;
    m_writeCheckpoint.isoMtime = isoMtime;
    m_writeCheckpoint.devicePath = device;
    m_writeCheckpoint.deviceSerial = serial;
    m_writeCheckpoint.deviceSize = driveSize;
    m_writeCheckpoint.offset = offset;
    saveWriteCheckpoint(m_writeCheckpoint);
    m_writeOffsetStart = offset;

    started = true;
    setBusy(true);
    m_flashButton->setEnabled(true);
    m_flashButton->setText(QStringLiteral("Abort write"));
    m_progress->setValue(isoSize > 0 ? static_cast<int>((offset * 100) / isoSize) : 0);
    m_writeClock.invalidate();
    setStatus(offset > 0 ? QStringLiteral("Resuming...") : QStringLiteral("Starting..."));
    m_flash.start(isoAbs, device, selectedFilesystem(), volumeLabel,
                  m_dataCheck->isChecked(), offset);
}

qint64 MainWindow::selectedDriveSize() const
{
    if (m_scanner.drives().isEmpty())
        return 0;
    return m_driveCombo->currentData(Qt::UserRole + 1).toLongLong();
}

QString MainWindow::selectedDevice() const
{
    if (m_scanner.drives().isEmpty())
        return {};
    return m_driveCombo->currentData().toString();
}

QString MainWindow::selectedDriveSerial() const
{
    if (m_scanner.drives().isEmpty())
        return {};
    return m_driveCombo->currentData(Qt::UserRole + 3).toString();
}

QString MainWindow::selectedFilesystem() const
{
    const QString id = m_fsCombo->currentData().toString();
    if (!id.isEmpty())
        return id;
    return m_dataCheck->isChecked() ? QString() : QStringLiteral("exfat");
}

void MainWindow::setIsoPath(const QString &path)
{
    m_isoEdit->setText(path);
    updateSpaceHint();
}

bool MainWindow::confirmAbort()
{
    return QMessageBox::warning(
               this, QStringLiteral("Abort write?"),
               QStringLiteral("This stops the write immediately.\n\n"
                              "The USB stick will be incomplete and not bootable until you resume or flash it again. "
               "A write aborted after the image is fully written may still boot."),
               QMessageBox::Cancel | QMessageBox::Ok, QMessageBox::Cancel)
        == QMessageBox::Ok;
}

void MainWindow::abortWrite()
{
    if (!m_flash.running() || !confirmAbort() || !m_flash.running())
        return;
    m_flashButton->setEnabled(false);
    setStatus(QStringLiteral("Aborting..."));
    m_flash.cancel();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (m_flash.running()) {
        if (!confirmAbort()) {
            event->ignore();
            return;
        }
        if (m_flash.running())
            m_flash.cancel();
    }
    if (m_downloader.running())
        m_downloader.cancel();
    QMainWindow::closeEvent(event);
}

void MainWindow::dragEnterEvent(QDragEnterEvent *event)
{
    if (m_flash.running() || m_downloader.running() || !event->mimeData()->hasUrls())
        return;
    const auto urls = event->mimeData()->urls();
    if (urls.isEmpty())
        return;
    const QString path = urls.first().toLocalFile();
    if (path.endsWith(QLatin1String(".iso"), Qt::CaseInsensitive))
        event->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent *event)
{
    if (m_flash.running() || m_downloader.running())
        return;
    const auto urls = event->mimeData()->urls();
    if (urls.isEmpty())
        return;
    const QString path = urls.first().toLocalFile();
    if (path.endsWith(QLatin1String(".iso"), Qt::CaseInsensitive))
        setIsoPath(path);
}
