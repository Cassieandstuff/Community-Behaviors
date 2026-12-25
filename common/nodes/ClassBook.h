#pragma once

#include <nodes/Node.h>

#include <Common/Base/Reflection/hkClass.h>
#include <Common/Base/Reflection/hkClassEnum.h>
#include <Common/Base/Reflection/hkClassMember.h>

#include <deque>
#include <string>
#include <vector>

namespace hky::schema {
    struct Field;
    class SchemaRegistry;
}

/// @file
/// @brief CB's classes as Havok describes a class (hkClass, its members, its enums), built from the schema descriptor the compiler
///        serializes them by, so the C++ class, the file and the reflection can never describe different objects.
/// @note  Building only. Registering what is built is each host's: the plugin's platform/classes/ClassRegistry.cpp, Behavior Kit's
///        include/bk/live/nodes/Register.cpp.

namespace CB::nodes {

    /// @brief One class: everything Havok keeps a pointer to lives here for the life of the book.
    /// @note A struct class (a schema class with no parent, an array element or inline member of a CB class) gets one too, built on
    ///       demand and never registered: only pointer-referenced objects reach the packfile's class table, but the signature walk
    ///       follows every member's class.
    struct BookClass {
        ClassBehavior                behavior{};
        std::string                  name, scopedName;
        std::vector<std::string>     memberNames;
        std::vector<::hkClassMember> members;
        std::vector<::hkClassEnum>   declaredEnums;   ///< the schema's `enums:`, in the signature's order
        /// @note Zeroed storage: every field is written before use, and in the game hkClass's constructor is the exe's.
        alignas(::hkClass) unsigned char storage[sizeof(::hkClass)]{};
        bool                         declared = false;   ///< a C++ type stands behind it (Declare)
        bool                         built    = false;
        bool                         building = false;

        BookClass()                            = default;
        BookClass(const BookClass&)            = delete;
        BookClass& operator=(const BookClass&) = delete;

        ::hkClass&       cls() { return *reinterpret_cast<::hkClass*>(storage); }
        const ::hkClass& cls() const { return *reinterpret_cast<const ::hkClass*>(storage); }
    };

    /// @brief The classes a host builds. Not locked: the host's registry holds its own lock.
    class ClassBook {
    public:
        /// @brief The host's own class of that name (Havok's, or one it reflects itself); null when it has none.
        using HostClass = const ::hkClass* (*)(const std::string& name);

        explicit ClassBook(HostClass hostClass) : m_hostClass(hostClass) {}

        BookClass& Declare(const ClassBehavior& behavior);

        /// @brief Fills `c`'s hkClass and members from the schema.
        /// @return false with `why` set when it can't: no descriptor, a size mismatch, a field kind with no Havok member type
        bool Build(BookClass& c, const hky::schema::SchemaRegistry& schema, std::string& why);

        /// @brief `f` as a Havok member type, by MemberKinds.h's table; false with `why` set for a kind no CB class can hold yet.
        bool MemberType(const hky::schema::Field& f, ::hkClassMember& m, const hky::schema::SchemaRegistry& schema, std::string& why);


    private:
        /// @brief One schema enum as the hkClassEnum the engine hashes; shared by every member and class naming it.
        struct BuiltEnum {
            std::string                      name;
            std::vector<std::string>         itemNames;
            std::vector<::hkClassEnum::Item> items;   ///< points into itemNames, built after it is complete
            ::hkClassEnum                    cls{ nullptr, nullptr, 0 };
        };

        /// @brief The hkClass for `name`: the host's, else a CB class's (a struct class gets one, built now).
        const ::hkClass* ClassFor(const std::string& name, const hky::schema::SchemaRegistry& schema, std::string& why);
        /// @brief The hkClassEnum for the schema enum `name`, built once; null with `why` set when the schema has none.
        const ::hkClassEnum* EnumFor(const std::string& name, const hky::schema::SchemaRegistry& schema, std::string& why);

        HostClass             m_hostClass;
        std::deque<BookClass> m_classes;   ///< a deque, so a class never moves once Havok holds pointers into it
        std::deque<BuiltEnum> m_enums;     ///< likewise, once a member points at one
    };

}  // namespace CB::nodes
