#include "Flasher.h"
#include "Protocol.h"
#include "Version.h"

#include <QCommandLineParser>
#include <QCoreApplication>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <cstring>
#include <thread>
#else
#include <csignal>
#endif

namespace {

#ifdef Q_OS_WIN
BOOL WINAPI handleCtrl(DWORD)
{
    Flasher::requestAbort();
    return TRUE;
}
#else
void handleSignal(int)
{
    Flasher::requestAbort();
}
#endif

}

int main(int argc, char *argv[])
{
#ifdef Q_OS_WIN
    SetConsoleCtrlHandler(handleCtrl, TRUE);
#else
    struct sigaction sa {};
    sa.sa_handler = handleSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
#endif

    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("omsticker-helper"));
    app.setApplicationVersion(QString::fromUtf8(kVersion));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Privileged OmSticker USB writer"));
    parser.addHelpOption();
    parser.addPositionalArgument(QStringLiteral("command"), QStringLiteral("flash"));
    parser.addOption({QStringLiteral("iso"), QStringLiteral("ISO image path"), QStringLiteral("path")});
    parser.addOption({QStringLiteral("device"), QStringLiteral("Whole-disk block device"), QStringLiteral("path")});
    parser.addOption({QStringLiteral("filesystem"), QStringLiteral("Data partition filesystem"),
                      QStringLiteral("fs"), QStringLiteral("exfat")});
    parser.addOption({QStringLiteral("label"), QStringLiteral("Data volume label"),
                      QStringLiteral("name"), QStringLiteral("OMARCHY")});
    parser.addOption({QStringLiteral("no-data-partition"),
                      QStringLiteral("Do not use leftover space")});
    parser.addOption({QStringLiteral("offset"), QStringLiteral("Resume write at this byte offset"),
                      QStringLiteral("bytes"), QStringLiteral("0")});
#ifdef Q_OS_WIN
    parser.addOption({QStringLiteral("pipe"), QStringLiteral("Named pipe for status/progress"),
                      QStringLiteral("name")});
#endif
    parser.process(app);

#ifdef Q_OS_WIN
    HANDLE pipeHandle = INVALID_HANDLE_VALUE;
    std::atomic<bool> pipeDone{false};
    std::thread cancelWatcher;
    const QString pipeName = parser.value(QStringLiteral("pipe"));
    if (!pipeName.isEmpty()) {
        const QString fullPipe = pipeName.startsWith(QStringLiteral("\\\\.\\pipe\\"))
            ? pipeName
            : QStringLiteral("\\\\.\\pipe\\%1").arg(pipeName);
        for (int i = 0; i < 40; ++i) {
            pipeHandle = CreateFileW(reinterpret_cast<LPCWSTR>(fullPipe.utf16()),
                                     GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                     FILE_FLAG_OVERLAPPED, nullptr);
            if (pipeHandle != INVALID_HANDLE_VALUE)
                break;
            Sleep(100);
        }
        if (pipeHandle != INVALID_HANDLE_VALUE) {
            Flasher::setOutputWriter([pipeHandle](const QByteArray &bytes) {
                DWORD offset = 0;
                while (offset < static_cast<DWORD>(bytes.size())) {
                    OVERLAPPED ov {};
                    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    DWORD written = 0;
                    const BOOL ok = WriteFile(pipeHandle, bytes.constData() + offset,
                                              static_cast<DWORD>(bytes.size()) - offset,
                                              &written, &ov);
                    if (!ok) {
                        if (GetLastError() == ERROR_IO_PENDING) {
                            WaitForSingleObject(ov.hEvent, 5000);
                            GetOverlappedResult(pipeHandle, &ov, &written, FALSE);
                        } else {
                            CloseHandle(ov.hEvent);
                            break;
                        }
                    }
                    CloseHandle(ov.hEvent);
                    if (written == 0)
                        break;
                    offset += written;
                }
            });
            cancelWatcher = std::thread([pipeHandle, &pipeDone] {
                char buf[64];
                while (!pipeDone.load()) {
                    OVERLAPPED ov {};
                    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    DWORD got = 0;
                    const BOOL ok = ReadFile(pipeHandle, buf, sizeof(buf) - 1, &got, &ov);
                    if (!ok) {
                        if (GetLastError() == ERROR_IO_PENDING) {
                            while (!pipeDone.load()) {
                                const DWORD w = WaitForSingleObject(ov.hEvent, 100);
                                if (w == WAIT_OBJECT_0) {
                                    GetOverlappedResult(pipeHandle, &ov, &got, FALSE);
                                    break;
                                }
                            }
                            if (pipeDone.load()) {
                                CancelIoEx(pipeHandle, &ov);
                                WaitForSingleObject(ov.hEvent, 500);
                                CloseHandle(ov.hEvent);
                                break;
                            }
                        } else {
                            CloseHandle(ov.hEvent);
                            break;
                        }
                    }
                    CloseHandle(ov.hEvent);
                    if (got > 0) {
                        buf[got] = '\0';
                        if (std::strstr(buf, "cancel") != nullptr) {
                            Flasher::requestAbort();
                            break;
                        }
                    } else {
                        break;
                    }
                }
            });
        }
    }
    struct PipeCleanup {
        HANDLE &h;
        std::atomic<bool> &done;
        std::thread &watcher;
        ~PipeCleanup()
        {
            done.store(true);
            if (watcher.joinable())
                watcher.join();
            Flasher::setOutputWriter({});
            if (h != INVALID_HANDLE_VALUE) {
                FlushFileBuffers(h);
                CloseHandle(h);
                h = INVALID_HANDLE_VALUE;
            }
        }
    } pipeCleanup{pipeHandle, pipeDone, cancelWatcher};
#endif

    const QStringList positional = parser.positionalArguments();
    if (positional.size() != 1 || positional.first() != QLatin1String("flash")) {
        parser.showHelp(1);
    }

    bool offsetOk = false;
    const qint64 offset = parser.value(QStringLiteral("offset")).toLongLong(&offsetOk);
    if (!offsetOk || offset < 0) {
        Flasher::emitMessage(proto::error(QStringLiteral("Invalid resume offset")));
        return 1;
    }

    Flasher flasher;
    flasher.isoPath = parser.value(QStringLiteral("iso"));
    flasher.devicePath = parser.value(QStringLiteral("device"));
    flasher.filesystem = parser.value(QStringLiteral("filesystem")).toLower();
    flasher.label = parser.value(QStringLiteral("label"));
    flasher.makeDataPartition = !parser.isSet(QStringLiteral("no-data-partition"));
    flasher.resumeOffset = offset;
    return flasher.run();
}
