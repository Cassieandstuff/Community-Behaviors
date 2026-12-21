#pragma once

#include <hky/interface/reflection/HavokSchema.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/// @file
/// @brief Which Havok member type each schema field kind becomes when ClassRegistry builds a CB class: the one table
///        RegisterAll builds members from and the build-time seam check (tools/cb-tests, cb-class-seam) reads.
/// @note  Havok-free on purpose, so the check links without the game SDK. A field kind missing here makes every class
///        using it unregistrable at kDataLoaded (2026-12-19: CBPath's `vec4array`, every human A-posed); the check
///        fails the build instead.

namespace CB::platform::classes {

    /// @brief hkClassMember::Type, by value (hk_2010.2.0-r1). ClassRegistry.cpp static_asserts each against the SDK's.
    enum class HkType : std::uint8_t {
        Void       = 0,
        Bool       = 1,
        Int8       = 3,
        UInt8      = 4,
        Int16      = 5,
        UInt16     = 6,
        Int32      = 7,
        UInt32     = 8,
        Int64      = 9,
        UInt64     = 10,
        Real       = 11,
        Vector4    = 12,
        Quaternion = 13,
        Pointer    = 20,
        Array      = 22,
        Enum       = 24,
        Struct     = 25,
        Flags      = 31,
        Half       = 32,
        StringPtr  = 33,
    };

    /// @brief The Havok member a field kind becomes.
    struct MemberKind {
        HkType type    = HkType::Void;
        HkType subtype = HkType::Void;
        bool   scalar  = false;   ///< the field's `scalar` fills `type` (a Scalar) or `subtype` (a ScalarArray)
        bool   klass   = false;   ///< the member names the class of the field's `ref`
    };

    /// @return the member `kind` becomes; nullopt for a kind no CB class can hold yet.
    constexpr std::optional<MemberKind> KindOf(hky::schema::FieldKind kind)
    {
        using K = hky::schema::FieldKind;
        using T = HkType;
        switch (kind) {
        case K::Scalar:      return MemberKind{ .scalar = true };
        case K::String:      return MemberKind{ T::StringPtr };
        case K::Vector4:     return MemberKind{ T::Vector4 };
        case K::Quaternion:  return MemberKind{ T::Quaternion };
        case K::EmptyPtr:    return MemberKind{ T::Pointer, T::Void };
        case K::EmptyArray:  return MemberKind{ T::Array, T::Void };
        case K::StringArray: return MemberKind{ T::Array, T::StringPtr };
        case K::Vec4Array:   return MemberKind{ T::Array, T::Vector4 };
        case K::ScalarArray: return MemberKind{ T::Array, T::Void, true };
        case K::Ptr:         return MemberKind{ T::Pointer, T::Struct, false, true };
        case K::PtrArray:    return MemberKind{ T::Array, T::Pointer, false, true };
        case K::StructArray: return MemberKind{ T::Array, T::Struct, false, true };
        case K::Struct:      return MemberKind{ T::Struct, T::Void, false, true };
        default:             return std::nullopt;
        }
    }

    /// @return the Havok type of a schema scalar; nullopt for one with none.
    constexpr std::optional<HkType> ScalarOf(hky::schema::Scalar s)
    {
        using S = hky::schema::Scalar;
        switch (s) {
        case S::Int8:   return HkType::Int8;
        case S::Byte:   return HkType::UInt8;
        case S::Int16:  return HkType::Int16;
        case S::UInt16: return HkType::UInt16;
        case S::Int32:  return HkType::Int32;
        case S::UInt32: return HkType::UInt32;
        case S::Int64:  return HkType::Int64;
        case S::UInt64: return HkType::UInt64;
        case S::Float:  return HkType::Real;
        case S::Half:   return HkType::Half;
        case S::Bool:   return HkType::Bool;
        }
        return std::nullopt;
    }

    /// @brief Whether a field is a member at all: padding is not, nor an unnamed void-typed ignored slot.
    /// @note  A NAMED void slot is a SERIALIZE_IGNORED member (the way Havok reflects its own runtime pointers, as
    ///        hkbBindable's cachedBindables): the schema hashes it into the class signature, so the registered class
    ///        must carry it too, or the engine computes another signature and refuses every file holding the class.
    constexpr bool IsMember(const hky::schema::Field& f)
    {
        using K = hky::schema::FieldKind;
        switch (f.kind) {
        case K::Pad:
        case K::Skip:
        case K::Vtable: return false;
        case K::EmptyArray:
        case K::EmptyPtr: return !f.name.empty();
        default: return true;
        }
    }

    /// @brief Every member RegisterAll would build from `schema` that it cannot, as "<class>.<member>: <why>".
    /// @note  The members it builds: every field of a class named CB… (a declared class, or a struct class one of them
    ///        reaches; which ones a build declares is the plugin's, so every CB class counts) and every `cb: true` field
    ///        it adds to a vanilla class. Checks what needs no game: the kind, the scalar, a named enum.
    std::vector<std::string> UnbuildableMembers(const hky::schema::SchemaRegistry& schema);

}  // namespace CB::platform::classes
