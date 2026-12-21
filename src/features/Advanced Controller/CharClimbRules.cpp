#include "PCH.h"

#include "CharClimbRules.h"

#include <config/Config.h>
#include <hky/codec/resource/PathKey.h>
#include <hky/relay/DynamicClip.h>

#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace CB::feature::controller::climbrules {

    namespace {

        constexpr const char* kRulesDir = "Data/SKSE/Plugins/Community Behaviors/Climbing";

        /// @brief One rule as read: what it names (one of the three), and what it says.
        struct Rule {
            std::string form, editorID, model;   ///< model: its PathKey, without a leading "meshes/"
            Climb       climb = Climb::Default;
            std::string source;
        };

        /// @brief A model path as the engine finds it: case and slashes aside, and without the `meshes/` every model path is under.
        std::string ModelKey(std::string_view path)
        {
            std::string key = hky::codec::resource::PathKey(path);
            constexpr std::string_view kMeshes = "meshes/";
            if (key.starts_with(kMeshes)) key.erase(0, kMeshes.size());
            return key;
        }

        std::vector<Rule> Load()
        {
            std::vector<Rule>             rules;
            const CB::config::JsonBatch batch = CB::config::LoadJson({ { kRulesDir }, { ".json" } });
            for (const auto& e : batch.errors) LOG_WARN("climbing rules: {}: {}", e.source.key, e.message);
            for (const CB::config::JsonDoc& doc : batch.docs) {
                const auto list = doc.json.find("climbing");
                if (list == doc.json.end() || !list->is_array()) {
                    LOG_WARN("climbing rules: {} has no \"climbing\" list", doc.source.key);
                    continue;
                }
                for (const auto& r : *list) {
                    Rule rule;
                    rule.source = doc.source.key;
                    const std::string says = r.value("climb", std::string());
                    rule.climb  = says == "never" ? Climb::Never : says == "always" ? Climb::Always : Climb::Default;
                    rule.form     = r.value("form", std::string());
                    rule.editorID = r.value("editorID", std::string());
                    if (const std::string model = r.value("model", std::string()); !model.empty()) rule.model = ModelKey(model);
                    if (rule.climb == Climb::Default || (rule.form.empty() && rule.editorID.empty() && rule.model.empty())) {
                        LOG_WARN("climbing rules: {}: a rule needs \"climb\" (never or always) and a \"form\", \"editorID\" or \"model\": {}", doc.source.key, r.dump());
                        continue;
                    }
                    rules.push_back(std::move(rule));
                }
            }
            LOG_INFO("climbing rules: {} from {} file(s)", rules.size(), batch.docs.size());
            return rules;
        }

        struct Table {
            std::mutex                              lock;
            bool                                    loaded = false;
            std::vector<Rule>                       rules;
            std::vector<RE::FormID>                 forms;   ///< each rule's base form as resolved (0: a model rule, or none there is)
            std::unordered_map<std::uint32_t, Climb> byRef;
        };
        Table& T()
        {
            static Table t;
            return t;
        }

        /// @brief The base form a rule names, by FormKey or EditorID; 0 for none there is.
        RE::FormID FormOf(const Rule& r)
        {
            RE::TESForm* form = nullptr;
            if (!r.form.empty()) {
                if (const auto key = hky::relay::ParseFormKey(r.form))
                    if (auto* dh = RE::TESDataHandler::GetSingleton()) form = dh->LookupForm(key->id, key->plugin);
            } else if (!r.editorID.empty()) {
                form = RE::TESForm::LookupByEditorID(r.editorID);
            }
            return form ? form->GetFormID() : 0;
        }

        /// @pre The lock is held.
        Climb Judge(Table& t, std::uint32_t ref)
        {
            const auto* object = RE::TESForm::LookupByID<RE::TESObjectREFR>(ref);
            const auto* base   = object ? object->GetBaseObject() : nullptr;
            if (!base) return Climb::Default;
            Climb byForm = Climb::Default, byModel = Climb::Default;
            std::string model;
            if (const auto* m = base->As<RE::TESModel>(); m && m->GetModel()) model = ModelKey(m->GetModel());
            for (std::size_t i = 0; i < t.rules.size(); ++i) {
                const Rule& r = t.rules[i];
                if (!r.model.empty()) {
                    if (r.model == model) byModel = r.climb;
                } else if (t.forms[i] != 0 && t.forms[i] == base->GetFormID()) {
                    byForm = r.climb;
                }
            }
            return byForm != Climb::Default ? byForm : byModel;
        }

    }  // namespace

    Climb Of(std::uint32_t ref)
    {
        if (ref == 0) return Climb::Default;
        Table&           t = T();
        std::scoped_lock held(t.lock);
        if (!t.loaded) {
            t.loaded = true, t.rules = Load();
            t.forms.assign(t.rules.size(), 0);
            for (std::size_t i = 0; i < t.rules.size(); ++i)
                if (t.rules[i].model.empty()) {
                    t.forms[i] = FormOf(t.rules[i]);
                    if (t.forms[i] == 0) LOG_WARN("climbing rules: {}: no form '{}' in this load order", t.rules[i].source, t.rules[i].form.empty() ? t.rules[i].editorID : t.rules[i].form);
                }
        }
        if (t.rules.empty()) return Climb::Default;
        if (const auto it = t.byRef.find(ref); it != t.byRef.end()) return it->second;
        /// @note A town's worth of references: past this many, what is remembered starts again.
        if (t.byRef.size() > 65536) t.byRef.clear();
        return t.byRef[ref] = Judge(t, ref);
    }

}  // namespace CB::feature::controller::climbrules
