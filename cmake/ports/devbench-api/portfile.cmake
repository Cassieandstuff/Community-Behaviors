# DevBench's MIT interface files, and nothing else of its source (the plugin itself is GPL-3.0): the header to include/,
# the source compiled into the consumer (devbench-api-config.cmake), the licence as the port's copyright.
# Pinned: a newer interface is a new REF and SHA512.
vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO alandtse/devbench
    REF 2f0dac74f409f895b8b74e5440be8371e33fe0b0
    SHA512 0bc46d6a09cf0b216373b1ec09d8da8b338b58b90618f3b1b8cea07616875a7fc85c6e777166a0998213f0e73e7ea099e20142591fe3de77f36113241985ae3e
    HEAD_REF main
)
file(INSTALL "${SOURCE_PATH}/include/DevBenchAPI.h" DESTINATION "${CURRENT_PACKAGES_DIR}/include")
file(INSTALL "${SOURCE_PATH}/include/DevBenchAPI.cpp" DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}/src")
file(INSTALL "${CMAKE_CURRENT_LIST_DIR}/devbench-api-config.cmake" DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}")
file(INSTALL "${SOURCE_PATH}/include/DevBenchAPI.LICENSE.txt" DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}" RENAME copyright)
