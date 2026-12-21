#include "PCH.h"

#include <platform/classes/ClassRegistry.h>
#include <platform/classes/MemberKinds.h>
#include <platform/game/Reflection.h>
#include <platform/hooks/Live.h>

#include <hky/interface/reflection/HavokSchema.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/Generator/hkbGenerator.h>
#include <Behavior/Behavior/Generator/Blender/hkbBlenderGenerator.h>
#include <Behavior/Behavior/Modifier/hkbModifier.h>
#include <Common/Base/Container/hkContainerAllocators.h>
#include <Common/Base/Reflection/hkClassAccess.h>
#include <Common/Base/Reflection/hkClassMemberAccess.h>
#include <Common/Base/Reflection/hkClassEnum.h>
#include <Common/Serialize/Util/hkBuiltinTypeRegistry.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace CB::platform::classes {
    struct EnumAccess;
}

/// @brief The enum pointers of a host-built hkClass record: a member's enum and the class's declared enums. The engine's
///        signature hashes both, so a class with an `enum:` field registered without them computes another signature
///        than the schema writes, and every file holding it is refused at load.
/// @note  CB's own specialization: hkClass and hkClassMember befriend the whole hkExtensionAccess family.
template <>
struct hkExtensionAccess<CB::platform::classes::EnumAccess> {
    static const ::hkClassEnum*& memberEnum(::hkClassMember& m) { return m.m_enum; }
    static const ::hkClassEnum*& declaredEnums(::hkClass& c) { return c.m_declaredEnums; }
    static int&                   numDeclaredEnums(::hkClass& c) { return c.m_numDeclaredEnums; }
};

namespace CB::platform::classes {

    namespace {

        namespace sc = hky::schema;

        using ClassAccess  = ::hkExtensionAccess<::hkClass>;
        using MemberAccess = ::hkExtensionAccess<::hkClassMember>;

        /// @brief Havok's hkTypeInfo, laid out as the exe's static initializers fill it (BSSynchronizedClipGenerator's
        ///        at 0x1400dc310): finish runs the finish constructor, cleanup calls virtual slot 0 with flag 0.
        struct TypeInfo {
            const char*   name;
            const char*   scopedName;   ///< "!" + name
            void          (*finish)(void*);
            void          (*cleanup)(void*);
            const void*   vtable;
            std::uint64_t size;
        };
        static_assert(sizeof(TypeInfo) == 0x30);

        /// @brief One class: everything the game keeps a pointer to lives here for the life of the process.
        /// @note A struct class (a schema class with no parent, an array element or inline member of a CB class) gets an
        ///       entry too, built on demand and never registered: only pointer-referenced objects reach the packfile's
        ///       class table, but the signature walk follows every member's class.
        struct Entry {
            ClassBehavior                 behavior{};
            std::string                   name, scopedName;
            std::vector<std::string>      memberNames;
            std::vector<::hkClassMember> members;
            std::vector<::hkClassEnum>   declaredEnums;   ///< the schema's `enums:`, in the signature's order
            /// @note Zeroed storage: every field is written before use, and hkClass's constructor is the exe's.
            alignas(::hkClass) unsigned char clsStorage[sizeof(::hkClass)]{};
            ::hkClass&                  cls = *reinterpret_cast<::hkClass*>(clsStorage);
            TypeInfo                      info{};
            bool                          declared   = false;   ///< a C++ type stands behind it (Declare)
            bool                          built      = false;
            bool                          building   = false;
            bool                          registered = false;
            std::string                   refusal;   ///< why the engine cannot load it as the schema writes it (Refusal)
        };

        /// @note A deque, so an entry never moves once the game holds pointers into it.
        /// @brief One schema enum as the hkClassEnum the engine hashes; shared by every member and class naming it.
        struct BuiltEnum {
            std::string                       name;
            std::vector<std::string>          itemNames;
            std::vector<::hkClassEnum::Item>  items;   ///< points into itemNames, built after it is complete
            ::hkClassEnum                     cls{ nullptr, nullptr, 0 };
        };

        struct State {
            std::mutex            lock;
            std::deque<Entry>     entries;
            std::deque<BuiltEnum> enums;   ///< a deque, so an enum never moves once a member points at it
            /// @brief Vanilla classes whose extension failed: the engine refuses every packfile holding one (Refusal).
            std::map<std::string, std::string, std::less<>> refusedVanilla;
        };
        State& S()
        {
            static State s;
            return s;
        }

