# Everything CommonLibSSE-NG's compile sees from CB: the language level, the directory-wide definitions and its build
# options. Two readers, one file: the commonlibsse-ng port compiles CommonLib with it (CMAKE_PROJECT_INCLUDE_BEFORE), and
# the root CMakeLists.txt includes it before any target exists, for CB's own code and for a CB_COMMONLIB_SOURCE_DIR build.
#
# It lives in the port's folder because vcpkg keys the port's binary cache on that folder's files: a setting that changes
# how CommonLib compiles belongs here and nowhere else, or a cached CommonLib would drift from it silently.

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

# CommonLib links with LTCG only in its Release configuration. CB builds RelWithDebInfo, where an in-tree CommonLib never
# had it, while the port builds Release: off, so the port's library is the one an in-tree build makes.
set(COMMONLIB_ENABLE_IPO OFF CACHE BOOL "" FORCE)
