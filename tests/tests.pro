CONFIG += c++20 console testcase
CONFIG -= app_bundle
QMAKE_CXXFLAGS += -Wall -Wextra
TEMPLATE = app
TARGET = omsticker-tests
DESTDIR = $$PWD/../build

INCLUDEPATH += ../src/shared ../src/helper ../src/app

SOURCES = test_omsticker.cpp \
    ../src/helper/FlasherCommon.cpp \
    ../src/app/DeviceScanner.cpp \
    ../src/app/FlashSession.cpp \
    ../src/app/IsoDownloader.cpp

HEADERS = ../src/shared/BlockDevice.h \
    ../src/shared/PartitionTable.h \
    ../src/shared/Protocol.h \
    ../src/shared/Version.h \
    ../src/helper/Flasher.h \
    ../src/app/DeviceScanner.h \
    ../src/app/FlashSession.h \
    ../src/app/IsoDownloader.h \
    ../src/app/WriteCheckpoint.h

unix {
    QT = core dbus network testlib
    SOURCES += ../src/helper/Flasher.cpp ../src/helper/UDisks.cpp
    HEADERS += ../src/helper/UDisks.h
    static_linux {
        QMAKE_CXXFLAGS += -I/usr/include/libfdisk
        QMAKE_LFLAGS += -static-libgcc -static-libstdc++
        LIBS += -Wl,-Bstatic -lfdisk -lblkid -luuid -Wl,-Bdynamic
    } else {
        CONFIG += link_pkgconfig
        PKGCONFIG += fdisk
    }
}

win32 {
    QT = core network testlib
    SOURCES += ../src/helper/WinFlasher.cpp
    LIBS += -ladvapi32 -lshell32
    static {
        QMAKE_LFLAGS += -static -static-libgcc -static-libstdc++
    }
}
