#include "PCH.h"

#include "features/Advanced Controller/CharGraph.h"
#include "features/Hand IK/HandIk.h"

#include <core/debug/Settings.h>
#include <core/ui/UiInput.h>
#include <platform/game/AnimationGraph.h>
#include <platform/startup/Startup.h>

#include <Common/Base/hkBase.h>
#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterData.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>
#include <Behavior/Behavior/Driver/HandIk/hkbHandIkDriverInfo.h>

#include <masher/Masher.h>

#include <PluginLogger.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief The proof that she can be animated while the game is paused (OI-1, the first step to reading a book in her
///        hands): a menu of ours pauses the game and itself advances her graph and a book's, and the book's page turns
///        on an event of hers. An experiment in the debug list, off by default: off, no menu and no sink exist.
/// @note  The recipe is the game's own (AE 1.6.1170). RaceSexMenu's kUpdate message calls the player's UpdateAnimation
///        with the timer's realTimeDelta, then NiAVObject::Update on her 3D; BookMenu's does the same with the book's
///        SimpleAnimationGraphManagerHolder. UI::ProcessMessages sends kUpdate on the main thread, paused or not, to a
///        menu that has kRequiresUpdate. Nothing on that path looks at the pause.

namespace CB::feature::books {

    namespace {

        using controller::GetGraphFloat;
        using controller::SetGraphFloat;

        constexpr std::string_view kEntry = "tests.paused-reading";
        constexpr const char*      kMenu  = "CB Paused Reading";

        /// @brief DirectInput scan codes, and XInput's B.
        constexpr masher::Key kStart{ masher::Device::Keyboard, 0x25 };   ///< K
        constexpr std::array  kStop{ kStart, masher::Key{ masher::Device::Keyboard, 0x01 }, masher::Key{ masher::Device::Keyboard, 0x0F },
                                    masher::Key{ masher::Device::Gamepad, 0x2000 } };

        /// @brief The try's script, in seconds of the menu's own clock.
        constexpr float kControlEnd  = 0.5f;    ///< until here nothing is advanced: what a pause does to her without us
        constexpr float kPageAt      = 4.5f;
        constexpr float kPageAgain   = 7.0f;    ///< no page by now: ask the way the graph asks itself
        constexpr float kReachAt     = 9.5f;
        constexpr float kReachEnd    = 12.5f;
        constexpr float kStopAt      = 13.0f;
        constexpr float kLeaveTime   = 1.5f;    ///< from the stop event to closing: her blend back to standing
        constexpr float kReachSettle = 1.0f;    ///< the reach's distance is judged after this long
        constexpr float kLongestStep = 0.1f;

        /// @brief Under this many game units, a hand has not moved (the control), or is on its target (the reach).
        constexpr float kStill = 0.05f;
        constexpr float kOnIt  = 2.0f;

        /// @brief Written before an update to a variable CB's world sensor writes in every update of her graph: still
        ///        there afterwards, our modifiers did not run.
        constexpr std::string_view kProbe      = "WS_WaterDepth";
        constexpr float            kProbeValue = -77.0f;

        float Distance(const RE::NiPoint3& a, const RE::NiPoint3& b) { return (a - b).Length(); }

        void Tell(const char* text) { RE::SendHUDMessage::ShowHUDMessage(text); }

        RE::NiAVObject* Node(RE::NiAVObject* root, const char* name) { return root ? root->GetObjectByName(RE::BSFixedString(name)) : nullptr; }

        /// @brief `node`'s place in the space `root`'s parent gives it, `root`'s own transform included.
        RE::NiTransform UpTo(const RE::NiAVObject* node, const RE::NiAVObject* root)
        {
            RE::NiTransform t = node->local;
            while (node != root && node->parent) node = node->parent, t = node->local * t;
            return t;
        }

