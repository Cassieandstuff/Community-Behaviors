#include "PCH.h"

#include "platform/relay/BehaviorVariables.h"

#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphStringData.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Utils/hkbSymbolIdMap.h>
#include <Behavior/Behavior/Variables/hkbVariableInfo.h>
#include <Behavior/Behavior/Variables/hkbVariableValueSet.h>

#include <bit>
#include <cstring>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <utility>

namespace CB::platform::relay {

    using hky::relay::Value;

    namespace {

        /// @return the index of variable `name` in `strings`, -1 when it declares none; names compared exactly.
        /// @note  Cached per (string data, interned name): a behavior's string data is its shared template, never edited
        ///        once loaded, and GraphVar's argument is interned, so its pointer is its identity.
        int LocalVariableIndex(const ::hkbBehaviorGraphStringData* strings, const char* name)
        {
            static std::shared_mutex                                                   lock;
            static std::map<std::pair<const void*, const char*>, int>                  cache;
            const std::pair<const void*, const char*>                                  key{ strings, name };
            {
                std::shared_lock guard(lock);
                if (const auto it = cache.find(key); it != cache.end()) return it->second;
            }
            int index = -1;
            for (int i = 0; i < strings->m_variableNames.getSize(); ++i) {
                const char* declared = strings->m_variableNames[i].cString();
                if (declared && std::strcmp(declared, name) == 0) {
                    index = i;
                    break;
                }
            }
            std::unique_lock guard(lock);
            cache.emplace(key, index);
            return index;
        }

    }  // namespace

    bool BehaviorVariables::Read(const char* name, Value& out) const
    {
        if (m_first && m_first->Read(name, out)) return true;
        const ::hkbBehaviorGraph* behavior  = m_context.m_behavior;
        const ::hkbCharacter*     character = m_context.m_character;
        const ::hkbBehaviorGraph* root      = character ? character->m_behaviorGraph.val() : nullptr;
        if (!name || !behavior || !root || !behavior->m_data || !behavior->m_data->m_stringData || !root->m_variableValueSet) return false;
        const int local = LocalVariableIndex(behavior->m_data->m_stringData, name);
        if (local < 0 || local >= behavior->m_data->m_variableInfos.getSize()) return false;
        const int   rootIndex = ::hkbSymbolIdMap::convertInternalId(behavior->m_variableIdMap, root->m_variableIdMap, local);
        const auto& words     = root->m_variableValueSet->m_wordVariableValues;
        if (rootIndex < 0 || rootIndex >= words.getSize()) return false;
        const ::hkInt32 word = words[rootIndex].m_value;
        switch (behavior->m_data->m_variableInfos[local].m_type) {
            case ::hkbVariableInfo::VARIABLE_TYPE_BOOL:  out = Value::Bool(word != 0); return true;
            case ::hkbVariableInfo::VARIABLE_TYPE_INT8:  out = Value::Int(static_cast<::hkInt8>(word)); return true;
            case ::hkbVariableInfo::VARIABLE_TYPE_INT16: out = Value::Int(static_cast<::hkInt16>(word)); return true;
            case ::hkbVariableInfo::VARIABLE_TYPE_INT32: out = Value::Int(word); return true;
            case ::hkbVariableInfo::VARIABLE_TYPE_REAL:  out = Value::Float(std::bit_cast<float>(word)); return true;
            default: return false;   ///< pointer / vector / quaternion: not a word value
        }
    }

}  // namespace CB::platform::relay
