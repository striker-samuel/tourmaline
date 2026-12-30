// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/App/SettingsRegistry.h>
#include <cassert>
#include <sstream>

using Registry = tour::SettingsRegistry;

static void Reject(const char* ini) {
    std::istringstream input(ini);
    try {
        Registry::Parse(input);
    } catch (const std::runtime_error&) {
        return;
    }
    assert(false && "bad settings accepted");
}

int main(int argc, char** argv) {
    assert(argc == 2);
    std::ifstream file(argv[1]);
    assert(file);
    const auto r = Registry::Parse(file);
    const auto parse = [](const std::string& ini) {
        return Registry::ParseBytes(std::vector<uint8_t>(ini.begin(), ini.end()));
    };
    const auto first = parse("[gi.Static]\nsource=pages\n");
    const auto second = parse("[gi.Static]\nsource=live\n");
    assert(first.source == "memory" && first.digest.starts_with("fnv1a64:"));
    assert(first.digest != second.digest);
    assert(first.digest == parse("[gi.Static]\nsource=pages\n").digest);
    const auto& balanced = r.quality.at(r.active);
    const auto& high = r.quality.at(Registry::Next(r.qualityCycle, r.active));
    assert(high.gi == balanced.gi);
    assert(r.gi.at(high.gi).source == Registry::GiSource::Hybrid);
    assert(r.shadows.at(high.shadows).resolution == 2048);
    assert(r.shadows.at(balanced.shadows).resolution == 1024);
    assert(r.gi.at(r.quality.at("Performance").gi).source == Registry::GiSource::Pages);
    assert(Registry::Next(r.qualityCycle, "High") == "Performance");
    assert(Registry::Next(r.giCycle, "unknown") == "Sky");
    assert(Registry::Next(r.giCycle, "Live") == "Sky");
    assert(Registry::Next({}, "").empty());

    std::istringstream text("\xEF\xBB\xBF[settings]\r\ngi_cycle = Only ; comment\r\n"
                            "[gi.Only]\nsource = off\nprobes=false\nintensity=0.25 # scale");
    const auto single = Registry::Parse(text);
    assert(single.active.empty());
    assert(Registry::Next(single.giCycle, "Only") == "Only");
    assert(!single.gi.at("Only").probes && single.gi.at("Only").intensity == 0.25f);

    const std::string ini = "[gi.Packed]\nsource=hybrid\n";
    std::vector<uint8_t> bytes(ini.begin(), ini.end());
    assert(Registry::ParseBytes(bytes).gi.at("Packed").source == Registry::GiSource::Hybrid);
    for (auto corrupt :
         {std::vector<uint8_t>{}, std::vector<uint8_t>{0}, std::vector<uint8_t>{'X'}}) {
        try {
            (void)Registry::ParseBytes(corrupt);
            assert(false && "bad settings page accepted");
        } catch (const std::runtime_error&) {
        }
    }

    Reject("[settings]\nactive=Unknown");
    Reject("[settings]\ngi_cycle=A,A\n[gi.A]\nsource=sky");
    Reject("[settings]\ngi_cycle=A,\n[gi.A]\nsource=sky");
    Reject("[quality.Bad]\ngi=Missing");
    Reject("[gi.A]\nsource=sky\n[gi.A]\nsource=live");
    Reject("[gi.A]\nsource=sky\nsource=off");
    Reject("[gi.A]\nsource=unknown");
    Reject("[gi.A]\nprobes=maybe");
    Reject("[gi.A]\nintensity=nan");
    Reject("[display.A]\nscale=1.2oops");
    Reject("[display.A]\nscale=0.1");
    Reject("[shadows.A]\nresolution=1025");
    Reject("[reflections.A]\nsteps=129");
    Reject("[reflections.A]\nstep=32");
    Reject("scale=1");
}