        /// @brief The book: the game's own animated journal, cloned, with a graph of its own, in her left hand.
        /// @note  Made as BookMenu makes its book (AE 0x1408f25e0). Both meshes are read from the game's files at run time.
        class Book {
        public:
            Book()                       = default;
            Book(const Book&)            = delete;
            Book& operator=(const Book&) = delete;
            ~Book() { Drop(); }

            /// @brief Clones the book, asks for its graph and hangs it on `hand`.
            /// @return Empty when it worked, else what was missing.
            std::string Make(RE::NiNode& hand)
            {
                RE::NiPointer<RE::NiNode> file, held;
                constexpr const char*     kBook = "Clutter\\Books\\Book01\\Character Assets\\JournalBasic.nif";
                constexpr const char*     kHeld = "AnimObjects\\AnimObjectBook.nif";
                if (RE::BSModelDB::Demand(kBook, file, RE::BSModelDB::DBTraits::ArgsType{}) != RE::BSResource::ErrorCode::kNone || !file)
                    return std::format("'{}' did not load", kBook);
                /// @note Only read, for how her idles hold a book: the mesh's own transform on her left hand.
                if (RE::BSModelDB::Demand(kHeld, held, RE::BSModelDB::DBTraits::ArgsType{}) == RE::BSResource::ErrorCode::kNone && held)
                    if (const RE::NiAVObject* node = Node(held.get(), "BookAnimObject")) m_grip = UpTo(node, held.get()), m_gripRead = true;

                RE::NiObject* made = file->Clone();
                m_model.reset(made ? made->AsNode() : nullptr);
                if (!m_model) return "the book did not clone";
                m_hinge = RE::NiPointer<RE::NiAVObject>(Node(m_model.get(), "Book TurnPage1"));
                m_edge  = RE::NiPointer<RE::NiAVObject>(Node(m_model.get(), "Book TurnPage10"));
                if (!m_hinge || !m_edge) return "the book has no page bones";

                std::memset(m_holder, 0, sizeof(m_holder));
                *reinterpret_cast<std::uintptr_t*>(m_holder) = RE::VTABLE_SimpleAnimationGraphManagerHolder[0].address();
                m_made = true;
                /// @brief AE 0x14054e590: reads the model's BGED extra data and starts the task that loads its behavior project.
                using Load = bool(RE::SimpleAnimationGraphManagerHolder*, const char*, RE::NiAVObject*, std::uint32_t);
                static REL::Relocation<Load> load{ REL::ID(32966) };
                if (!load(Holder(), nullptr, m_model.get(), 0)) return "the book names no behavior project";

                m_hand = RE::NiPointer<RE::NiNode>(&hand);
                Place();
                hand.AttachChild(m_model.get(), true);
                return {};
            }

            /// @brief Whether its graph is there: the project loads on the game's own threads, some frames after Make.
            bool Ready()
            {
                if (m_ready || !m_made) return m_ready;
                RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
                m_ready = Holder()->GetAnimationGraphManager(manager) && manager && !manager->graphs.empty();
                return m_ready;
            }

            bool Send(const char* event) { return m_made && Holder()->NotifyAnimationGraph(RE::BSFixedString(event)); }

            /// @brief Advances its graph by `dt` and lays its page's hinge where her idle's page has it.
            void Advance(float dt)
            {
                if (!m_made) return;
                /// @brief IAnimationGraphManagerHolder::UpdateAnimationGraphManager(float), AE 0x14054c130.
                using Update = bool(RE::IAnimationGraphManagerHolder*, float);
                static REL::Relocation<Update> update{ REL::ID(32898) };
                update(Holder(), dt);
                Place();
            }

            bool         InHand() const { return m_hand && m_model && m_model->parent; }
            bool         GripRead() const { return m_gripRead; }
            RE::NiPoint3 Edge() const { return m_edge->world.translate; }
            /// @brief The page's edge from its hinge, in the book's own space: it swings over as the page turns.
            RE::NiPoint3 Page() const { return UpTo(m_edge.get(), m_model.get()).translate - UpTo(m_hinge.get(), m_model.get()).translate; }

