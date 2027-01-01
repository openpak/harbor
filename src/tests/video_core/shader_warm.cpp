// SPDX-FileCopyrightText: Copyright 2026 OpenPak Harbor
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_set>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/cityhash.h"
#include "shader_recompiler/exception.h"
#include "video_core/shader_warm/shader_warm.h"

namespace {

using namespace VideoCommon::ShaderWarm;

constexpr u64 TEST_NOP_INST = 0x50B0000000070F00ULL;
constexpr u64 TEST_SELF_BRANCH_A = 0xE2400FFFFF87000FULL;

std::vector<u8> MakeNvnControl(u32 nvn_stage, u32 code_length,
                               std::array<u32, 3> workgroup = {1, 1, 1},
                               u32 shared_memory = 0) {
    std::vector<u8> ctl(NvnControlStandardSize, 0);
    auto put32 = [&](size_t off, u32 val) { std::memcpy(ctl.data() + off, &val, sizeof(val)); };
    put32(0x000, NvnControlMagic);
    put32(0x004, NvnControlVersionNx1);
    put32(NvnControlOffsetC1, code_length);
    put32(NvnControlOffsetCodeLength, code_length);
    put32(NvnControlOffsetStage, nvn_stage);
    put32(NvnControlOffsetWorkgroup + 0, workgroup[0]);
    put32(NvnControlOffsetWorkgroup + 4, workgroup[1]);
    put32(NvnControlOffsetWorkgroup + 8, workgroup[2]);
    put32(NvnControlOffsetSharedMemory, shared_memory);
    return ctl;
}

std::vector<u8> MakeGraphicsCode(u32 sph_type, u32 shader_type, u32 local_low, u32 local_crs,
                                 bool with_nvn_header) {
    Shader::ProgramHeader sph{};
    sph.common0.sph_type.Assign(sph_type);
    sph.common0.version.Assign(3);
    sph.common0.shader_type.Assign(shader_type);
    sph.common1.shader_local_memory_low_size.Assign(local_low);
    sph.common3.shader_local_memory_crs_size.Assign(local_crs);

    const std::array<u64, 3> body{TEST_NOP_INST, TEST_NOP_INST, TEST_SELF_BRANCH_A};
    const size_t prefix = with_nvn_header ? NvnCodeHeaderSize : 0;
    std::vector<u8> out(prefix + sizeof(sph) + body.size() * sizeof(u64), 0);
    if (with_nvn_header) {
        const u32 magic = NvnGraphicsCodeMagic;
        std::memcpy(out.data(), &magic, sizeof(magic));
    }
    std::memcpy(out.data() + prefix, &sph, sizeof(sph));
    std::memcpy(out.data() + prefix + sizeof(sph), body.data(), body.size() * sizeof(u64));
    return out;
}

std::vector<u8> MakeComputeCode(bool with_nvn_header) {
    const std::array<u64, 3> body{TEST_NOP_INST, TEST_NOP_INST, TEST_SELF_BRANCH_A};
    const size_t prefix = with_nvn_header ? NvnCodeHeaderSize : 0;
    std::vector<u8> out(prefix + body.size() * sizeof(u64), 0);
    if (with_nvn_header) {
        const u32 magic = NvnComputeCodeMagic;
        std::memcpy(out.data(), &magic, sizeof(magic));
    }
    std::memcpy(out.data() + prefix, body.data(), body.size() * sizeof(u64));
    return out;
}

std::filesystem::path MakeTestDir(std::string_view tag) {
    auto dir = std::filesystem::current_path() / "harbor_shader_warm_test" / tag;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

} // namespace

TEST_CASE("ShaderWarm: ParseNvnShaderData graphics with and without NVN header", "[video_core]") {
    const auto with_hdr = MakeGraphicsCode(1, 1, 64, 16, true);
    const auto without_hdr = MakeGraphicsCode(1, 1, 64, 16, false);
    const auto ctl = MakeNvnControl(0, static_cast<u32>(with_hdr.size()));

    const auto parsed_a = ParseNvnShaderData(with_hdr, ctl);
    REQUIRE(parsed_a.has_value());
    CHECK(parsed_a->stage == Shader::Stage::VertexB);
    CHECK(parsed_a->local_memory_size == 80u);
    CHECK(parsed_a->texture_bound == 2u);
    CHECK(parsed_a->code.size() == (sizeof(Shader::ProgramHeader) / sizeof(u64)) + 3);

    const auto parsed_b = ParseNvnShaderData(without_hdr, {});
    REQUIRE(parsed_b.has_value());
    CHECK(parsed_b->stage == Shader::Stage::VertexB);
    CHECK(parsed_b->unique_hash == parsed_a->unique_hash);
    CHECK(parsed_b->code == parsed_a->code);

    // Hash matches GenericEnvironment::Analyze() (SPH + body before SELF_BRANCH).
    const size_t expected_hash_len = sizeof(Shader::ProgramHeader) + 2 * sizeof(u64);
    const u64 expected_hash = Common::CityHash64(
        reinterpret_cast<const char*>(without_hdr.data()), expected_hash_len);
    CHECK(parsed_a->unique_hash == expected_hash);

    // Fragment stage (sph_type = 2, shader_type = 5, NVN stage = 1).
    const auto frag = MakeGraphicsCode(2, 5, 32, 0, true);
    const auto frag_ctl = MakeNvnControl(1, static_cast<u32>(frag.size()));
    const auto parsed_frag = ParseNvnShaderData(frag, frag_ctl);
    REQUIRE(parsed_frag.has_value());
    CHECK(parsed_frag->stage == Shader::Stage::Fragment);
    CHECK(parsed_frag->local_memory_size == 32u);

    // Stage disagreement between control and SPH must be rejected.
    const auto wrong_ctl = MakeNvnControl(0, static_cast<u32>(frag.size()));
    CHECK_FALSE(ParseNvnShaderData(frag, wrong_ctl).has_value());
}

TEST_CASE("ShaderWarm: ParseNvnShaderData compute and malformed rejection", "[video_core]") {
    const auto cs_code = MakeComputeCode(true);
    const auto cs_ctl = MakeNvnControl(5, static_cast<u32>(cs_code.size()), {8, 4, 2}, 4096);

    const auto parsed = ParseNvnShaderData(cs_code, cs_ctl);
    REQUIRE(parsed.has_value());
    CHECK(parsed->IsCompute());
    CHECK(parsed->workgroup_size == std::array<u32, 3>{8, 4, 2});
    CHECK(parsed->shared_memory_size == 4096u);
    CHECK(parsed->code.size() == 3u);

    // Reject empty, truncated, or zeroed garbage buffers.
    CHECK_FALSE(ParseNvnShaderData({}, {}).has_value());
    const std::vector<u8> junk(256, 0);
    CHECK_FALSE(ParseNvnShaderData(junk, {}).has_value());

    // Compute control paired with graphics code magic must fail.
    const auto gfx_code = MakeGraphicsCode(1, 1, 0, 0, true);
    CHECK_FALSE(ParseNvnShaderData(gfx_code, cs_ctl).has_value());
}

TEST_CASE("ShaderWarm: WarmEnvironment reads and guesses missing state", "[video_core]") {
    const auto cs_code = MakeComputeCode(true);
    const auto cs_ctl = MakeNvnControl(5, static_cast<u32>(cs_code.size()), {16, 1, 1}, 2048);
    const auto rec = ParseNvnShaderData(cs_code, cs_ctl);
    REQUIRE(rec.has_value());

    WarmEnvironment env{*rec};
    CHECK(env.ShaderStage() == Shader::Stage::Compute);
    CHECK(env.StartAddress() == 0u);
    CHECK(env.WorkgroupSize() == std::array<u32, 3>{16, 1, 1});
    CHECK(env.SharedMemorySize() == 2048u);
    CHECK(env.TextureBoundBuffer() == 2u);
    CHECK(env.IsProprietaryDriver());
    CHECK_FALSE(env.HadGuessedReads());

    CHECK(env.ReadInstruction(0) == TEST_NOP_INST);
    CHECK(env.ReadInstruction(16) == TEST_SELF_BRANCH_A);
    CHECK_THROWS_AS(env.ReadInstruction(24), Shader::LogicError);
    CHECK_THROWS_AS(env.ReadInstruction(4), Shader::LogicError);

    CHECK(env.ReadCbufValue(2, 0x10) == 0u);
    CHECK(env.HadGuessedReads());
    CHECK(env.ReadTextureType(42) == Shader::TextureType::Color2D);
    CHECK(env.ReadTexturePixelFormat(42) == Shader::TexturePixelFormat::A8B8G8R8_UNORM);
    CHECK_FALSE(env.IsTexturePixelFormatInteger(42));
}

TEST_CASE("ShaderWarm: warm-shaders.bin persistence, .done and .progress markers", "[video_core]") {
    const auto dir = MakeTestDir("persistence");
    const auto warm_file = dir / "warm-shaders.bin";

    const auto vs = ParseNvnShaderData(MakeGraphicsCode(1, 1, 16, 0, false), {});
    const auto cs = ParseNvnShaderData(
        MakeComputeCode(true), MakeNvnControl(5, 0x30 + 24, {8, 8, 1}, 1024));
    REQUIRE(vs.has_value());
    REQUIRE(cs.has_value());

    REQUIRE(AppendWarmRecord(warm_file, *vs));
    REQUIRE(AppendWarmRecord(warm_file, *vs)); // duplicate should deduplicate on read
    REQUIRE(AppendWarmRecord(warm_file, *cs));

    // Append a truncated trailing record to verify crash resilience.
    {
        std::ofstream trunc(warm_file, std::ios::binary | std::ios::app);
        const std::array<char, 11> garbage{'x', 'y', 'z', 1, 2, 3, 4, 5, 6, 7, 8};
        trunc.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
    }

    const auto loaded = ReadWarmRecords(warm_file);
    REQUIRE(loaded.size() == 2u);
    CHECK(loaded[0].unique_hash == vs->unique_hash);
    CHECK(loaded[0].stage == Shader::Stage::VertexB);
    CHECK(loaded[1].unique_hash == cs->unique_hash);
    CHECK(loaded[1].stage == Shader::Stage::Compute);
    CHECK(loaded[1].workgroup_size == std::array<u32, 3>{8, 8, 1});

    const auto file_hash = HashWarmFile(warm_file);
    REQUIRE(file_hash.has_value());

    WarmStamp stamp{
        .warm_file_size = file_hash->first,
        .warm_file_hash = file_hash->second,
        .driver_id = 18,
        .driver_version = 100,
        .vendor_id = 0x5143,
        .device_id = 0x07400001,
        .pipeline_cache_version = 19,
        .feature_flags = 1,
    };

    // Progress save & resume on matching stamp, ignored on mismatched driver.
    const std::unordered_set<u64> partial{vs->unique_hash};
    REQUIRE(WriteWarmProgress(warm_file, stamp, partial));
    const auto resumed = ReadWarmProgress(warm_file, stamp);
    CHECK(resumed.size() == 1u);
    CHECK(resumed.contains(vs->unique_hash));

    WarmStamp newer_driver = stamp;
    newer_driver.driver_version = 101;
    CHECK(ReadWarmProgress(warm_file, newer_driver).empty());

    // Writing .done clears .progress and matches only the exact stamp.
    REQUIRE(WriteWarmDone(warm_file, stamp));
    CHECK_FALSE(std::filesystem::exists(WarmProgressPath(warm_file)));
    const auto done_stamp = ReadWarmDone(warm_file);
    REQUIRE(done_stamp.has_value());
    CHECK(*done_stamp == stamp);
    CHECK_FALSE(*done_stamp == newer_driver);

    // Skip flag semantics.
    ClearSkipWarm();
    CHECK_FALSE(IsSkipWarmRequested());
    RequestSkipWarm();
    CHECK(IsSkipWarmRequested());
    CHECK(TakeSkipWarm());
    CHECK_FALSE(IsSkipWarmRequested());

    // DeleteWarmFilesAt cleans up all warm artifacts.
    std::string err;
    CHECK(DeleteWarmFilesAt(warm_file, &err));
    CHECK(err.empty());
    CHECK_FALSE(std::filesystem::exists(warm_file));
    CHECK_FALSE(std::filesystem::exists(WarmDonePath(warm_file)));

    std::error_code ec;
    std::filesystem::remove_all(dir.parent_path(), ec);
}
