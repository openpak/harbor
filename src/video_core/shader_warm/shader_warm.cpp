// SPDX-FileCopyrightText: Copyright 2026 OpenPak Harbor
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <system_error>
#include <unordered_set>

#include <fmt/format.h>

#include "common/cityhash.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "shader_recompiler/exception.h"
#include "video_core/shader_warm/shader_warm.h"

namespace VideoCommon::ShaderWarm {

namespace {

constexpr std::array<char, 8> WARM_FILE_MAGIC{'H', 'B', 'R', 'W', 'A', 'R', 'M', '1'};
constexpr std::array<char, 8> WARM_DONE_MAGIC{'H', 'B', 'R', 'D', 'O', 'N', 'E', '1'};
constexpr std::array<char, 8> WARM_PROG_MAGIC{'H', 'B', 'R', 'P', 'R', 'O', 'G', '1'};

constexpr u64 SELF_BRANCH_A = 0xE2400FFFFF87000FULL;
constexpr u64 SELF_BRANCH_B = 0xE2400FFFFF07000FULL;
constexpr u64 EXIT_VALUE = 0xE30000000007000FULL;

constexpr u32 MAX_COMPUTE_WORKGROUP_DIM = 1024u;
constexpr u32 MAX_COMPUTE_SHARED_MEMORY = 96u * 1024u;

std::atomic<bool> g_skip_warm{false};

template <typename T>
T ReadLe(std::span<const u8> data, size_t offset) noexcept {
    T val{};
    std::memcpy(&val, data.data() + offset, sizeof(T));
    return val;
}

std::optional<Shader::Stage> MapNvnStage(u32 nvn_stage) noexcept {
    switch (nvn_stage) {
    case 0:
        return Shader::Stage::VertexB;
    case 1:
        return Shader::Stage::Fragment;
    case 2:
        return Shader::Stage::Geometry;
    case 3:
        return Shader::Stage::TessellationControl;
    case 4:
        return Shader::Stage::TessellationEval;
    case 5:
        return Shader::Stage::Compute;
    default:
        return std::nullopt;
    }
}

std::optional<Shader::Stage> MapSphShaderType(u32 shader_type) noexcept {
    switch (shader_type) {
    case 1:
        return Shader::Stage::VertexB;
    case 2:
        return Shader::Stage::TessellationControl;
    case 3:
        return Shader::Stage::TessellationEval;
    case 4:
        return Shader::Stage::Geometry;
    case 5:
        return Shader::Stage::Fragment;
    default:
        return std::nullopt;
    }
}

struct ParsedControl {
    Shader::Stage stage{Shader::Stage::VertexB};
    u32 c1_offset{};
    u32 code_length{};
    std::array<u32, 3> workgroup{1, 1, 1};
    u32 shared_memory{};
};

std::optional<ParsedControl> ParseNvnControl(std::span<const u8> control) noexcept {
    if (control.size() < NvnControlMinSize) {
        return std::nullopt;
    }
    const u32 magic = ReadLe<u32>(control, 0);
    const u32 version = ReadLe<u32>(control, 4);
    if (magic != NvnControlMagic || version != NvnControlVersionNx1) {
        return std::nullopt;
    }
    const auto stage = MapNvnStage(ReadLe<u32>(control, NvnControlOffsetStage));
    if (!stage) {
        return std::nullopt;
    }
    const u32 c1_offset = ReadLe<u32>(control, NvnControlOffsetC1);
    const u32 code_length = ReadLe<u32>(control, NvnControlOffsetCodeLength);
    if (code_length == 0 || code_length > MaxWarmShaderBytes || c1_offset > code_length) {
        return std::nullopt;
    }
    ParsedControl out{};
    out.stage = *stage;
    out.c1_offset = c1_offset;
    out.code_length = code_length;
    if (*stage == Shader::Stage::Compute) {
        for (size_t i = 0; i < 3; ++i) {
            const u32 dim = ReadLe<u32>(control, NvnControlOffsetWorkgroup + i * sizeof(u32));
            out.workgroup[i] = std::clamp(dim, 1u, MAX_COMPUTE_WORKGROUP_DIM);
        }
        const u32 smem = ReadLe<u32>(control, NvnControlOffsetSharedMemory);
        if (smem <= MAX_COMPUTE_SHARED_MEMORY) {
            out.shared_memory = smem;
        }
    }
    return out;
}

bool WriteFileAtomic(const std::filesystem::path& target, std::span<const u8> bytes) {
    auto tmp = target;
    tmp += ".tmp";
    try {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        if (!file.is_open()) {
            return false;
        }
        file.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
        file.flush();
        if (!file.good()) {
            file.close();
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return false;
        }
        file.close();
        std::error_code ec;
        std::filesystem::rename(tmp, target, ec);
        if (ec) {
            std::filesystem::remove(target, ec);
            ec.clear();
            std::filesystem::rename(tmp, target, ec);
            if (ec) {
                std::filesystem::remove(tmp, ec);
                return false;
            }
        }
        return true;
    } catch (...) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        return false;
    }
}

struct HashStagePair {
    u64 hash;
    u32 stage;
    bool operator==(const HashStagePair&) const noexcept = default;
};

struct HashStagePairHash {
    size_t operator()(const HashStagePair& p) const noexcept {
        return static_cast<size_t>(p.hash ^ (static_cast<u64>(p.stage) * 0x9e3779b97f4a7c15ULL));
    }
};

} // namespace

