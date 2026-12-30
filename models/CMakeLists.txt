# libsci_models - NWP model grids (HRRR, GFS, RRFS, GEFS and the model suite) -> .RDA grid frames. Built only when
# ecCodes is found, like the MRMS processor.
find_path(MODELS_ECCODES_INCLUDE_DIR eccodes.h)
find_library(MODELS_ECCODES_LIBRARY NAMES eccodes)

if(NOT (MODELS_ECCODES_INCLUDE_DIR AND MODELS_ECCODES_LIBRARY))
    message(STATUS "ecCodes header/library not found; model processor disabled")
    return()
endif()

find_package(CURL REQUIRED)

add_library(sci_models STATIC src/ModelsProcessor.cpp src/ModelSuite.cpp)
add_library(sci::models ALIAS sci_models)

target_include_directories(sci_models
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${MODELS_ECCODES_INCLUDE_DIR}
)
target_link_libraries(sci_models
    PUBLIC
        sci_core
    PRIVATE
        sci_l3              # RDA writer and grid frame type
        sci_aws             # S3 access to the NOAA model buckets
        CURL::libcurl
        ${SCI_SQLITE3_TARGET}
        ${MODELS_ECCODES_LIBRARY}
        Threads::Threads
)
