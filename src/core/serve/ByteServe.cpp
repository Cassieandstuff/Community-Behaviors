#include "PCH.h"

#include "core/serve/ByteServe.h"
#include "core/bootstrap/CompileGate.h"   // CB::EnsureCompiledAndArmed — backstop trigger for the lazy compile
#include "core/resolve/Resolver.h"
#include "core/discover/ServeKey.h"

#include <platform/classes/ClassRegistry.h>
#include <platform/game/Resource.h>
#include <platform/hooks/Override.h>
#include <hky/codec/resource/PathKey.h>
#include <hky/codec/serialization/packfile/PackFileTypes.h>
#include <hky/disk/Disk.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// ByteServe — the unified byte-substitution serve layer (replaces the `.br` project rename).
//
// Every typed-hkx asset (behavior PROJECT, hkbCharacterData, hkbBehaviorGraph, skeleton, ...) loads
// through BSResourceAssetLoader::Func3 (0x140bc4d30), which identifies the asset by its CANONICAL
// PATH and resolves+reads it in one inner call: FUN_140ba88b0 (0x140ba88b0), reached ONLY from Func3
// (verified — so this seam is typed-hkx-only; textures/meshes use other loaders). We detour that
// resolver and, for the assets BR owns, SWAP the path to BR's compiled bytes in the consolidated
// cache "Data\Meshes\community_behaviors_cache\<vanilla path>" — WITHOUT changing the caller's descriptor. The
// loaded asset keeps its VANILLA identity, so the per-project BSSpeedSamplerDBManager key resolves
// (no ice-skating, BR-1) and the AnimationClipData table keys on the stock entry (no `.br` alias).
//
// Confirmed by an instrumentation pass (the log): project/character/behavior all funnel through here
// as "Actors\Character\...\X.hkx" (Meshes-relative, original case), each resolved twice — first
// ".hkt" then ".hkx"; we act on the ".hkx" attempt. Char/behaviors are served from the cache the
// warm-up materialized (gated on RedirectReady so the files exist); the PROJECT is synthesized
// on-demand by Resolver::ProjectRedirect (which also performs the readiness WAIT that keeps an early
// actor from getting un-merged behaviors) and returns its swap path.

namespace CB::core::serve {

    namespace {

        using ResolveNext = CB::platform::hooks::Override<&CB::platform::game::BSResourceAssetLoader_ResolveTypedHkx>::Next;
        Resolver*  s_resolver = nullptr;

        std::atomic<int> s_logBudget{ 80 };   // cap the "serving" spam in NPC-dense cells

        /// @brief Park this open until the warm-up has exited (no time limit; the arm thread exits on every path).
        /// @note  Logs the first waiting thread's id: a wait on the main thread stops the window until the warm-up ends.
        void WaitForWarmUp(const char* a_raw, const char* a_why)
        {
            static std::atomic<bool> logged{ false };
            if (!logged.exchange(true))
                LOG_INFO("[byteserve] '{}' waits for the warm-up ({}) on thread {}.", a_raw, a_why, ::GetCurrentThreadId());
            const auto t0 = std::chrono::steady_clock::now();
            CB::EnsureCompiledAndArmed();
            CB::WaitForCompile();
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (secs >= 1.0) LOG_INFO("[byteserve] '{}' waited {:.1f} s for the warm-up.", a_raw, secs);
        }

        /// @return the class names of the packfile `bytes` (its __classnames__ section); nullopt when it is not one.
        std::optional<std::vector<std::string>> PackfileClassNames(std::vector<std::uint8_t> bytes)
        {
            try {
                if (bytes.size() < 0x40) return std::nullopt;
                hky::codec::BinaryReaderEx br(false, true, std::move(bytes));
                br.StepIn(0x11);
                br.BigEndian = br.ReadByte() == 0x0;
                br.StepOut();
                hky::codec::HKXHeader header;
                header.Read(br);
                br.SetPosition(header.SectionOffset == -1 ? 0x40 : static_cast<std::size_t>(header.SectionOffset) + 0x40);
                hky::codec::HKXSection section;
                section.Read(br, header.ContentsVersionString);
                std::vector<std::string> names;
                for (auto& [offset, name] : section.ReadClassnames(header.Endian == 0, header.PointerSize == 8).OffsetClassNamesMap)
                    names.push_back(std::move(name));
                return names;
            } catch (const std::exception&) {
                return std::nullopt;
            }
        }

