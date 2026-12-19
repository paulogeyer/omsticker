#include "FlashSession.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>

#ifdef Q_OS_WIN
#include <QLocalServer>
#include <QLocalSocket>
#include <QUuid>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

namespace {

QString quoteWinArg(const QString &arg)
{
    if (!arg.isEmpty() && !arg.contains(QLatin1Char(' ')) && !arg.contains(QLatin1Char('\t'))
        && !arg.contains(QLatin1Char('"'))) {
        return arg;
    }
    QString out(QLatin1Char('"'));
    int backslashes = 0;
    for (const QChar c : arg) {
        if (c == QLatin1Char('\\')) {
            ++backslashes;
        } else if (c == QLatin1Char('"')) {
            out.append(QString(backslashes * 2 + 1, QLatin1Char('\\')));
            out.append(QLatin1Char('"'));
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(QString(backslashes, QLatin1Char('\\')));
                backslashes = 0;
            }
            out.append(c);
        }
    }
    if (backslashes > 0)
        out.append(QString(backslashes * 2, QLatin1Char('\\')));
    out.append(QLatin1Char('"'));
    return out;
}

}
#endif

FlashSession::FlashSession(QObject *parent)
    : QObject(parent)
#ifndef Q_OS_WIN
    , m_process(std::make_unique<QProcess>())
#endif
{
#ifdef Q_OS_WIN
    connect(&m_winPollTimer, &QTimer::timeout, this, &FlashSession::pollWinProcess);
#else
    m_killTimer.setSingleShot(true);
    connect(&m_killTimer, &QTimer::timeout, this, [this] {
        if (m_process && m_process->state() != QProcess::NotRunning)
            m_process->kill();
    });

    connect(m_process.get(), &QProcess::readyReadStandardOutput, this, [this] {
        drainStdout(false);
    });
    connect(m_process.get(), &QProcess::readyReadStandardError, this, [this] { drainStderr(); });
    connect(m_process.get(), &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            m_killTimer.stop();
            report(false, QStringLiteral("Could not start the USB writer: %1").arg(m_process->errorString()));
        }
    });
    connect(m_process.get(), &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        m_killTimer.stop();
        drainStdout(true);
        drainStderr();
        if (m_reported)
            return;
        if (m_cancelled) {
            report(false, QStringLiteral("Write aborted."));
            return;
        }
        const QString detail = QString::fromLocal8Bit(m_stderr).trimmed();
        if (status != QProcess::NormalExit) {
            report(false, detail.isEmpty() ? QStringLiteral("Helper process crashed")
                                           : QStringLiteral("Helper process crashed: %1").arg(detail.left(500)));
            return;
        }
        if (code == 0) {
            report(true, QStringLiteral("USB stick is ready."));
            return;
        }
        if (code == 126 || code == 127)
            report(false, QStringLiteral("Could not start the USB writer"));
        else if (detail.isEmpty())
            report(false, QStringLiteral("Flash helper failed"));
        else
            report(false, QStringLiteral("Flash helper failed: %1").arg(detail.left(500)));
    });
#endif
}

FlashSession::~FlashSession()
{
#ifdef Q_OS_WIN
    if (running())
        cancel();
    cleanupWinProcess();
#else
    m_killTimer.stop();
    if (!m_process)
        return;
    if (m_process->state() != QProcess::NotRunning) {
        m_cancelled = true;
        m_process->terminate();
        if (!m_process->waitForFinished(300)) {
            m_process->kill();
            m_process->waitForFinished(200);
        }
    }
    if (m_process->state() != QProcess::NotRunning) {
        m_process->disconnect();
        m_process.release();
    }
#endif
}

void FlashSession::processOutputBytes(const QByteArray &data, bool flush)
{
    m_buffer += data;
    while (true) {
        const int newline = m_buffer.indexOf('\n');
        if (newline < 0)
            break;
        const QByteArray line = m_buffer.left(newline);
        m_buffer.remove(0, newline + 1);
        handleLine(line);
    }
    if (flush && !m_buffer.isEmpty()) {
        const QByteArray tail = m_buffer;
        m_buffer.clear();
        handleLine(tail);
    }
}

