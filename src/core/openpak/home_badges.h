// SPDX-FileCopyrightText: Copyright 2026 tobagin
// SPDX-License-Identifier: AGPL-3.0-only

// OpenPak live HOME screen experience for Harbor:
//   - Polls https://openpak.org/api/v1/switch/home (with installed game versions for update checks)
//   - Merges live OpenPak friends from OpenPak::Baas::Friends()
//   - Bumps per-title generation bytes read by qlaunch's ApplicationView poll for <1s live reload
//   - Composites badges onto qlaunch-fetched tile icons and appends live hovered NACP title info
//   - Delivers opt-in native top-left overlayDisp toasts when new OpenPak live events start

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/openpak/baas_models.h"
#include "core/openpak/home_badges_core.h"

namespace Core {
class System;
}

namespace OpenPak::HomeBadges {

struct HomeEvent {
    std::string id;
    std::uint64_t title_id{};
    std::string title;
};

struct SyncSnapshot {
    std::vector<HomeBadgesCore::OnlineCountEntry> entries;
    std::vector<HomeEvent> events;
};

/// Starts the background HOME status sync tied to the emulated console session.
void Start(Core::System& system);

/// Stops the background sync thread cleanly during console shutdown.
void Stop();

/// Call whenever any Settings::values.openpak_home_* toggle changes to refresh HOME tiles live.
void NotifySettingsChanged();

/// Call whenever OpenPak::Baas's friend list or friend presence changes.
void NotifyFriendsChanged();

/// Returns the current generation byte for qlaunch's ApplicationView (+0x50 on FW20+) so HOME
/// automatically re-fetches control data whenever counts, friends, events, updates, or toggles
/// change. Returns 0 when untracked.
[[nodiscard]] std::uint8_t GetGeneration(std::uint64_t application_id);

/// Applies enabled HOME tile badges and hovered NACP title banner in-place to a qlaunch
/// GetApplicationControlData buffer. Strictly fail-soft; updates icon_size on re-encode.
void ApplyDecorations(std::uint64_t application_id, std::span<std::uint8_t> control_buffer,
                      std::size_t nacp_size, std::size_t& icon_size);

/// Computes the active HomeBadgesCore::Feature* mask from Settings::values.openpak_home_*.
[[nodiscard]] std::uint32_t CurrentFeatureMask();

// ---- Pure parsing / testing helpers ----

[[nodiscard]] bool ParseSwitchHomeJson(std::string_view json, SyncSnapshot& out);
[[nodiscard]] bool ParseStatusFallbackJson(std::string_view json, SyncSnapshot& out);
[[nodiscard]] std::string BuildInstalledPayloadJson(
    std::span<const std::pair<std::uint64_t, std::uint32_t>> installed);

void ApplySnapshotForTest(const SyncSnapshot& snapshot,
                          std::span<const OpenPak::Baas::Friend> friends,
                          std::uint32_t feature_mask);
void ResetForTest();

} // namespace OpenPak::HomeBadges