        /// @brief Why the cached unit for `serveKey` must not be served: the classes it holds that the engine cannot load
        ///        as CB writes them (ClassRegistry's Refusal), "<class> (<why>)" joined; empty when it may be served.
        /// @note  Asked at every open, not once: the answer changes when RegisterAll runs at kDataLoaded, after the warm-up
        ///        may already have compiled the unit (2026-12-19: 0_master compiled at 20:48:15, CBPath refused at
        ///        20:48:18, then served to every human, who A-posed). A unit's class names are read once (the cache is
        ///        immutable while serving); an unreadable file is served as before.
        std::string RefusedClasses(const std::string& serveKey)
        {
            static std::mutex                                                                     lock;
            static std::unordered_map<std::string, std::shared_ptr<const std::vector<std::string>>> classNames;
            std::shared_ptr<const std::vector<std::string>> names;
            {
                std::scoped_lock guard(lock);
                if (const auto it = classNames.find(serveKey); it != classNames.end()) names = it->second;
            }
            /// @note Read outside the lock, so one unit's first open never holds up another's; two threads opening the
            ///       same unit first both read it, and the first to finish is kept.
            if (!names) {
                const std::filesystem::path file =
                    std::filesystem::current_path() / "Data" / CB::core::discover::CacheDiskRel(serveKey);
                std::optional<std::vector<std::uint8_t>> bytes = hky::disk::ReadBytes(file);
                std::optional<std::vector<std::string>>  read  = bytes ? PackfileClassNames(std::move(*bytes)) : std::nullopt;
                if (!read) {
                    LOG_WARN("[byteserve] cannot read the classes '{}' holds ({}) - served unchecked.", file.string(),
                             bytes ? "not a packfile" : "unreadable");
                    read.emplace();
                }
                std::scoped_lock guard(lock);
                names = classNames.try_emplace(serveKey, std::make_shared<const std::vector<std::string>>(std::move(*read)))
                            .first->second;
            }
            std::string refused;
            for (const std::string& name : *names) {
                const std::string why = CB::platform::classes::Refusal(name);
                if (why.empty()) continue;
                if (!refused.empty()) refused += "; ";
                refused += name + " (" + why + ")";
            }
            return refused;
        }

        /// @brief Log, once per unit, that it is not served.
        void LogRefused(const std::string& serveKey, const std::string& refused)
        {
            static std::mutex                      lock;
            static std::unordered_set<std::string> logged;
            std::scoped_lock                       guard(lock);
            if (logged.insert(serveKey).second)
                LOG_ERROR("[byteserve] not serving '{}': it holds {} - the engine would crash on it or refuse it, so the "
                          "vanilla unit loads instead.", serveKey, refused);
        }

