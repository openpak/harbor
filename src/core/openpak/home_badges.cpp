// SPDX-FileCopyrightText: Copyright 2026 tobagin
// SPDX-License-Identifier: AGPL-3.0-only

#include "core/openpak/home_badges.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include "common/logging.h"
#include "common/settings.h"
#include "common/stb.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/service/ns/application_manager_interface.h"
#include "core/hle/service/psc/ovln/ovln_agent.h"
#include "core/hle/service/psc/ovln/ovln_types.h"
#include "core/openpak/baas.h"
#include "core/openpak/platform.h"
#include "core/openpak/session.h"

namespace OpenPak::HomeBadges {

namespace {

namespace CoreBadge = OpenPak::HomeBadgesCore;

constexpr const char* kHomeHost = "openpak.org";
constexpr int kHomePort = 443;
constexpr const char* kPathHome = "/api/v1/switch/home";
constexpr const char* kPathStatus = "/api/v1/status";
constexpr auto kInitialDelay = std::chrono::seconds(3);
constexpr auto kRefreshInterval = std::chrono::seconds(180);
constexpr auto kRetryInterval = std::chrono::seconds(15);
constexpr std::uint32_t kToastTag = 10001;
constexpr std::uint64_t kToastSendOption = 0x0101; // Back + RemoveFront
constexpr std::uint32_t kToastQueueLength = 4;

struct TrackedEntry {
    std::uint32_t players{};
    std::uint8_t friends{};
    std::uint8_t flags{};
    std::uint16_t min_ver{};
    std::uint32_t last_features{};
    std::uint8_t generation{1};
};

struct State {
    std::mutex mutex;
    std::condition_variable cv;
    std::thread worker;
    Core::System* system{nullptr};
    bool running{false};
    bool wake_sync{false};

    /// Server-provided snapshot (without friend merge), kept so friend updates re-merge instantly.
    std::vector<CoreBadge::OnlineCountEntry> server_entries;
    /// Active per-title merged state + generation byte read by NS.
    std::unordered_map<std::uint64_t, TrackedEntry> tracked;
    /// Current feature mask (updated from Settings or tests).
    std::uint32_t feature_mask{CoreBadge::DefaultFeatureFlags};
    bool has_synced{false};
    bool events_seeded{false};
    std::unordered_set<std::string> seen_event_ids;
    std::uint64_t toast_seq{1};
    std::shared_ptr<Service::PSC::OvlnAgent::SenderState> ovln_sender;
};

State& GetState() {
    static State state;
    return state;
}

bool ParseHexU64(std::string_view s, std::uint64_t& out) {
    if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.remove_prefix(2);
    }
    if (s.size() != 16) {
        return false;
    }
    std::uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value, 16);
    if (ec != std::errc{} || ptr != s.data() + s.size() || value == 0) {
        return false;
    }
    out = value;
    return true;
}

std::uint8_t NextGen(std::uint8_t g) {
    return (g == 255) ? 1 : static_cast<std::uint8_t>(g + 1);
}

void JpgWriteCallback(void* context, void* data, int size) {
    if (context == nullptr || data == nullptr || size <= 0) {
        return;
    }
    auto* out = static_cast<std::vector<std::uint8_t>*>(context);
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    out->insert(out->end(), bytes, bytes + size);
}

