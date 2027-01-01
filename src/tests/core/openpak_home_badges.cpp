// SPDX-FileCopyrightText: Copyright 2026 tobagin
// SPDX-License-Identifier: AGPL-3.0-only

#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/stb.h"
#include "core/openpak/home_badges.h"

namespace {

namespace HB = OpenPak::HomeBadges;
namespace CoreBadge = OpenPak::HomeBadgesCore;

void PushBytes(void* ctx, void* data, int size) {
    auto* out = static_cast<std::vector<std::uint8_t>*>(ctx);
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    out->insert(out->end(), bytes, bytes + size);
}

std::vector<std::uint8_t> MakeSolidJpeg(int w, int h, std::uint8_t r, std::uint8_t g,
                                        std::uint8_t b) {
    std::vector<std::uint8_t> rgb(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    for (std::size_t i = 0; i < rgb.size(); i += 3) {
        rgb[i] = r;
        rgb[i + 1] = g;
        rgb[i + 2] = b;
    }
    std::vector<std::uint8_t> jpg;
    REQUIRE(stbi_write_jpg_to_func(PushBytes, &jpg, w, h, 3, rgb.data(), 90) != 0);
    return jpg;
}

} // namespace

TEST_CASE("OpenPak HOME badges JSON parsing and payload builder", "[core][openpak]") {
    HB::SyncSnapshot snap;
    const char* home_json = R"({
        "titles": [
            {"title_id": "0100c2500fc20000", "players": 6, "supported": true, "event": true, "update": false},
            {"title_id": "0100c2500fc20000", "players": 2, "supported": true, "update": true},
            {"title_id": "0100000000010000", "players": 0, "supported": true, "ver": "1.3.0"},
            {"title_id": "bad", "players": 99}
        ],
        "events": [
            {"id": "ev-1", "title_id": "0100c2500fc20000", "title": "Splatfest Weekend"}
        ]
    })";
    REQUIRE(HB::ParseSwitchHomeJson(home_json, snap));
    REQUIRE(snap.entries.size() == 2);
    CHECK(snap.entries[0].title_id == 0x0100C2500FC20000ULL);
    CHECK(snap.entries[0].players == 8);
    CHECK((snap.entries[0].flags & CoreBadge::TileFlagSupported) != 0);
    CHECK((snap.entries[0].flags & CoreBadge::TileFlagEventLive) != 0);
    CHECK((snap.entries[0].flags & CoreBadge::TileFlagUpdateReady) != 0);
    CHECK(snap.entries[1].title_id == 0x0100000000010000ULL);
    CHECK(snap.entries[1].min_ver == CoreBadge::ParsePackedVersion("1.3.0", 5));

    REQUIRE(snap.events.size() == 1);
    CHECK(snap.events[0].id == "ev-1");
    CHECK(snap.events[0].title_id == 0x0100C2500FC20000ULL);
    CHECK(snap.events[0].title == "Splatfest Weekend");

    HB::SyncSnapshot fallback;
    const char* status_json = R"({
        "titles": [
            {"namespace": "switch", "title_id": "0100152000022000", "players": 14},
            {"namespace": "wiiu", "title_id": "000500001010ec00", "players": 9}
        ]
    })";
    REQUIRE(HB::ParseStatusFallbackJson(status_json, fallback));
    REQUIRE(fallback.entries.size() == 1);
    CHECK(fallback.entries[0].title_id == 0x0100152000022000ULL);
    CHECK(fallback.entries[0].players == 14);

    const std::pair<std::uint64_t, std::uint32_t> installed[] = {
        {0x0100C2500FC20000ULL, 655360},
    };
    const std::string body = HB::BuildInstalledPayloadJson(installed);
    CHECK(body.find("\"0100c2500fc20000\":655360") != std::string::npos);
}

