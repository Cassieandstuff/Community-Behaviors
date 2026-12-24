# CB's CommonLibSSE-NG: the private MIT tree (Cassieandstuff/CommonLibSSE-NG), compiled under CommonLibConfig.cmake
# beside this file. Pinned: a newer CommonLib is a new REF. vcpkg_from_git, not vcpkg_from_github: the repository is
# private, so the fetch goes through git and its credential helper.
vcpkg_from_git(
    OUT_SOURCE_PATH SOURCE_PATH
    URL https://github.com/Cassieandstuff/CommonLibSSE-NG.git
    REF c3160b385da9cdf482e72b5ddd4fa218c21d4fcb
    HEAD_REF main
)

# openvr is a submodule of CommonLib, which vcpkg_from_git doesn't fetch: this REF is the submodule's commit (v1.0.15).
vcpkg_from_git(
    OUT_SOURCE_PATH OPENVR_PATH
    URL https://github.com/ValveSoftware/openvr.git
    REF 60eb187801956ad277f1cae6680e3a410ee0873b
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        "-DCMAKE_PROJECT_INCLUDE_BEFORE=${CMAKE_CURRENT_LIST_DIR}/CommonLibConfig.cmake"
        "-DOPENVR_DIR=${OPENVR_PATH}"
)
vcpkg_cmake_install()
vcpkg_cmake_config_fixup(PACKAGE_NAME CommonLibSSE CONFIG_PATH lib/cmake/CommonLibSSE)

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")