/// Reconciles server_entries + live friends + feature_mask into state.tracked, bumping generation
/// on every changed or removed title so qlaunch reloads tiles cleanly within ~1s.
/// Caller must hold state.mutex.
void ReconcileLocked(State& state, std::span<const OpenPak::Baas::Friend> friends,
                     std::uint32_t features) {
    state.feature_mask = features;

    std::unordered_map<std::uint64_t, CoreBadge::OnlineCountEntry> merged;
    merged.reserve(state.server_entries.size() + 16);

    for (const auto& entry : state.server_entries) {
        if (entry.title_id == 0) {
            continue;
        }
        auto it = merged.find(entry.title_id);
        if (it == merged.end()) {
            merged.emplace(entry.title_id, entry);
        } else {
            const std::uint64_t sum =
                static_cast<std::uint64_t>(it->second.players) + entry.players;
            it->second.players =
                sum > 0xFFFFFFFFULL ? 0xFFFFFFFFU : static_cast<std::uint32_t>(sum);
            it->second.flags |= entry.flags;
            if (entry.min_ver > it->second.min_ver) {
                it->second.min_ver = entry.min_ver;
            }
        }
    }

    // Merge OpenPak friends currently online/playing a Switch title (state 1=Online, 2=Playing).
    if ((features & CoreBadge::FeatureFriendsAccent) != 0) {
        for (const auto& f : friends) {
            if ((f.state != 1 && f.state != 2) || f.application_id == 0) {
                continue;
            }
            auto it = merged.find(f.application_id);
            if (it == merged.end()) {
                CoreBadge::OnlineCountEntry e{};
                e.title_id = f.application_id;
                e.players = 1;
                e.friends = 1;
                e.flags = CoreBadge::TileFlagSupported;
                merged.emplace(f.application_id, e);
            } else {
                if (it->second.friends < 255) {
                    ++it->second.friends;
                }
                if (it->second.players < it->second.friends) {
                    it->second.players = it->second.friends;
                }
            }
        }
    }

    // Update existing tracked titles and clear removed ones (keep entry with bumped gen so
    // qlaunch re-fetches clean unbadged artwork).
    for (auto& [tid, tr] : state.tracked) {
        const auto it = merged.find(tid);
        if (it == merged.end()) {
            const bool had_data =
                tr.players != 0 || tr.friends != 0 || tr.flags != 0 || tr.min_ver != 0;
            if (had_data || tr.last_features != features) {
                tr.players = 0;
                tr.friends = 0;
                tr.flags = 0;
                tr.min_ver = 0;
                tr.last_features = features;
                tr.generation = NextGen(tr.generation);
            }
        } else {
            const auto& e = it->second;
            if (tr.players != e.players || tr.friends != e.friends || tr.flags != e.flags ||
                tr.min_ver != e.min_ver || tr.last_features != features) {
                tr.players = e.players;
                tr.friends = e.friends;
                tr.flags = e.flags;
                tr.min_ver = e.min_ver;
                tr.last_features = features;
                tr.generation = NextGen(tr.generation);
            }
        }
    }

    // Insert newly discovered titles.
    for (const auto& [tid, e] : merged) {
        if (state.tracked.contains(tid)) {
            continue;
        }
        if (state.tracked.size() >= CoreBadge::MaxCountEntries) {
            break;
        }
        TrackedEntry tr{};
        tr.players = e.players;
        tr.friends = e.friends;
        tr.flags = e.flags;
        tr.min_ver = e.min_ver;
        tr.last_features = features;
        tr.generation = 1;
        state.tracked.emplace(tid, tr);
    }
}

