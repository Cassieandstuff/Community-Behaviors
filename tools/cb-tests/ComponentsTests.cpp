/// @file
/// @brief Reading other plugins' component messages (<CB-Components.h>, config/components): what's taken, what's refused
///        and with which status, what's written back, and the one order.

#include "TestSupport.h"

#include "../../include/CB-Components.h"
#include <config/components/Components.h>

#include <cstring>
#include <string>
#include <vector>

namespace CB::config::tests {

namespace {

namespace cc = CB::config::components;

CB_Component Variable(const char* name, std::uint32_t type, std::int32_t i)
{
    CB_Component c{};
    c.kind    = CB_COMPONENT_VARIABLE;
    c.project = "actors\\Character";
    c.name    = name;
    c.type    = type;
    c.value.i = i;
    return c;
}

CB_ComponentsMessage Message(const CB_Component* components, std::uint32_t count)
{
    CB_ComponentsMessage m{};
    m.version       = CB_COMPONENTS_VERSION;
    m.size          = sizeof m;
    m.components    = components;
    m.componentSize = sizeof(CB_Component);
    m.count         = count;
    return m;
}

std::uint32_t StatusOf(CB_ComponentsMessage& m, std::vector<cc::Declaration>* out = nullptr)
{
    std::vector<cc::Declaration> local;
    return cc::Read(&m, sizeof m, "Test", false, out ? *out : local).status;
}

void ReadChecks()
{
    CB_Component good[3] = { Variable("bFlag", CB_COMPONENT_BOOL, 1), Variable("iCount", CB_COMPONENT_INT32, -5), {} };
    good[2].kind    = CB_COMPONENT_EVENT;
    good[2].project = "actors";
    good[2].graph   = "Behaviors\\0_Master.hkx";
    good[2].name    = "MyEvent";
    CB_ComponentsMessage m = Message(good, 3);
    std::vector<cc::Declaration> out;
    Check(StatusOf(m, &out) == CB_COMPONENTS_TAKEN && out.size() == 3, "a good message is taken whole");
    Check(m.status == CB_COMPONENTS_TAKEN && m.readVersion == CB_COMPONENTS_VERSION && std::strlen(m.detail) > 0,
          "the status, the version read and a detail are written back");
    Check(out.size() == 3 && out[0].source == "plugin:Test" && out[0].type == "VARIABLE_TYPE_BOOL" && out[0].word == 1 &&
              out[0].project == "actors/character" && out[1].word == -5 && out[2].isEvent && out[2].graph == "behaviors/0_master.hkx" &&
              out[2].name == "MyEvent",
          "declarations keep the name byte-exact and fold the paths as path identity");

    CB_Component havok = Variable("fBad", 4, 0);   // Havok's VARIABLE_TYPE_REAL, by mistake
    CB_ComponentsMessage mh = Message(&havok, 1);
    Check(StatusOf(mh) == CB_COMPONENTS_INVALID, "a Havok type number is the author's mistake");

    CB_Component future = Variable("fNew", 40, 0);
    CB_ComponentsMessage mf = Message(&future, 1);
    Check(StatusOf(mf) == CB_COMPONENTS_NEWER, "an unknown type above the known ones needs a newer CB");

    CB_Component kind3 = Variable("x", CB_COMPONENT_BOOL, 0);
    kind3.kind = 3;
    CB_ComponentsMessage mk = Message(&kind3, 1);
    Check(StatusOf(mk) == CB_COMPONENTS_NEWER, "an unknown kind needs a newer CB");

    CB_Component reserved = Variable("x", CB_COMPONENT_BOOL, 0);
    reserved.reserved1 = 1;
    CB_ComponentsMessage mr = Message(&reserved, 1);
    Check(StatusOf(mr) == CB_COMPONENTS_NEWER, "a reserved field that isn't 0 needs a newer CB, not the author's fix");

    CB_Component bad[2] = { Variable("bOk", CB_COMPONENT_BOOL, 0), Variable("bTwo", CB_COMPONENT_BOOL, 2) };
    CB_ComponentsMessage mb = Message(bad, 2);
    std::vector<cc::Declaration> none;
    Check(StatusOf(mb, &none) == CB_COMPONENTS_INVALID && none.empty(), "one bad component refuses the whole message");
    Check(std::string(mb.detail).find("bTwo") != std::string::npos, "the detail names the component");

    CB_Component i8 = Variable("iSmall", CB_COMPONENT_INT8, 200);
    CB_ComponentsMessage mi = Message(&i8, 1);
    Check(StatusOf(mi) == CB_COMPONENTS_INVALID, "an INT8 of 200 is out of range");

    CB_Component noName = Variable("", CB_COMPONENT_BOOL, 0);
    CB_ComponentsMessage mn = Message(&noName, 1);
    Check(StatusOf(mn) == CB_COMPONENTS_INVALID, "an empty name is refused");

    CB_ComponentsMessage mv = Message(good, 1);
    mv.version = 2;
    Check(StatusOf(mv) == CB_COMPONENTS_NEWER, "a larger version needs a newer CB");

    CB_ComponentsMessage ms = Message(good, 1);
    ms.componentSize = 48;
    Check(StatusOf(ms) == CB_COMPONENTS_INVALID, "a componentSize below 56 is refused");
    ms.componentSize = 60;
    Check(StatusOf(ms) == CB_COMPONENTS_INVALID, "a componentSize that isn't a multiple of 8 is refused");

    /// @note A later version's message: CB reads its own 288 bytes and refuses when the rest isn't 0.
    std::vector<unsigned char> longer(sizeof(CB_ComponentsMessage) + 8, 0);
    CB_ComponentsMessage       ml = Message(good, 1);
    ml.size                       = static_cast<std::uint32_t>(longer.size());
    std::memcpy(longer.data(), &ml, sizeof ml);
    std::vector<cc::Declaration> got;
    Check(cc::Read(longer.data(), static_cast<std::uint32_t>(longer.size()), "Test", false, got).status == CB_COMPONENTS_TAKEN,
          "a longer message whose new fields are 0 is taken");
    longer.back() = 1;
    got.clear();
    Check(cc::Read(longer.data(), static_cast<std::uint32_t>(longer.size()), "Test", false, got).status == CB_COMPONENTS_NEWER,
          "a longer message with a new field set needs a newer CB");

    /// @note Too short to hold `status`: nothing is written back.
    CB_ComponentsMessage tiny = Message(good, 1);
    tiny.size   = 20;
    tiny.status = 99;
    std::vector<cc::Declaration> t;
    Check(cc::Read(&tiny, 20, "Test", false, t).status == CB_COMPONENTS_INVALID && tiny.status == 99,
          "a message too short for its status is refused without a write past its size");

    CB_ComponentsMessage late = Message(good, 1);
    std::vector<cc::Declaration> l;
    Check(cc::Read(&late, sizeof late, "Test", true, l).status == CB_COMPONENTS_LATE && l.empty(), "after the close a message is late");
}

void OrderChecks()
{
    CB_Component a[2] = { Variable("zeta", CB_COMPONENT_BOOL, 0), Variable("alpha", CB_COMPONENT_BOOL, 1) };
    CB_Component b[2] = { a[1], a[0] };
    CB_ComponentsMessage ma = Message(a, 2), mb = Message(b, 2);
    std::vector<cc::Declaration> da, db;
    cc::Read(&ma, sizeof ma, "Same", false, da);
    cc::Read(&mb, sizeof mb, "Same", false, db);
    cc::Sort(da);
    cc::Sort(db);
    Check(da.size() == 2 && da[0].name == "alpha" && cc::Hash(da) == cc::Hash(db), "the order and the hash don't depend on arrival");
    db[0].word = 0;
    Check(cc::Hash(da) != cc::Hash(db), "a changed value changes the hash");
}

}  // namespace

void RunComponentsTests()
{
    ReadChecks();
    OrderChecks();
}

}  // namespace CB::config::tests
