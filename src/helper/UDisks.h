#pragma once

#include <QString>
#include <QVariantMap>

#include <csignal>

class UDisks
{
public:
    QString error;

    static QString encodeBlockObjectName(const QString &name);
    QString blockPath(const QString &device) const;
    bool unmountTree(const QString &device);
    int openWriteFd(const QString &device);
    bool rescan(const QString &device);
    bool waitForBlock(const QString &device, int timeoutMs = 20000);
    bool formatPartition(const QString &partition, const QString &filesystem, const QString &label,
                         const volatile sig_atomic_t *abortFlag = nullptr);
    void cancelJobs(const QString &device);

private:
    bool call(const QString &path, const QString &interface, const QString &method,
              const QList<QVariant> &args, QList<QVariant> *reply = nullptr, int timeoutMs = 300000);
};