void SendLiveEventToast(State& state, Core::System& system, std::string_view line1,
                        std::string_view line2) {
    std::array<std::uint8_t, 0x50> payload{};
    if (!line2.empty()) {
        std::snprintf(reinterpret_cast<char*>(payload.data()), 0x40, "%.28s\n%.28s",
                      std::string(line1).c_str(), std::string(line2).c_str());
    } else {
        std::snprintf(reinterpret_cast<char*>(payload.data()), 0x40, "%.60s",
                      std::string(line1).c_str());
    }

    std::uint64_t seq = 0;
    {
        std::scoped_lock lk{state.mutex};
        seq = state.toast_seq++;
    }
    std::memcpy(payload.data() + 0x48, &seq, sizeof(seq));

    auto& agent = Service::PSC::GetOvlnAgent();
    const Service::PSC::OverlayNotification msg =
        Service::PSC::MakeNotification(kToastTag, payload);
    const u64 tick = system.CoreTiming().GetClockTicks();

    Service::PSC::OvlnStatus status = Service::PSC::OvlnStatus::InvalidArgument;
    std::shared_ptr<Service::PSC::OvlnAgent::SenderState> sender;
    {
        std::scoped_lock lk{state.mutex};
        sender = state.ovln_sender;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!sender) {
            Service::PSC::SourceName name{};
            constexpr std::string_view source = "overlay";
            std::copy(source.begin(), source.end(), name.name.begin());
            if (agent.OpenSender(name, kToastQueueLength, sender) !=
                Service::PSC::OvlnStatus::Success) {
                sender.reset();
                break;
            }
        }
        status = agent.Send(*sender, kToastSendOption, msg, tick);
        if (status != Service::PSC::OvlnStatus::InvalidArgument) {
            break;
        }
        sender.reset();
    }

    {
        std::scoped_lock lk{state.mutex};
        state.ovln_sender = std::move(sender);
    }

    LOG_INFO(WebService, "[OpenPak] HOME event toast '{}' -> {}", line1,
             status == Service::PSC::OvlnStatus::Success ? "ok" : "deferred");
}

void ProcessEventToasts(State& state, Core::System& system, const std::vector<HomeEvent>& events) {
    const bool allow_toasts = Settings::values.openpak_home_event_toasts.GetValue();
    std::vector<HomeEvent> to_notify;

    {
        std::scoped_lock lk{state.mutex};
        if (!state.events_seeded) {
            state.seen_event_ids.clear();
            for (const auto& ev : events) {
                if (!ev.id.empty()) {
                    state.seen_event_ids.insert(ev.id);
                }
            }
            state.events_seeded = true;
            return;
        }

        for (const auto& ev : events) {
            if (ev.id.empty() || state.seen_event_ids.contains(ev.id)) {
                continue;
            }
            state.seen_event_ids.insert(ev.id);
            if (allow_toasts && to_notify.size() < 3) {
                to_notify.push_back(ev);
            }
        }
    }

    for (const auto& ev : to_notify) {
        SendLiveEventToast(state, system, "OpenPak Event Live!", ev.title);
    }
}

std::vector<std::pair<std::uint64_t, std::uint32_t>> CollectInstalledVersions(Core::System& system) {
    std::vector<std::pair<std::uint64_t, std::uint32_t>> installed;
    try {
        const auto records = Service::NS::ListLibraryApplicationRecords(system);
        installed.reserve(records.size());
        for (const auto& rec : records) {
            if (rec.application_id == 0) {
                continue;
            }
            const u32 ver = Service::NS::GetInstalledApplicationVersion(system, rec.application_id);
            installed.emplace_back(rec.application_id, ver);
            if (installed.size() >= 160) {
                break;
            }
        }
    } catch (const std::exception& e) {
        LOG_DEBUG(WebService, "[OpenPak] HOME installed scan skipped: {}", e.what());
    }
    return installed;
}

bool FetchHomeSnapshot(Core::System& system, SyncSnapshot& out) {
    httplib::SSLClient client(kHomeHost, kHomePort);
    OpenPak::Platform::ApplySystemCa(client);
    client.set_connection_timeout(8);
    client.set_read_timeout(12);
    client.set_write_timeout(8);
    client.set_follow_location(true);

    httplib::Headers headers{
        {"Accept", "application/json"},
        {"User-Agent", "Harbor/OpenPak"},
    };

    const auto installed = CollectInstalledVersions(system);
    if (!installed.empty()) {
        const std::string body = BuildInstalledPayloadJson(installed);
        if (auto res = client.Post(kPathHome, headers, body, "application/json");
            res && res->status == 200 && ParseSwitchHomeJson(res->body, out)) {
            return true;
        }
    }

    if (auto res = client.Get(kPathHome, headers);
        res && res->status == 200 && ParseSwitchHomeJson(res->body, out)) {
        return true;
    }

    if (auto res = client.Get(kPathStatus, headers);
        res && res->status == 200 && ParseStatusFallbackJson(res->body, out)) {
        return true;
    }

    return false;
}