            void Drop()
            {
                if (m_model && m_model->parent) m_model->parent->DetachChild(m_model.get());
                if (m_made) {
                    /// @note A virtual call to the game's destructor: it waits for a load still under way.
                    static_cast<RE::IAnimationGraphManagerHolder*>(Holder())->~IAnimationGraphManagerHolder();
                    m_made = m_ready = false;
                }
                m_hinge.reset(), m_edge.reset(), m_model.reset(), m_hand.reset();
            }

        private:
            RE::SimpleAnimationGraphManagerHolder* Holder() { return reinterpret_cast<RE::SimpleAnimationGraphManagerHolder*>(m_holder); }

            void Place()
            {
                /// @note `m_model`'s own local is what is being set, so the hinge is taken below it.
                m_model->local            = RE::NiTransform{};
                const RE::NiPoint3 hinge  = UpTo(m_hinge.get(), m_model.get()).translate;
                m_model->local            = m_grip;
                m_model->local.translate  = m_grip * (-hinge);
            }

            /// @note Raw storage under the game's vtable: CommonLib declares the class but has no constructor for it.
            alignas(8) std::byte          m_holder[sizeof(RE::SimpleAnimationGraphManagerHolder)]{};
            bool                          m_made = false, m_ready = false, m_gripRead = false;
            RE::NiTransform               m_grip;
            RE::NiPointer<RE::NiNode>     m_model, m_hand;
            RE::NiPointer<RE::NiAVObject> m_hinge, m_edge;
        };

        /// @brief One hand of hers as her hand IK data has it.
        struct Reach {
            const ::hkbCharacter* character = nullptr;
            int                   hand      = -1;
            RE::NiPoint3          palm;   ///< in the wrist bone's space
        };

        /// @brief Her active graph's character and her right hand in it; `hand` is -1 when her data has none.
        Reach RightHand(RE::PlayerCharacter& player)
        {
            Reach                                            out;
            RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
            if (!player.GetAnimationGraphManager(manager) || !manager || manager->graphs.empty()) return out;
            const std::uint32_t active = manager->GetRuntimeData().activeGraph;
            if (active >= manager->graphs.size() || !manager->graphs[active]) return out;
            out.character = reinterpret_cast<const ::hkbCharacter*>(&manager->graphs[active]->characterInstance);

            const ::hkbCharacterSetup*   setup    = out.character->m_setup.val();
            const ::hkbCharacterData*    data     = setup ? setup->m_data.val() : nullptr;
            const ::hkbHandIkDriverInfo* info     = data ? data->m_handIkDriverInfo.val() : nullptr;
            const ::hkaSkeleton*         skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
            if (!info || !skeleton) return out;
            for (int i = 0; i < info->m_hands.getSize() && i < handik::kMaxHands; ++i) {
                const auto& h    = info->m_hands[i];
                const char* name = h.m_wristIndex >= 0 && h.m_wristIndex < skeleton->m_bones.getSize() ? skeleton->m_bones[h.m_wristIndex].m_name.cString() : nullptr;
                if (!name || !std::string_view(name).contains("R Hand")) continue;
                const __m128& o = h.m_handOffsetLS.getQuad();
                out.hand        = i;
                out.palm        = { o.m128_f32[0], o.m128_f32[1], o.m128_f32[2] };
                break;
            }
            return out;
        }

        /// @brief One try, from the key to a few seconds after the menu closed. Main thread only.
        class Try {
        public:
            static Try& Get()
            {
                static Try s;
                return s;
            }

            bool Open() const { return m_open; }

