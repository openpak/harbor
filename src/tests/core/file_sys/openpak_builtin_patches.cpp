// SPDX-FileCopyrightText: Copyright 2026 OpenPak
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/file_sys/openpak_builtin_patches.h"

namespace FileSys::OpenPakBuiltinPatches {

TEST_CASE("OpenPakBuiltinPatches Grounded v1.13 friend user-info deadlock patch",
          "[core][file_sys][openpak]") {
    const Patch* patch = Find("b46b22d9ac7e567bed7f1330b017c10700000000");
    REQUIRE(patch != nullptr);
    CHECK(patch->checked_offset == 0x2265884);
    CHECK(patch->checked_size == 16);

    constexpr std::array<u8, 16> expected_orig{
        0xAA, 0xFF, 0xFF, 0x35, 0x20, 0x01, 0x00, 0x54,
        0x60, 0x02, 0x00, 0x12, 0xF4, 0x4F, 0x49, 0xA9,
    };

    std::vector<u8> nso(0x2265900, 0);
    // Wrong bytes must be rejected without modifying the buffer.
    CHECK_FALSE(Apply(*patch, nso));
    CHECK(nso[0x226588C] == 0);

    // Matching original bytes must apply the single-instruction patch at 0x226588C.
    std::copy(expected_orig.begin(), expected_orig.end(), nso.begin() + 0x2265884);
    REQUIRE(Apply(*patch, nso));

    // Only bytes [0x226588C..0x2265890) change from `and w0, w19, #0x1` to `mov w0, wzr`.
    CHECK(nso[0x226588C] == 0xE0);
    CHECK(nso[0x226588D] == 0x03);
    CHECK(nso[0x226588E] == 0x1F);
    CHECK(nso[0x226588F] == 0x2A);
    CHECK(std::equal(expected_orig.begin(), expected_orig.begin() + 8, nso.begin() + 0x2265884));
    CHECK(std::equal(expected_orig.begin() + 12, expected_orig.end(), nso.begin() + 0x2265890));
}

} // namespace FileSys::OpenPakBuiltinPatches