WarmEnvironment::WarmEnvironment(const WarmShaderRecord& record_) : record{record_} {
    sph = record.sph;
    stage = record.stage;
    start_address = 0;
    is_proprietary_driver = (record.texture_bound == 2);
}

u64 WarmEnvironment::ReadInstruction(u32 address) {
    if ((address % sizeof(u64)) != 0) {
        throw Shader::LogicError("WarmEnvironment: unaligned instruction address {:#x}", address);
    }
    const size_t word_index = static_cast<size_t>(address) / sizeof(u64);
    if (word_index >= record.code.size()) {
        throw Shader::LogicError("WarmEnvironment: out-of-bounds instruction address {:#x}",
                                 address);
    }
    return record.code[word_index];
}

u32 WarmEnvironment::ReadCbufValue(u32 /*cbuf_index*/, u32 /*cbuf_offset*/) {
    guessed_reads = true;
    return 0;
}

u32 WarmEnvironment::ReadStorageBufferValue(u32 /*cbuf_index*/, u32 /*cbuf_offset*/,
                                            u32 /*byte_offset*/) {
    guessed_reads = true;
    return 0;
}

Shader::TextureType WarmEnvironment::ReadTextureType(u32 /*raw_handle*/) {
    guessed_reads = true;
    return Shader::TextureType::Color2D;
}

Shader::TexturePixelFormat WarmEnvironment::ReadTexturePixelFormat(u32 /*raw_handle*/) {
    guessed_reads = true;
    return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
}

bool WarmEnvironment::IsTexturePixelFormatInteger(u32 /*raw_handle*/) {
    guessed_reads = true;
    return false;
}

u32 WarmEnvironment::ReadViewportTransformState() {
    return 1;
}

u32 WarmEnvironment::TextureBoundBuffer() const {
    return record.texture_bound;
}

u32 WarmEnvironment::LocalMemorySize() const {
    return record.local_memory_size;
}

u32 WarmEnvironment::SharedMemorySize() const {
    return record.shared_memory_size;
}

std::array<u32, 3> WarmEnvironment::WorkgroupSize() const {
    return record.workgroup_size;
}

