# ── common/nodes ───────────────────────────────────────────────────────────────
# CB's own graph nodes, each written once (README.md here). Two hosts compile these sources, each against its own copy of
# the Havok headers: the plugin, and Behavior Kit, which fetches this repository and adds only this folder
# (SOURCE_SUBDIR common/nodes). So nothing here may use the root's CMake helpers, CommonLibSSE or SKSE.
#
# An INTERFACE library: the consumer's target compiles the sources, with its own Havok include folders and settings.
# Include root is common/: consumers write <nodes/Fade.h>.
# MemberKinds.cpp is compiled by cb-class-seam as well, which has no Havok.
add_library(cb-nodes INTERFACE)
add_library(cb::nodes ALIAS cb-nodes)
target_sources(cb-nodes INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/ClassBook.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Fade.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/MemberKinds.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Nodes.cpp")
target_include_directories(cb-nodes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(cb-nodes INTERFACE hky::core hky::locomotion)