            void Begin()
            {
                auto* player = RE::PlayerCharacter::GetSingleton();
                auto* ui     = RE::UI::GetSingleton();
                if (!player || !ui) return;
                End();
                m_open = true;
                Reset();
                m_wasAt    = player->GetPosition();
                m_wasYaw   = player->GetAngleZ();
                m_paused   = false;
                m_reach    = RightHand(*player);
                m_listening = player->AddAnimationGraphEventSink(&m_sink);
                LOG_INFO("paused reading: starts at ({:.1f}, {:.1f}, {:.1f}); listening to her graph: {}; right hand in her hand IK data: {}", m_wasAt.x,
                         m_wasAt.y, m_wasAt.z, m_listening ? "yes" : "NO", m_reach.hand >= 0 ? std::to_string(m_reach.hand) : std::string("NONE"));

                RE::NiAVObject* body = player->GetCurrent3D();
                RE::NiAVObject* left = Node(body, "NPC L Hand [LHnd]");
                std::string     why  = left && left->AsNode() ? m_book.Make(*left->AsNode()) : std::string("she has no left hand node");
                if (!why.empty()) {
                    LOG_WARN("paused reading: no book of ours ({}): her own idle's book stays, and only her half is tried", why);
                    m_book.Drop();
                } else {
                    LOG_INFO("paused reading: the book is in her left hand{}", m_book.GripRead() ? "" : ", at the hand's own origin (her idle's book did not load)");
                }
                m_lastWrist = Wrist(body);
            }

            /// @brief The menu's frame: everything that moves while the game stands still moves from here.
            void Frame(float realDelta)
            {
                auto* player = RE::PlayerCharacter::GetSingleton();
                auto* ui     = RE::UI::GetSingleton();
                if (!m_open || !player || !ui) return;
                RE::NiAVObject* body = player->GetCurrent3D();
                if (!body) return Close();

                const float dt = std::clamp(realDelta, 0.0f, kLongestStep);
                m_at += dt;
                m_paused = m_paused || ui->GameIsPaused();
                m_unpausedFrames += ui->GameIsPaused() ? 0 : 1;
                if (m_at < kControlEnd) {
                    ++m_controlFrames;
                    m_controlTravel += Travel(body);
                    return;
                }
                Script(*player);

                const bool reaching = m_at >= kReachAt && m_at < kReachEnd && m_leaveAt < 0.0f && m_book.InHand() && m_reach.hand >= 0;
                if (reaching) {
                    const RE::NiPoint3 to = m_book.Edge();
                    handik::Submit(m_reach.character, m_reach.hand, { { to.x, to.y, to.z }, 1.0f, 0.4f, 0.4f }, dt);
                }

                float      probe  = 0.0f;
                const bool probed = GetGraphFloat(player, kProbe, probe) && SetGraphFloat(player, kProbe, kProbeValue);
                player->UpdateAnimation(dt);
                if (probed) {
                    float after = kProbeValue;
                    ++m_probes;
                    if (GetGraphFloat(player, kProbe, after) && after != kProbeValue) ++m_probesAnswered;
                    else SetGraphFloat(player, kProbe, probe);
                }
                ++m_frames;
                m_advanced += dt;
                if (m_reach.character && platform::game::WantsFootIk(m_reach.character)) ++m_footIkFrames;

                Book_(dt);
                RE::NiUpdateData update;
                body->Update(update);
                m_travel += Travel(body);
                if (m_book.InHand()) {
                    const float off = Distance(Palm(body), m_book.Edge());
                    if (m_at < kReachAt) m_offBefore = off;
                    else if (reaching && m_at >= kReachAt + kReachSettle) m_offWorst = (std::max)(m_offWorst, off), m_offSum += off, ++m_offCount;
                }
            }

            /// @brief Ends the reading early: she leaves the idle as at the script's end.
            void Leave()
            {
                if (m_leaveAt >= 0.0f) return;
                auto* player = RE::PlayerCharacter::GetSingleton();
                m_leaveAt    = m_at;
                const bool taken = player && player->NotifyAnimationGraph("IdleStop");
                LOG_INFO("paused reading: {:.2f} s: IdleStop, {}", m_at, taken ? "taken" : "NOT taken");
            }

