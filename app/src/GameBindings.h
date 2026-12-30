// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include "GameModule.h"
#include <cstdint>
#include <string>

namespace app {
// Query into host storage. Always validate against the executable, including
// the first build. Do not retain partial tables returned by rejected images.
inline bool QueryGame(TourGameQueryV1 query,
                      const TourGameContractV1& expected,
                      TourGameApiV1& result,
                      std::string& error) {
    error.clear();
    if (expected.abi != TOUR_GAME_ABI || expected.table_bytes != sizeof(TourGameApiV1) ||
        expected.reserved != 0) {
        error = "invalid host contract";
        return false;
    }
    TourGameApiV1 table{};
    if (!query || !query(TOUR_GAME_ABI, sizeof(table), &table)) {
        error = "tour_game_query_v1 refused the host ABI or table size";
        return false;
    }
    const auto& got = table.contract;
    const auto matches = [&](const char* field, uint64_t host, uint64_t candidate) {
        if (host == candidate)
            return true;
        error = std::string("restart required: ") + field + " expected " + std::to_string(host) +
                ", received " + std::to_string(candidate);
        return false;
    };
    if (!matches("abi", TOUR_GAME_ABI, got.abi) ||
        !matches("table_bytes", sizeof(table), got.table_bytes) ||
        !matches("reserved", 0, got.reserved) ||
        !matches("project_id", expected.project_id, got.project_id) ||
        !matches("services_version", expected.services_version, got.services_version) ||
        !matches("services_bytes", expected.services_bytes, got.services_bytes) ||
        !matches("state_version", expected.state_version, got.state_version) ||
        !matches("state_bytes", expected.state_bytes, got.state_bytes) ||
        !matches("state_alignment", expected.state_alignment, got.state_alignment) ||
        !matches("contract_id", expected.contract_id, got.contract_id))
        return false;
    if (!table.start || !table.update || !table.stop) {
        error = "missing start, update or stop callback";
        return false;
    }
    result = table;
    return true;
}

// The normal game needs no filesystem, watcher, SDL loader or publication.
class StaticGame {
  public:
    bool Preflight(const TourGameContractV1& expected, std::string& error) {
        return QueryGame(tour_game_query_v1, expected, m_api, error);
    }
    void Start(void* state, const void* services) {
        m_state = state;
        m_services = services;
        m_api.start(m_state, m_services);
    }
    void Update(float dt) {
        m_api.update(m_state, m_services, dt);
    }
    void Stop() {
        m_api.stop(m_state, m_services);
        m_state = nullptr;
        m_services = nullptr;
    }

  private:
    TourGameApiV1 m_api{};
    void* m_state = nullptr;
    const void* m_services = nullptr;
};
} // namespace app