#ifndef Q_OS_WIN
void FlashSession::drainStdout(bool flushRemainder)
{
    if (!m_process)
        return;
    processOutputBytes(m_process->readAllStandardOutput(), flushRemainder);
}

void FlashSession::drainStderr()
{
    if (!m_process)
        return;
    m_stderr += m_process->readAllStandardError();
    if (m_stderr.size() > 8192)
        m_stderr = m_stderr.right(8192);
}
#else
void FlashSession::cleanupWinProcess()
{
    m_winPollTimer.stop();
    if (m_pipeSocket) {
        m_pipeSocket->disconnect(this);
        m_pipeSocket->close();
        m_pipeSocket->deleteLater();
        m_pipeSocket = nullptr;
    }
    if (m_pipeServer) {
        m_pipeServer->close();
        m_pipeServer.reset();
    }
    if (m_winProcess) {
        CloseHandle(static_cast<HANDLE>(m_winProcess));
        m_winProcess = nullptr;
    }
}

void FlashSession::pollWinProcess()
{
    if (!m_winProcess)
        return;
    HANDLE h = static_cast<HANDLE>(m_winProcess);
    if (WaitForSingleObject(h, 0) != WAIT_OBJECT_0)
        return;

    DWORD code = 1;
    GetExitCodeProcess(h, &code);
    if (m_pipeSocket && m_pipeSocket->bytesAvailable() > 0)
        processOutputBytes(m_pipeSocket->readAll(), true);
    else if (!m_buffer.isEmpty())
        processOutputBytes({}, true);

    cleanupWinProcess();
    if (m_reported)
        return;
    if (m_cancelled) {
        report(false, QStringLiteral("Write aborted."));
        return;
    }
    if (code == 0)
        report(true, QStringLiteral("USB stick is ready."));
    else
        report(false, QStringLiteral("Flash helper exited with code %1").arg(code));
}
#endif

void FlashSession::report(bool ok, const QString &message)
{
    if (m_reported)
        return;
    m_reported = true;
    emit finished(ok, message);
}

QString FlashSession::helperPath()
{
    const QString env = qEnvironmentVariable("OMSTICKER_HELPER");
    if (!env.isEmpty() && QFile::exists(env))
        return env;
#ifdef Q_OS_WIN
    return QCoreApplication::applicationDirPath() + QStringLiteral("/omsticker-helper.exe");
#else
    const QString local = QCoreApplication::applicationDirPath() + QStringLiteral("/omsticker-helper");
    if (QFile::exists(local))
        return local;
#ifdef OMSTICKER_HELPER_PATH
    return QStringLiteral(OMSTICKER_HELPER_PATH);
#else
    return QStringLiteral("/usr/lib/omsticker/omsticker-helper");
#endif
#endif
}

bool FlashSession::running() const
{
#ifdef Q_OS_WIN
    return m_winProcess != nullptr;
#else
    return m_process && m_process->state() != QProcess::NotRunning;
#endif
}

