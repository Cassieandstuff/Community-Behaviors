#include <nodes/ClassBook.h>
#include <nodes/MemberKinds.h>

#include <hky/interface/reflection/HavokSchema.h>

#include <Common/Base/Reflection/hkClassAccess.h>
#include <Common/Base/Reflection/hkClassMemberAccess.h>

#include <cstddef>
#include <optional>

namespace CB::nodes {
    struct EnumAccess;
}

/// @brief The enum pointers of a host-built hkClass record: a member's enum and the class's declared enums. The engine's
///        signature hashes both, so a class with an `enum:` field registered without them computes another signature
///        than the schema writes, and every file holding it is refused at load.
/// @note  CB's own specialization: hkClass and hkClassMember befriend the whole hkExtensionAccess family.
template <>
struct hkExtensionAccess<CB::nodes::EnumAccess> {
    static const ::hkClassEnum*& memberEnum(::hkClassMember& m) { return m.m_enum; }
    static const ::hkClassEnum*& declaredEnums(::hkClass& c) { return c.m_declaredEnums; }
    static int&                  numDeclaredEnums(::hkClass& c) { return c.m_numDeclaredEnums; }
};

namespace CB::nodes {

    namespace {

        namespace sc = hky::schema;

        using ClassAccess  = ::hkExtensionAccess<::hkClass>;
        using MemberAccess = ::hkExtensionAccess<::hkClassMember>;

        /// @note MemberKinds.h mirrors hkClassMember::Type, so the build-time seam check links without the game SDK.
        static_assert(static_cast<int>(HkType::Void) == ::hkClassMember::TYPE_VOID);
        static_assert(static_cast<int>(HkType::Bool) == ::hkClassMember::TYPE_BOOL);
        static_assert(static_cast<int>(HkType::Int8) == ::hkClassMember::TYPE_INT8);
        static_assert(static_cast<int>(HkType::UInt8) == ::hkClassMember::TYPE_UINT8);
        static_assert(static_cast<int>(HkType::Int16) == ::hkClassMember::TYPE_INT16);
        static_assert(static_cast<int>(HkType::UInt16) == ::hkClassMember::TYPE_UINT16);
        static_assert(static_cast<int>(HkType::Int32) == ::hkClassMember::TYPE_INT32);
        static_assert(static_cast<int>(HkType::UInt32) == ::hkClassMember::TYPE_UINT32);
        static_assert(static_cast<int>(HkType::Int64) == ::hkClassMember::TYPE_INT64);
        static_assert(static_cast<int>(HkType::UInt64) == ::hkClassMember::TYPE_UINT64);
        static_assert(static_cast<int>(HkType::Real) == ::hkClassMember::TYPE_REAL);
        static_assert(static_cast<int>(HkType::Vector4) == ::hkClassMember::TYPE_VECTOR4);
        static_assert(static_cast<int>(HkType::Quaternion) == ::hkClassMember::TYPE_QUATERNION);
        static_assert(static_cast<int>(HkType::Pointer) == ::hkClassMember::TYPE_POINTER);
        static_assert(static_cast<int>(HkType::Array) == ::hkClassMember::TYPE_ARRAY);
        static_assert(static_cast<int>(HkType::Enum) == ::hkClassMember::TYPE_ENUM);
        static_assert(static_cast<int>(HkType::Struct) == ::hkClassMember::TYPE_STRUCT);
        static_assert(static_cast<int>(HkType::Flags) == ::hkClassMember::TYPE_FLAGS);
        static_assert(static_cast<int>(HkType::Half) == ::hkClassMember::TYPE_HALF);
        static_assert(static_cast<int>(HkType::StringPtr) == ::hkClassMember::TYPE_STRINGPTR);

        ::hkClassMember::Type Havok(HkType t) { return static_cast<::hkClassMember::Type>(t); }

    }  // namespace

    BookClass& ClassBook::Declare(const ClassBehavior& behavior)
    {
        BookClass& c = m_classes.emplace_back();
        c.behavior   = behavior;
        c.name       = behavior.name;
        c.scopedName = "!" + c.name;
        c.declared   = true;
        return c;
    }

    const ::hkClass* ClassBook::ClassFor(const std::string& name, const sc::SchemaRegistry& schema, std::string& why)
    {
        if (const ::hkClass* hosts = m_hostClass(name)) return hosts;
        BookClass* found = nullptr;
        for (BookClass& c : m_classes)
            if (c.name == name) found = &c;
        if (!found) {
            if (!name.starts_with("CB")) {
                why = "no class for '" + name + "' (neither a bound game class nor a CB class)";
                return nullptr;
            }
            found             = &m_classes.emplace_back();
            found->name       = name;
            found->scopedName = "!" + name;
        }
        if (found->building) {
            why = "'" + name + "' refers to itself";
            return nullptr;
        }
        if (!found->built && !Build(*found, schema, why)) {
            why = "'" + name + "': " + why;
            return nullptr;
        }
        return &found->cls();
    }

    const ::hkClassEnum* ClassBook::EnumFor(const std::string& name, const sc::SchemaRegistry& schema, std::string& why)
    {
        for (const BuiltEnum& b : m_enums)
            if (b.name == name) return &b.cls;
        const sc::EnumDef* def = schema.FindEnum(name);
        if (!def) {
            why = "no schema enum '" + name + "'";
            return nullptr;
        }
        BuiltEnum& b = m_enums.emplace_back();
        b.name       = name;
        b.itemNames.reserve(def->items.size());
        for (const sc::EnumItem& it : def->items) b.itemNames.push_back(it.name);
        b.items.reserve(def->items.size());
        for (std::size_t i = 0; i < def->items.size(); ++i)
            b.items.emplace_back(static_cast<int>(def->items[i].value), b.itemNames[i].c_str());
        b.cls = ::hkClassEnum(b.name.c_str(), b.items.data(), static_cast<int>(b.items.size()));
        return &b.cls;
    }