            /// @brief The menu is gone (closed by us, or by a load): drops the book, and leaves the rest to After.
            void End()
            {
                if (!m_open) return;
                m_open       = false;
                auto* player = RE::PlayerCharacter::GetSingleton();
                if (m_listening && player) player->RemoveAnimationGraphEventSink(&m_sink);
                m_listening = false;
                m_book.Drop();
                if (!player) return;
                m_closedAt   = player->GetPosition();
                m_after      = 0.0f;
                m_watching   = true;
                m_afterFrames = 0;
                m_afterTravel = 0.0f;
            }

            /// @brief The game's frames after the menu closed: whether the game goes on, and where she is.
            void After(float dt)
            {
                if (!m_watching) return;
                auto* player = RE::PlayerCharacter::GetSingleton();
                auto* ui     = RE::UI::GetSingleton();
                if (!player || !ui || !player->GetCurrent3D()) return;
                m_after += std::clamp(dt, 0.0f, kLongestStep);
                if (m_afterFrames++ == 0) m_lastWrist = Wrist(player->GetCurrent3D());
                else m_afterTravel += Travel(player->GetCurrent3D());
                if (!m_landed && m_after >= 0.25f) m_landed = true, m_landedAt = player->GetPosition();
                if (m_after < 2.0f) return;
                m_watching = false;
                Verdict(*player, ui->GameIsPaused());
            }

        private:
            struct Heard {
                std::string tag, payload;
                float       at = 0.0f;
            };

            /// @brief Her graph's events while the menu is up.
            /// @note  They come inside UpdateAnimation, on the menu's own frame: nothing else advances her then.
            class Sink final : public RE::BSTEventSink<RE::BSAnimationGraphEvent> {
            public:
                RE::BSEventNotifyControl ProcessEvent(const RE::BSAnimationGraphEvent* event, RE::BSTEventSource<RE::BSAnimationGraphEvent>*) override
                {
                    if (event) Try::Get().Hear(event->tag.c_str(), event->payload.c_str());
                    return RE::BSEventNotifyControl::kContinue;
                }
            };

            void Hear(const char* tag, const char* payload)
            {
                Heard h{ tag ? tag : "", payload ? payload : "", m_at };
                ++m_events;
                /// @note The clip's annotation 'SoundPlay.NPCHumanBookPageTurn', in either of the two shapes it may come in.
                if (h.payload.contains("BookPageTurn") || h.tag.contains("BookPageTurn")) ++m_pageDue, m_pages.push_back(m_at);
                if (h.tag == "AnimObjectUnequip") m_idleLeft = true;
                if (m_heard.size() < 60) m_heard.push_back(std::move(h));
            }

            void Script(RE::PlayerCharacter& player)
            {
                const auto send = [&](const char* event) {
                    const bool taken = player.NotifyAnimationGraph(event);
                    LOG_INFO("paused reading: {:.2f} s: {}, {}", m_at, event, taken ? "taken" : "NOT taken");
                    return taken;
                };
                if (m_step == 0 && m_leaveAt < 0.0f) {
                    m_readTaken = send("IdleBook_Read");
                    m_step      = 1;
                }
                if (m_step == 1 && m_at >= kPageAt && m_leaveAt < 0.0f) send("IdleBook_OnePage"), m_step = 2;
                /// @note What the reading state itself sends when it is time for the next page (mt_behavior's IdleBookBehavior).
                if (m_step == 2 && m_at >= kPageAgain && m_leaveAt < 0.0f) {
                    if (m_pages.empty() || m_pages.back() < kPageAt) send("00NextClip");
                    m_step = 3;
                }
                if (m_at >= kStopAt) Leave();
                if (m_leaveAt >= 0.0f && m_at >= m_leaveAt + kLeaveTime) Close();
            }

