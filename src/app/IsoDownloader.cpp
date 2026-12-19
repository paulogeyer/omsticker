#include "IsoDownloader.h"
#include "Version.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRegularExpression>
#include <QUrl>

#include <thread>

namespace {
constexpr auto kFallbackIso = "https://iso.omarchy.org/omarchy-4.0.6.iso";
constexpr int kIsoMagicOffset = 32769;

QNetworkRequest requestFor(const QUrl &url)
{
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("OmSticker/%1").arg(QString::fromUtf8(kVersion)));
    return request;
}

bool existingFileMatches(const QString &path, const QString &expectedHash,
                         const std::shared_ptr<std::atomic<bool>> &cancelFlag)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    if (file.size() < 64 * 1024)
        return false;
    if (!file.seek(kIsoMagicOffset) || file.read(5) != QByteArrayLiteral("CD001"))
        return false;
    if (!file.seek(0))
        return false;

    QCryptographicHash hasher(QCryptographicHash::Sha256);
    QByteArray buf(4 * 1024 * 1024, Qt::Uninitialized);
    while (!file.atEnd()) {
        if (cancelFlag && cancelFlag->load())
            return false;
        const qint64 n = file.read(buf.data(), buf.size());
        if (n < 0)
            return false;
        if (n == 0)
            break;
        hasher.addData(QByteArrayView(buf.constData(), n));
    }
    if (cancelFlag && cancelFlag->load())
        return false;
    return QString::fromLatin1(hasher.result().toHex()) == expectedHash;
}

}

QString IsoDownloader::versionFromFileName(const QString &fileName)
{
    static const QRegularExpression re(QStringLiteral(R"(omarchy-([0-9][0-9.]*)\.iso)"));
    const auto match = re.match(fileName);
    return match.hasMatch() ? match.captured(1) : fileName;
}

bool IsoDownloader::trustedIsoUrl(const QString &url)
{
    static const QRegularExpression re(
        QStringLiteral(R"(^https://iso\.omarchy\.org/omarchy-[0-9][0-9.]*\.iso$)"));
    return re.match(url).hasMatch();
}

bool IsoDownloader::newerVersion(const QString &a, const QString &b)
{
    const QStringList pa = a.split(QLatin1Char('.'));
    const QStringList pb = b.split(QLatin1Char('.'));
    const int n = qMax(pa.size(), pb.size());
    for (int i = 0; i < n; ++i) {
        const int va = i < pa.size() ? pa.at(i).toInt() : 0;
        const int vb = i < pb.size() ? pb.at(i).toInt() : 0;
        if (va != vb)
            return va > vb;
    }
    return false;
}

QString IsoDownloader::newestIsoUrl(const QString &html)
{
    static const QRegularExpression re(
        QStringLiteral(R"(https://iso\.omarchy\.org/omarchy-[0-9][0-9.]*\.iso)"));
    QString best;
    QString bestVersion;
    auto it = re.globalMatch(html);
    while (it.hasNext()) {
        const QString url = it.next().captured();
        if (!trustedIsoUrl(url))
            continue;
        const QString version = versionFromFileName(QFileInfo(QUrl(url).path()).fileName());
        if (best.isEmpty() || newerVersion(version, bestVersion)) {
            best = url;
            bestVersion = version;
        }
    }
    return best;
}

QString IsoDownloader::parseSha256(const QByteArray &body)
{
    static const QRegularExpression ws(QStringLiteral("\\s+"));
    const QString hex = QString::fromUtf8(body).trimmed().section(ws, 0, 0).trimmed().toLower();
    if (hex.size() != 64)
        return {};
    for (const QChar c : hex) {
        if (!c.isDigit() && (c < QLatin1Char('a') || c > QLatin1Char('f')))
            return {};
    }
    return hex;
}

IsoDownloader::IsoDownloader(QObject *parent)
    : QObject(parent)
{
}

IsoDownloader::~IsoDownloader()
{
    m_active = false;
    if (m_verifyCancel)
        m_verifyCancel->store(true);
    if (m_reply) {
        m_reply->disconnect(this);
        m_reply->abort();
        m_reply->deleteLater();
        m_reply = nullptr;
    }
    m_file.reset();
    m_hash.reset();
}

