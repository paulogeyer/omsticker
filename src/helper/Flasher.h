#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>

#include <csignal>
#include <functional>

#ifndef Q_OS_WIN
#include "UDisks.h"
#endif

class Flasher
{
public:
    ~Flasher();

    QString isoPath;
    QString devicePath;
    QString filesystem = QStringLiteral("exfat");
    QString label = QStringLiteral("OMARCHY");
    bool makeDataPartition = true;
    qint64 resumeOffset = 0;

    int run();

    static void requestAbort();
    static bool abortRequested();
    static const volatile sig_atomic_t *abortFlagPtr();
    static void setOutputWriter(std::function<void(const QByteArray &)> writer);
    static void emitMessage(const QByteArray &bytes);
    static QString sanitizeVolumeLabel(const QString &rawLabel, const QString &filesystem);
    static bool verifyWrittenPrefixIO(const std::function<bool(qint64, char *, size_t)> &readIso,
                                      const std::function<bool(qint64, char *, size_t)> &readDev,
                                      qint64 offset, bool allowModifiedPartitionTable = false);
#ifndef Q_OS_WIN
    static bool verifyWrittenPrefix(int isoFd, int devFd, qint64 offset,
                                    bool allowModifiedPartitionTable = false);
    static bool partitionDiskImage(int fd, const QString &devName, const QString &filesystem,
                                   const QString &sanitizedLabel, qint64 isoSize,
                                   bool resumingAfterWrite, int *outPartnoOneBased,
                                   QString *outError);
#endif

private:
#ifndef Q_OS_WIN
    UDisks m_udisks;
    QString m_canonicalDevice;
    int m_devFd = -1;
#else
    int m_diskNumber = -1;
    quint32 m_sectorSize = 512;
    int m_dataPartno = 0;
    quint64 m_dataPartStartBytes = 0;
    void *m_diskHandle = nullptr;
    QVector<void *> m_lockedVolumes;
#endif
    QString m_dataPartition;
    quint64 m_devSize = 0;
    qint64 m_isoSize = 0;
    bool m_resumedFullImage = false;
    bool m_imageWritten = false;

    void closeDevice(bool syncFirst = false);
    bool fail(const QString &message, bool clearCheckpoint = false);
    bool validateIso();
    bool validateDevice();
#ifndef Q_OS_WIN
    bool isUsbOrRemovable(const QString &sysName) const;
    bool unmountDevice();
    int openDevice();
    QString partitionNode(int partnoOneBased) const;
#else
    bool lockAndDismountVolumes();
    bool openDevice();
#endif
    bool writeIso();
    bool createDataPartition();
    bool formatDataPartition();
    QString sanitizedLabel() const;
};
