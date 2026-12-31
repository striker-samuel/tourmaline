// SPDX-License-Identifier: MIT
#include <Engine/Geometry/cgal_intersection.h>
#include <Engine/Geometry/seam_gltf.h>
#include <filesystem>
#include <iostream>

namespace {
namespace fs = std::filesystem;
namespace geo = smvk::geometry;

tour::HeightfieldData ReadTerrain(const fs::path& path) {
    tour::HeightfieldData field;
    std::ifstream in(path);
    auto& p = field.origin;
    auto& d = field.spacing;
    if (!(in >> field.width >> field.height >> p.x >> p.y >> p.z >> d.x >> d.y) ||
        field.width < 2 || field.height < 2 || uint64_t(field.width) * field.height > 8192u * 8192 ||
        !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
        !(d.x > 0 && d.y > 0 && std::isfinite(d.x) && std::isfinite(d.y)))
        throw std::runtime_error("Invalid heightfield dimensions, origin or spacing");
    field.heights.resize(size_t(field.width) * field.height);
    for (auto& sample : field.heights)
        if (!(in >> sample) || !std::isfinite(sample))
            throw std::runtime_error("Invalid or missing height sample");
    if (!(in >> std::ws).eof())
        throw std::runtime_error("Extra height samples");
    return field;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 5 || (std::string_view(argv[2]) != "--terrain" &&
                      std::string_view(argv[2]) != "--mesh")) {
        std::cerr << "SeamBaker world.obj (--terrain heights.txt | --mesh other.obj) NEW_DIR\n"
                     "Terrain: width height originX originY originZ spacingX spacingZ followed by "
                     "row-major heights in metres (X varies fastest).\n";
        return 64;
    }
    geo::TriangleSoup mesh;
    std::string error;
    if (!geo::LoadObjTriangles(argv[1], mesh, error))
        throw std::runtime_error(error);
    geo::CurveSet curves;
    tour::HeightfieldData terrain;
    if (std::string_view(argv[2]) == "--terrain") {
        terrain = ReadTerrain(argv[3]);
        curves = geo::ExtractTerrainIntersection(terrain, mesh);
    } else {
#ifdef TOURMALINE_EDITOR_WITH_CGAL
        geo::TriangleSoup other;
        if (!geo::LoadObjTriangles(argv[3], other, error) ||
            !geo::ExtractMeshIntersectionsCGAL(mesh, other, curves, error))
            throw std::runtime_error(error);
#else
        throw std::runtime_error("Mesh intersections require TOURMALINE_EDITOR_CGAL_INTERSECTIONS");
#endif
    }
    std::cout << "curves " << curves.curves.size() << " ambiguous " << curves.ambiguous << '\n';
    if (curves.curves.empty())
        return 0;
    const fs::path output(argv[4]);
    if (fs::exists(output))
        throw std::runtime_error("Output directory already exists");
    auto stage = output;
    stage += ".staging";
    if (!fs::create_directory(stage))
        throw std::runtime_error("Cannot reserve staging directory");
    try {
        if (!geo::SaveCurvesObj((stage / "curves.obj").string(), curves, error) ||
            !geo::SaveRibbonGltf((stage / "skirt.gltf").string(),
                                 geo::BakeVerticalSkirt(curves), error) ||
            (terrain.valid() && !geo::SaveRibbonGltf((stage / "ribbon.gltf").string(),
                                                      geo::BakeTerrainRibbon(curves, terrain), error)))
            throw std::runtime_error(error);
        fs::rename(stage, output);
    } catch (...) {
        std::error_code ec;
        fs::remove_all(stage, ec);
        throw;
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "SeamBaker: " << e.what() << '\n';
    return 1;
}
