// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Graph/graph.h>
#include <glm/glm.hpp>
#include <span>

namespace tour::motion {
inline constexpr uint32_t version = 1, hz = 60, maxSlots = 65536;
enum class Kernel : uint32_t { Wall = 1, Surface, Fracture };

// The source graph owns emitter/sink IDs. Node and wire IDs here are local
// to one sink. Operator parameters live only on their owning nodes.
struct Program {
    uint32_t schema = version;
    Document graph;
    std::map<uint32_t, float> values;
    std::string target, prototype;
    uint32_t count = 256, seed = 42;
    float lifetime = 5;
    bool add(uint32_t id, std::string_view type, float value = 0);
    static Program preset(Kernel kind);
};
struct Parameters {
    uint32_t count{}, seed{}, lifeTicks{};
    float radius{}, delay{}, settle{}, offset{}, speedLimit{}, releaseSeconds{}, strength{};
};
struct Plan {
    Kernel kernel{};
    uint64_t key{}; // pipeline identity, independent of parameters, provider IDs and authoring IDs
    uint32_t sink{};
    Parameters params{};
    std::vector<uint32_t> order;
    std::string target, prototype, error;
    explicit operator bool() const {
        return key && error.empty();
    }
};
bool validPlan(const Plan& plan);
Plan compile(std::string_view effect, uint32_t sink, const Program& source);

// Layouts shared with particle_motion.hlsli. Grid targets have an explicit
// row fraction. The surface sampler never uses the visible LOD's triangles.
struct alignas(16) Target {
    glm::vec4 positionRow{};
    glm::vec4 rotation{0, 0, 0, 1};
};
struct alignas(16) Identity {
    uint32_t owner{}, generation{}, target{}, delayTicks{};
};
static_assert(sizeof(Target) == 32 && sizeof(Identity) == 16);
std::vector<Target> wall(uint32_t count, uint32_t columns, glm::vec2 pitch = {0.32f, 0.16f});
struct Translation {
    glm::vec3 position{}, velocity{};
};
void spring(Translation& state, glm::vec3 target, float settle, float activeSeconds);
uint32_t mixBits(uint32_t x);
glm::vec3 scatter(uint32_t seed, uint32_t ordinal, float radius);
Translation wallPose(const Parameters&, const Target&, uint32_t ordinal, uint32_t ageTicks);

// One record per nondegenerate indexed triangle with its original index.
// CDF and vertices are a single immutable cook product, independent of view.
struct alignas(16) Triangle {
    glm::vec4 aCdf{}, b{}, c{};
    glm::uvec4 indices{}; // source indices xyz, source triangle ID w
};
static_assert(sizeof(Triangle) == 64 && offsetof(Triangle, indices) == 48);
struct Surface {
    uint64_t topology{};
    std::vector<Triangle> triangles;
    std::string error;
    explicit operator bool() const {
        return topology && !triangles.empty() && error.empty();
    }
};
Surface surface(std::span<const glm::vec3> vertices,
                std::span<const uint32_t> indices,
                uint64_t topology);
struct Attachment {
    uint64_t topology{};
    uint32_t triangle{};
    glm::vec3 weights{};
};
Attachment attach(const Surface&, uint32_t seed, uint32_t ordinal);
struct Tracker {
    Translation state;
    bool valid{}, released{}, deformed{};
    // Once detached, no further lookup is permitted, even if geometry returns.
    void tick(const Surface* mesh,
              const Attachment&,
              const glm::mat4& model,
              float offset,
              float limit,
              bool release,
              std::span<const glm::vec4> positions = {});
};

// Only the application's fixed clock consumes events. Input order within
// a tick must not decide which owner gets the last free range.
struct Event {
    uint64_t world{}, instance{};
    uint32_t generation{}, sink{};
    uint64_t tick{}, sequence{};
    uint32_t seed{};
    glm::mat4 model{1};
};
struct Grant {
    Event event;
    uint32_t asked{}, first{}, count{};
    bool complete() const {
        return asked == count;
    }
};
struct Request {
    Event event;
    uint32_t count{};
};
std::vector<Grant> reserve(std::span<const Request> pending, uint32_t capacity);
} // namespace tour::motion
