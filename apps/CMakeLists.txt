# Daemons and command-line tools. Each binary links only sci_core and the
# library of its own data family.
if(SCI_BUILD_L2)
    add_subdirectory(stratoform-l2)
    add_subdirectory(tools/l2-convert)
    add_subdirectory(tools/l2-bench)
endif()

if(SCI_BUILD_L3)
    add_subdirectory(stratoform-l3)
    add_subdirectory(tools/l3-convert)
endif()

if(TARGET sci_mrms)
    add_subdirectory(stratoform-mrms)
endif()

if(TARGET sci_models)
    add_subdirectory(stratoform-models)
endif()
