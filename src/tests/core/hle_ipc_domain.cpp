// SPDX-FileCopyrightText: Copyright 2026 OpenPak Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "core/hle/ipc.h"
#include "core/hle/service/hle_ipc.h"

namespace Service {

TEST_CASE("CMIF domain object IDs pack unaligned immediately after out_raw bytes",
          "[core][hle][ipc]") {
    // Reproduces the exact Horizon nn::sf::cmif domain reply layout for acc
    // IManagerForSystemService cmds 132 and 142:
    //   words 0..1  (bytes  0.. 7): CommandHeader
    //   words 2..3  (bytes  8..15): 16-byte alignment padding
    //   words 4..7  (bytes 16..31): DomainMessageHeader (num_objects = 1)
    //   words 8..9  (bytes 32..39): DataPayloadHeader ("SFCO")
    //   words 10..11(bytes 40..47): ResultSuccess
    //   byte  48    (DomainOutHeader + 0x20): bool started = true
    //   bytes 49..52(DomainOutHeader + 0x21): u32_le out_object_id (unaligned)
    constexpr u32 DomainHeaderByte = 16;
    constexpr u32 DataPayloadWord = 10;
    constexpr u32 ResultWords = 2;
    constexpr u32 OutBoolByte = (DataPayloadWord + ResultWords) * sizeof(u32);
    constexpr u32 OutObjectByte = OutBoolByte + sizeof(bool);

    static_assert(OutBoolByte == DomainHeaderByte + 0x20);
    static_assert(OutObjectByte == DomainHeaderByte + 0x21);

    std::array<u32, IPC::COMMAND_BUFFER_LENGTH> cmd_buf{};
    // Pre-fill simulated guest TLS buffer with a stale UUID word at word 13 (e.g. byte 52 = 0x79).
    std::array<u32, IPC::COMMAND_BUFFER_LENGTH> guest_tls{};
    guest_tls[13] = 0xc17c9f79u;

    auto* const cmd_bytes = reinterpret_cast<u8*>(cmd_buf.data());
    cmd_bytes[OutBoolByte] = 1;

    // Simulate a caller whose initial write_size only covered up through word 12 (52 bytes),
    // which used to leave guest_tls[13] untouched so reading bytes 49..52 yielded 0x79000000.
    u32 write_size = 13;
    const std::array<u32, 1> ids{5u};
    WriteDomainObjectIds(cmd_buf, OutObjectByte, ids, write_size);

    REQUIRE(write_size == 14);

    // Copy write_size words into guest TLS, matching HLERequestContext::WriteToOutgoingCommandBuffer.
    std::memcpy(guest_tls.data(), cmd_buf.data(), write_size * sizeof(u32));

    const auto* const tls_bytes = reinterpret_cast<const u8*>(guest_tls.data());
    REQUIRE(tls_bytes[DomainHeaderByte + 0x20] == 1);

    u32_le read_object_id{};
    std::memcpy(&read_object_id, tls_bytes + DomainHeaderByte + 0x21, sizeof(read_object_id));
    REQUIRE(read_object_id == 5u);
}

TEST_CASE("CMIF domain object IDs pack multiple objects at unaligned offset", "[core][hle][ipc]") {
    std::array<u32, IPC::COMMAND_BUFFER_LENGTH> cmd_buf{};
    auto* const cmd_bytes = reinterpret_cast<u8*>(cmd_buf.data());
    cmd_bytes[48] = 0xAA;

    u32 write_size = 13;
    const std::array<u32, 2> ids{0x01020304u, 0x11223344u};
    WriteDomainObjectIds(cmd_buf, 49, ids, write_size);

    // Ends at byte 49 + 8 = 57 -> DivCeil(57, 4) = 15 words.
    REQUIRE(write_size == 15);
    REQUIRE(cmd_bytes[48] == 0xAA);

    u32_le first{};
    u32_le second{};
    std::memcpy(&first, cmd_bytes + 49, sizeof(first));
    std::memcpy(&second, cmd_bytes + 53, sizeof(second));
    REQUIRE(first == 0x01020304u);
    REQUIRE(second == 0x11223344u);
}

TEST_CASE("CMIF domain object IDs at aligned offset do not shrink write_size", "[core][hle][ipc]") {
    std::array<u32, IPC::COMMAND_BUFFER_LENGTH> cmd_buf{};
    u32 write_size = 14;
    const std::array<u32, 1> ids{7u};
    WriteDomainObjectIds(cmd_buf, 48, ids, write_size);

    REQUIRE(write_size == 14);
    REQUIRE(cmd_buf[12] == 7u);
}

} // namespace Service
