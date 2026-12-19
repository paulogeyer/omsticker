QT += widgets network svg
CONFIG += c++20
QMAKE_CXXFLAGS += -Wall -Wextra
TEMPLATE = app
TARGET = omsticker
DESTDIR = $$PWD/../../build

SOURCES = main.cpp MainWindow.cpp DeviceScanner.cpp FlashSession.cpp IsoDownloader.cpp
HEADERS = MainWindow.h DeviceScanner.h FlashSession.h IsoDownloader.h Style.h WriteCheckpoint.h \
    ../shared/Protocol.h ../shared/Version.h ../shared/BlockDevice.h
INCLUDEPATH += ../shared
RESOURCES += ../../data/resources.qrc

unix {
    isEmpty(PREFIX): PREFIX = /usr
    DEFINES += OMSTICKER_HELPER_PATH=\\\"$$PREFIX/lib/omsticker/omsticker-helper\\\"
    static_linux {
        QT += waylandclient
        QMAKE_LFLAGS += -static-libgcc -static-libstdc++
    }
    target.path = $$PREFIX/bin
    desktop.path = $$PREFIX/share/applications
    desktop.files = $$PWD/../../data/omsticker.desktop
    icon.path = $$PREFIX/share/icons/hicolor/scalable/apps
    icon.files = $$PWD/../../data/icons/omsticker.svg
    INSTALLS += target desktop icon
}

win32 {
    LIBS += -lshell32
    static {
        QMAKE_LFLAGS += -static -static-libgcc -static-libstdc++
    }
}