void WorkerLoop() {
    auto& state = GetState();
    auto wait_for = [&](std::chrono::seconds dur) -> bool {
        std::unique_lock lk{state.mutex};
        state.cv.wait_for(lk, dur, [&] { return !state.running || state.wake_sync; });
        state.wake_sync = false;
        return state.running;
    };

    if (!wait_for(kInitialDelay)) {
        return;
    }

    while (true) {
        Core::System* sys = nullptr;
        {
            std::scoped_lock lk{state.mutex};
            if (!state.running || state.system == nullptr) {
                return;
            }
            sys = state.system;
        }

        const std::uint32_t features = CurrentFeatureMask();
        const bool want_network =
            (features != 0 || Settings::values.openpak_home_event_toasts.GetValue()) &&
            !Settings::values.airplane_mode.GetValue() && OpenPak::Session::Enabled();

        bool ok = true;
        if (want_network) {
            SyncSnapshot snap;
            ok = FetchHomeSnapshot(*sys, snap);
            if (ok) {
                const auto friends = OpenPak::Baas::Friends();
                {
                    std::scoped_lock lk{state.mutex};
                    state.server_entries = std::move(snap.entries);
                    state.has_synced = true;
                    ReconcileLocked(state, *friends, CurrentFeatureMask());
                }
                ProcessEventToasts(state, *sys, snap.events);
                LOG_DEBUG(WebService, "[OpenPak] HOME sync: {} titles, {} live events",
                          state.server_entries.size(), snap.events.size());
            } else {
                LOG_DEBUG(WebService, "[OpenPak] HOME sync failed; retrying in {}s",
                          kRetryInterval.count());
            }
        } else {
            // Still reconcile friends/feature mask so disabling features clears badges cleanly.
            const auto friends = OpenPak::Baas::Friends();
            std::scoped_lock lk{state.mutex};
            ReconcileLocked(state, *friends, features);
        }

        if (!wait_for(ok ? kRefreshInterval : kRetryInterval)) {
            return;
        }
    }
}

} // namespace

std::uint32_t CurrentFeatureMask() {
    std::uint32_t mask = 0;
    if (Settings::values.openpak_home_badges.GetValue()) {
        mask |= CoreBadge::FeatureBadgePill;
    }
    if (Settings::values.openpak_home_title_banner.GetValue()) {
        mask |= CoreBadge::FeatureTitleBanner;
    }
    if (Settings::values.openpak_home_event_tags.GetValue()) {
        mask |= CoreBadge::FeatureEventTag;
    }
    if (Settings::values.openpak_home_update_badges.GetValue()) {
        mask |= CoreBadge::FeatureUpdateBadge;
    }
    if (Settings::values.openpak_home_supported_marks.GetValue()) {
        mask |= CoreBadge::FeatureSupportedMark;
    }
    if (Settings::values.openpak_home_friends.GetValue()) {
        mask |= CoreBadge::FeatureFriendsAccent;
    }
    return mask;
}

void Start(Core::System& system) {
    Stop();
    auto& state = GetState();
    {
        std::scoped_lock lk{state.mutex};
        state.system = &system;
        state.running = true;
        state.wake_sync = false;
        state.has_synced = false;
        state.events_seeded = false;
        state.seen_event_ids.clear();
        state.ovln_sender.reset();
        state.feature_mask = CurrentFeatureMask();
        state.worker = std::thread(WorkerLoop);
    }
}

void Stop() {
    auto& state = GetState();
    std::thread to_join;
    {
        std::scoped_lock lk{state.mutex};
        state.running = false;
        state.system = nullptr;
        state.ovln_sender.reset();
        to_join = std::move(state.worker);
    }
    state.cv.notify_all();
    if (to_join.joinable()) {
        to_join.join();
    }
}

