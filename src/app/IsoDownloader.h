#pragma once

#include <QCryptographicHash>
#include <QNetworkAccessManager>
#include <QObject>
#include <QSaveFile>
#include <QUrl>
#include <atomic>
#include <memory>

class QNetworkReply;

class IsoDownloader : public QObject
{
    Q_OBJECT
public:
    explicit IsoDownloader(QObject *parent = nullptr);
    ~IsoDownloader() override;
    void start(const QString &directory);
    void cancel();
    bool running() const { return m_active; }
    QString version() const { return m_version; }
    QString fileName() const { return m_fileName; }

    static QString versionFromFileName(const QString &fileName);
    static bool trustedIsoUrl(const QString &url);
    static bool newerVersion(const QString &a, const QString &b);
    static QString newestIsoUrl(const QString &html);
    static QString parseSha256(const QByteArray &body);

signals:
    void resolved(const QString &version, const QString &fileName, bool fallback);
    void statusChanged(const QString &message);
    void progressChanged(qint64 received, qint64 total);
    void finished(bool ok, const QString &pathOrError);

private:
    std::unique_ptr<QSaveFile> m_file;
    std::unique_ptr<QCryptographicHash> m_hash;
    std::shared_ptr<std::atomic<bool>> m_verifyCancel;
    QNetworkAccessManager m_nam;
    QNetworkReply *m_reply = nullptr;
    QByteArray m_magic;
    QString m_expectedHash;
    QString m_rejectReason;
    bool m_active = false;
    bool m_fallback = false;
    bool m_checkedMagic = false;
    QString m_version;
    QString m_fileName;
    void fetchChecksum(const QUrl &isoUrl, const QString &directory);
    void verifyExistingOrDownload(const QUrl &isoUrl, const QString &destination);
    void beginDownload(const QUrl &url, const QString &destination);
    void fail(const QString &message);
};