TEST_CASE("OpenPak HOME badges friend merging, generation bump, and compositing",
          "[core][openpak]") {
    HB::ResetForTest();

    constexpr std::uint64_t kTitleId = 0x0100C2500FC20000ULL;
    HB::SyncSnapshot snap;
    snap.entries.push_back(CoreBadge::OnlineCountEntry{
        .title_id = kTitleId,
        .players = 5,
        .friends = 0,
        .flags = CoreBadge::TileFlagEventLive | CoreBadge::TileFlagSupported,
        .min_ver = CoreBadge::ParsePackedVersion("2.0.0", 5),
    });

    OpenPak::Baas::Friend friend_playing{};
    friend_playing.id = 42;
    friend_playing.state = 2;
    friend_playing.application_id = kTitleId;
    const OpenPak::Baas::Friend friends[] = {friend_playing};

    HB::ApplySnapshotForTest(snap, friends, CoreBadge::DefaultFeatureFlags);
    const auto gen1 = HB::GetGeneration(kTitleId);
    CHECK(gen1 == 1);

    // Same snapshot & friends -> generation stays stable (no redundant qlaunch reload).
    HB::ApplySnapshotForTest(snap, friends, CoreBadge::DefaultFeatureFlags);
    CHECK(HB::GetGeneration(kTitleId) == gen1);

    // Friend leaves -> generation bumps immediately so qlaunch reloads emerald pill.
    HB::ApplySnapshotForTest(snap, {}, CoreBadge::DefaultFeatureFlags);
    const auto gen2 = HB::GetGeneration(kTitleId);
    CHECK(gen2 != gen1);

    // Re-apply with friend active and verify NACP + JPEG decoration.
    HB::ApplySnapshotForTest(snap, friends, CoreBadge::DefaultFeatureFlags);

    constexpr std::size_t kNacpSize = 0x4000;
    const auto base_jpg = MakeSolidJpeg(256, 256, 20, 20, 20);
    std::vector<std::uint8_t> control(kNacpSize + 0x20000, 0);
    std::memcpy(control.data(), "Splatoon 3", 11);
    std::memcpy(control.data() + 0x3060, "1.0.0", 6); // Older than min_ver 2.0.0 -> update badge!
    std::memcpy(control.data() + kNacpSize, base_jpg.data(), base_jpg.size());

    std::size_t icon_size = base_jpg.size();
    HB::ApplyDecorations(kTitleId, control, kNacpSize, icon_size);

    const std::string title_after(reinterpret_cast<const char*>(control.data()));
    CHECK(title_after ==
          "Splatoon 3 \xC2\xB7 1 friend \xC2\xB7 5 online \xC2\xB7 Event Live! \xC2\xB7 Update available");
    // Empty second language slot remains untouched.
    CHECK(control[0x300] == 0);

    // Output JPEG is valid and decodes cleanly with painted cyan dot + coral event + amber update.
    REQUIRE(icon_size >= 4);
    CHECK(control[kNacpSize] == 0xFF);
    CHECK(control[kNacpSize + 1] == 0xD8);

    int w = 0;
    int h = 0;
    int comp = 0;
    unsigned char* decoded =
        stbi_load_from_memory(control.data() + kNacpSize, static_cast<int>(icon_size), &w, &h,
                              &comp, STBI_rgb);
    REQUIRE(decoded != nullptr);
    CHECK(w == 256);
    CHECK(h == 256);

    // Top-left friend dot center around (31, 31): cyan (high B, high G, low R).
    const auto* dot_px = decoded + (31 * 256 + 31) * 3;
    CHECK(dot_px[2] > 180);
    CHECK(dot_px[1] > 140);
    CHECK(dot_px[0] < 120);

    // Bottom-right amber update badge around (226, 236): high R, medium G, low B.
    const auto* upd_px = decoded + (236 * 256 + 226) * 3;
    CHECK(upd_px[0] > 180);
    CHECK(upd_px[1] > 110);
    CHECK(upd_px[2] < 80);

    stbi_image_free(decoded);

    // Disabling all features bumps generation and leaves JPEG byte-for-byte untouched.
    HB::ApplySnapshotForTest(snap, friends, 0);
    std::vector<std::uint8_t> clean_control(kNacpSize + 0x20000, 0);
    std::memcpy(clean_control.data(), "Splatoon 3", 11);
    std::memcpy(clean_control.data() + kNacpSize, base_jpg.data(), base_jpg.size());
    std::size_t clean_icon_size = base_jpg.size();
    HB::ApplyDecorations(kTitleId, clean_control, kNacpSize, clean_icon_size);
    CHECK(std::string(reinterpret_cast<const char*>(clean_control.data())) == "Splatoon 3");
    CHECK(clean_icon_size == base_jpg.size());
    CHECK(std::memcmp(clean_control.data() + kNacpSize, base_jpg.data(), base_jpg.size()) == 0);

    HB::ResetForTest();
}