std::optional<WarmShaderRecord> ParseNvnShaderData(std::span<const u8> code_bytes,
                                                   std::span<const u8> control_bytes) {
    if (code_bytes.size() < sizeof(u64)) {
        return std::nullopt;
    }

    const auto parsed_control = ParseNvnControl(control_bytes);
    bool stripped_nvn_header = false;
    bool header_says_compute = false;
    bool header_says_graphics = false;

    if (code_bytes.size() > NvnCodeHeaderSize) {
        const u32 code_magic = ReadLe<u32>(code_bytes, 0);
        if (code_magic == NvnGraphicsCodeMagic) {
            code_bytes = code_bytes.subspan(NvnCodeHeaderSize);
            stripped_nvn_header = true;
            header_says_graphics = true;
        } else if (code_magic == NvnComputeCodeMagic) {
            code_bytes = code_bytes.subspan(NvnCodeHeaderSize);
            stripped_nvn_header = true;
            header_says_compute = true;
        }
    }

    // Determine whether this is a compute or graphics shader.
    const bool is_compute =
        (parsed_control && parsed_control->stage == Shader::Stage::Compute) || header_says_compute;

    if (is_compute && header_says_graphics) {
        return std::nullopt;
    }

    // Clamp code span to control's code_length when valid, and always to MaxWarmShaderBytes.
    size_t max_bytes = std::min(code_bytes.size(), MaxWarmShaderBytes);
    if (parsed_control) {
        size_t ctl_len = parsed_control->code_length;
        if (stripped_nvn_header && ctl_len > NvnCodeHeaderSize) {
            ctl_len -= NvnCodeHeaderSize;
        }
        if (ctl_len >= sizeof(u64)) {
            max_bytes = std::min(max_bytes, ctl_len);
        }
    }
    max_bytes &= ~size_t{sizeof(u64) - 1};
    if (max_bytes < sizeof(u64)) {
        return std::nullopt;
    }

    WarmShaderRecord record{};
    record.texture_bound = 2; // NVN proprietary driver convention

    size_t scan_start_bytes = 0;
    if (is_compute) {
        record.stage = Shader::Stage::Compute;
        if (parsed_control) {
            record.workgroup_size = parsed_control->workgroup;
            record.shared_memory_size = parsed_control->shared_memory;
        }
        scan_start_bytes = 0;
    } else {
        if (max_bytes < sizeof(Shader::ProgramHeader) + sizeof(u64)) {
            return std::nullopt;
        }
        Shader::ProgramHeader sph{};
        std::memcpy(&sph, code_bytes.data(), sizeof(sph));

        const u32 sph_type = sph.common0.sph_type.Value();
        const u32 sph_version = sph.common0.version.Value();
        if (sph_version != 3 || (sph_type != 1 && sph_type != 2)) {
            return std::nullopt;
        }
        const auto sph_stage = MapSphShaderType(sph.common0.shader_type.Value());
        if (!sph_stage) {
            return std::nullopt;
        }
        if (parsed_control && parsed_control->stage != *sph_stage) {
            return std::nullopt;
        }
        if (*sph_stage == Shader::Stage::Fragment && sph_type != 2) {
            return std::nullopt;
        }
        if (*sph_stage != Shader::Stage::Fragment && sph_type != 1) {
            return std::nullopt;
        }

        const u64 local_size = sph.LocalMemorySize();
        if (local_size > (std::numeric_limits<u32>::max)() - sph.common3.shader_local_memory_crs_size) {
            return std::nullopt;
        }

        record.stage = *sph_stage;
        record.sph = sph;
        record.local_memory_size =
            static_cast<u32>(local_size) + sph.common3.shader_local_memory_crs_size;
        scan_start_bytes = sizeof(Shader::ProgramHeader);
    }

    // Locate the Maxwell shader terminator matching GenericEnvironment::TryFindSize().
    size_t hash_bytes = 0;
    size_t store_bytes = 0;
    bool found_terminator = false;
    size_t exit_end_bytes = 0;

    for (size_t off = scan_start_bytes; off + sizeof(u64) <= max_bytes; off += sizeof(u64)) {
        const u64 inst = ReadLe<u64>(code_bytes, off);
        if (inst == SELF_BRANCH_A || inst == SELF_BRANCH_B) {
            hash_bytes = off;
            store_bytes = off + sizeof(u64);
            found_terminator = true;
            break;
        }
        if (exit_end_bytes == 0 && inst == EXIT_VALUE) {
            exit_end_bytes = off + sizeof(u64);
        }
    }

    if (!found_terminator) {
        if (parsed_control && max_bytes > scan_start_bytes) {
            hash_bytes = max_bytes;
            store_bytes = max_bytes;
        } else if (exit_end_bytes > scan_start_bytes) {
            hash_bytes = exit_end_bytes;
            store_bytes = exit_end_bytes;
        } else {
            return std::nullopt;
        }
    }

    if (hash_bytes <= scan_start_bytes || store_bytes > MaxWarmShaderBytes) {
        return std::nullopt;
    }

    const size_t word_count = store_bytes / sizeof(u64);
    record.code.resize(word_count);
    std::memcpy(record.code.data(), code_bytes.data(), store_bytes);
    record.unique_hash =
        Common::CityHash64(reinterpret_cast<const char*>(record.code.data()), hash_bytes);
    return record;
}