void NotifySettingsChanged() {
    auto& state = GetState();
    const auto friends = OpenPak::Baas::Friends();
    const std::uint32_t features = CurrentFeatureMask();
    bool should_wake = false;
    {
        std::scoped_lock lk{state.mutex};
        ReconcileLocked(state, *friends, features);
        if (state.running && !state.has_synced && features != 0) {
            state.wake_sync = true;
            should_wake = true;
        }
    }
    if (should_wake) {
        state.cv.notify_all();
    }
}

void NotifyFriendsChanged() {
    auto& state = GetState();
    const auto friends = OpenPak::Baas::Friends();
    std::scoped_lock lk{state.mutex};
    ReconcileLocked(state, *friends, CurrentFeatureMask());
}

std::uint8_t GetGeneration(std::uint64_t application_id) {
    if (application_id == 0) {
        return 0;
    }
    auto& state = GetState();
    std::scoped_lock lk{state.mutex};
    const auto it = state.tracked.find(application_id);
    return it == state.tracked.end() ? 0 : it->second.generation;
}

void ApplyDecorations(std::uint64_t application_id, std::span<std::uint8_t> control_buffer,
                      std::size_t nacp_size, std::size_t& icon_size) {
    if (application_id == 0 || control_buffer.size() < nacp_size) {
        return;
    }

    TrackedEntry entry{};
    std::uint32_t features = 0;
    {
        auto& state = GetState();
        std::scoped_lock lk{state.mutex};
        const auto it = state.tracked.find(application_id);
        if (it == state.tracked.end()) {
            return;
        }
        entry = it->second;
        features = state.feature_mask;
    }

    bool has_update = (entry.flags & CoreBadge::TileFlagUpdateReady) != 0;
    if (!has_update && entry.min_ver != 0 && nacp_size >= 0x3070) {
        const char* disp_ver = reinterpret_cast<const char*>(control_buffer.data() + 0x3060);
        const std::uint16_t installed_packed = CoreBadge::ParsePackedVersion(disp_ver, 16);
        if (installed_packed != 0 && installed_packed < entry.min_ver) {
            has_update = true;
        }
    }

    const CoreBadge::TileRenderSpec spec{
        .players = entry.players,
        .friends = entry.friends,
        .flags = entry.flags,
        .has_update = has_update,
        .features = features,
    };

    // 1. Decorate hovered title text inside NACP (qlaunch-only).
    CoreBadge::DecorateNacpTitleBanner(control_buffer.data(), nacp_size, spec);

    // 2. Composite badges onto tile JPEG only when at least one visual badge is active.
    if (!CoreBadge::NeedsIconComposite(spec) || icon_size < 4) {
        return;
    }

    const std::size_t icon_cap = control_buffer.size() - nacp_size;
    if (icon_cap < 4 || icon_size > icon_cap) {
        return;
    }

    std::uint8_t* icon_ptr = control_buffer.data() + nacp_size;
    if (icon_ptr[0] != 0xFF || icon_ptr[1] != 0xD8) {
        return;
    }

    int w = 0;
    int h = 0;
    int comp = 0;
    unsigned char* rgb =
        stbi_load_from_memory(icon_ptr, static_cast<int>(icon_size), &w, &h, &comp, STBI_rgb);
    if (rgb == nullptr) {
        return;
    }

    if (w >= 64 && h >= 64 && w <= 512 && h <= 512) {
        CoreBadge::CompositeHomeBadgesRgb(rgb, w, h, spec);

        std::vector<std::uint8_t> encoded;
        encoded.reserve(icon_size + 4096);
        bool written = false;
        for (const int quality : {85, 72, 60}) {
            encoded.clear();
            if (stbi_write_jpg_to_func(JpgWriteCallback, &encoded, w, h, STBI_rgb, rgb, quality) &&
                !encoded.empty() && encoded.size() <= icon_cap) {
                std::memcpy(icon_ptr, encoded.data(), encoded.size());
                if (encoded.size() < icon_cap) {
                    std::memset(icon_ptr + encoded.size(), 0, icon_cap - encoded.size());
                }
                icon_size = encoded.size();
                written = true;
                break;
            }
        }
        if (!written) {
            LOG_DEBUG(Service_NS,
                      "[OpenPak] HOME badge JPEG exceeded buffer cap ({} bytes) for {:016X}",
                      icon_cap, application_id);
        }
    }

    stbi_image_free(rgb);
}