            /// @brief The book's half of a frame.
            void Book_(float dt)
            {
                if (!m_book.InHand()) return;
                if (!m_bookReady && m_book.Ready()) {
                    m_bookReady = true;
                    LOG_INFO("paused reading: {:.2f} s: the book's own graph is there; Open, {}", m_at, m_book.Send("Open") ? "taken" : "NOT taken");
                }
                if (m_bookReady && m_pageDue > 0) {
                    m_pageDue    = 0;
                    const bool taken = m_book.Send("PageForward");
                    if (taken) m_pageFrom = m_book.Page(), m_pageFollows = true;
                    LOG_INFO("paused reading: {:.2f} s: her page event reached the book; PageForward, {}", m_at, taken ? "taken" : "NOT taken");
                }
                m_book.Advance(dt);
                if (m_pageFollows) m_pageSwing = (std::max)(m_pageSwing, Distance(m_book.Page(), m_pageFrom));
                HideHers();
            }

            /// @brief Her idle brings a stiff book and a page of its own: out of sight while ours is there.
            void HideHers()
            {
                auto*           player = RE::PlayerCharacter::GetSingleton();
                RE::NiAVObject* body   = player ? player->GetCurrent3D() : nullptr;
                for (const auto& [parent, name] : { std::pair{ "NPC L Hand [LHnd]", "BookAnimObjectRoot" }, std::pair{ "NPC L MagicNode [LMag]", "Page" } })
                    if (RE::NiAVObject* o = Node(Node(body, parent), name)) o->SetAppCulled(true), m_hidHers = true;
            }

            void Close()
            {
                if (auto* queue = RE::UIMessageQueue::GetSingleton()) queue->AddMessage(kMenu, RE::UI_MESSAGE_TYPE::kHide, nullptr);
            }

            /// @brief Her right wrist in her own space, so that moving her doesn't count.
            static RE::NiPoint3 Wrist(RE::NiAVObject* body)
            {
                const RE::NiAVObject* wrist = Node(body, "NPC R Hand [RHnd]");
                return wrist ? body->world.Invert() * wrist->world.translate : RE::NiPoint3{};
            }

            RE::NiPoint3 Palm(RE::NiAVObject* body) const
            {
                const RE::NiAVObject* wrist = Node(body, "NPC R Hand [RHnd]");
                return wrist ? wrist->world * m_reach.palm : RE::NiPoint3{};
            }

            float Travel(RE::NiAVObject* body)
            {
                const RE::NiPoint3 now  = Wrist(body);
                const float        step = Distance(now, m_lastWrist);
                m_lastWrist             = now;
                return step;
            }

            void Reset()
            {
                m_at = m_advanced = m_controlTravel = m_travel = m_offSum = m_offWorst = m_pageSwing = 0.0f;
                m_offBefore = m_leaveAt = -1.0f;
                m_frames = m_controlFrames = m_unpausedFrames = m_footIkFrames = m_probes = m_probesAnswered = m_offCount = 0;
                m_events = m_pageDue = m_step = 0;
                m_readTaken = m_bookReady = m_pageFollows = m_idleLeft = m_hidHers = m_watching = m_landed = false;
                m_heard.clear(), m_pages.clear();
            }

