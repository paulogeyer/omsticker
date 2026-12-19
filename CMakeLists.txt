cmake_minimum_required(VERSION 3.22)
project(omsticker VERSION 0.9.3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

option(OMSTICKER_STATIC "Link runtime libraries statically where supported" OFF)
option(OMSTICKER_BUILD_TESTS "Build automated tests" ON)

if(WIN32 AND OMSTICKER_STATIC)
    set(CMAKE_FIND_LIBRARY_SUFFIXES ".a" ".lib")
    string(APPEND CMAKE_CXX_STANDARD_LIBRARIES " -lbz2 -lcrypt32 -lws2_32 -lbcrypt")
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

if(WIN32)
    find_package(Qt6 REQUIRED COMPONENTS Core Widgets Network Svg)
    if(OMSTICKER_STATIC)
        if(TARGET OpenSSL::Crypto)
            target_link_libraries(OpenSSL::Crypto INTERFACE crypt32 ws2_32 bcrypt)
        endif()
        if(TARGET Freetype::Freetype)
            target_link_libraries(Freetype::Freetype INTERFACE bz2)
        endif()
        find_library(OMSTICKER_HARFBUZZ_STATIC NAMES libharfbuzz.a)
        if(OMSTICKER_HARFBUZZ_STATIC AND TARGET harfbuzz::harfbuzz)
            set_target_properties(harfbuzz::harfbuzz PROPERTIES
                IMPORTED_LOCATION "${OMSTICKER_HARFBUZZ_STATIC}"
                IMPORTED_LOCATION_RELEASE "${OMSTICKER_HARFBUZZ_STATIC}"
                IMPORTED_LOCATION_NOCONFIG "${OMSTICKER_HARFBUZZ_STATIC}"
                IMPORTED_IMPLIB "${OMSTICKER_HARFBUZZ_STATIC}"
                IMPORTED_IMPLIB_RELEASE "${OMSTICKER_HARFBUZZ_STATIC}"
                IMPORTED_IMPLIB_NOCONFIG "${OMSTICKER_HARFBUZZ_STATIC}"
            )
            find_library(OMSTICKER_GRAPHITE2_STATIC NAMES libgraphite2.a)
            if(OMSTICKER_GRAPHITE2_STATIC)
                target_link_libraries(harfbuzz::harfbuzz INTERFACE "${OMSTICKER_GRAPHITE2_STATIC}")
            endif()
            target_link_libraries(harfbuzz::harfbuzz INTERFACE usp10 gdi32 rpcrt4)
        endif()
    endif()
else()
    find_package(Qt6 REQUIRED COMPONENTS Core DBus Widgets Network Svg)
endif()

if(OMSTICKER_BUILD_TESTS)
    find_package(Qt6 REQUIRED COMPONENTS Test)
endif()

qt_standard_project_setup()

# Helper binary
set(HELPER_SOURCES
    src/helper/main.cpp
    src/helper/FlasherCommon.cpp
)
if(WIN32)
    list(APPEND HELPER_SOURCES src/helper/WinFlasher.cpp)
else()
    list(APPEND HELPER_SOURCES src/helper/Flasher.cpp src/helper/UDisks.cpp)
endif()

qt_add_executable(omsticker-helper ${HELPER_SOURCES})
target_include_directories(omsticker-helper PRIVATE src/shared src/helper)
target_compile_options(omsticker-helper PRIVATE -Wall -Wextra)
if(WIN32)
    target_link_libraries(omsticker-helper PRIVATE Qt6::Core advapi32)
    if(OMSTICKER_STATIC)
        target_link_options(omsticker-helper PRIVATE -static -static-libgcc -static-libstdc++)
    endif()
else()
    target_compile_definitions(omsticker-helper PRIVATE OMSTICKER_NO_LIBFDISK)
    target_link_libraries(omsticker-helper PRIVATE Qt6::Core Qt6::DBus)
    if(OMSTICKER_STATIC)
        target_link_options(omsticker-helper PRIVATE -static-libgcc -static-libstdc++)
    endif()
endif()

# GUI application
qt_add_executable(omsticker
    WIN32
    src/app/main.cpp
    src/app/MainWindow.cpp
    src/app/DeviceScanner.cpp
    src/app/FlashSession.cpp
    src/app/IsoDownloader.cpp
    data/resources.qrc
)
target_include_directories(omsticker PRIVATE src/shared src/app)
target_compile_options(omsticker PRIVATE -Wall -Wextra)
target_link_libraries(omsticker PRIVATE Qt6::Widgets Qt6::Network Qt6::Svg)
if(WIN32)
    target_link_libraries(omsticker PRIVATE shell32)
    if(OMSTICKER_STATIC)
        qt_import_plugins(omsticker
            EXCLUDE_BY_TYPE imageformats
            INCLUDE Qt6::QSvgPlugin
        )
        target_link_libraries(omsticker PRIVATE bz2 zstd crypt32 ws2_32 bcrypt)
        target_link_options(omsticker PRIVATE -static -static-libgcc -static-libstdc++)
    endif()
else()
    target_compile_definitions(omsticker PRIVATE OMSTICKER_HELPER_PATH="/usr/lib/omsticker/omsticker-helper")
    if(OMSTICKER_STATIC)
        target_link_options(omsticker PRIVATE -static-libgcc -static-libstdc++)
    endif()
endif()

# Unit tests
if(OMSTICKER_BUILD_TESTS)
    set(TEST_SOURCES
        tests/test_omsticker.cpp
        src/helper/FlasherCommon.cpp
        src/app/DeviceScanner.cpp
        src/app/FlashSession.cpp
        src/app/IsoDownloader.cpp
    )
    if(WIN32)
        list(APPEND TEST_SOURCES src/helper/WinFlasher.cpp)
    else()
        list(APPEND TEST_SOURCES src/helper/Flasher.cpp src/helper/UDisks.cpp)
    endif()

    qt_add_executable(omsticker-tests ${TEST_SOURCES})
    target_include_directories(omsticker-tests PRIVATE src/shared src/helper src/app)
    target_compile_options(omsticker-tests PRIVATE -Wall -Wextra)
    if(WIN32)
        target_link_libraries(omsticker-tests PRIVATE Qt6::Core Qt6::Network Qt6::Test advapi32 shell32)
        if(OMSTICKER_STATIC)
            target_link_libraries(omsticker-tests PRIVATE zstd crypt32 ws2_32 bcrypt)
            target_link_options(omsticker-tests PRIVATE -static -static-libgcc -static-libstdc++)
        endif()
    else()
        target_compile_definitions(omsticker-tests PRIVATE OMSTICKER_NO_LIBFDISK)
        target_link_libraries(omsticker-tests PRIVATE Qt6::Core Qt6::DBus Qt6::Network Qt6::Test)
        if(OMSTICKER_STATIC)
            target_link_options(omsticker-tests PRIVATE -static-libgcc -static-libstdc++)
        endif()
    endif()
endif()
