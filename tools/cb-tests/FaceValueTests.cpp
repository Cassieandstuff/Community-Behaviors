/// @file
/// @brief cb-tests over the face tracks' files, shapes and values (features/Face Tracks).

#include "TestSupport.h"

#include <features/Face Tracks/FaceFiles.h>
#include <features/Face Tracks/FaceShapes.h>
#include <features/Face Tracks/FaceValues.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace CB::config::tests {

namespace {

namespace f = CB::feature::face;

bool Near(float a, float b) { return std::fabs(a - b) < 1e-5f; }

template <class T>
void Put(std::vector<std::uint8_t>& out, T value)
{
    const auto at = out.size();
    out.resize(at + sizeof(T));
    std::memcpy(out.data() + at, &value, sizeof(T));
}

/// @brief A tri of two points and one triangle, with texture coordinates, a point label and two shapes.
std::vector<std::uint8_t> MakeTri()
{
    std::vector<std::uint8_t> out;
    for (const char c : std::string("FRTRI003")) Put(out, c);
    for (const std::uint32_t each : { 2u, 1u, 0u, 1u, 0u, 3u, 1u, 2u, 0u, 0u, 0u, 0u, 0u, 0u }) Put(out, each);
    for (int i = 0; i < 2 * 3; ++i) Put(out, 9.0f);
    for (int i = 0; i < 3; ++i) Put(out, 0u);
    Put(out, 0u), Put(out, 2u), Put(out, 'a'), Put(out, '\0');
    for (int i = 0; i < 3 * 2; ++i) Put(out, 0.5f);
    for (int i = 0; i < 3; ++i) Put(out, 0u);
    const auto shape = [&](const std::string& name, float scale, std::vector<std::int16_t> moves) {
        Put(out, static_cast<std::uint32_t>(name.size() + 1));
        for (const char c : name) Put(out, c);
        Put(out, '\0');
        Put(out, scale);
        for (const auto each : moves) Put(out, each);
    };
    shape("Basis", 1.0f, { 1, 1, 1, 1, 1, 1 });
    shape("jawopen", 0.5f, { 0, 0, 0, 2, -4, 6 });
    return out;
}

void Files()
{
    f::Extensions extensions;
    f::ReadExtensions("\xEF\xBB\xBF# a comment\r\nExtensionFile = Meshes\\Head.tri, extra/one.TRI\r\n#ExtensionFile = no.tri, no.tri\r\n"
                      "extensionfile=head.tri,extra\\two.tri , extra\\one.tri\r\nOther = head.tri, three.tri\r\nExtensionFile = lone.tri", extensions);
    Check(extensions.size() == 1 && extensions.contains("head.tri"), "a head's tri is one, whatever its case, slashes and folder");
    Check(extensions["head.tri"] == std::vector<std::string>{ "extra\\one.tri", "extra\\two.tri" }, "several lines for one head add up, each file once");

    std::vector<std::string> names;
    f::ReadShapeNames("Cat|jawOpen\n#Cat|no\nnothing\nOther| JAWOPEN \nCat|tongueOut", names);
    Check(names == std::vector<std::string>{ "jawOpen", "tongueOut" }, "a shape name counts once, with its first spelling");
}

void Shapes()
{
    const std::vector<std::string> category{ "tongueOut", "jawOpen" };
    const auto                     file = MakeTri();
    f::Tri                         tri;
    std::string                    why;
    Check(f::ReadTri(file, category, tri, why), "a tri is read: " + why);
    Check(tri.points == 2 && tri.shapes.size() == 2, "a tri has one shape per name of the category");
    Check(tri.shapes[0].offsets.empty(), "a shape the file lacks stays empty");
    Check(tri.shapes[1].offsets.size() == 1 && tri.shapes[1].offsets[0].point == 1, "only the moved points are kept, and names fold case");

    std::vector<float> points{ 1, 1, 1, 7, 2, 2, 2, 7 };
    f::AddShape(points.data(), tri.shapes[1], 0.5f);
    Check(points == std::vector<float>{ 1, 1, 1, 7, 2.5f, 1, 3.5f, 7 }, "a shape moves its points by offset, scale and weight");

    for (std::size_t size = 0; size < file.size(); ++size)
        if (f::ReadTri(std::span(file).first(size), category, tri, why)) Check(false, "a tri cut at " + std::to_string(size) + " bytes is refused");
    auto broken = file;
    const std::uint32_t huge = 0xFFFFFFFFu;
    std::memcpy(broken.data() + 8 + 4 * 3, &huge, sizeof(huge));
    Check(!f::ReadTri(broken, category, tri, why), "a tri with impossible counts is refused");
}

void Values()
{
    Check(f::Weight(0.4f, 0.0f) == 0.4f && f::Weight(-1.0f, 0.0f) == 0.0f && f::Weight(3.0f, 0.0f) == 1.0f, "a weight is the track's value, 0 to 1");
    Check(Near(f::Weight(0.4f, f::kHoldSeconds), 0.4f), "a value stands for a while after its last write");
    Check(Near(f::Weight(0.4f, f::kHoldSeconds + f::kEaseSeconds / 2), 0.2f), "then it eases out");
    Check(f::Weight(1.0f, f::kHoldSeconds + f::kEaseSeconds) == 0.0f && f::Weight(1.0f, 1000.0f) == 0.0f, "and is gone for good");
    Check(f::GameShare(0.0f, 0.0f) == 0.0f && f::GameShare(1.0f, 0.0f) == 1.0f, "the game's face is gone at 0 and whole at 1");
    Check(f::GameShare(0.0f, 1000.0f) == 1.0f, "the game's face is whole again once nothing writes its share");
}

}  // namespace

void RunFaceValueTests()
{
    Files();
    Shapes();
    Values();
}

}  // namespace CB::config::tests
