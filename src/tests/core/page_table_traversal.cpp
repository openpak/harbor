// SPDX-FileCopyrightText: Copyright 2026 OpenPak Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include "common/page_table.h"
#include "core/hle/kernel/k_page_table_base.h"

namespace Kernel {

namespace {

constexpr std::size_t kPageBits = 12;
constexpr std::size_t kPageSize = std::size_t{1} << kPageBits;

// Align backing storage to PageSize so Common::PageTable::PageEntryData's biased pointer
// encoding (backing_ptr - (page << 12)) preserves the lower 12 bits cleanly.
struct alignas(kPageSize) BackingPages {
    std::array<u8, kPageSize * 4> data{};
};

void MapPage(Common::PageTable& pt, u64 guest_page, u8* backing_page) {
    const auto biased = reinterpret_cast<uintptr_t>(backing_page) - (guest_page << kPageBits);
    pt.entries.GetAndFault(guest_page).Store(false, Common::PageType::Memory, 0, biased);
}

} // namespace

TEST_CASE("PageTable traversal aligns subsequent pages after an unaligned start",
          "[core][kernel][page_table]") {
    BackingPages backing{};
    Common::PageTable pt{};
    pt.Resize(20, kPageBits);

    constexpr u64 base_page = 0x10;
    u8* const page0 = backing.data.data() + 0 * kPageSize;
    u8* const page1 = backing.data.data() + 1 * kPageSize;
    u8* const page2 = backing.data.data() + 3 * kPageSize; // intentionally non-contiguous

    MapPage(pt, base_page + 0, page0);
    MapPage(pt, base_page + 1, page1);
    MapPage(pt, base_page + 2, page2);

    // Mirrors Grounded's FOnlineFriendsSwitch::ReadFriendsList stack buffer at +0xc78 crossing
    // into the top stack page during guest-to-guest IPC CopyMemoryFromUserToLinear.
    const Common::ProcessAddress start_addr{(base_page << kPageBits) + 0xc78};

    Common::PageTable::TraversalContext ctx{};
    uintptr_t host_addr = 0;

    REQUIRE(KPageTableBase::BeginTraversalHostAddr(pt, &host_addr, &ctx, start_addr));
    REQUIRE(host_addr == reinterpret_cast<uintptr_t>(page0 + 0xc78));

    REQUIRE(KPageTableBase::ContinueTraversalHostAddr(pt, &host_addr, &ctx));
    REQUIRE(host_addr == reinterpret_cast<uintptr_t>(page1));

    REQUIRE(KPageTableBase::ContinueTraversalHostAddr(pt, &host_addr, &ctx));
    REQUIRE(host_addr == reinterpret_cast<uintptr_t>(page2));
}

TEST_CASE("PageTable traversal skips unmapped page and stays page-aligned",
          "[core][kernel][page_table]") {
    BackingPages backing{};
    Common::PageTable pt{};
    pt.Resize(20, kPageBits);

    constexpr u64 base_page = 0x20;
    u8* const page0 = backing.data.data() + 0 * kPageSize;
    u8* const page2 = backing.data.data() + 2 * kPageSize;

    MapPage(pt, base_page + 0, page0);
    // base_page + 1 intentionally unmapped
    MapPage(pt, base_page + 2, page2);

    const Common::ProcessAddress start_addr{(base_page << kPageBits) + 0x550};

    Common::PageTable::TraversalContext ctx{};
    uintptr_t host_addr = 0;

    REQUIRE(KPageTableBase::BeginTraversalHostAddr(pt, &host_addr, &ctx, start_addr));
    REQUIRE(host_addr == reinterpret_cast<uintptr_t>(page0 + 0x550));

    REQUIRE_FALSE(KPageTableBase::ContinueTraversalHostAddr(pt, &host_addr, &ctx));
    REQUIRE(host_addr == 0);

    REQUIRE(KPageTableBase::ContinueTraversalHostAddr(pt, &host_addr, &ctx));
    REQUIRE(host_addr == reinterpret_cast<uintptr_t>(page2));
}

TEST_CASE("PageTable unaligned cross-page copy preserves tail of second page",
          "[core][kernel][page_table]") {
    BackingPages backing{};
    std::memset(backing.data.data(), 0xAA, backing.data.size());

    Common::PageTable pt{};
    pt.Resize(20, kPageBits);

    constexpr u64 base_page = 0x30;
    u8* const page0 = backing.data.data() + 0 * kPageSize;
    u8* const page1 = backing.data.data() + 2 * kPageSize; // non-contiguous backing

    MapPage(pt, base_page + 0, page0);
    MapPage(pt, base_page + 1, page1);

    constexpr std::size_t copy_offset = 0xc78;
    constexpr std::size_t copy_size = 0x960;
    const Common::ProcessAddress start_addr{(base_page << kPageBits) + copy_offset};

    Common::PageTable::TraversalContext ctx{};
    uintptr_t cur_addr = 0;
    REQUIRE(KPageTableBase::BeginTraversalHostAddr(pt, &cur_addr, &ctx, start_addr));

    // Mirror CopyMemoryFromUserToLinear's multi-page copy loop using the traversal results.
    std::size_t cur_size = kPageSize - (cur_addr & (kPageSize - 1));
    std::size_t tot_size = cur_size;
    while (tot_size < copy_size) {
        uintptr_t next_addr = 0;
        REQUIRE(KPageTableBase::ContinueTraversalHostAddr(pt, &next_addr, &ctx));
        if (next_addr != cur_addr + cur_size) {
            std::memset(reinterpret_cast<void*>(cur_addr), 0x00, cur_size);
            cur_addr = next_addr;
            cur_size = kPageSize;
        } else {
            cur_size += kPageSize;
        }
        tot_size += kPageSize;
    }
    if (tot_size > copy_size) {
        cur_size -= (tot_size - copy_size);
    }
    std::memset(reinterpret_cast<void*>(cur_addr), 0x00, cur_size);

    // Bytes [0..0xc77] of page0 must be untouched, [0xc78..0xfff] zeroed.
    for (std::size_t i = 0; i < copy_offset; ++i) {
        REQUIRE(page0[i] == 0xAA);
    }
    for (std::size_t i = copy_offset; i < kPageSize; ++i) {
        REQUIRE(page0[i] == 0x00);
    }

    // Bytes [0..0x5d7] of page1 must be zeroed, [0x5d8..0xfff] untouched (previously [0xc78..0xfff]
    // was clobbered when ContinueTraversal kept the 0xc78 sub-page offset).
    constexpr std::size_t page1_written = copy_size - (kPageSize - copy_offset);
    static_assert(page1_written == 0x5d8);
    for (std::size_t i = 0; i < page1_written; ++i) {
        REQUIRE(page1[i] == 0x00);
    }
    for (std::size_t i = page1_written; i < kPageSize; ++i) {
        REQUIRE(page1[i] == 0xAA);
    }
}

} // namespace Kernel