std::filesystem::path WarmFilePath(u64 title_id) {
    const auto shader_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir);
    return shader_dir / fmt::format("{:016x}", title_id) / "warm-shaders.bin";
}

std::filesystem::path WarmDonePath(const std::filesystem::path& warm_file) {
    auto p = warm_file;
    p.replace_extension(".done");
    return p;
}

std::filesystem::path WarmProgressPath(const std::filesystem::path& warm_file) {
    auto p = warm_file;
    p.replace_extension(".progress");
    return p;
}

std::optional<std::pair<u64, u64>> HashWarmFile(const std::filesystem::path& warm_file) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(warm_file, ec)) {
        return std::nullopt;
    }
    std::ifstream file(warm_file, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return std::nullopt;
    }
    const auto end_pos = file.tellg();
    if (end_pos <= 0) {
        return std::nullopt;
    }
    const u64 file_size = static_cast<u64>(end_pos);
    file.seekg(0, std::ios::beg);
    std::vector<char> data(static_cast<size_t>(file_size));
    if (!file.read(data.data(), static_cast<std::streamsize>(file_size))) {
        return std::nullopt;
    }
    const u64 hash = Common::CityHash64(data.data(), data.size());
    return std::make_pair(file_size, hash);
}

bool AppendWarmRecord(const std::filesystem::path& warm_file, const WarmShaderRecord& record) {
    if (record.code.empty() || record.code.size() > MaxWarmShaderWords) {
        return false;
    }
    try {
        if (warm_file.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(warm_file.parent_path(), ec);
        }
        std::ofstream file(warm_file, std::ios::binary | std::ios::ate | std::ios::app);
        if (!file.is_open()) {
            return false;
        }
        if (file.tellp() == 0) {
            file.write(WARM_FILE_MAGIC.data(), WARM_FILE_MAGIC.size());
            file.write(reinterpret_cast<const char*>(&WarmFormatVersion),
                       sizeof(WarmFormatVersion));
        }

        const u32 stage_val = static_cast<u32>(record.stage);
        const u32 code_words = static_cast<u32>(record.code.size());
        file.write(reinterpret_cast<const char*>(&stage_val), sizeof(stage_val));
        file.write(reinterpret_cast<const char*>(&record.unique_hash), sizeof(record.unique_hash));
        file.write(reinterpret_cast<const char*>(&record.local_memory_size),
                   sizeof(record.local_memory_size));
        file.write(reinterpret_cast<const char*>(&record.shared_memory_size),
                   sizeof(record.shared_memory_size));
        file.write(reinterpret_cast<const char*>(record.workgroup_size.data()),
                   sizeof(record.workgroup_size));
        file.write(reinterpret_cast<const char*>(&record.texture_bound),
                   sizeof(record.texture_bound));
        file.write(reinterpret_cast<const char*>(&record.sph), sizeof(record.sph));
        file.write(reinterpret_cast<const char*>(&code_words), sizeof(code_words));
        file.write(reinterpret_cast<const char*>(record.code.data()),
                   static_cast<std::streamsize>(record.code.size() * sizeof(u64)));
        return file.good();
    } catch (...) {
        return false;
    }
}

