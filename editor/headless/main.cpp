// SPDX-License-Identifier: MIT
#include "session.h"
#include <Engine/Scene/scene.h>
#include <iomanip>
#include <iostream>

int main(int argc, char** argv) try {
    if (argc < 3) {
        std::cerr << "editorheadless PROJECT SCENE.tour [--rename UUID NAME] [--parent UUID PARENT_UUID]\n"
                     "  [--undo] [--redo] [--inspect] [--out NEW.tour]\n"
                     "editorheadless PROJECT SCENE.tour --gpu --cookie LIGHT_UUID\n"
                     "Scene and output paths are project-relative. Edits execute in order.\n";
        return 64;
    }
    editor::Session session(argv[1], argv[2]);
    std::string output, light;
    bool gpu = false, edited = false;
    for (int i = 3; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&]() -> std::string {
            if (++i >= argc)
                throw std::runtime_error("Missing argument to " + arg);
            return argv[i];
        };
        if (arg == "--gpu")
            gpu = true;
        else if (arg == "--cookie")
            light = next();
        else if (arg == "--out")
            output = next();
        else if (arg == "--inspect") {
            const auto& scene = session.world().m_hierarchy;
            for (uint32_t n = 0; n < scene.hierarchy.size(); ++n)
                if (tour::IsNodeAlive(scene, n))
                    std::cout << "node " << n << " parent " << scene.hierarchy[n].parent << " uuid "
                              << tour::GetNodeUuid(scene, n) << " name "
                              << std::quoted(std::string(tour::getNodeName(scene, n))) << '\n';
        } else {
            edited = true;
            if (arg == "--undo")
                session.Undo();
            else if (arg == "--redo")
                session.Redo();
            else if (arg == "--rename" || arg == "--parent") {
                const auto uuid = next();
                if (arg == "--rename")
                    session.Rename(uuid, next());
                else
                    session.Parent(uuid, next());
            } else
                throw std::runtime_error("Unsupported operation " + arg);
        }
    }
    if (gpu || !light.empty()) {
        if (!gpu || light.empty() || !output.empty() || edited)
            throw std::runtime_error("Cookie baking requires --gpu --cookie LIGHT_UUID on a saved scene");
        editor::BakeCookie(session, light);
    } else if (!output.empty())
        session.SaveCopy(output);
    else if (edited)
        throw std::runtime_error("Edits require --out NEW.tour");
    return 0;
} catch (const std::exception& e) {
    std::cerr << "EditorHeadless: " << e.what() << '\n';
    return 1;
}
