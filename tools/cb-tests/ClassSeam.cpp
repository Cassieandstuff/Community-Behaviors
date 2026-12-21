/// @file
/// @brief cb-class-seam: every member ClassRegistry builds from the compiled-in schema has a Havok member type here
///        (platform/classes/MemberKinds.h). Run by the build before the plugin links, and by ctest.
/// @note  It cannot live in HKY-SDK's engine-tests: the table it checks against is CB's. A schema change there that adds
///        a field kind to a CB class therefore fails CB's next build, not the game (2026-12-19, CBPath's `vec4array`).

#include <platform/classes/MemberKinds.h>

#include <cstdio>
#include <string>

int main()
{
    const hky::schema::SchemaRegistry* schema = hky::schema::SharedRegistry();
    if (!schema) {
        std::fprintf(stderr, "cb-class-seam: no schema registry: %s\n", hky::schema::SharedRegistryError().c_str());
        return 1;
    }
    const std::vector<std::string> bad = CB::platform::classes::UnbuildableMembers(*schema);
    for (const std::string& line : bad)
        std::fprintf(stderr, "cb-class-seam: FAIL %s - ClassRegistry cannot register the class, and every behavior "
                             "holding it would not be served\n", line.c_str());
    if (!bad.empty()) {
        std::fprintf(stderr, "cb-class-seam: %zu member(s) without a Havok member type\n", bad.size());
        return 1;
    }
    std::printf("cb-class-seam: every CB class member has a Havok member type\n");
    return 0;
}