std::vector<WarmShaderRecord> ReadWarmRecords(const std::filesystem::path& warm_file) {
    std::vector<WarmShaderRecord> records;
    std::ifstream file(warm_file, std::ios::binary);
    if (!file.is_open()) {
        return records;
    }

    std::array<char, 8> magic{};
    u32 version{};
    if (!file.read(magic.data(), magic.size()) ||
        !file.read(reinterpret_cast<char*>(&version), sizeof(version))) {
        return records;
    }
    if (magic != WARM_FILE_MAGIC || version != WarmFormatVersion) {
        LOG_INFO(Render_Vulkan, "Ignoring stale or invalid shader warm file {}",
                 Common::FS::PathToUTF8String(warm_file));
        return records;
    }

    std::unordered_set<HashStagePair, HashStagePairHash> seen;
    while (file.peek() != std::char_traits<char>::eof()) {
        u32 stage_val{};
        WarmShaderRecord rec{};
        u32 code_words{};

        if (!file.read(reinterpret_cast<char*>(&stage_val), sizeof(stage_val)) ||
            !file.read(reinterpret_cast<char*>(&rec.unique_hash), sizeof(rec.unique_hash)) ||
            !file.read(reinterpret_cast<char*>(&rec.local_memory_size),
                       sizeof(rec.local_memory_size)) ||
            !file.read(reinterpret_cast<char*>(&rec.shared_memory_size),
                       sizeof(rec.shared_memory_size)) ||
            !file.read(reinterpret_cast<char*>(rec.workgroup_size.data()),
                       sizeof(rec.workgroup_size)) ||
            !file.read(reinterpret_cast<char*>(&rec.texture_bound), sizeof(rec.texture_bound)) ||
            !file.read(reinterpret_cast<char*>(&rec.sph), sizeof(rec.sph)) ||
            !file.read(reinterpret_cast<char*>(&code_words), sizeof(code_words))) {
            break;
        }

        if (stage_val > static_cast<u32>(Shader::Stage::Compute) || code_words == 0 ||
            code_words > MaxWarmShaderWords) {
            break;
        }
        rec.stage = static_cast<Shader::Stage>(stage_val);
        rec.code.resize(code_words);
        if (!file.read(reinterpret_cast<char*>(rec.code.data()),
                       static_cast<std::streamsize>(rec.code.size() * sizeof(u64)))) {
            break;
        }

        if (seen.insert(HashStagePair{rec.unique_hash, stage_val}).second) {
            records.push_back(std::move(rec));
        }
    }
    return records;
}

std::optional<WarmStamp> ReadWarmDone(const std::filesystem::path& warm_file) {
    std::ifstream file(WarmDonePath(warm_file), std::ios::binary);
    if (!file.is_open()) {
        return std::nullopt;
    }
    std::array<char, 8> magic{};
    u32 version{};
    WarmStamp stamp{};
    if (!file.read(magic.data(), magic.size()) ||
        !file.read(reinterpret_cast<char*>(&version), sizeof(version)) ||
        !file.read(reinterpret_cast<char*>(&stamp), sizeof(stamp))) {
        return std::nullopt;
    }
    if (magic != WARM_DONE_MAGIC || version != WarmFormatVersion) {
        return std::nullopt;
    }
    return stamp;
}

bool WriteWarmDone(const std::filesystem::path& warm_file, const WarmStamp& stamp) {
    std::vector<u8> buf(WARM_DONE_MAGIC.size() + sizeof(WarmFormatVersion) + sizeof(WarmStamp));
    size_t pos = 0;
    std::memcpy(buf.data() + pos, WARM_DONE_MAGIC.data(), WARM_DONE_MAGIC.size());
    pos += WARM_DONE_MAGIC.size();
    std::memcpy(buf.data() + pos, &WarmFormatVersion, sizeof(WarmFormatVersion));
    pos += sizeof(WarmFormatVersion);
    std::memcpy(buf.data() + pos, &stamp, sizeof(stamp));

    const bool ok = WriteFileAtomic(WarmDonePath(warm_file), buf);
    if (ok) {
        std::error_code ec;
        std::filesystem::remove(WarmProgressPath(warm_file), ec);
    }
    return ok;
}