bool ParseSwitchHomeJson(std::string_view json_text, SyncSnapshot& out) {
    out.entries.clear();
    out.events.clear();
    if (json_text.empty()) {
        return false;
    }

    const auto root = nlohmann::json::parse(json_text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return false;
    }
    const auto titles_it = root.find("titles");
    if (titles_it == root.end() || !titles_it->is_array()) {
        return false;
    }

    for (const auto& item : *titles_it) {
        if (!item.is_object()) {
            continue;
        }
        const auto tid_it = item.find("title_id");
        if (tid_it == item.end() || !tid_it->is_string()) {
            continue;
        }
        std::uint64_t tid = 0;
        if (!ParseHexU64(tid_it->get_ref<const std::string&>(), tid)) {
            continue;
        }

        std::uint32_t players = 0;
        if (const auto p_it = item.find("players");
            p_it != item.end() && p_it->is_number_integer()) {
            const auto v = p_it->get<std::int64_t>();
            if (v > 0) {
                players = v > 0xFFFFFFFFLL ? 0xFFFFFFFFU : static_cast<std::uint32_t>(v);
            }
        }

        std::uint8_t flags = 0;
        if (const auto it = item.find("supported");
            it != item.end() && it->is_boolean() && it->get<bool>()) {
            flags |= CoreBadge::TileFlagSupported;
        }
        if (const auto it = item.find("event");
            it != item.end() && it->is_boolean() && it->get<bool>()) {
            flags |= CoreBadge::TileFlagEventLive;
        }
        if (const auto it = item.find("update");
            it != item.end() && it->is_boolean() && it->get<bool>()) {
            flags |= CoreBadge::TileFlagUpdateReady;
        }

        std::uint16_t min_ver = 0;
        if (const auto it = item.find("ver"); it != item.end() && it->is_string()) {
            const auto& vs = it->get_ref<const std::string&>();
            min_ver = CoreBadge::ParsePackedVersion(vs.c_str(), vs.size());
        }

        if (players == 0 && flags == 0 && min_ver == 0) {
            continue;
        }

        bool merged = false;
        for (auto& existing : out.entries) {
            if (existing.title_id == tid) {
                const std::uint64_t sum =
                    static_cast<std::uint64_t>(existing.players) + players;
                existing.players =
                    sum > 0xFFFFFFFFULL ? 0xFFFFFFFFU : static_cast<std::uint32_t>(sum);
                existing.flags |= flags;
                if (min_ver > existing.min_ver) {
                    existing.min_ver = min_ver;
                }
                merged = true;
                break;
            }
        }
        if (!merged && out.entries.size() < CoreBadge::MaxCountEntries) {
            out.entries.push_back(CoreBadge::OnlineCountEntry{
                .title_id = tid,
                .players = players,
                .friends = 0,
                .flags = flags,
                .min_ver = min_ver,
            });
        }
    }

    if (const auto ev_it = root.find("events"); ev_it != root.end() && ev_it->is_array()) {
        for (const auto& ev : *ev_it) {
            if (!ev.is_object()) {
                continue;
            }
            const auto id_it = ev.find("id");
            const auto tid_it = ev.find("title_id");
            if (id_it == ev.end() || !id_it->is_string() || tid_it == ev.end() ||
                !tid_it->is_string()) {
                continue;
            }
            const auto& id = id_it->get_ref<const std::string&>();
            std::uint64_t tid = 0;
            if (id.empty() || !ParseHexU64(tid_it->get_ref<const std::string&>(), tid)) {
                continue;
            }
            std::string title = "OpenPak Live Event";
            if (const auto t_it = ev.find("title");
                t_it != ev.end() && t_it->is_string() && !t_it->get_ref<const std::string&>().empty()) {
                title = t_it->get_ref<const std::string&>();
            }
            out.events.push_back(HomeEvent{
                .id = id,
                .title_id = tid,
                .title = std::move(title),
            });
        }
    }

    return true;
}

