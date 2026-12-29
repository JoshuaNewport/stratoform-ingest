# sci_l3_decode - Level III product parsing and RDA encoding only.
#
# The part of sci_l3 that turns a raw Level III product into the RDA bytes the
# daemon stores (FrameEncoder.h). Needs only zlib, bzip2 and header-only
# nlohmann/json: no AWS SDK, SQLite, curl or threads, so other projects can
# build it on their own (the StratoForm app's archive playback includes this
# file directly). sci_l3 links it, so the daemon runs the same code.
#
# Inputs: ZLIB::ZLIB and BZip2::BZip2 targets must exist. nlohmann/json comes
# from the nlohmann_json::nlohmann_json target if defined, else from
# SCI_NLOHMANN_JSON_INCLUDE_DIR (the directory holding nlohmann/json.hpp).

if(TARGET sci_l3_decode)
    return()
endif()

set(_sci_l3_dir ${CMAKE_CURRENT_LIST_DIR})
add_library(sci_l3_decode STATIC
    ${_sci_l3_dir}/src/LevelIII_Parser.cpp
    ${_sci_l3_dir}/src/PacketHandlers.cpp
    ${_sci_l3_dir}/src/ProductInfo.cpp
    ${_sci_l3_dir}/src/ProductDatabase.cpp
    ${_sci_l3_dir}/src/RdaWriter.cpp
    ${_sci_l3_dir}/src/FrameEncoder.cpp
    ${_sci_l3_dir}/src/VadTable.cpp
)
add_library(sci::l3_decode ALIAS sci_l3_decode)
target_compile_features(sci_l3_decode PUBLIC cxx_std_17)
target_include_directories(sci_l3_decode PUBLIC ${_sci_l3_dir}/include)
target_link_libraries(sci_l3_decode PRIVATE ZLIB::ZLIB BZip2::BZip2)
if(TARGET nlohmann_json::nlohmann_json)
    target_link_libraries(sci_l3_decode PRIVATE nlohmann_json::nlohmann_json)
elseif(SCI_NLOHMANN_JSON_INCLUDE_DIR)
    target_include_directories(sci_l3_decode PRIVATE ${SCI_NLOHMANN_JSON_INCLUDE_DIR})
endif()
if(WIN32)
    target_link_libraries(sci_l3_decode PRIVATE ws2_32)
endif()