    bool ClassBook::MemberType(const sc::Field& f, ::hkClassMember& m, const sc::SchemaRegistry& schema, std::string& why)
    {
        using M = ::hkClassMember;
        const std::optional<MemberKind> kind = KindOf(f.kind);
        if (!kind) {
            why = "no Havok member type for its field kind here";
            return false;
        }
        const std::optional<HkType> scalar = kind->scalar ? ScalarOf(f.scalar) : std::nullopt;
        if (kind->scalar && !scalar) {
            why = "no Havok member type for its scalar";
            return false;
        }
        if (f.kind == sc::FieldKind::Scalar) {
            const M::Type t = Havok(*scalar);
            /// @note The schema's reflection (HavokSchema.cpp Reflect): an `enum:` field, or `hktype: enum|flags`, is
            ///       an ENUM/FLAGS member over its scalar storage, as the exe's static tables declare theirs
            ///       (hkbBehaviorGraph's variableMode: TYPE_ENUM, TYPE_INT8, flags 0). An `hkyenum:` field is not.
            const bool named = !f.enumName.empty() && !f.enumHkyOnly;
            if (!named && f.hkType != "enum" && f.hkType != "flags") {
                MemberAccess::type(m) = t;
                return true;
            }
            const bool flags = f.hkType == "flags" || (f.hkType != "enum" && f.isFlags);
            MemberAccess::type(m)    = flags ? M::TYPE_FLAGS : M::TYPE_ENUM;
            MemberAccess::subtype(m) = t;
            if (named) {
                const ::hkClassEnum* en = EnumFor(f.enumName, schema, why);
                if (!en) return false;
                hkExtensionAccess<EnumAccess>::memberEnum(m) = en;
            }
            return true;
        }
        MemberAccess::type(m)    = Havok(kind->type);
        MemberAccess::subtype(m) = Havok(scalar ? *scalar : kind->subtype);
        if (!kind->klass) return true;
        MemberAccess::klass(m) = const_cast<::hkClass*>(ClassFor(f.ref, schema, why));
        return MemberAccess::klass(m) != nullptr;
    }

    bool ClassBook::Build(BookClass& c, const sc::SchemaRegistry& schema, std::string& why)
    {
        const sc::ClassSchema* cs = schema.Find(c.name);
        if (!cs) {
            why = "no schema descriptor";
            return false;
        }
        const ::hkClass* parent = nullptr;
        if (!cs->parent.empty()) {
            parent = ClassFor(cs->parent, schema, why);
            if (!parent) {
                why = "its parent '" + cs->parent + "': " + why;
                return false;
            }
        } else if (c.declared) {
            why = "a declared (pointer-referenced) class needs a parent with a vtable";
            return false;
        }
        const int size = schema.ComputeSize(c.name, &why);
        if (size < 0) return false;
        if (c.declared && static_cast<std::size_t>(size) != c.behavior.size) {
            why = "the descriptor lays out " + std::to_string(size) + " bytes, the C++ class " + std::to_string(c.behavior.size);
            return false;
        }
        const std::vector<int> offsets = schema.OwnFieldOffsets(c.name, &why);
        if (offsets.size() != cs->fields.size()) return false;
        c.building = true;
        c.memberNames.clear();
        c.members.clear();

        /// @note Names first, members after: a member keeps its name's c_str(), so the names never reallocate later.
        for (const auto& f : cs->fields)
            if (IsMember(f)) c.memberNames.push_back(f.name);
        std::size_t named = 0;
        for (std::size_t i = 0; i < cs->fields.size(); ++i) {
            const sc::Field& f = cs->fields[i];
            if (!IsMember(f)) continue;
            ::hkClassMember m{};
            MemberAccess::name(m)   = c.memberNames[named++].c_str();
            MemberAccess::offset(m) = static_cast<::hkUint16>(offsets[i]);
            const bool empty        = f.kind == sc::FieldKind::EmptyPtr || f.kind == sc::FieldKind::EmptyArray;
            MemberAccess::flags(m)  = static_cast<::hkUint16>(f.ignored || empty ? ::hkClassMember::SERIALIZE_IGNORED : 0);
            if (!MemberType(f, m, schema, why)) {
                c.building = false;
                why        = "member '" + f.name + "': " + why;
                return false;
            }
            c.members.push_back(m);
        }
        c.building = false;

        c.declaredEnums.clear();
        c.declaredEnums.reserve(cs->enums.size());
        for (const std::string& en : cs->enums) {
            const ::hkClassEnum* built = EnumFor(en, schema, why);
            if (!built) {
                why = "declared enum: " + why;
                return false;
            }
            c.declaredEnums.push_back(*built);
        }

        ::hkClass& cls = c.cls();
        ClassAccess::name(cls)                     = c.name.c_str();
        ClassAccess::parent(cls)                   = parent;
        ClassAccess::objectSize(cls)               = size;
        ClassAccess::declaredMembers(cls)          = c.members.data();
        ClassAccess::numDeclaredMembers(cls)       = static_cast<int>(c.members.size());
        ClassAccess::describedVersion(cls)         = 1;
        ClassAccess::numImplementedInterfaces(cls) = cs->interfaces;
        hkExtensionAccess<EnumAccess>::declaredEnums(cls)    = c.declaredEnums.empty() ? nullptr : c.declaredEnums.data();
        hkExtensionAccess<EnumAccess>::numDeclaredEnums(cls) = static_cast<int>(c.declaredEnums.size());
        c.built = true;
        return true;
    }

}  // namespace CB::nodes
