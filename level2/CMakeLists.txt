# libsci_l2 - NEXRAD Level II parsing, volumetric generation, storage,
# AWS fetching and admin API.
find_package(CURL REQUIRED)
find_package(BZip2 REQUIRED)
find_package(ZLIB REQUIRED)
find_package(nlohmann_json QUIET)

# Parsing, dealiasing and RDA encoding live in sci_l2_decode (decode.cmake).
include(${CMAKE_CURRENT_SOURCE_DIR}/decode.cmake)

add_library(sci_l2 STATIC
    src/FrameWriter.cpp
    src/FrameStorageManager.cpp
    src/DatabaseUtils.cpp
    src/AWSInitializer.cpp
    src/BackgroundFrameFetcher.cpp
    src/ChunkIngest.cpp
    src/TerminalUI.cpp
    src/admin/AdminAPI.cpp
    src/admin/AdminServer.cpp
)
add_library(sci::l2 ALIAS sci_l2)

target_include_directories(sci_l2 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(sci_l2
    PUBLIC
        sci_l2_decode
        sci_core
        sci_aws
        CURL::libcurl
        BZip2::BZip2
        Threads::Threads
    PRIVATE
        ZLIB::ZLIB
        ${SCI_SQLITE3_TARGET}
)