bool ParseStatusFallbackJson(std::string_view json_text, SyncSnapshot& out) {
    out.entries.clear();
    out.events.clear();
    if (json_text.empty()) {
        return false;
    }

    const auto root = nlohmann::json::parse(json_text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return false;
    }
    const auto titles_it = root.find("titles");
    if (titles_it == root.end() || !titles_it->is_array()) {
        return false;
    }

    for (const auto& item : *titles_it) {
        if (!item.is_object()) {
            continue;
        }
        const auto ns_it = item.find("namespace");
        const auto tid_it = item.find("title_id");
        const auto p_it = item.find("players");
        if (ns_it == item.end() || !ns_it->is_string() ||
            ns_it->get_ref<const std::string&>() != "switch") {
            continue;
        }
        if (tid_it == item.end() || !tid_it->is_string() || p_it == item.end() ||
            !p_it->is_number_integer()) {
            continue;
        }
        const auto v = p_it->get<std::int64_t>();
        if (v <= 0) {
            continue;
        }
        std::uint64_t tid = 0;
        if (!ParseHexU64(tid_it->get_ref<const std::string&>(), tid)) {
            continue;
        }
        const std::uint32_t players =
            v > 0xFFFFFFFFLL ? 0xFFFFFFFFU : static_cast<std::uint32_t>(v);

        bool merged = false;
        for (auto& existing : out.entries) {
            if (existing.title_id == tid) {
                const std::uint64_t sum =
                    static_cast<std::uint64_t>(existing.players) + players;
                existing.players =
                    sum > 0xFFFFFFFFULL ? 0xFFFFFFFFU : static_cast<std::uint32_t>(sum);
                merged = true;
                break;
            }
        }
        if (!merged && out.entries.size() < CoreBadge::MaxCountEntries) {
            out.entries.push_back(CoreBadge::OnlineCountEntry{
                .title_id = tid,
                .players = players,
                .friends = 0,
                .flags = CoreBadge::TileFlagSupported,
                .min_ver = 0,
            });
        }
    }

    return true;
}

std::string BuildInstalledPayloadJson(
    std::span<const std::pair<std::uint64_t, std::uint32_t>> installed) {
    nlohmann::json obj = nlohmann::json::object();
    for (const auto& [tid, ver] : installed) {
        if (tid == 0) {
            continue;
        }
        obj[fmt::format("{:016x}", tid)] = ver;
    }
    return nlohmann::json{{"installed", std::move(obj)}}.dump();
}

void ApplySnapshotForTest(const SyncSnapshot& snapshot,
                          std::span<const OpenPak::Baas::Friend> friends,
                          std::uint32_t feature_mask) {
    auto& state = GetState();
    std::scoped_lock lk{state.mutex};
    state.server_entries = snapshot.entries;
    ReconcileLocked(state, friends, feature_mask);
}

void ResetForTest() {
    Stop();
    auto& state = GetState();
    std::scoped_lock lk{state.mutex};
    state.server_entries.clear();
    state.tracked.clear();
    state.feature_mask = CoreBadge::DefaultFeatureFlags;
    state.has_synced = false;
    state.events_seeded = false;
    state.seen_event_ids.clear();
    state.toast_seq = 1;
}

} // namespace OpenPak::HomeBadges
