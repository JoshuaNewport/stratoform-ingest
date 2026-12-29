# l2-bench - time each stage of turning one Level II volume into .RDA frames.
add_executable(l2-bench main.cpp)
target_link_libraries(l2-bench PRIVATE sci_core sci_l2)
