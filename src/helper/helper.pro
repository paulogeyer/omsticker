CONFIG += c++20 console
CONFIG -= app_bundle
QMAKE_CXXFLAGS += -Wall -Wextra
TEMPLATE = app
TARGET = omsticker-helper
DESTDIR = $$PWD/../../build

SOURCES = main.cpp FlasherCommon.cpp
HEADERS = Flasher.h ../shared/Protocol.h ../shared/Version.h ../shared/BlockDevice.h ../shared/PartitionTable.h
INCLUDEPATH += ../shared

unix {
    QT = core dbus
    SOURCES += Flasher.cpp UDisks.cpp
    HEADERS += UDisks.h
    static_linux {
        QMAKE_CXXFLAGS += -I/usr/include/libfdisk
        QMAKE_LFLAGS += -static-libgcc -static-libstdc++
        LIBS += -Wl,-Bstatic -lfdisk -lblkid -luuid -Wl,-Bdynamic
    } else {
        CONFIG += link_pkgconfig
        PKGCONFIG += fdisk
    }
    isEmpty(PREFIX): PREFIX = /usr
    target.path = $$PREFIX/lib/omsticker
    INSTALLS += target
}

win32 {
    QT = core
    SOURCES += WinFlasher.cpp
    LIBS += -ladvapi32
    static {
        QMAKE_LFLAGS += -static -static-libgcc -static-libstdc++
    }
}
