// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <string_view>

namespace editor::ecotope {
struct MapLayer {
    const char* group;
    const char* name;
    const char* key;
};
// The first three entries match the brush preview buttons. Keys are stable TCP tokens.
inline constexpr MapLayer mapLayers[] = {
    {"Terrain", "Ecotope weights", "ecotope"},
    {"Terrain", "Placement density", "density"},
    {"Terrain", "Terrain coverage", "coverage"},
    {"Palette", "Deep water", "deep_water"},
    {"Palette", "Shallows", "shallows"},
    {"Palette", "Soil", "soil"},
    {"Palette", "Grass", "grass"},
    {"Simulation", "Moisture", "moisture"},
    {"Simulation", "Fertility", "fertility"},
    {"Simulation", "Traction", "traction"},
    {"Simulation", "Warmth", "warmth"},
    {"Clouds", "Clouds", "clouds"},
    {"Clouds", "Cloud coverage", "cloud_cover"},
    {"Clouds", "Cloud convection", "cloud_convection"},
    {"Wind", "Wind speed", "wind_speed"},
    {"Wind", "Wind direction", "wind_direction"},
    {"Wind", "Wind X", "wind_x"},
    {"Wind", "Wind Z", "wind_z"},
    {"Weather", "Daytime temperature", "temperature"},
    {"Weather", "Storm intensity", "storm"},
    {"Weather", "Rain", "rain"},
    {"Weather", "Fog density scale", "fog"},
    {"Weather", "Sun scatter scale", "sun_scatter"},
    {"Weather", "Heat distortion", "heat"},
    {"Terrain", "Elevation", "height"},
    {"Terrain", "Base weight", "base"},
    {"Terrain", "Red weight", "red"},
    {"Terrain", "Blue weight", "blue"},
    {"Terrain", "Alpine weight", "alpine"},
    {"Palette", "Deep extinction", "extinction"},
    {"Palette", "Shallow ripples", "ripples"},
    {"Palette", "Soil roughness", "roughness"},
    {"Palette", "Blade height", "blade_height"},
    {"Weather", "Sky lighting scale", "ibl"},
    {"Weather", "Aerial scale", "aerial"},
    {"Weather", "Wind scale", "wind_scale"},
};
constexpr int LayerIndex(std::string_view key) {
    for (int i = 0; i < int(sizeof(mapLayers) / sizeof(*mapLayers)); ++i)
        if (key == mapLayers[i].key)
            return i;
    return -1;
}
} // namespace editor::ecotope
