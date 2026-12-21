#include <platform/classes/MemberKinds.h>

namespace CB::platform::classes {

    namespace {

        namespace sc = hky::schema;

        /// @brief Why `f` is a member RegisterAll cannot build, as far as the schema alone tells; empty when it can.
        std::string Unbuildable(const sc::Field& f, const sc::SchemaRegistry& schema)
        {
            const std::optional<MemberKind> kind = KindOf(f.kind);
            if (!kind) return "no Havok member type for its field kind (platform/classes/MemberKinds.h KindOf)";
            if (kind->scalar && !ScalarOf(f.scalar)) return "no Havok member type for its scalar";
            if (f.kind == sc::FieldKind::Scalar && !f.enumName.empty() && !f.enumHkyOnly && !schema.FindEnum(f.enumName))
                return "no schema enum '" + f.enumName + "'";
            return {};
        }

    }  // namespace

    std::vector<std::string> UnbuildableMembers(const sc::SchemaRegistry& schema)
    {
        std::vector<std::string> out;
        for (const auto& [name, cs] : schema.All()) {
            if (cs.metadata) continue;
            const bool own = name.starts_with("CB");
            if (!own && !cs.vanillaSignature) continue;
            for (const sc::Field& f : cs.fields) {
                if (!IsMember(f) || (!own && !f.cbAdded)) continue;
                if (const std::string why = Unbuildable(f, schema); !why.empty())
                    out.push_back(name + "." + f.name + ": " + why);
            }
        }
        return out;
    }

}  // namespace CB::platform::classes