void IsoDownloader::fail(const QString &message)
{
    if (m_verifyCancel) {
        m_verifyCancel->store(true);
        m_verifyCancel.reset();
    }
    if (m_reply) {
        m_reply->deleteLater();
        m_reply = nullptr;
    }
    m_file.reset();
    m_hash.reset();
    m_active = false;
    emit finished(false, message);
}

void IsoDownloader::start(const QString &directory)
{
    if (m_active)
        return;
    m_active = true;
    m_fallback = false;
    m_version.clear();
    m_fileName.clear();
    m_expectedHash.clear();
    m_rejectReason.clear();
    m_checkedMagic = false;
    m_magic.clear();
    m_verifyCancel.reset();

    m_reply = m_nam.get(requestFor(QUrl(QStringLiteral("https://omarchy.org/"))));
    connect(m_reply, &QNetworkReply::finished, this, [this, directory] {
        QNetworkReply *discover = m_reply;
        m_reply = nullptr;
        if (!discover)
            return;
        if (!m_active || discover->error() == QNetworkReply::OperationCanceledError) {
            discover->deleteLater();
            if (m_active)
                fail(QStringLiteral("Download cancelled"));
            return;
        }
        if (discover->error() != QNetworkReply::NoError) {
            const QString err = discover->errorString();
            discover->deleteLater();
            fail(QStringLiteral("Could not check for latest ISO: %1").arg(err));
            return;
        }
        QString url = newestIsoUrl(QString::fromUtf8(discover->readAll()));
        discover->deleteLater();
        if (!m_active)
            return;
        if (url.isEmpty()) {
            url = QString::fromUtf8(kFallbackIso);
            m_fallback = true;
        }
        m_fileName = QFileInfo(QUrl(url).path()).fileName();
        if (m_fileName.isEmpty())
            m_fileName = QStringLiteral("omarchy.iso");
        m_version = versionFromFileName(m_fileName);
        emit resolved(m_version, m_fileName, m_fallback);
        fetchChecksum(QUrl(url), directory);
    });
}

void IsoDownloader::fetchChecksum(const QUrl &isoUrl, const QString &directory)
{
    QUrl checksumUrl(isoUrl.toString() + QStringLiteral(".sha256"));
    m_reply = m_nam.get(requestFor(checksumUrl));
    connect(m_reply, &QNetworkReply::finished, this, [this, isoUrl, directory] {
        QNetworkReply *reply = m_reply;
        m_reply = nullptr;
        if (!reply)
            return;
        if (!m_active || reply->error() == QNetworkReply::OperationCanceledError) {
            reply->deleteLater();
            if (m_active)
                fail(QStringLiteral("Download cancelled"));
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            const QString err = reply->errorString();
            reply->deleteLater();
            fail(QStringLiteral("Could not fetch ISO checksum: %1").arg(err));
            return;
        }
        const QString hash = parseSha256(reply->readAll());
        reply->deleteLater();
        if (!m_active)
            return;
        if (hash.isEmpty()) {
            fail(QStringLiteral("Could not verify the ISO download: missing SHA-256 checksum"));
            return;
        }
        m_expectedHash = hash;
        verifyExistingOrDownload(isoUrl, QDir(directory).filePath(m_fileName));
    });
}

void IsoDownloader::verifyExistingOrDownload(const QUrl &isoUrl, const QString &destination)
{
    const QFileInfo existing(destination);
    if (!existing.exists() || !existing.isFile() || existing.size() < 64 * 1024) {
        beginDownload(isoUrl, destination);
        return;
    }

    emit statusChanged(QStringLiteral("Verifying existing Omarchy %1...").arg(m_version));
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    m_verifyCancel = cancelFlag;
    const QString expectedHash = m_expectedHash;
    QPointer<IsoDownloader> self(this);

    std::thread([self, isoUrl, destination, expectedHash, cancelFlag] {
        const bool ok = existingFileMatches(destination, expectedHash, cancelFlag);
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, isoUrl, destination, cancelFlag, ok] {
                if (!self || !self->m_active || cancelFlag->load())
                    return;
                self->m_verifyCancel.reset();
                if (ok) {
                    self->m_active = false;
                    emit self->finished(true, destination);
                } else {
                    self->beginDownload(isoUrl, destination);
                }
            },
            Qt::QueuedConnection);
    }).detach();
}