        // SEH-guarded bounded C-string copy (POD-only; a bad pointer degrades to "" instead of AV).
        bool SehCopy(const char* a_p, char* a_out, std::size_t a_cap) {
            __try {
                std::size_t n = 0;
                while (n + 1 < a_cap && a_p[n] != '\0') { a_out[n] = a_p[n]; ++n; }
                a_out[n] = '\0';
                return n > 0;
            } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        std::int64_t OnResolve(ResolveNext next, const char* a_path, void* a_entry, std::uint64_t a_flag, void* a_ctx) {
            // Ready() gate: Init runs on a background thread, so until it completes the resolver's state
            // (m_sources/m_skeletonServe/…) is still being written — read nothing, pass the open through
            // to vanilla. Safe: nothing BR owns loads this early in startup, and Init finishes before it
            // would. Lock-free acquire; once ready, the resolver is immutable for the process lifetime.
            if (s_resolver && s_resolver->Ready() && a_path) {
                // Sized well above any real Meshes-relative typed-hkx path (deep authored/VFS trees can
                // exceed the old 300): a truncated copy would clip the ".hkx" suffix, fail the ".hkx" test, and
                // silently pass a legitimately-owned graph through to vanilla with no swap.
                char raw[1024];
                if (SehCopy(a_path, raw, sizeof raw)) {
                    const std::size_t rn = std::char_traits<char>::length(raw);
                    if (hky::codec::resource::HasExt(std::string_view(raw, rn), ".hkx")) {
                        // Serve key is meshes-prefixed; the resolver path is Meshes-relative.
                        const std::string serveKey = "meshes/" + CB::core::discover::NormalizeKey(raw);

                        // (1) Owned character / behavior graph — swap to the cache the warm-up wrote.
                        //     Gate on RedirectReady so we never point at a not-yet-materialized file.
                        if (s_resolver->Owns(serveKey)) {
                            /// @note An owned graph is never served half-compiled, nor before the native animations
                            ///       its actor root may bind are written: RedirectReady arms before those, so a root
                            ///       holding any waits for the whole warm-up.
                            if (!s_resolver->RedirectReady())
                                WaitForWarmUp(raw, "graphs");
                            else if (!CB::WarmUpFinished() &&
                                     s_resolver->CompilesAnimationsUnder(CB::core::discover::FolderRootOf(serveKey)))
                                WaitForWarmUp(raw, "native animations");
                            // Owns() is membership only — a graph that FAILED to compile is still owned
                            // but has no cache file. Redirecting to a missing file abandons the vanilla
                            // open with no fallback (→ A-pose/CTD), so require the file to exist before
                            // swapping; otherwise fall through to vanilla (safe degradation).
                            /// @note Nor is a unit holding a class the engine cannot load (ClassRegistry.h
                            ///       RegisterAll): vanilla's loads instead of an A-pose or a crash.
                            if (s_resolver->RedirectReady() && s_resolver->HasCacheFile(serveKey)) {
                                if (const std::string refused = RefusedClasses(serveKey); !refused.empty()) {
                                    LogRefused(serveKey, refused);
                                    return next(a_path, a_entry, a_flag, a_ctx);
                                }
                                thread_local std::string swap;
                                swap = CB::core::discover::CacheSwapPath(serveKey);
                                if (s_logBudget.fetch_sub(1) > 0)
                                    LOG_INFO("[byteserve] serving '{}' -> '{}'.", raw, swap);
                                return next(swap.c_str(), a_entry, a_flag, a_ctx);
                            }
                            // not ready yet (pre-warm-up load), or owned-but-uncompiled (no cache file)
                            // → fall through to vanilla, safe.
                        }
                        // (2) Owned PROJECT — waits for the warm-up here, then ProjectRedirect synthesizes BR's
                        //     project into community_behaviors_cache\, and returns the swap path ("" if not ours).
                        else {
                            /// @note The project of a tree CB owns waits like its graphs; the project sits AT its folder
                            ///       root (e.g. meshes/actors/character/defaultmale.hkx).
                            if (!CB::WarmUpFinished() && s_resolver->RedirectsProject(raw)) {
                                const std::size_t slash = serveKey.find_last_of('/');
                                if (!s_resolver->RedirectReady())
                                    WaitForWarmUp(raw, "graphs");
                                else if (s_resolver->CompilesAnimationsUnder(serveKey.substr(0, slash)))
                                    WaitForWarmUp(raw, "native animations");
                            }
                            thread_local std::string pswap;
                            pswap = s_resolver->ProjectRedirect(raw);
                            if (!pswap.empty()) {
                                if (s_logBudget.fetch_sub(1) > 0)
                                    LOG_INFO("[byteserve] serving project '{}' -> '{}'.", raw, pswap);
                                return next(pswap.c_str(), a_entry, a_flag, a_ctx);
                            }
                        }
                    }
                }
            }
            return next(a_path, a_entry, a_flag, a_ctx);
        }

    }  // namespace

    void SetResolver(Resolver* a_resolver) { s_resolver = a_resolver; }

    void Install() {
        CB::platform::hooks::Override<&CB::platform::game::BSResourceAssetLoader_ResolveTypedHkx>::Subscribe(&OnResolve, CB::platform::hooks::Priority::Normal, "ByteServe");
    }

}  // namespace CB::core::serve