        ::hkClass* ExeClass(::hkBuiltinTypeRegistry* registry, const char* name);

        /// @brief The game's hkClass for a parent or a member's target class, by name; null for a name the exe does not
        ///        register.
        /// @note The link shim binds the named ones to the exe's own class objects; any other comes from the exe's
        ///       class-name registry, the same object. Either way names and parent chains read the same, which is what
        ///       the registries and the parent-chain class tests use.
        const ::hkClass* GameClass(const std::string& name)
        {
            if (name == "hkbGenerator") return &::hkbGeneratorClass;
            if (name == "hkbBlenderGenerator") return &::hkbBlenderGeneratorClass;
            if (name == "hkbModifier") return &::hkbModifierClass;
            if (name == "hkbBindable") return &::hkbBindableClass;
            if (name == "hkReferencedObject") return &game::hkReferencedObjectClass;
            if (name.starts_with("CB")) return nullptr;
            ::hkBuiltinTypeRegistry* registry = ::hkBuiltinTypeRegistry::s_instance;
            return registry ? ExeClass(registry, name.c_str()) : nullptr;
        }

        bool Build(Entry& e, const sc::SchemaRegistry& schema, std::string& why);

        /// @brief The hkClass for `name`: the game's, else a CB entry's (a struct class gets one, built now).
        const ::hkClass* ClassFor(const std::string& name, const sc::SchemaRegistry& schema, std::string& why)
        {
            if (const ::hkClass* gameClass = GameClass(name)) return gameClass;
            Entry* entry = nullptr;
            for (Entry& e : S().entries)
                if (e.name == name) entry = &e;
            if (!entry) {
                if (!name.starts_with("CB")) {
                    why = "no class for '" + name + "' (neither a bound game class nor a CB class)";
                    return nullptr;
                }
                entry             = &S().entries.emplace_back();
                entry->name       = name;
                entry->scopedName = "!" + name;
            }
            if (entry->building) {
                why = "'" + name + "' refers to itself";
                return nullptr;
            }
            if (!entry->built && !Build(*entry, schema, why)) {
                why = "'" + name + "': " + why;
                return nullptr;
            }
            return &entry->cls;
        }

        /// @brief The engine-facing hkClassEnum for the schema enum `name`, built once; null with `why` set when the
        ///        schema has none.
        const ::hkClassEnum* EnumFor(const std::string& name, const sc::SchemaRegistry& schema, std::string& why)
        {
            for (const BuiltEnum& b : S().enums)
                if (b.name == name) return &b.cls;
            const sc::EnumDef* def = schema.FindEnum(name);
            if (!def) {
                why = "no schema enum '" + name + "'";
                return nullptr;
            }
            BuiltEnum& b = S().enums.emplace_back();
            b.name       = name;
            b.itemNames.reserve(def->items.size());
            for (const sc::EnumItem& it : def->items) b.itemNames.push_back(it.name);
            b.items.reserve(def->items.size());
            for (std::size_t i = 0; i < def->items.size(); ++i)
                b.items.emplace_back(static_cast<int>(def->items[i].value), b.itemNames[i].c_str());
            b.cls = ::hkClassEnum(b.name.c_str(), b.items.data(), static_cast<int>(b.items.size()));
            return &b.cls;
        }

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

        /// @brief `f` as a Havok member type, by MemberKinds.h's table; false with `why` set for a kind no CB class can
        ///        hold yet.
        bool MemberType(const sc::Field& f, ::hkClassMember& m, const sc::SchemaRegistry& schema, std::string& why)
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

