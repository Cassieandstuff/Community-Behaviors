# ---------------------------------------------------------------------------
# Regen bundles — regenerate every DERIVED .hky bundle from its dedicated source at BUILD time.
#
# SOURCE: $CB_REGEN_SOURCE is a root of per-bundle source folders, each named for the bundle it
# regenerates (e.g. `Skyrim.hky\`, `XPMSSE.hky\`) and laid out like a game Data folder: a loose meshes\
# tree and/or the *.bsa archives themselves, read in place (no unpacking; loose beats any archive).
# Every source runs the SAME regen (BehaviorConverter --regen-master: decompile whatever the source
# contains, gate every unit's served bytes vs its own binaries, pack) into <PACKED_DIR>/<Name>.hky.
# A new derived bundle = a new source folder; nothing here is bundle-specific. Unset / not a directory
# -> regen SKIPPED with a warning and whatever is already deployed stays.
#
# cb_regen_sources(<outVar>)       # the <Name>.hky source dirs under $CB_REGEN_SOURCE (may be empty)
#
# cb_regen_bundles(
#   CONVERTER_TARGET <target>      # the BehaviorConverter exe target
#   PACKED_DIR       <dir>         # where each packed <Name>.hky lands (deployed/consumed)
#   [HISTORY_DIR     <dir>]        # <dir>/<Name stem>/current and previous: links to this and the last regen
#   [STRICT]                       # fail the build on graphdata drift (default: report)
#   [CODE <paths...>]              # files the converter reads besides its code (its templates/)
#   [DEPENDS <files...>]           # extra inputs that should retrigger regen
# )
#
# Each bundle is a BUILDER asset (builder_asset, cb-<stem>): regenerated only when its key changes (the converter's
# compiled code, the source folder's content, the command), into a cache entry every build tree with the same key
# shares. The entry holds packed/<Name>.hky (linked into PACKED_DIR) and the unpacked <Name>.hky/ tree.
# ---------------------------------------------------------------------------
function(cb_regen_sources out)
    set(_found "")
    set(_root "$ENV{CB_REGEN_SOURCE}")
    if(NOT _root STREQUAL "")
        file(TO_CMAKE_PATH "${_root}" _root)   # normalize backslashes from the Windows env var
        if(IS_DIRECTORY "${_root}")
            file(GLOB _cands CONFIGURE_DEPENDS "${_root}/*.hky")
            foreach(_c ${_cands})
                if(IS_DIRECTORY "${_c}")
                    list(APPEND _found "${_c}")
                endif()
            endforeach()
        endif()
    endif()
    set(${out} "${_found}" PARENT_SCOPE)
endfunction()

function(cb_regen_bundles)
    cmake_parse_arguments(RB "STRICT" "CONVERTER_TARGET;PACKED_DIR;HISTORY_DIR" "DEPENDS;CODE" ${ARGN})

    if(NOT RB_CONVERTER_TARGET OR NOT RB_PACKED_DIR)
        message(FATAL_ERROR "cb_regen_bundles: CONVERTER_TARGET and PACKED_DIR are required")
    endif()
    if(NOT COMMAND builder_asset)
        message(FATAL_ERROR "cb_regen_bundles: BUILDER's builder_asset is not available (FetchContent BUILDER first)")
    endif()

    cb_regen_sources(_sources)
    if(NOT _sources)
        message(WARNING "cb_regen_bundles: CB_REGEN_SOURCE is unset, not a directory, or holds no <Name>.hky "
                        "source folders ('$ENV{CB_REGEN_SOURCE}') — skipping bundle regeneration; the "
                        "already-deployed bundles (if any) are used.")
        return()
    endif()

    set(_strict_arg "")
    if(RB_STRICT)
        set(_strict_arg "--strict")
    endif()

    # One asset per source. --keep-unpacked writes <entry>/<Name>.hky/; the regen stages on that volume, so the entry
    # root's depth plus the tree's own (up to 170 characters) needs the converter's longPathAware manifest.
    set(_targets "")
    foreach(_src ${_sources})
        get_filename_component(_name "${_src}" NAME)   # "<Name>.hky" — original case, it names the bundle
        get_filename_component(_stem "${_src}" NAME_WE)
        string(TOLOWER "cb-${_stem}" _asset)
        set(_history "")
        if(RB_HISTORY_DIR)
            set(_history HISTORY "${RB_HISTORY_DIR}/${_stem}")
        endif()
        builder_asset(${_asset}
            GENERATOR ${RB_CONVERTER_TARGET}
            COMMAND   "$<TARGET_FILE:${RB_CONVERTER_TARGET}>" --regen-master "${_src}" "@ENTRY@/packed/${_name}"
                      --keep-unpacked "@ENTRY@" ${_strict_arg}
            INPUTS    "${_src}" ${RB_DEPENDS}
            CODE      ${RB_CODE}
            OUTPUTS   "packed/${_name}" TO "${RB_PACKED_DIR}/${_name}"
            ${_history})
        list(APPEND _targets builder-asset-${_asset})
        message(STATUS "cb_regen_bundles: ${_name} regenerates from ${_src} (packed -> ${RB_PACKED_DIR}/${_name})")
    endforeach()

    add_custom_target(generate-base-master ALL)
    add_dependencies(generate-base-master ${_targets})
endfunction()
