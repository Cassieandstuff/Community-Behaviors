#include "PCH.h"

#include "core/discover/PlannedBundles.h"

#include "core/discover/BundleManifest.h"

#include <hky/codec/format/LoadOrderText.h>
#include <hky/codec/resource/PathKey.h>
#include <hky/merge/LoadPlan.h>

#include <algorithm>
#include <system_error>
#include <unordered_map>

namespace CB::core::discover {

    std::vector<PlannedBundle> PlannedBundles(const std::filesystem::path& dataDir, const std::filesystem::path& loadOrderIni,
                                              std::vector<std::string>* warnings)
    {
        namespace fs = std::filesystem;
        using hky::codec::resource::HasExt;
        using hky::codec::resource::PathKey;
        const auto warn = [&](std::string w) {
            if (warnings) warnings->push_back(std::move(w));
        };

        std::vector<PlannedBundle>                                found;
        std::unordered_map<std::string, std::vector<std::string>> masters;
        const fs::path                                            root = dataDir / "community_behaviors" / "plugins";
        std::error_code                                           ec;
        if (fs::is_directory(root, ec))
            for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
                if (!HasExt(it->path().filename().string(), ".hky")) continue;
                const std::string stem = PathKey(it->path().stem().string());
                /// @note A bundle that can't be read still counts as present for its dependents, as in the Resolver's scan.
                masters.try_emplace(stem);
                if (stem == "skyrim") {
                    found.push_back({ stem, it->path(), 0, std::nullopt });
                    continue;
                }
                auto reader = BundleReader::Open(it->path());
                if (!reader) {
                    warn("cannot read bundle '" + it->path().string() + "'");
                    continue;
                }
                std::vector<std::string> mfWarn;
                const BundleManifest     mf = BundleManifest::Parse(reader->read("manifest.json"), it->path().stem().string(), mfWarn);
                for (auto& w : mfWarn) warn(std::move(w));
                masters[stem] = mf.masters;
                found.push_back({ stem, it->path(), 0, std::move(reader) });
            }

        const auto order = hky::codec::ReadLoadOrder(loadOrderIni).value_or(hky::codec::LoadOrder{});
        auto       plan  = hky::merge::PlanLoadOrder(masters, order);
        for (auto& w : plan.warnings) warn(std::move(w));

        std::vector<PlannedBundle> out;
        out.reserve(found.size());
        for (PlannedBundle& b : found) {
            if (plan.dropped.count(b.stem)) continue;
            const auto r = plan.rank.find(b.stem);
            b.rank       = r != plan.rank.end() ? r->second : 0;
            out.push_back(std::move(b));
        }
        std::sort(out.begin(), out.end(), [](const PlannedBundle& a, const PlannedBundle& b) { return a.rank != b.rank ? a.rank < b.rank : a.stem < b.stem; });
        return out;
    }

}  // namespace CB::core::discover
