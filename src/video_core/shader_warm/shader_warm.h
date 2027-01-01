// SPDX-FileCopyrightText: Copyright 2026 OpenPak Harbor
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

#include "common/common_types.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/program_header.h"
#include "shader_recompiler/stage.h"

namespace VideoCommon::ShaderWarm {

constexpr u32 WarmFormatVersion = 1;

// Switch 1 NVN control & GLSLC code header constants.
constexpr u32 NvnControlMagic = 0x98761234u;
constexpr u32 NvnControlVersionNx1 = 1u;
constexpr size_t NvnControlMinSize = 0x758u;
constexpr size_t NvnControlStandardSize = 0x880u;
constexpr size_t NvnControlOffsetC1 = 0x700u;
constexpr size_t NvnControlOffsetCodeLength = 0x704u;
constexpr size_t NvnControlOffsetStage = 0x714u;
constexpr size_t NvnControlOffsetWorkgroup = 0x748u;
constexpr size_t NvnControlOffsetSharedMemory = 0x754u;

constexpr size_t NvnCodeHeaderSize = 0x30u;
constexpr u32 NvnGraphicsCodeMagic = 0x12345678u;
constexpr u32 NvnComputeCodeMagic = 0x12345679u;

constexpr size_t MaxWarmShaderBytes = 0x100000u; // 1 MiB, matches GenericEnvironment::MAXIMUM_SIZE
constexpr size_t MaxWarmShaderWords = MaxWarmShaderBytes / sizeof(u64);

/// Self-contained Switch 1 Maxwell shader program captured from NVN load time or warm-shaders.bin.
struct WarmShaderRecord {
    Shader::Stage stage{Shader::Stage::VertexB};
    u64 unique_hash{};
    u32 local_memory_size{};
    u32 shared_memory_size{};
    std::array<u32, 3> workgroup_size{1, 1, 1};
    u32 texture_bound{2};
    Shader::ProgramHeader sph{};
    /// Maxwell 64-bit instruction words (starts with 80-byte ProgramHeader for graphics stages).
    std::vector<u64> code;

    [[nodiscard]] bool IsCompute() const noexcept {
        return stage == Shader::Stage::Compute;
    }

    [[nodiscard]] bool IsGraphics() const noexcept {
        return !IsCompute();
    }
};

/// Fingerprint of the warm file and host GPU driver/configuration used for .done and .progress
/// completion markers (Lichii-style driver-change invalidation).
struct WarmStamp {
    u64 warm_file_size{};
    u64 warm_file_hash{};
    u32 driver_id{};
    u32 driver_version{};
    u32 vendor_id{};
    u32 device_id{};
    u32 pipeline_cache_version{};
    u32 feature_flags{};

    [[nodiscard]] bool operator==(const WarmStamp&) const noexcept = default;
};

/// Speculative Shader::Environment for pre-warming Switch 1 Maxwell shaders without live draw
/// state (Lichii-style GuessMissing semantics: returns safe defaults for unknown cbuf/texture
/// reads and tracks whether any read was guessed).
class WarmEnvironment final : public Shader::Environment {
public:
    explicit WarmEnvironment(const WarmShaderRecord& record_);
    ~WarmEnvironment() override = default;

    [[nodiscard]] u64 ReadInstruction(u32 address) override;
    [[nodiscard]] u32 ReadCbufValue(u32 cbuf_index, u32 cbuf_offset) override;
    [[nodiscard]] u32 ReadStorageBufferValue(u32 cbuf_index, u32 cbuf_offset,
                                             u32 byte_offset) override;
    [[nodiscard]] Shader::TextureType ReadTextureType(u32 raw_handle) override;
    [[nodiscard]] Shader::TexturePixelFormat ReadTexturePixelFormat(u32 raw_handle) override;
    [[nodiscard]] bool IsTexturePixelFormatInteger(u32 raw_handle) override;
    [[nodiscard]] u32 ReadViewportTransformState() override;
    [[nodiscard]] u32 TextureBoundBuffer() const override;
    [[nodiscard]] u32 LocalMemorySize() const override;
    [[nodiscard]] u32 SharedMemorySize() const override;
    [[nodiscard]] std::array<u32, 3> WorkgroupSize() const override;
    [[nodiscard]] bool HasHLEMacroState() const override {
        return false;
    }
    [[nodiscard]] std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(
        u32 bank, u32 offset) override {
        return std::nullopt;
    }
    void Dump(u64 pipeline_hash, u64 shader_hash) override {}