        /// @brief Fill `e`'s hkClass, members and type info from the schema; false with `why` set when it can't.
        bool Build(Entry& e, const sc::SchemaRegistry& schema, std::string& why)
        {
            const sc::ClassSchema* cs = schema.Find(e.name);
            if (!cs) { why = "no schema descriptor"; return false; }
            const ::hkClass* parent = nullptr;
            if (!cs->parent.empty()) {
                parent = ClassFor(cs->parent, schema, why);
                if (!parent) { why = "its parent '" + cs->parent + "': " + why; return false; }
            } else if (e.declared) {
                why = "a declared (pointer-referenced) class needs a parent with a vtable";
                return false;
            }
            const int size = schema.ComputeSize(e.name, &why);
            if (size < 0) return false;
            if (e.declared && static_cast<std::size_t>(size) != e.behavior.size) {
                why = "the descriptor lays out " + std::to_string(size) + " bytes, the C++ class " + std::to_string(e.behavior.size);
                return false;
            }
            const std::vector<int> offsets = schema.OwnFieldOffsets(e.name, &why);
            if (offsets.size() != cs->fields.size()) return false;
            e.building = true;
            e.memberNames.clear();
            e.members.clear();

            /// @note Names first, members after: a member keeps its name's c_str(), so the names never reallocate later.
            for (const auto& f : cs->fields)
                if (IsMember(f)) e.memberNames.push_back(f.name);
            std::size_t named = 0;
            for (std::size_t i = 0; i < cs->fields.size(); ++i) {
                const sc::Field& f = cs->fields[i];
                if (!IsMember(f)) continue;
                ::hkClassMember m{};
                MemberAccess::name(m)   = e.memberNames[named++].c_str();
                MemberAccess::offset(m) = static_cast<::hkUint16>(offsets[i]);
                const bool empty = f.kind == sc::FieldKind::EmptyPtr || f.kind == sc::FieldKind::EmptyArray;
                MemberAccess::flags(m)  = static_cast<::hkUint16>(f.ignored || empty ? ::hkClassMember::SERIALIZE_IGNORED : 0);
                if (!MemberType(f, m, schema, why)) {
                    e.building = false;
                    why        = "member '" + f.name + "': " + why;
                    return false;
                }
                e.members.push_back(m);
            }
            e.building = false;

            e.declaredEnums.clear();
            e.declaredEnums.reserve(cs->enums.size());
            for (const std::string& en : cs->enums) {
                const ::hkClassEnum* built = EnumFor(en, schema, why);
                if (!built) { why = "declared enum: " + why; return false; }
                e.declaredEnums.push_back(*built);
            }

            ClassAccess::name(e.cls)               = e.name.c_str();
            ClassAccess::parent(e.cls)             = parent;
            ClassAccess::objectSize(e.cls)         = size;
            ClassAccess::declaredMembers(e.cls)    = e.members.data();
            ClassAccess::numDeclaredMembers(e.cls) = static_cast<int>(e.members.size());
            ClassAccess::describedVersion(e.cls)   = 1;
            ClassAccess::numImplementedInterfaces(e.cls) = cs->interfaces;
            hkExtensionAccess<EnumAccess>::declaredEnums(e.cls)    = e.declaredEnums.empty() ? nullptr : e.declaredEnums.data();
            hkExtensionAccess<EnumAccess>::numDeclaredEnums(e.cls) = static_cast<int>(e.declaredEnums.size());

            /// @note A struct class has no C++ type behind it (no finish, cleanup or vtable): it is never registered, so
            ///       it needs no type info.
            if (e.declared) {
                e.info.name       = e.name.c_str();
                e.info.scopedName = e.scopedName.c_str();
                e.info.finish     = e.behavior.finish;
                e.info.cleanup    = e.behavior.cleanup;
                e.info.vtable     = e.behavior.vtable();
                e.info.size       = e.behavior.size;
            }
            e.built = true;
            return true;
        }

        /// @brief The exe's class named `name`, from the class-name registry: the same object its getClassType and
        ///        staticClass return. Null when none is registered.
        ::hkClass* ExeClass(::hkBuiltinTypeRegistry* registry, const char* name)
        {
            void* names = registry->getClassNameRegistry();
            if (!names) return nullptr;
            /// @note getClassByName is the class-name registry's slot 4 (0x140b14930, AE 1.6.1170).
            using GetClassByName = ::hkClass* (*)(void*, const char*);
            return (*reinterpret_cast<GetClassByName* const*>(names))[4](names, name);
        }

        /// @brief A vanilla class the schema extends: the member list CB gave the exe's hkClass, and what it replaced.
        struct Extension {
            std::string                    name;
            ::hkClass*                   cls = nullptr;
            std::deque<std::string>        memberNames;
            std::vector<::hkClassMember> members;
        };
        std::deque<Extension>& Extensions()
        {
            static std::deque<Extension> e;
            return e;
        }
        /// @brief Set once ExtendVanillaClasses has run: Extensions() is read-only from then on.
        std::atomic<bool> g_extensionsPublished{ false };

