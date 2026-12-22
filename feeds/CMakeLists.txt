# stratoform-feeds is Python: nothing to compile. Installing puts the package
# in <prefix>/lib/stratoform-feeds and the launcher in <prefix>/bin, where the
# launcher finds the package. Runtime needs are listed in requirements.txt.
install(DIRECTORY stratoform_feeds
        DESTINATION lib/stratoform-feeds
        PATTERN "__pycache__" EXCLUDE)
install(PROGRAMS ${CMAKE_SOURCE_DIR}/apps/stratoform-feeds/stratoform-feeds
        DESTINATION bin)

# Build tree: link the launcher into <build>/bin next to the other daemons.
# It resolves the link and loads the package from this source tree, so edits
# need no rebuild.
add_custom_target(stratoform-feeds ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
    COMMAND ${CMAKE_COMMAND} -E create_symlink
            ${CMAKE_SOURCE_DIR}/apps/stratoform-feeds/stratoform-feeds
            ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/stratoform-feeds
    COMMENT "Linking stratoform-feeds into ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    VERBATIM)
