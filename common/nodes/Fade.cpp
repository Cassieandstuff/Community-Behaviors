#include <nodes/Fade.h>
#include <nodes/FadeCurve.h>
#include <nodes/Host.h>

#include <string>

namespace CB::nodes {

    /// @note Bit 2 of m_userData: it has no modify of its own, and is passed over there.
    FadeModifier::FadeModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag)
    {
        m_userData |= 2;
        m_along = 0.0f;
    }

    FadeModifier::FadeModifier(const FadeModifier& other)
    :   hkbModifier(other),
        m_condition(other.m_condition),
        m_riseTime(other.m_riseTime),
        m_fallTime(other.m_fallTime),
        m_most(other.m_most),
        m_weight(0.0f),
        m_along(0.0f)
    {
        m_userData |= 2;
        if (m_condition) m_condition->addReference();
    }

    FadeModifier::~FadeModifier()
    {
        if (m_condition && m_cloneState == CLONE_STATE_CLONE) m_condition->removeReference();
    }

    const ::hkClass* FadeModifier::getClassType() const
    {
        static const ::hkClass* const cls = host::ClassOf(kClassName);
        return cls;
    }

    void FadeModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_NODE_TIMED("FadeModifier::update");
        const bool  in  = !m_condition || m_condition->isTrue(context);
        const float now = FadeStep(m_along, in, m_riseTime, m_fallTime, m_most, timestep);
        if (now == m_weight) return;
        const bool shows = now > 0.0f, showed = m_weight > 0.0f;
        m_weight         = now;
        host::WriteBack(context, *this, "weight", m_weight);
        if (shows != showed)
            host::Say(context, std::string("fade: '") + (m_name.cString() ? m_name.cString() : "") + "' " + (shows ? "comes in" : "is out"));
    }

    bool FadeModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* FadeModifier::cloneNode(::hkbBehaviorGraph&) const { return new FadeModifier(*this); }

}  // namespace CB::nodes