        /// @brief Gives every vanilla class the schema extends (`cb: true` members) its new member list, in the exe's
        ///        own hkClass object: the exe's members, then CB's at the offsets the schema lays them out at.
        /// @note  Patching the exe's object (not registering another) keeps one description for every consumer: the
        ///        registries, getClassType, staticClass, and the behavior loader, which hashes it and refuses a packfile
        ///        whose stored signature differs. Each class is checked against the engine's own hash twice: before (the
        ///        exe's description is the one the schema's vanilla signature describes) and after (the engine now
        ///        computes the signature CB writes into every packfile). A failed check leaves the exe's description.
        void ExtendVanillaClasses(::hkBuiltinTypeRegistry* registry, const sc::SchemaRegistry& schema)
        {
            for (const auto& [name, cs] : schema.All()) {
                if (!cs.vanillaSignature) continue;
                ::hkClass* cls = ExeClass(registry, name.c_str());
                if (!cls) {
                    LOG_ERROR("classes: {} extends no class the exe registers - not extended", name);
                    S().refusedVanilla[name] = "the exe registers no such class to extend";
                    continue;
                }
                const std::uint32_t before = game::hkClass_GetSignature(cls, 0);
                if (before != cs.vanillaSignature) {
                    LOG_ERROR("classes: {}: the exe's description hashes to {:#010x}, the schema describes {:#010x} - not extended",
                              name, before, cs.vanillaSignature);
                    S().refusedVanilla[name] = std::format("not extended: the exe's description hashes to {:#010x}, the schema "
                                                           "describes {:#010x}", before, cs.vanillaSignature);
                    continue;
                }
                std::string            why;
                const std::vector<int> offsets = schema.OwnFieldOffsets(name, &why);
                if (offsets.size() != cs.fields.size()) {
                    LOG_ERROR("classes: {}: no field offsets ({}) - not extended", name, why);
                    S().refusedVanilla[name] = "not extended: no field offsets (" + why + ")";
                    continue;
                }
                Extension& x = Extensions().emplace_back();
                x.name       = name;
                x.cls        = cls;
                x.members.assign(ClassAccess::declaredMembers(*cls), ClassAccess::declaredMembers(*cls) + ClassAccess::numDeclaredMembers(*cls));
                bool ok = true;
                for (std::size_t i = 0; i < cs.fields.size() && ok; ++i) {
                    const sc::Field& f = cs.fields[i];
                    if (!f.cbAdded) continue;
                    ::hkClassMember m{};
                    MemberAccess::name(m)   = x.memberNames.emplace_back(f.name).c_str();
                    MemberAccess::offset(m) = static_cast<::hkUint16>(offsets[i]);
                    MemberAccess::flags(m)  = static_cast<::hkUint16>(f.ignored ? ::hkClassMember::SERIALIZE_IGNORED : 0);
                    if (!MemberType(f, m, schema, why)) {
                        LOG_ERROR("classes: {}.{}: {} - not extended", name, f.name, why);
                        S().refusedVanilla[name] = "not extended: member '" + f.name + "': " + why;
                        ok = false;
                        break;
                    }
                    x.members.push_back(m);
                }
                if (!ok) {
                    Extensions().pop_back();
                    continue;
                }
                const ::hkClassMember* oldMembers = ClassAccess::declaredMembers(*cls);
                const int                oldCount   = ClassAccess::numDeclaredMembers(*cls);
                ClassAccess::declaredMembers(*cls)    = x.members.data();
                ClassAccess::numDeclaredMembers(*cls) = static_cast<int>(x.members.size());
                const std::uint32_t after = game::hkClass_GetSignature(cls, 0);
                if (after != cs.signature) {
                    ClassAccess::declaredMembers(*cls)    = oldMembers;
                    ClassAccess::numDeclaredMembers(*cls) = oldCount;
                    Extensions().pop_back();
                    LOG_ERROR("classes: {}: extended, the engine computes {:#010x}, the schema writes {:#010x} - restored the exe's "
                              "description: every behavior holding it is refused at load",
                              name, after, cs.signature);
                    S().refusedVanilla[name] = std::format("not extended: the engine computes {:#010x}, the schema writes {:#010x}",
                                                           after, cs.signature);
                    continue;
                }
                LOG_INFO("classes: extended {}: {} member(s) after the exe's {}, signature {:#010x} -> {:#010x} (the engine agrees)",
                         name, x.members.size() - static_cast<std::size_t>(oldCount), oldCount, before, after);
            }
            g_extensionsPublished.store(true, std::memory_order_release);
        }

    }  // namespace