    [[nodiscard]] bool HadGuessedReads() const noexcept {
        return guessed_reads;
    }

private:
    const WarmShaderRecord& record;
    bool guessed_reads{false};
};

/// Parses Switch 1 NVN shader code (at `NVNshaderData::data`) and optional control section (at
/// `NVNshaderData::control`) into a validated `WarmShaderRecord`. Returns `std::nullopt` if the
/// data is truncated, malformed, or not a recognized Maxwell graphics/compute program.
[[nodiscard]] std::optional<WarmShaderRecord> ParseNvnShaderData(
    std::span<const u8> code_bytes, std::span<const u8> control_bytes);

/// Computes the per-title shader warm file paths under `<ShaderDir>/<title_id:016x>/`.
[[nodiscard]] std::filesystem::path WarmFilePath(u64 title_id);
[[nodiscard]] std::filesystem::path WarmDonePath(const std::filesystem::path& warm_file);
[[nodiscard]] std::filesystem::path WarmProgressPath(const std::filesystem::path& warm_file);

/// Computes `(file_size, CityHash64(contents))` for `warm_file`, or `std::nullopt` if missing.
[[nodiscard]] std::optional<std::pair<u64, u64>> HashWarmFile(
    const std::filesystem::path& warm_file);

/// Appends one `WarmShaderRecord` to `warm_file` (creating the file & header if needed).
bool AppendWarmRecord(const std::filesystem::path& warm_file, const WarmShaderRecord& record);

/// Loads all valid, deduplicated records from `warm_file`. Truncated trailing records are ignored
/// safely without discarding prior entries.
[[nodiscard]] std::vector<WarmShaderRecord> ReadWarmRecords(const std::filesystem::path& warm_file);

/// Completion marker (.done) helpers.
[[nodiscard]] std::optional<WarmStamp> ReadWarmDone(const std::filesystem::path& warm_file);
bool WriteWarmDone(const std::filesystem::path& warm_file, const WarmStamp& stamp);

/// Partial progress (.progress) helpers used when pre-warming is skipped/cancelled mid-boot.
[[nodiscard]] std::unordered_set<u64> ReadWarmProgress(const std::filesystem::path& warm_file,
                                                       const WarmStamp& expected_stamp);
bool WriteWarmProgress(const std::filesystem::path& warm_file, const WarmStamp& stamp,
                       const std::unordered_set<u64>& built_hashes);

/// Deletes warm-shaders.bin, .done, .progress, and leftover temporary files for `title_id`.
bool DeleteWarmFiles(u64 title_id, std::string* error = nullptr);
bool DeleteWarmFilesAt(const std::filesystem::path& warm_file, std::string* error = nullptr);

/// Skip signal for cancelling an in-progress boot pre-warm pass without stopping game launch.
void RequestSkipWarm() noexcept;
[[nodiscard]] bool TakeSkipWarm() noexcept;
[[nodiscard]] bool IsSkipWarmRequested() noexcept;
void ClearSkipWarm() noexcept;

/// Optional environment override (`HARBOR_SHADER_PREWARM=0|1|2`) for diagnostics/testing.
/// Returns `std::nullopt` when unset.
[[nodiscard]] std::optional<u32> EnvPrewarmModeOverride();

} // namespace VideoCommon::ShaderWarm
