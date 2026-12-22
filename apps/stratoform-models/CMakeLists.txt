# stratoform-models - model run (HRRR, GFS, RRFS, GEFS) ingest daemon.
add_executable(stratoform-models main.cpp)
target_link_libraries(stratoform-models PRIVATE sci_core sci_models)
install(TARGETS stratoform-models RUNTIME DESTINATION bin)
