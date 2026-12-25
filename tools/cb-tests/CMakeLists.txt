# ── tools/cb-tests ───────────────────────────────────────────────────────
# cb-tests — unit tests over CB's own libraries (never deployed). The engine's tests (engine-tests) live in HKY-SDK.

add_executable(cb-tests CbTests.cpp CompatTests.cpp ComponentsTests.cpp QueryStatsTests.cpp FloatSlotTests.cpp TrackSmoothingTests.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/platform/physics/QueryStats.cpp")   # game-free: the plugin's query counters
target_sources(cb-tests PRIVATE FaceValueTests.cpp)
target_include_directories(cb-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../src")
target_link_libraries(cb-tests PRIVATE config)

set_target_properties(cb-tests PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF)

if(MSVC)
    target_compile_options(cb-tests PRIVATE /W4 /wd4100 /MP /EHsc)
endif()

add_test(NAME cb-tests COMMAND cb-tests)

# cb-class-seam — every member ClassRegistry builds from the schema has a Havok member type (MemberKinds.h). It runs in
# the build, before the plugin links: a field kind the table lacks fails here, not as an A-pose in game. The stamp is
# written only on success, so a failing check runs again on the next build.
add_executable(cb-class-seam ClassSeam.cpp "${CMAKE_CURRENT_SOURCE_DIR}/../../src/platform/classes/MemberKinds.cpp")
target_include_directories(cb-class-seam PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../src")
target_link_libraries(cb-class-seam PRIVATE hky::core)
set_target_properties(cb-class-seam PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF)
if(MSVC)
    target_compile_options(cb-class-seam PRIVATE /W4 /wd4100 /EHsc)
endif()
set(_cb_class_seam_stamp "${CMAKE_CURRENT_BINARY_DIR}/cb-class-seam.stamp")
add_custom_command(
    OUTPUT  "${_cb_class_seam_stamp}"
    COMMAND cb-class-seam
    COMMAND "${CMAKE_COMMAND}" -E touch "${_cb_class_seam_stamp}"
    DEPENDS cb-class-seam
    COMMENT "Checking every CB class member has a Havok member type (cb-class-seam)"
    VERBATIM)
add_custom_target(cb-class-seam-check ALL DEPENDS "${_cb_class_seam_stamp}")
if(TARGET CommunityBehaviors)
    add_dependencies(CommunityBehaviors cb-class-seam-check)
endif()
add_test(NAME cb-class-seam COMMAND cb-class-seam)
