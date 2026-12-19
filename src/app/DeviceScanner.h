#pragma once

#include <QObject>
#include <QProcess>
#include <QTimer>
#include <QVector>

struct UsbDrive {
    QString path;
    QString byId;
    QString model;
    QString vendor;
    QString serial;
    qint64 sizeBytes = 0;
    bool usb = false;
    bool removable = false;

    bool operator==(const UsbDrive &other) const = default;
    QString displayName() const;
};

class DeviceScanner : public QObject
{
    Q_OBJECT
public:
    explicit DeviceScanner(QObject *parent = nullptr);
    ~DeviceScanner() override;
    QVector<UsbDrive> drives() const { return m_drives; }
    void refresh();

    static QVector<UsbDrive> parseWindowsJson(const QByteArray &data);

signals:
    void updated();

private:
    QVector<UsbDrive> m_drives;
    QProcess m_process;
    QTimer m_timeoutTimer;
    bool m_initialized = false;
    void parseOutput(const QByteArray &data);
#ifndef Q_OS_WIN
    static void lookupById(QVector<UsbDrive> &drives);
#endif
};
