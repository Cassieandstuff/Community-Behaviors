# The compile's identity, narrower than the whole plugin DLL: one hash over every source that decides what the behavior
# cache, the animation ledger and the adsf summaries hold, written into a header the cache key reads
# (core/resolve/CacheKey.cpp, its "sources" line). An install that changes only a feature outside these (the controller,
# a menu) then starts warm; everything else still counts as changed.
#
# Run as a script, on every build:
#   cmake -DOUT_H=<header> -DROOTS=<label=path|label=path...> -DFEATURES=<src/features> -DTOOLCHAIN=<text> -P CompileSources.cmake
#
# It errs on the side of cold:
#   - every file of a listed root is hashed, by its path inside the root and its contents (not where the checkout is);
#   - a feature folder joins when any of its sources registers a graph feature (CB_REGISTER_FEATURE or feature-sdk/),
#     with every folder its files include ("features/<folder>/..."), and every file loose in src/features (ERGate.h);
#   - the toolchain and the build configuration are part of it;
#   - a root that is missing leaves the hash empty, which the cache key treats as unreadable: it never matches.
# The header is rewritten only when the hash changes, so an unchanged tree recompiles nothing.

cmake_minimum_required(VERSION 3.21)

if(NOT DEFINED OUT_H OR NOT DEFINED ROOTS OR NOT DEFINED FEATURES)
    message(FATAL_ERROR "CompileSources.cmake: OUT_H, ROOTS and FEATURES are required")
endif()

set(_globs "*.h" "*.hpp" "*.hxx" "*.inl" "*.ipp" "*.c" "*.cc" "*.cpp" "*.cxx" "*.asm" "*.def" "*.yaml" "*.yml"
           "*.json" "*.txt" "*.cmake" "*.props" "*.in")
set(_list "toolchain\t${TOOLCHAIN}\n")
set(_ok TRUE)
string(REPLACE "|" ";" _roots "${ROOTS}")

file(GLOB _featureDirs LIST_DIRECTORIES true "${FEATURES}/*")
set(_picked "")
foreach(_d IN LISTS _featureDirs)
    get_filename_component(_n "${_d}" NAME)
    if(NOT IS_DIRECTORY "${_d}")
        # A file loose in the features folder (ERGate.h) may be included by any feature: always hashed.
        list(APPEND _roots "feature/${_n}=${_d}")
        continue()
    endif()
    file(GLOB_RECURSE _fs "${_d}/*.cpp" "${_d}/*.h" "${_d}/*.hpp" "${_d}/*.inl")
    foreach(_f IN LISTS _fs)
        file(STRINGS "${_f}" _hit REGEX "CB_REGISTER_FEATURE|feature-sdk/" LIMIT_COUNT 1)
        if(_hit)
            list(APPEND _picked "${_n}")
            break()
        endif()
    endforeach()
endforeach()
# A picked folder that includes another feature folder's file ("features/<folder>/...") brings that folder in too, until
# nothing new joins.
set(_open ${_picked})
while(_open)
    list(POP_FRONT _open _n)
    file(GLOB_RECURSE _fs "${FEATURES}/${_n}/*.cpp" "${FEATURES}/${_n}/*.h" "${FEATURES}/${_n}/*.hpp" "${FEATURES}/${_n}/*.inl")
    foreach(_f IN LISTS _fs)
        file(STRINGS "${_f}" _incs REGEX "#[ \t]*include[ \t]*[<\"]features/[^/>\"]+/")
        foreach(_i IN LISTS _incs)
            string(REGEX REPLACE ".*features/([^/>\"]+)/.*" "\\1" _m "${_i}")
            if(IS_DIRECTORY "${FEATURES}/${_m}" AND NOT _m IN_LIST _picked)
                list(APPEND _picked "${_m}")
                list(APPEND _open "${_m}")
            endif()
        endforeach()
    endforeach()
endwhile()
foreach(_n IN LISTS _picked)
    list(APPEND _roots "feature/${_n}=${FEATURES}/${_n}")
endforeach()
list(SORT _roots)

foreach(_r IN LISTS _roots)
    string(FIND "${_r}" "=" _eq)
    if(_eq LESS 1)
        set(_ok FALSE)
        continue()
    endif()
    string(SUBSTRING "${_r}" 0 ${_eq} _label)
    math(EXPR _from "${_eq} + 1")
    string(SUBSTRING "${_r}" ${_from} -1 _path)
    if(IS_DIRECTORY "${_path}")
        set(_patterns "")
        foreach(_g IN LISTS _globs)
            list(APPEND _patterns "${_path}/${_g}")
        endforeach()
        file(GLOB_RECURSE _files ${_patterns})
        list(SORT _files)
        set(_count 0)
        foreach(_f IN LISTS _files)
            file(RELATIVE_PATH _rel "${_path}" "${_f}")
            # Build trees and git's own files inside a root, by the path inside it: a root that itself sits under a
            # build folder (a fetched dependency) is still hashed whole. A root's own tests/ feed no plugin code. Home's
            # CMakeUserPresets.json holds the tree's own paths, so the same sources in another tree would hash otherwise.
            if(_rel MATCHES "(^|/)(\\.git|build|out|_deps)/" OR _rel MATCHES "^tests/" OR _rel MATCHES "(^|/)CMakeUserPresets\\.json$")
                continue()
            endif()
            file(SHA256 "${_f}" _h)
            string(APPEND _list "${_label}/${_rel}\t${_h}\n")
            math(EXPR _count "${_count} + 1")
        endforeach()
        if(_count EQUAL 0)
            message(WARNING "CompileSources: '${_label}' has no sources (${_path}): every cache starts cold")
            set(_ok FALSE)
        endif()
    elseif(EXISTS "${_path}")
        file(SHA256 "${_path}" _h)
        string(APPEND _list "${_label}\t${_h}\n")
    else()
        message(WARNING "CompileSources: '${_label}' is missing (${_path}): the compile's identity is unreadable, so every cache starts cold")
        set(_ok FALSE)
    endif()
endforeach()

if(_ok)
    string(SHA256 _all "${_list}")
else()
    set(_all "")
endif()
file(WRITE "${OUT_H}.new"
"// GENERATED by cmake/CompileSources.cmake -- DO NOT EDIT.\n"
"#pragma once\n"
"/// @brief The compile's identity (cmake/CompileSources.cmake); empty when a source couldn't be read.\n"
"inline constexpr const char* kCompileSources = \"${_all}\";\n")
file(COPY_FILE "${OUT_H}.new" "${OUT_H}" ONLY_IF_DIFFERENT)
file(REMOVE "${OUT_H}.new")
