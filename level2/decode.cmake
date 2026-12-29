# sci_l2_decode: NEXRAD Level II parsing (Message 1 and 31; bzip2, gzip and
# uncompressed volumes), velocity dealiasing and RDA frame encoding, with
# only zlib, bzip2, nlohmann/json and std::thread: no AWS SDK, SQLite or curl,
# so other projects can build it from source. stratoform-l2, l2-convert and
# the StratoForm app's archive playback all use it, so they write the same
# frames.
#
# Inputs: ZLIB::ZLIB and BZip2::BZip2 targets must exist. nlohmann/json comes
# from the nlohmann_json::nlohmann_json target if defined, else from
# SCI_NLOHMANN_JSON_INCLUDE_DIR (the directory holding nlohmann/json.hpp).
# It is public: sci/l2/RadarFrame.h includes it.

if(TARGET sci_l2_decode)
    return()
endif()

set(_sci_l2_dir ${CMAKE_CURRENT_LIST_DIR})
add_library(sci_l2_decode STATIC
    ${_sci_l2_dir}/src/RadarParser.cpp
    ${_sci_l2_dir}/src/RadarFrame.cpp
    ${_sci_l2_dir}/src/Dealias.cpp
    ${_sci_l2_dir}/src/VolumetricGenerator.cpp
    ${_sci_l2_dir}/src/DecompressionUtils.cpp
    ${_sci_l2_dir}/src/FrameEncoder.cpp
    ${_sci_l2_dir}/src/StreamingVolume.cpp
)
add_library(sci::l2_decode ALIAS sci_l2_decode)
target_compile_features(sci_l2_decode PUBLIC cxx_std_17)
target_include_directories(sci_l2_decode PUBLIC ${_sci_l2_dir}/include)
target_link_libraries(sci_l2_decode PRIVATE ZLIB::ZLIB BZip2::BZip2)
# Parallel bzip2 record decompression (RadarDecompression::set_decompress_threads).
if(NOT TARGET Threads::Threads)
    find_package(Threads REQUIRED)
endif()
target_link_libraries(sci_l2_decode PUBLIC Threads::Threads)
if(TARGET nlohmann_json::nlohmann_json)
    target_link_libraries(sci_l2_decode PUBLIC nlohmann_json::nlohmann_json)
elseif(SCI_NLOHMANN_JSON_INCLUDE_DIR)
    target_include_directories(sci_l2_decode PUBLIC ${SCI_NLOHMANN_JSON_INCLUDE_DIR})
endif()