            void Verdict(RE::PlayerCharacter& player, bool paused) const
            {
                std::string heard;
                for (const Heard& h : m_heard) heard += std::format("{}{:.2f} {}{}{}", heard.empty() ? "" : ", ", h.at, h.tag, h.payload.empty() ? "" : ".", h.payload);
                LOG_INFO("paused reading: {} events of hers: {}", m_events, heard.empty() ? "none" : heard);

                const auto yes  = [](bool b) { return b ? "YES" : "NO"; };
                const bool held = m_controlFrames > 0 && m_controlTravel < kStill;
                LOG_INFO("paused reading: verdict 1, her graph advanced under the pause: {} ({} frames, {:.1f} s; her right wrist moved {:.1f} units, and {:.2f} in the "
                         "{} frames before we advanced her{}; the game was paused: {}, {} frames not; IdleBook_Read taken: {})",
                         yes(m_paused && held && m_travel > 1.0f), m_frames, m_advanced, m_travel, m_controlTravel, m_controlFrames,
                         held ? "" : ", so something else moves her too", yes(m_paused), m_unpausedFrames, yes(m_readTaken));
                std::string pages;
                for (const float p : m_pages) pages += std::format("{}{:.2f}", pages.empty() ? "" : ", ", p);
                LOG_INFO("paused reading: verdict 2, her page event arrived and the book followed: {} (page events at {}; the book's graph: {}; its page swung {:.1f} units; "
                         "her own idle's book was there: {})",
                         yes(m_pageFollows && m_pageSwing > 5.0f), pages.empty() ? "none" : pages, yes(m_bookReady), m_pageSwing, yes(m_hidHers));
                if (m_offCount > 0)
                    LOG_INFO("paused reading: verdict 3, her right hand followed the page's edge: {} (palm to edge {:.1f} units before, {:.1f} on average and {:.1f} at worst "
                             "while led; the game asked for foot IK in {} of {} frames)",
                             yes(m_offSum / static_cast<float>(m_offCount) < kOnIt), m_offBefore, m_offSum / static_cast<float>(m_offCount), m_offWorst, m_footIkFrames, m_frames);
                else
                    LOG_INFO("paused reading: verdict 3, her right hand followed the page's edge: NOT TRIED (ended early, no book, or no hand IK data)");
                LOG_INFO("paused reading: verdict 4, our own modifiers ran in her graph: {} ({} of {} updates)",
                         m_probes ? yes(m_probesAnswered == m_probes) : "NOT KNOWN: no world sensor in her graph", m_probesAnswered, m_probes);
                /// @note The first quarter second alone: later she may be walking because the player walks her.
                const float jump = Distance(m_landedAt, m_closedAt);
                LOG_INFO("paused reading: verdict 5, the game went on cleanly: {} (paused now: {}; moved {:.1f} units while paused, {:.1f} in the first 0.25 s after; turned {:.1f} "
                         "degrees since the start; her idle ended: {}; her wrist moved {:.1f} units in the {} frames after)",
                         yes(!paused && Distance(m_closedAt, m_wasAt) < 1.0f && jump < 30.0f && m_afterTravel > kStill), yes(paused), Distance(m_closedAt, m_wasAt), jump,
                         (player.GetAngleZ() - m_wasYaw) * 57.29578f, m_idleLeft ? "YES" : "not seen", m_afterTravel, m_afterFrames);
            }

            Sink               m_sink;
            Book               m_book;
            Reach              m_reach;
            bool               m_open = false, m_listening = false, m_watching = false, m_landed = false, m_paused = false;
            bool               m_readTaken = false, m_bookReady = false, m_pageFollows = false, m_idleLeft = false, m_hidHers = false;
            float              m_at = 0.0f, m_advanced = 0.0f, m_leaveAt = -1.0f, m_after = 0.0f, m_wasYaw = 0.0f;
            float              m_controlTravel = 0.0f, m_travel = 0.0f, m_afterTravel = 0.0f;
            float              m_offBefore = -1.0f, m_offSum = 0.0f, m_offWorst = 0.0f, m_pageSwing = 0.0f;
            int                m_frames = 0, m_controlFrames = 0, m_unpausedFrames = 0, m_footIkFrames = 0, m_probes = 0, m_probesAnswered = 0, m_offCount = 0;
            int                m_events = 0, m_pageDue = 0, m_step = 0, m_afterFrames = 0;
            RE::NiPoint3       m_wasAt, m_closedAt, m_landedAt, m_lastWrist, m_pageFrom;
            std::vector<Heard> m_heard;
            std::vector<float> m_pages;
        };