void FlashSession::start(const QString &iso, const QString &device, const QString &filesystem,
                         const QString &label, bool dataPartition, qint64 offset)
{
    if (running())
        return;
    m_buffer.clear();
    m_stderr.clear();
    m_reported = false;
    m_cancelled = false;
    m_imageWritten = false;
    m_clearCheckpoint = false;
    const QString helper = helperPath();
    if (!QFileInfo::exists(helper)) {
        report(false, QStringLiteral("USB writer helper was not found"));
        return;
    }
    QStringList args{QStringLiteral("flash"), QStringLiteral("--iso"), iso, QStringLiteral("--device"),
                     device, QStringLiteral("--filesystem"), filesystem, QStringLiteral("--label"), label,
                     QStringLiteral("--offset"), QString::number(offset)};
    if (!dataPartition)
        args << QStringLiteral("--no-data-partition");

#ifdef Q_OS_WIN
    cleanupWinProcess();
    const QString pipeName = QStringLiteral("omsticker-%1-%2")
                                 .arg(QCoreApplication::applicationPid())
                                 .arg(QUuid::createUuid().toString(QUuid::Id128));
    m_pipeServer = std::make_unique<QLocalServer>();
    m_pipeServer->setSocketOptions(QLocalServer::WorldAccessOption);
    if (!m_pipeServer->listen(pipeName)) {
        const QString err = m_pipeServer->errorString();
        cleanupWinProcess();
        report(false, QStringLiteral("Could not create helper communication pipe: %1").arg(err));
        return;
    }
    connect(m_pipeServer.get(), &QLocalServer::newConnection, this, [this] {
        if (!m_pipeServer)
            return;
        QLocalSocket *sock = m_pipeServer->nextPendingConnection();
        if (!sock)
            return;
        if (m_pipeSocket) {
            sock->close();
            sock->deleteLater();
            return;
        }
        m_pipeSocket = sock;
        connect(m_pipeSocket, &QLocalSocket::readyRead, this, [this] {
            if (m_pipeSocket)
                processOutputBytes(m_pipeSocket->readAll(), false);
        });
        connect(m_pipeSocket, &QLocalSocket::disconnected, this, [this] {
            if (m_pipeSocket && m_pipeSocket->bytesAvailable() > 0)
                processOutputBytes(m_pipeSocket->readAll(), true);
            else if (!m_buffer.isEmpty())
                processOutputBytes({}, true);
        });
    });

    args << QStringLiteral("--pipe") << pipeName;
    QStringList quoted;
    quoted.reserve(args.size());
    for (const QString &a : args)
        quoted << quoteWinArg(a);
    const QString paramStr = quoted.join(QLatin1Char(' '));
    const QString helperWin = QDir::toNativeSeparators(helper);

    SHELLEXECUTEINFOW sei {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = reinterpret_cast<LPCWSTR>(helperWin.utf16());
    sei.lpParameters = reinterpret_cast<LPCWSTR>(paramStr.utf16());
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        const DWORD err = GetLastError();
        cleanupWinProcess();
        if (err == ERROR_CANCELLED)
            report(false, QStringLiteral("Administrator permission was denied."));
        else
            report(false, QStringLiteral("Could not start the USB writer (Windows error %1)").arg(err));
        return;
    }
    m_winProcess = sei.hProcess;
    m_winPollTimer.start(150);
#else
    m_killTimer.stop();
    m_process->start(helper, args);
#endif
}

void FlashSession::cancel()
{
    if (!running())
        return;
    m_cancelled = true;
#ifdef Q_OS_WIN
    if (m_pipeSocket && m_pipeSocket->isOpen()) {
        m_pipeSocket->write("cancel\n");
        m_pipeSocket->flush();
    }
#else
    m_process->terminate();
    m_killTimer.start(3000);
#endif
}

void FlashSession::handleLine(const QByteArray &line)
{
    const QByteArray trimmed = line.trimmed();
    if (trimmed.isEmpty())
        return;
    const QJsonDocument doc = QJsonDocument::fromJson(trimmed);
    if (!doc.isObject())
        return;
    const QJsonObject obj = doc.object();
    const QString type = obj.value(QStringLiteral("type")).toString();
    if (type == QLatin1String("status")) {
        emit statusChanged(obj.value(QStringLiteral("message")).toString());
    } else if (type == QLatin1String("progress")) {
        const qint64 current = obj.value(QStringLiteral("current")).toVariant().toLongLong();
        const qint64 total = obj.value(QStringLiteral("total")).toVariant().toLongLong();
        const int percent = total > 0 ? qBound(0, static_cast<int>((current * 100) / total), 100) : 0;
        emit progressChanged(percent, current, total, obj.value(QStringLiteral("synced")).toBool());
    } else if (type == QLatin1String("error")) {
        m_imageWritten = obj.value(QStringLiteral("imageWritten")).toBool();
        m_clearCheckpoint = obj.value(QStringLiteral("clearCheckpoint")).toBool();
        report(false, obj.value(QStringLiteral("message")).toString());
    } else if (type == QLatin1String("done")) {
        const QString warning = obj.value(QStringLiteral("warning")).toString();
        const QString part = obj.value(QStringLiteral("dataPartition")).toString();
        const QString fs = obj.value(QStringLiteral("filesystem")).toString();
        if (!warning.isEmpty())
            report(true, warning);
        else if (part.isEmpty())
            report(true, QStringLiteral("USB stick is ready. No leftover space was available for a data partition."));
        else
            report(true, QStringLiteral("USB stick is ready. Leftover space is %1 on %2.").arg(fs, part));
    }
}