void IsoDownloader::cancel()
{
    if (!m_active)
        return;
    if (m_verifyCancel) {
        m_verifyCancel->store(true);
        m_verifyCancel.reset();
        m_active = false;
        emit finished(false, QStringLiteral("Download cancelled"));
        return;
    }
    if (m_reply) {
        m_reply->abort();
        return;
    }
    m_active = false;
    emit finished(false, QStringLiteral("Download cancelled"));
}

void IsoDownloader::beginDownload(const QUrl &url, const QString &destination)
{
    m_file = std::make_unique<QSaveFile>(destination);
    if (!m_file->open(QIODevice::WriteOnly)) {
        const QString error = m_file->errorString();
        m_file.reset();
        fail(QStringLiteral("Could not save ISO: %1").arg(error));
        return;
    }
    m_hash = std::make_unique<QCryptographicHash>(QCryptographicHash::Sha256);
    m_checkedMagic = false;
    m_magic.clear();
    m_rejectReason.clear();

    m_reply = m_nam.get(requestFor(url));
    connect(m_reply, &QNetworkReply::downloadProgress, this, &IsoDownloader::progressChanged);
    connect(m_reply, &QNetworkReply::readyRead, this, [this] {
        if (!m_reply || !m_file || !m_hash)
            return;
        const QByteArray chunk = m_reply->readAll();
        if (chunk.isEmpty())
            return;
        if (!m_checkedMagic && m_magic.size() < kIsoMagicOffset + 5)
            m_magic += chunk;
        if (!m_checkedMagic && m_magic.size() >= kIsoMagicOffset + 5) {
            m_checkedMagic = true;
            if (m_magic.mid(kIsoMagicOffset, 5) != QByteArrayLiteral("CD001")) {
                m_rejectReason = QStringLiteral("Downloaded file is not a valid ISO 9660 image");
                m_reply->abort();
                return;
            }
            m_magic.clear();
        }
        m_hash->addData(chunk);
        if (m_file->write(chunk) != chunk.size()) {
            m_rejectReason = QStringLiteral("Could not save ISO: %1").arg(m_file->errorString());
            m_reply->abort();
            return;
        }
    });
    connect(m_reply, &QNetworkReply::finished, this, [this, destination] {
        QNetworkReply *reply = m_reply;
        m_reply = nullptr;
        if (!reply)
            return;
        if (!m_rejectReason.isEmpty()) {
            reply->deleteLater();
            const QString reason = m_rejectReason;
            m_file.reset();
            m_hash.reset();
            m_active = false;
            emit finished(false, reason);
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            const QString error = reply->error() == QNetworkReply::OperationCanceledError
                ? QStringLiteral("Download cancelled")
                : reply->errorString();
            reply->deleteLater();
            m_file.reset();
            m_hash.reset();
            m_active = false;
            emit finished(false, error);
            return;
        }
        const QByteArray tail = reply->readAll();
        if (!tail.isEmpty() && m_file && m_hash) {
            if (!m_checkedMagic)
                m_magic += tail;
            m_hash->addData(tail);
            if (m_file->write(tail) != tail.size()) {
                const QString error = m_file->errorString();
                reply->deleteLater();
                m_file.reset();
                m_hash.reset();
                m_active = false;
                emit finished(false, QStringLiteral("Could not save ISO: %1").arg(error));
                return;
            }
        }
        reply->deleteLater();
        if (!m_checkedMagic && m_magic.size() >= kIsoMagicOffset + 5
            && m_magic.mid(kIsoMagicOffset, 5) == QByteArrayLiteral("CD001"))
            m_checkedMagic = true;
        if (!m_checkedMagic || !m_hash || !m_file) {
            m_file.reset();
            m_hash.reset();
            m_active = false;
            emit finished(false, QStringLiteral("Downloaded file is not a valid ISO 9660 image"));
            return;
        }
        const QString got = QString::fromLatin1(m_hash->result().toHex());
        if (got != m_expectedHash) {
            m_file.reset();
            m_hash.reset();
            m_active = false;
            emit finished(false, QStringLiteral("Downloaded ISO failed the SHA-256 check"));
            return;
        }
        const bool committed = m_file->commit();
        const QString error = m_file->errorString();
        m_file.reset();
        m_hash.reset();
        m_active = false;
        if (!committed) {
            emit finished(false, QStringLiteral("Could not save ISO: %1").arg(error));
        } else {
            emit finished(true, destination);
        }
    });
}