        /// @brief The menu: no movie, nothing drawn. It pauses the game and hands its frames to the try.
        class PausedReadingMenu final : public RE::IMenu {
        public:
            PausedReadingMenu()
            {
                menuFlags.set(Flag::kPausesGame, Flag::kRequiresUpdate, Flag::kDisablePauseMenu);
                inputContext = Context::kMenuMode;
            }
            ~PausedReadingMenu() override { Try::Get().End(); }

            static RE::IMenu* Create() { return new PausedReadingMenu(); }

            RE::UI_MESSAGE_RESULTS ProcessMessage(RE::UIMessage& message) override
            {
                switch (message.type.get()) {
                case RE::UI_MESSAGE_TYPE::kShow:
                    Try::Get().Begin();
                    return RE::UI_MESSAGE_RESULTS::kHandled;
                case RE::UI_MESSAGE_TYPE::kUpdate:
                    if (const auto* timer = RE::BSTimer::GetSingleton()) Try::Get().Frame(timer->realTimeDelta);
                    return RE::UI_MESSAGE_RESULTS::kPassOn;
                case RE::UI_MESSAGE_TYPE::kHide:
                case RE::UI_MESSAGE_TYPE::kForceHide:
                    Try::Get().End();
                    return RE::UI_MESSAGE_RESULTS::kHandled;
                default:
                    return RE::UI_MESSAGE_RESULTS::kPassOn;
                }
            }
            void AdvanceMovie(float, std::uint32_t) override {}
            void PostDisplay() override {}
            void RefreshPlatform() override {}
        };

        /// @return Why the try can't start now, or null.
        const char* Refusal(RE::PlayerCharacter& player)
        {
            const auto* camera = RE::PlayerCamera::GetSingleton();
            if (!player.Is3DLoaded()) return "she is not in the world";
            if (!camera || camera->IsInFirstPerson()) return "go to third person first";
            const auto* state = player.AsActorState();
            if (state->IsWeaponDrawn()) return "put the weapon away first";
            if (state->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal) return "stand up first";
            if (player.IsInMidair() || player.IsInCombat() || player.IsOnMount() || player.IsSneaking()) return "stand still on the ground, out of combat, first";
            return nullptr;
        }

        bool g_ready = false;

        /// @brief After each input dispatch, paused or not: the key, and the frames after a try.
        void Tick()
        {
            if (!g_ready) return;
            Try& t = Try::Get();
            if (t.Open()) {
                if (std::ranges::any_of(kStop, [](masher::Key key) { return masher::Pressed(key); })) t.Leave();
                return;
            }
            if (const auto* timer = RE::BSTimer::GetSingleton()) t.After(timer->realTimeDelta);
            if (!masher::Pressed(kStart) || !masher::GameplayOwnsInput()) return;
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* queue  = RE::UIMessageQueue::GetSingleton();
            auto* ui     = RE::UI::GetSingleton();
            if (!player || !queue || !ui || ui->GameIsPaused()) return;
            if (const char* why = Refusal(*player)) {
                LOG_INFO("paused reading: K, but not now: {}", why);
                Tell(std::format("Paused reading: {}", why).c_str());
                return;
            }
            queue->AddMessage(kMenu, RE::UI_MESSAGE_TYPE::kShow, nullptr);
        }

        void Register()
        {
            if (!core::debug::On(kEntry)) return;
            auto* ui = RE::UI::GetSingleton();
            if (!REL::Module::IsAE() || !ui) {
                LOG_WARN("paused reading: AE only, so it stays off");
                return;
            }
            ui->Register(kMenu, &PausedReadingMenu::Create);
            g_ready = true;
            LOG_INFO("paused reading: on. K, standing with nothing drawn in third person, starts it");
        }

        [[maybe_unused]] const bool s_registered = platform::startup::OnDataLoaded(&Register, "paused reading");
        [[maybe_unused]] const bool s_dispatch   = core::ui::AfterInputDispatch(&Tick, "Paused reading", kEntry);

    }  // namespace

}  // namespace CB::feature::books