std::unordered_set<u64> ReadWarmProgress(const std::filesystem::path& warm_file,
                                         const WarmStamp& expected_stamp) {
    std::unordered_set<u64> built;
    std::ifstream file(WarmProgressPath(warm_file), std::ios::binary);
    if (!file.is_open()) {
        return built;
    }
    std::array<char, 8> magic{};
    u32 version{};
    WarmStamp stamp{};
    u32 count{};
    if (!file.read(magic.data(), magic.size()) ||
        !file.read(reinterpret_cast<char*>(&version), sizeof(version)) ||
        !file.read(reinterpret_cast<char*>(&stamp), sizeof(stamp)) ||
        !file.read(reinterpret_cast<char*>(&count), sizeof(count))) {
        return built;
    }
    if (magic != WARM_PROG_MAGIC || version != WarmFormatVersion || !(stamp == expected_stamp) ||
        count > 1'000'000u) {
        return built;
    }
    built.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        u64 h{};
        if (!file.read(reinterpret_cast<char*>(&h), sizeof(h))) {
            built.clear();
            return built;
        }
        built.insert(h);
    }
    return built;
}

bool WriteWarmProgress(const std::filesystem::path& warm_file, const WarmStamp& stamp,
                       const std::unordered_set<u64>& built_hashes) {
    const u32 count = static_cast<u32>(built_hashes.size());
    std::vector<u8> buf(WARM_PROG_MAGIC.size() + sizeof(WarmFormatVersion) + sizeof(WarmStamp) +
                        sizeof(count) + built_hashes.size() * sizeof(u64));
    size_t pos = 0;
    std::memcpy(buf.data() + pos, WARM_PROG_MAGIC.data(), WARM_PROG_MAGIC.size());
    pos += WARM_PROG_MAGIC.size();
    std::memcpy(buf.data() + pos, &WarmFormatVersion, sizeof(WarmFormatVersion));
    pos += sizeof(WarmFormatVersion);
    std::memcpy(buf.data() + pos, &stamp, sizeof(stamp));
    pos += sizeof(stamp);
    std::memcpy(buf.data() + pos, &count, sizeof(count));
    pos += sizeof(count);
    for (const u64 h : built_hashes) {
        std::memcpy(buf.data() + pos, &h, sizeof(h));
        pos += sizeof(h);
    }
    return WriteFileAtomic(WarmProgressPath(warm_file), buf);
}

bool DeleteWarmFilesAt(const std::filesystem::path& warm_file, std::string* error) {
    const auto done_path = WarmDonePath(warm_file);
    const auto prog_path = WarmProgressPath(warm_file);
    auto done_tmp = done_path;
    done_tmp += ".tmp";
    auto prog_tmp = prog_path;
    prog_tmp += ".tmp";

    bool ok = true;
    for (const auto& path : {warm_file, done_path, prog_path, done_tmp, prog_tmp}) {
        std::error_code ec;
        if (std::filesystem::exists(path, ec) && !std::filesystem::remove(path, ec)) {
            ok = false;
            if (error && error->empty()) {
                *error = fmt::format("Failed to remove {}: {}", Common::FS::PathToUTF8String(path),
                                     ec.message());
            }
        }
    }
    return ok;
}

bool DeleteWarmFiles(u64 title_id, std::string* error) {
    return DeleteWarmFilesAt(WarmFilePath(title_id), error);
}

void RequestSkipWarm() noexcept {
    g_skip_warm.store(true, std::memory_order_release);
}

bool TakeSkipWarm() noexcept {
    return g_skip_warm.exchange(false, std::memory_order_acq_rel);
}

bool IsSkipWarmRequested() noexcept {
    return g_skip_warm.load(std::memory_order_acquire);
}

void ClearSkipWarm() noexcept {
    g_skip_warm.store(false, std::memory_order_release);
}

std::optional<u32> EnvPrewarmModeOverride() {
    const char* env = std::getenv("HARBOR_SHADER_PREWARM");
    if (!env || env[0] == '\0') {
        return std::nullopt;
    }
    if (std::strcmp(env, "0") == 0 || std::strcmp(env, "off") == 0 ||
        std::strcmp(env, "false") == 0) {
        return 0u;
    }
    if (std::strcmp(env, "1") == 0 || std::strcmp(env, "background") == 0) {
        return 1u;
    }
    if (std::strcmp(env, "2") == 0 || std::strcmp(env, "before_start") == 0 ||
        std::strcmp(env, "always") == 0 || std::strcmp(env, "on") == 0) {
        return 2u;
    }
    return std::nullopt;
}

} // namespace VideoCommon::ShaderWarm
