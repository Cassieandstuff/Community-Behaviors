#pragma once

#include <cstdint>

namespace RE {
    class Actor;
}

/// @file
/// @brief The interface Mu Facial Expression Extended (MFEE, Nexus 109636) hands to other plugins, version 7, as far as
///        CB calls it: named face shapes in categories, a value per actor for each, loaded from its own config and tris.
/// @note  Declared for CB from its published interface; nothing of MFEE's is shipped, and CB runs without it.
/// @warning The order is the vtable's: overloads of one name stay together and in this order (MSVC lays them out by name).

namespace CB::external::mfee {

    inline constexpr const char*   kPlugin          = "MuFacialExpressionExtended";
    inline constexpr std::uint32_t kExchangeMessage = 0x4D464546;  ///< the SKSE message that asks for the interface
    inline constexpr std::uint32_t kVersion         = 7;

    class IPlugin {
    public:
        virtual ~IPlugin()                 = default;
        virtual std::uint32_t GetVersion() = 0;
    };

    /// @brief The message's data: MFEE fills in `plugin`.
    struct Exchange {
        IPlugin* plugin = nullptr;
    };

    class IFaces : public IPlugin {
    public:
        class IString {
        public:
            virtual void String(const char* text) = 0;
        };

        virtual bool RegisterNewMorphData(const char* baseTri, const char* extraTri)                = 0;
        virtual bool RegisterNewMorphNameOnCategory(const char* category, const char* morph)        = 0;

        virtual std::uint32_t GetExpressionCategorySize()                                           = 0;
        virtual void          GetExpressionCategory(std::int32_t category, IString& result)         = 0;
        virtual void          GetExpressionCategory(const char* morph, IString& result)             = 0;
        virtual std::int32_t  GetExpressionCategoryNumber(const char* category)                     = 0;
        virtual bool          IsValidExpressionCategory(const char* category)                       = 0;

        virtual std::uint32_t GetExpressionMorphSize(const char* category)                          = 0;
        virtual std::uint32_t GetExpressionMorphSize(std::int32_t category)                         = 0;
        virtual void GetExpressionMorph(const char* category, std::int32_t morph, IString& result)  = 0;
        virtual void GetExpressionMorph(std::int32_t category, std::int32_t morph, IString& result) = 0;

        virtual std::int32_t GetExpressionMorphNumber(const char* morph)                            = 0;
        virtual bool         IsValidExpressionMorph(const char* morph)                              = 0;

        virtual std::int32_t GetExpressionValue(RE::Actor* actor, const char* morph)                               = 0;
        virtual std::int32_t GetExpressionValue(RE::Actor* actor, std::uint32_t category, std::uint32_t morph)     = 0;

        /// @param value 0 to 100 (MFEE clamps to the range of its own config)
        /// @param milliseconds how long MFEE takes to get there; 0 = at once
        virtual void SetExpression(RE::Actor* actor, const char* morph, std::int32_t value, std::int32_t milliseconds) = 0;
        virtual void SetExpression(RE::Actor* actor, const char* category, std::uint32_t morph, std::int32_t value,
                                   std::int32_t milliseconds)                                                          = 0;
        virtual void SetExpression(RE::Actor* actor, std::uint32_t category, std::uint32_t morph, std::int32_t value,
                                   std::int32_t milliseconds)                                                          = 0;
    };

}  // namespace CB::external::mfee