    bool Declare(const ClassBehavior& behavior)
    {
        std::scoped_lock lock(S().lock);
        Entry& e     = S().entries.emplace_back();
        e.behavior   = behavior;
        e.name       = behavior.name;
        e.scopedName = "!" + e.name;
        e.declared   = true;
        return true;
    }

    void RegisterAll(const sc::SchemaRegistry& schema)
    {
        std::scoped_lock lock(S().lock);
        ::hkBuiltinTypeRegistry* registry = ::hkBuiltinTypeRegistry::s_instance;
        if (!registry) {
            LOG_ERROR("classes: Havok's type registry does not exist yet - {} CB class(es) not registered", S().entries.size());
            for (Entry& e : S().entries)
                if (e.declared) e.refusal = "not registered: Havok's type registry did not exist at kDataLoaded";
            return;
        }
        ExtendVanillaClasses(registry, schema);
        /// @note Indexed, not ranged: building a class may append its struct classes' entries (a deque keeps every
        ///       entry in place, but a range-for's end iterator would go stale).
        for (std::size_t i = 0; i < S().entries.size(); ++i) {
            Entry& e = S().entries[i];
            if (!e.declared || e.registered) continue;
            std::string why;
            if (!e.built && !Build(e, schema, why)) {
                LOG_ERROR("classes: {} not registered: {}", e.name, why);
                e.refusal = "not registered: " + why;
                continue;
            }
            /// @note addType is the registry's virtual slot 6 (+0x30): 0x140b143d0 in the vtable at 0x141966200 (AE
            ///       1.6.1170, verified 2026-10-20). It files the class by name, the type info, and, since the parent
            ///       chain implements an interface, the vtable -> class map the graph's clone fixups read.
            using AddType = void (*)(::hkBuiltinTypeRegistry*, TypeInfo*, const ::hkClass&);
            const auto addType = (*reinterpret_cast<AddType* const*>(registry))[6];
            addType(registry, &e.info, e.cls);
            e.registered = true;
            /// @note The behavior loader hashes this hkClass and compares the result with the signature the schema
            ///       wrote into every packfile; on a mismatch the file is refused and the project's remaining
            ///       behaviors with it. Registered either way: a refused file is an A-pose, an unregistered class a crash.
            const std::uint32_t engineSig = game::hkClass_GetSignature(&e.cls, 0);
            const std::uint32_t schemaSig = schema.Find(e.name)->signature;
            if (engineSig != schemaSig) {
                LOG_ERROR("classes: {} signature mismatch - the engine computes {:#010x}, the schema writes {:#010x}: "
                          "every behavior holding it is refused at load", e.name, engineSig, schemaSig);
                e.refusal = std::format("signature mismatch: the engine computes {:#010x}, the schema writes {:#010x}", engineSig,
                                        schemaSig);
            }
            LOG_INFO("classes: registered {} ({} bytes, {} member(s), signature {:#010x})", e.name, ClassAccess::objectSize(e.cls),
                     e.members.size(), engineSig);
        }
    }

    bool Extended(const char* cls)
    {
        if (!g_extensionsPublished.load(std::memory_order_acquire)) return false;
        for (const Extension& x : Extensions())
            if (x.name == cls) return true;
        return false;
    }

    bool Registered(const char* name)
    {
        std::scoped_lock lock(S().lock);
        for (const Entry& e : S().entries)
            if (e.name == name) return e.registered;
        return false;
    }

    std::string Refusal(std::string_view name)
    {
        std::scoped_lock lock(S().lock);
        for (const Entry& e : S().entries) {
            if (e.name != name || !e.declared) continue;
            if (!e.refusal.empty()) return e.refusal;
            if (!e.registered) return "not registered yet (RegisterAll runs at kDataLoaded)";
            return {};
        }
        if (const auto it = S().refusedVanilla.find(name); it != S().refusedVanilla.end()) return it->second;
        return {};
    }

    const void* ClassOf(const char* name)
    {
        std::scoped_lock lock(S().lock);
        for (const Entry& e : S().entries)
            if (e.name == name) return e.registered ? &e.cls : nullptr;
        return nullptr;
    }

}  // namespace CB::platform::classes
