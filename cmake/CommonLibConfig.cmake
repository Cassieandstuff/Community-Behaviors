# Everything CommonLibSSE-NG's compile sees from CB: the language level, the directory-wide definitions and its build
# options. Included at the top of the root CMakeLists.txt, before any target exists.
#
# A prebuilt CommonLib (CB_COMMONLIB_PREFIX) is compiled under this same file, from the same submodule commit, so it is
# the library an in-tree build would make. A setting that changes how CommonLib compiles belongs here and nowhere else:
# Home keys its shared prebuilt on this file's text, and a setting outside it would let a prebuilt drift silently.

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)

# Full NG: one DLL for SE + AE + VR, addressed at runtime via REL::VariantID. xbyak enables trampoline hooks; the fork's
# unit tests are off (we don't build them). SKSE_SUPPORT_PATCH_SAFETY stays at its ON default.
set(ENABLE_SKYRIM_SE   ON  CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_AE   ON  CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_VR   ON  CACHE BOOL "" FORCE)
set(SKSE_SUPPORT_XBYAK ON  CACHE BOOL "" FORCE)
set(BUILD_TESTS        OFF CACHE BOOL "" FORCE)
