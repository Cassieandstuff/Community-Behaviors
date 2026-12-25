#pragma once

#include "CharMovementModel.h"

#include <hky/locomotion/Intent.h>
#include <hky/locomotion/RootTurn.h>

#include <memory>
#include <span>
#include <string>
#include <vector>
#include <string_view>

/// @file
/// @brief The movement model's numbers (acceleration, friction, braking, turning, grip) per character: what the graph's
///        CBMotionModifier publishes (its members, bindings applied), else GASP's defaults (locomotion::Profile); the
///        config menu overrides them live for the session.
/// @note  The graph is the config: persistent changes are made to the modifier (BK), not to settings.ini.

namespace CB::feature::controller::tuning {

    /// @brief One tunable number: its CBMotionModifier member, its label, the profile member it sets, and the factor the
    ///        modifier and the menu show it in (degrees for the angular ones, 1 otherwise).
    struct Field {
        std::string_view            key, label, unit;
        float hky::locomotion::Profile::*member;
        float                       shown = 1.0f;   ///< modifier and menu value = profile value x this
        float                       max   = 0.0f;   ///< the menu's slider ceiling, in shown units
    };

    /// @brief Every tunable number, in CBMotionModifier's member order.
    std::span<const Field> Fields();

    /// @brief The modifier's members outside the movement profile: radians where the modifier says degrees.
    struct Extras {
        float attackTurnRate       = 12.566371f;   ///< rad/s while an attack may still turn (720 deg/s)
        float attackCommitTurnRate = 0.0f;         ///< rad/s once its swing commits
        float slopeSpeedDown       = 1.0f;
        float slopeSpeedUp         = 0.5f;
        float slidePullStart       = 0.08726646f;  ///< rad below the max slope where the ground starts letting go (5 deg)
        float slidePullFull        = 0.17453293f;  ///< rad past the max slope where it holds nothing (10 deg)
        float walkSpeedScale = 1.0f, runSpeedScale = 1.0f, sideSpeedScale = 1.0f, backSpeedScale = 1.0f;
    };

    /// @brief The intent's rules with the five stick lengths unset (0): the player's frame takes them from the game's
    ///        stick thresholds (settings.ini fStickMoveThreshold / fStickRunThreshold).
    inline hky::locomotion::IntentRules GameStickIntent()
    {
        hky::locomotion::IntentRules r;
        r.moveEnter = r.moveExit = r.runEnter = r.runExit = r.commitLength = 0.0f;
        return r;
    }

    /// @brief One row of a CBMotionModifier's grip table: a material or group, named as a rule file's group members are, and its
    ///        friction (the grip law's).
    struct GripRow {
        std::string material;   ///< byte-exact
        float       grip = 0.0f;
    };

    /// @brief What a CBMotionModifier publishes for one character each update.
    struct Published {
        hky::locomotion::Profile        profile = hky::locomotion::kPlayer;
        hky::locomotion::FacingControls controls{ 1.0f, 1.0f };
        Extras                          extras;
        hky::locomotion::IntentRules    intent = GameStickIntent();
        /// @brief The modifier's rule rows as a rule file's document (CharMoveRules merges it after the files); null = none.
        std::shared_ptr<const std::string> rules;
        /// @brief The node's grip table, on top of the grip law's defaults (hky::locomotion::DefaultGrips); null = none.
        /// @note  Carried only: the ground step reads it from the grip law's step on (grip-law.md G3).
        std::shared_ptr<const std::vector<GripRow>> grips;
        float brace = 0.0f;   ///< 0-1: how well her standing feet hold (the grip law's); the higher of this and a rule's `brace`
    };

    /// @brief Record `actor`'s modifier output (CBMotionModifier::update).
    void Publish(RE::FormID actor, const Published& values, const void* node);

    /// @brief `actor`'s profile now: what its modifier published within the last kStale seconds, else GASP's defaults;
    ///        then the menu's session override.
    /// @note  Read per actor per frame from job threads: a copy, under a lock.
    hky::locomotion::Profile Current(RE::FormID actor);
    /// @brief The player's (Current for the player's FormID).
    hky::locomotion::Profile Current();
    /// @brief `actor`'s facing controls, as Current.
    hky::locomotion::FacingControls Controls(RE::FormID actor);
    /// @brief `actor`'s other members (attack turning, slopes, speed scales), as Current.
    Extras ExtrasOf(RE::FormID actor);
    /// @brief The player's (ExtrasOf for the player's FormID; the defaults without a player).
    Extras PlayerExtras();
    /// @brief `actor`'s intent rules (radians, seconds), as Current; 0 in a stick length = the game's (GameStickIntent).
    hky::locomotion::IntentRules IntentOf(RE::FormID actor);
    /// @brief `actor`'s rule rows as a document, as Current; null when its modifier has none or none runs.
    std::shared_ptr<const std::string> RulesOf(RE::FormID actor);

    /// @brief Override, for the session, every field of `profile` that differs from the player's published profile.
    void Set(const hky::locomotion::Profile& profile);
    /// @brief Drop the session override.
    void Reset();
    /// @return whether the menu overrides any field now
    bool Overriding();

}  // namespace CB::feature::controller::tuning
