// SPDX-FileCopyrightText: 2026 tobagin
// SPDX-License-Identifier: AGPL-3.0-only

// Linux and the BSDs: the Secret Service (GNOME Keyring, KWallet, KeePassXC) through libsecret,
// mirrored with a host-bound AES-256-GCM local store under <config>/secrets so sessions without an
// active Secret Service daemon (such as SteamOS Game Mode under gamescope) share the console's
// device key and OpenPak credentials seamlessly with Desktop Mode. Never plaintext on disk.
//
// Secret Service items: schema "org.openpak.harbor", attributes service = "org.openpak.harbor",
// account = <key>.

#include <array>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/openpak/secret_store.h"
#include "frontend_common/secret_store.h"

#ifdef HARBOR_HAS_LIBSECRET
#include <libsecret/secret.h>
#endif

namespace FrontendCommon {

namespace {

namespace fs = std::filesystem;

constexpr std::string_view ProbeKey = "harbor-secret-probe";
constexpr std::string_view ProbeValue = R"({"probe":"a \"quoted\" value","n":1234})";
constexpr std::string_view DeviceKeyPrefix = "harbor-device-key-";

constexpr std::array<unsigned char, 4> SealedMagic{'H', 'S', 'S', '1'};
constexpr std::size_t PepperSize = 32;
constexpr std::size_t KeySize = 32;
constexpr std::size_t IvSize = 12;
constexpr std::size_t TagSize = 16;
constexpr std::size_t MinBlobSize = SealedMagic.size() + IvSize + TagSize;

struct CipherCtxDeleter {
    void operator()(EVP_CIPHER_CTX* ctx) const {
        EVP_CIPHER_CTX_free(ctx);
    }
};
using CipherCtx = std::unique_ptr<EVP_CIPHER_CTX, CipherCtxDeleter>;

bool ProbeStore(OpenPak::SecretStore& store) {
    const bool works = store.Store(ProbeKey, ProbeValue) && store.Load(ProbeKey) == ProbeValue;
    store.Erase(ProbeKey);
    return works && !store.Load(ProbeKey).has_value();
}

std::string HexPrefix16(std::string_view key) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(key.data()), key.size(), digest);
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (std::size_t i = 0; i < 16; ++i) {
        out.push_back(digits[digest[i] >> 4]);
        out.push_back(digits[digest[i] & 0x0F]);
    }
    return out;
}

std::string TrimAscii(std::string text) {
    const auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!text.empty() && is_space(static_cast<unsigned char>(text.front()))) {
        text.erase(text.begin());
    }
    while (!text.empty() && is_space(static_cast<unsigned char>(text.back()))) {
        text.pop_back();
    }
    return text;
}

std::optional<std::string> ReadHostMachineId() {
    for (const char* candidate : {"/etc/machine-id", "/var/lib/dbus/machine-id", "/etc/hostid"}) {
        std::ifstream file(candidate, std::ios::binary);
        if (!file) {
            continue;
        }
        std::string contents{std::istreambuf_iterator<char>(file), {}};
        contents = TrimAscii(std::move(contents));
        if (!contents.empty()) {
            return contents;
        }
    }
    return std::nullopt;
}

bool HmacSha256(std::span<const unsigned char> key, std::string_view message,
                std::array<unsigned char, KeySize>& out) {
    unsigned int out_len = 0;
    const unsigned char* res =
        HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
             reinterpret_cast<const unsigned char*>(message.data()), message.size(), out.data(),
             &out_len);
    return res != nullptr && out_len == out.size();
}

bool EnsureOwnerDir(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        return false;
    }
    return ::chmod(dir.c_str(), 0700) == 0;
}

bool WriteOwnerOnlyFile(const fs::path& path, std::span<const unsigned char> data) {
    static std::atomic<std::uint64_t> counter{0};
    if (!EnsureOwnerDir(path.parent_path())) {
        return false;
    }
    const fs::path tmp = path.string() + ".tmp." + std::to_string(static_cast<long long>(::getpid())) +
                         "." + std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    if (::fchmod(fd, 0600) != 0) {
        ::close(fd);
        ::unlink(tmp.c_str());
        return false;
    }
    std::size_t written = 0;
    while (written < data.size()) {
        const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            ::unlink(tmp.c_str());
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    const bool synced = (::fsync(fd) == 0);
    const bool closed = (::close(fd) == 0);
    if (!synced || !closed) {
        ::unlink(tmp.c_str());
        return false;
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

std::optional<std::vector<unsigned char>> ReadAllBytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    std::vector<unsigned char> out;
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size < 0 || size > 4 * 1024 * 1024) {
        return std::nullopt;
    }
    out.resize(static_cast<std::size_t>(size));
    file.seekg(0, std::ios::beg);
    if (!out.empty() && !file.read(reinterpret_cast<char*>(out.data()), size)) {
        return std::nullopt;
    }
    return out;
}

/// Host-bound AES-256-GCM secret store under `<config>/secrets`.
/// Keys are bound to the machine id, the current POSIX UID, a 0600 per-host random vault key, and
/// the secret name (as GCM AAD), so copying the NAND alone or moving sealed files to another host
/// cannot decrypt them.
class LocalSealedStore final : public OpenPak::SecretStore {
public:
    LocalSealedStore(fs::path dir_, std::string machine_id_, bool primary_unavailable_)
        : dir{std::move(dir_)}, machine_id{std::move(machine_id_)},
          primary_unavailable{primary_unavailable_} {}

    ~LocalSealedStore() override {
        OPENSSL_cleanse(pepper.data(), pepper.size());
    }

    std::optional<std::string> Load(std::string_view key, bool* unreadable) override {
        std::scoped_lock lock{mutex};
        const fs::path path = EntryPath(key);
        std::error_code ec;
        const bool exists = fs::exists(path, ec);
        if (ec) {
            if (unreadable) {
                *unreadable = true;
            }
            return std::nullopt;
        }
        if (!exists) {
            // When running without Secret Service (e.g. SteamOS Game Mode), an existing console's
            // device key created in Desktop Mode before mirroring may still live only in KWallet /
            // GNOME Keyring. Report unreadable on device-key misses so Calibration::Load() stays in
            // StoreUnavailable instead of falsely locking the console as NotOnThisHost.
            if (primary_unavailable && key.starts_with(DeviceKeyPrefix)) {
                if (unreadable) {
                    *unreadable = true;
                }
            }
            return std::nullopt;
        }

        bool pepper_unreadable = false;
        if (!EnsurePepperLocked(false, &pepper_unreadable)) {
            if (unreadable) {
                *unreadable = true;
            }
            return std::nullopt;
        }
        const auto blob = ReadAllBytes(path);
        if (!blob) {
            if (unreadable) {
                *unreadable = true;
            }
            return std::nullopt;
        }
        std::string plaintext;
        if (!OpenLocked(key, *blob, plaintext)) {
            LOG_WARNING(Frontend, "harbor: local secret store entry could not be decrypted");
            if (unreadable) {
                *unreadable = true;
            }
            return std::nullopt;
        }
        return plaintext;
    }

    bool Store(std::string_view key, std::string_view secret) override {
        std::scoped_lock lock{mutex};
        if (!EnsurePepperLocked(true, nullptr)) {
            return false;
        }
        std::vector<unsigned char> blob;
        if (!SealLocked(key, secret, blob)) {
            return false;
        }
        return WriteOwnerOnlyFile(EntryPath(key), blob);
    }

    void Erase(std::string_view key) override {
        std::scoped_lock lock{mutex};
        std::error_code ec;
        fs::remove(EntryPath(key), ec);
    }

private:
    fs::path VaultPath() const {
        return dir / ".vault";
    }

    fs::path EntryPath(std::string_view key) const {
        return dir / (HexPrefix16(key) + ".seal");
    }

    bool EnsurePepperLocked(bool create, bool* unreadable) {
        if (has_pepper) {
            return true;
        }
        const fs::path vault = VaultPath();
        std::error_code ec;
        const bool exists = fs::exists(vault, ec);
        if (ec) {
            if (unreadable) {
                *unreadable = true;
            }
            return false;
        }
        if (exists) {
            const auto bytes = ReadAllBytes(vault);
            if (!bytes || bytes->size() != PepperSize) {
                if (unreadable) {
                    *unreadable = true;
                }
                return false;
            }
            std::memcpy(pepper.data(), bytes->data(), PepperSize);
            has_pepper = true;
            return true;
        }
        if (!create) {
            return false;
        }
        std::array<unsigned char, PepperSize> fresh{};
        if (RAND_bytes(fresh.data(), static_cast<int>(fresh.size())) != 1) {
            return false;
        }
        if (!WriteOwnerOnlyFile(vault, fresh)) {
            OPENSSL_cleanse(fresh.data(), fresh.size());
            return false;
        }
        pepper = fresh;
        OPENSSL_cleanse(fresh.data(), fresh.size());
        has_pepper = true;
        return true;
    }

    bool DeriveEntryKeyLocked(std::string_view key, std::array<unsigned char, KeySize>& out) const {
        std::string master_msg;
        master_msg.append("org.openpak.harbor.local-secret-store.v1");
        master_msg.push_back('\0');
        master_msg.append(machine_id);
        master_msg.push_back('\0');
        master_msg.append(std::to_string(static_cast<unsigned long long>(::getuid())));

        std::array<unsigned char, KeySize> master{};
        if (!HmacSha256(pepper, master_msg, master)) {
            return false;
        }

        std::string entry_msg;
        entry_msg.append("entry");
        entry_msg.push_back('\0');
        entry_msg.append(key);

        const bool ok = HmacSha256(master, entry_msg, out);
        OPENSSL_cleanse(master.data(), master.size());
        return ok;
    }

    static std::string BuildAad(std::string_view key) {
        std::string aad;
        aad.reserve(SealedMagic.size() + 1 + key.size());
        aad.append(reinterpret_cast<const char*>(SealedMagic.data()), SealedMagic.size());
        aad.push_back('\0');
        aad.append(key);
        return aad;
    }

    bool SealLocked(std::string_view key, std::string_view plaintext,
                    std::vector<unsigned char>& blob) const {
        if (plaintext.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return false;
        }
        std::array<unsigned char, KeySize> entry_key{};
        if (!DeriveEntryKeyLocked(key, entry_key)) {
            return false;
        }
        std::array<unsigned char, IvSize> iv{};
        if (RAND_bytes(iv.data(), static_cast<int>(iv.size())) != 1) {
            OPENSSL_cleanse(entry_key.data(), entry_key.size());
            return false;
        }

        const std::string aad = BuildAad(key);
        CipherCtx ctx{EVP_CIPHER_CTX_new()};
        blob.resize(SealedMagic.size() + IvSize + plaintext.size() + TagSize);
        std::memcpy(blob.data(), SealedMagic.data(), SealedMagic.size());
        std::memcpy(blob.data() + SealedMagic.size(), iv.data(), IvSize);

        int len = 0;
        int final_len = 0;
        bool ok = ctx != nullptr &&
                  EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
                  EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(IvSize),
                                      nullptr) == 1 &&
                  EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, entry_key.data(), iv.data()) == 1 &&
                  EVP_EncryptUpdate(ctx.get(), nullptr, &len,
                                    reinterpret_cast<const unsigned char*>(aad.data()),
                                    static_cast<int>(aad.size())) == 1;
        if (ok && !plaintext.empty()) {
            ok = EVP_EncryptUpdate(ctx.get(), blob.data() + SealedMagic.size() + IvSize, &len,
                                   reinterpret_cast<const unsigned char*>(plaintext.data()),
                                   static_cast<int>(plaintext.size())) == 1 &&
                 static_cast<std::size_t>(len) == plaintext.size();
        }
        if (ok) {
            ok = EVP_EncryptFinal_ex(ctx.get(),
                                     blob.data() + SealedMagic.size() + IvSize + plaintext.size(),
                                     &final_len) == 1 &&
                 final_len == 0 &&
                 EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, static_cast<int>(TagSize),
                                     blob.data() + SealedMagic.size() + IvSize + plaintext.size()) == 1;
        }
        OPENSSL_cleanse(entry_key.data(), entry_key.size());
        if (!ok) {
            blob.clear();
        }
        return ok;
    }

    bool OpenLocked(std::string_view key, std::span<const unsigned char> blob,
                    std::string& plaintext) const {
        if (blob.size() < MinBlobSize ||
            std::memcmp(blob.data(), SealedMagic.data(), SealedMagic.size()) != 0) {
            return false;
        }
        const std::size_t cipher_len = blob.size() - MinBlobSize;
        if (cipher_len > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return false;
        }

        std::array<unsigned char, KeySize> entry_key{};
        if (!DeriveEntryKeyLocked(key, entry_key)) {
            return false;
        }

        const unsigned char* iv = blob.data() + SealedMagic.size();
        const unsigned char* cipher = iv + IvSize;
        const unsigned char* tag = cipher + cipher_len;
        const std::string aad = BuildAad(key);

        CipherCtx ctx{EVP_CIPHER_CTX_new()};
        plaintext.assign(cipher_len, '\0');

        int len = 0;
        int final_len = 0;
        bool ok = ctx != nullptr &&
                  EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
                  EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(IvSize),
                                      nullptr) == 1 &&
                  EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, entry_key.data(), iv) == 1 &&
                  EVP_DecryptUpdate(ctx.get(), nullptr, &len,
                                    reinterpret_cast<const unsigned char*>(aad.data()),
                                    static_cast<int>(aad.size())) == 1;
        if (ok && cipher_len > 0) {
            ok = EVP_DecryptUpdate(ctx.get(), reinterpret_cast<unsigned char*>(plaintext.data()),
                                   &len, cipher, static_cast<int>(cipher_len)) == 1 &&
                 static_cast<std::size_t>(len) == cipher_len;
        }
        if (ok) {
            ok = EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, static_cast<int>(TagSize),
                                     const_cast<unsigned char*>(tag)) == 1 &&
                 EVP_DecryptFinal_ex(ctx.get(),
                                     reinterpret_cast<unsigned char*>(plaintext.data()) + cipher_len,
                                     &final_len) == 1 &&
                 final_len == 0;
        }
        OPENSSL_cleanse(entry_key.data(), entry_key.size());
        if (!ok) {
            OPENSSL_cleanse(plaintext.data(), plaintext.size());
            plaintext.clear();
        }
        return ok;
    }

    fs::path dir;
    std::string machine_id;
    bool primary_unavailable = false;
    mutable std::mutex mutex;
    std::array<unsigned char, PepperSize> pepper{};
    bool has_pepper = false;
};

/// Mirrors writes and reads between the system Secret Service (`primary`) and the host-bound local
/// store (`local`) so Desktop Mode and SteamOS Game Mode stay in sync automatically.
class HybridSecretStore final : public OpenPak::SecretStore {
public:
    HybridSecretStore(std::shared_ptr<OpenPak::SecretStore> primary_,
                      std::shared_ptr<OpenPak::SecretStore> local_)
        : primary{std::move(primary_)}, local{std::move(local_)} {}

    std::optional<std::string> Load(std::string_view key, bool* unreadable) override {
        bool primary_unreadable = false;
        if (auto value = primary->Load(key, &primary_unreadable)) {
            const auto local_value = local->Load(key);
            if (!local_value || *local_value != *value) {
                (void)local->Store(key, *value);
            }
            return value;
        }
        bool local_unreadable = false;
        if (auto value = local->Load(key, &local_unreadable)) {
            if (!primary_unreadable) {
                (void)primary->Store(key, *value);
            }
            return value;
        }
        if ((primary_unreadable || local_unreadable) && unreadable) {
            *unreadable = true;
        }
        return std::nullopt;
    }

    bool Store(std::string_view key, std::string_view secret) override {
        const bool primary_ok = primary->Store(key, secret);
        const bool local_ok = local->Store(key, secret);
        if (!local_ok) {
            LOG_WARNING(Frontend, "harbor: failed to mirror secret to host-bound local store");
        }
        if (!primary_ok) {
            LOG_WARNING(Frontend, "harbor: failed to write secret to system Secret Service");
        }
        return primary_ok || local_ok;
    }

    void Erase(std::string_view key) override {
        primary->Erase(key);
        local->Erase(key);
    }

private:
    std::shared_ptr<OpenPak::SecretStore> primary;
    std::shared_ptr<OpenPak::SecretStore> local;
};

#ifdef HARBOR_HAS_LIBSECRET

constexpr const char* Service = "org.openpak.harbor";

const SecretSchema* Schema() {
    static const SecretSchema schema = {
        "org.openpak.harbor",
        SECRET_SCHEMA_NONE,
        {
            {"service", SECRET_SCHEMA_ATTRIBUTE_STRING},
            {"account", SECRET_SCHEMA_ATTRIBUTE_STRING},
            {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING},
        },
        0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    };
    return &schema;
}

/// Logs a libsecret error (never a value) and frees it. True when there was one.
bool Failed(GError* error, const char* what) {
    if (!error) {
        return false;
    }
    LOG_WARNING(Frontend, "harbor: the password store could not {}: {}", what, error->message);
    g_error_free(error);
    return true;
}

// GNOME Keyring through libsecret has been seen to hand back an empty secret for a value it had
// accepted (a JSON value with \" escapes; a PIN lost in 3 runs of 3). Values are therefore kept
// base64-encoded behind a prefix, every write is read back, and both sides retry. Values written
// before the encoding (no prefix) still load as they are.
constexpr std::string_view EncodedPrefix = "b64:";
constexpr int Attempts = 3;

std::string Encode(std::string_view value) {
    gchar* encoded = g_base64_encode(reinterpret_cast<const guchar*>(value.data()), value.size());
    std::string out = std::string{EncodedPrefix} + encoded;
    g_free(encoded);
    return out;
}

std::optional<std::string> Decode(const std::string& stored) {
    if (!stored.starts_with(EncodedPrefix)) {
        return stored; // written before the encoding
    }
    const std::string body = stored.substr(EncodedPrefix.size());
    gsize length = 0;
    guchar* decoded = g_base64_decode(body.c_str(), &length);
    std::string out{reinterpret_cast<const char*>(decoded), length};
    g_free(decoded);
    return out;
}

bool IsGamescopeSession() {
    if (const char* gs = std::getenv("GAMESCOPE_WAYLAND_DISPLAY"); gs && gs[0] != '\0') {
        return true;
    }
    if (const char* ui = std::getenv("SteamGamepadUI"); ui && std::strcmp(ui, "1") == 0) {
        return true;
    }
    if (const char* desktop = std::getenv("XDG_CURRENT_DESKTOP"); desktop != nullptr) {
        std::string lower{desktop};
        for (char& c : lower) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (lower.find("gamescope") != std::string::npos) {
            return true;
        }
    }
    return false;
}

class LibsecretStore final : public OpenPak::SecretStore {
public:
    std::optional<std::string> Load(std::string_view key, bool* unreadable) override {
        const std::string account{key};
        for (int attempt = 1; attempt <= Attempts; attempt++) {
            bool missing = false;
            const auto stored = LookUp(account, &missing);
            if (missing) {
                return std::nullopt;
            }
            // An empty answer is never what was stored (an encoded value has at least the prefix).
            if (stored && !stored->empty()) {
                return Decode(*stored);
            }
            LOG_WARNING(Frontend, "harbor: the password store answered an empty or failed read "
                                  "(attempt {} of {})",
                        attempt, Attempts);
        }
        if (unreadable) {
            *unreadable = true;
        }
        return std::nullopt;
    }

    bool Store(std::string_view key, std::string_view secret) override {
        const std::string account{key};
        const std::string value = Encode(secret);
        const std::string label = "Harbor (OpenPak): " + account;
        for (int attempt = 1; attempt <= Attempts; attempt++) {
            GError* error = nullptr;
            const gboolean ok = secret_password_store_sync(
                Schema(), SECRET_COLLECTION_DEFAULT, label.c_str(), value.c_str(), nullptr, &error,
                "service", Service, "account", account.c_str(), nullptr);
            if (!Failed(error, "be written") && ok) {
                bool missing = false;
                const auto back = LookUp(account, &missing);
                if (back && *back == value) {
                    return true;
                }
                LOG_WARNING(Frontend, "harbor: the password store kept {} of {} bytes (attempt {} of {})",
                            back ? back->size() : 0, value.size(), attempt, Attempts);
            }
        }
        return false;
    }

    void Erase(std::string_view key) override {
        const std::string account{key};
        GError* error = nullptr;
        secret_password_clear_sync(Schema(), nullptr, &error, "service", Service, "account",
                                   account.c_str(), nullptr);
        Failed(error, "forget a secret");
    }

private:
    /// The stored string as libsecret returns it. `missing` is set when there is no such item.
    static std::optional<std::string> LookUp(const std::string& account, bool* missing) {
        GError* error = nullptr;
        gchar* secret = secret_password_lookup_sync(Schema(), nullptr, &error, "service", Service,
                                                    "account", account.c_str(), nullptr);
        if (Failed(error, "be read")) {
            return std::nullopt;
        }
        if (!secret) {
            *missing = true;
            return std::nullopt;
        }
        std::string value{secret};
        secret_password_free(secret);
        return value;
    }
};

/// Mirrors any pre-existing unlocked Harbor items from Secret Service into the local store once
/// when Desktop Mode connects, so subsequent Game Mode launches already have all keys and tokens.
void SyncLibsecretToLocal(SecretService* service, OpenPak::SecretStore& local) {
    GHashTable* attrs = g_hash_table_new(g_str_hash, g_str_equal);
    g_hash_table_insert(attrs, const_cast<char*>("service"), const_cast<char*>(Service));

    GError* error = nullptr;
    GList* items = secret_service_search_sync(
        service, Schema(), attrs,
        static_cast<SecretSearchFlags>(SECRET_SEARCH_ALL | SECRET_SEARCH_LOAD_SECRETS), nullptr,
        &error);
    g_hash_table_unref(attrs);
    if (Failed(error, "list existing secrets")) {
        return;
    }

    std::size_t mirrored = 0;
    for (GList* node = items; node != nullptr; node = node->next) {
        auto* item = static_cast<SecretItem*>(node->data);
        if (!item || secret_item_get_locked(item)) {
            continue;
        }
        GHashTable* item_attrs = secret_item_get_attributes(item);
        const char* account =
            item_attrs ? static_cast<const char*>(g_hash_table_lookup(item_attrs, "account"))
                       : nullptr;
        SecretValue* secret_val = secret_item_get_secret(item);
        if (account && account[0] != '\0' && std::string_view{account} != ProbeKey && secret_val) {
            const gchar* text = secret_value_get_text(secret_val);
            if (text && text[0] != '\0') {
                if (const auto decoded = Decode(std::string{text})) {
                    const auto existing = local.Load(account);
                    if (!existing || *existing != *decoded) {
                        if (local.Store(account, *decoded)) {
                            ++mirrored;
                        }
                    }
                }
            }
        }
        if (secret_val) {
            secret_value_unref(secret_val);
        }
        if (item_attrs) {
            g_hash_table_unref(item_attrs);
        }
    }
    g_list_free_full(items, g_object_unref);
    if (mirrored > 0) {
        LOG_INFO(Frontend, "harbor: mirrored {} existing secret(s) to host-bound local store",
                 mirrored);
    }
}

#endif

std::shared_ptr<OpenPak::SecretStore> TryCreateLocalStore(bool primary_unavailable) {
    const auto machine_id = ReadHostMachineId();
    if (!machine_id) {
        LOG_WARNING(Frontend, "harbor: no host machine-id available for local secret store");
        return nullptr;
    }
    const fs::path secrets_dir =
        Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "secrets";
    auto local =
        std::make_shared<LocalSealedStore>(secrets_dir, *machine_id, primary_unavailable);
    if (!ProbeStore(*local)) {
        LOG_WARNING(Frontend, "harbor: host-bound local secret store failed round-trip check");
        return nullptr;
    }
    return local;
}

} // namespace

std::shared_ptr<OpenPak::SecretStore> CreateLocalSealedSecretStoreForTest(
    const std::filesystem::path& dir, std::string machine_id, bool primary_unavailable) {
    return std::make_shared<LocalSealedStore>(dir, std::move(machine_id), primary_unavailable);
}

std::shared_ptr<OpenPak::SecretStore> CreateHybridSecretStoreForTest(
    std::shared_ptr<OpenPak::SecretStore> primary, std::shared_ptr<OpenPak::SecretStore> local) {
    return std::make_shared<HybridSecretStore>(std::move(primary), std::move(local));
}

std::shared_ptr<OpenPak::SecretStore> CreatePlatformSecretStore() {
#ifdef HARBOR_HAS_LIBSECRET
    GError* error = nullptr;
    SecretService* service = secret_service_get_sync(SECRET_SERVICE_NONE, nullptr, &error);
    if (service) {
        bool usable = true;
        SecretCollection* default_collection = secret_collection_for_alias_sync(
            service, SECRET_COLLECTION_DEFAULT, SECRET_COLLECTION_NONE, nullptr, &error);
        if (error) {
            LOG_WARNING(Frontend, "harbor: could not inspect default Secret Service collection ({})",
                        error->message);
            g_error_free(error);
            error = nullptr;
            usable = false;
        } else if (!default_collection) {
            LOG_WARNING(Frontend, "harbor: no default Secret Service collection available");
            usable = false;
        } else {
            if (secret_collection_get_locked(default_collection) && IsGamescopeSession()) {
                LOG_INFO(Frontend, "harbor: default Secret Service collection is locked in "
                                   "gamescope session; using host-bound local secret store");
                usable = false;
            }
            g_object_unref(default_collection);
        }

        if (usable) {
            auto libsecret = std::make_shared<LibsecretStore>();
            if (ProbeStore(*libsecret)) {
                auto local = TryCreateLocalStore(false);
                if (local) {
                    SyncLibsecretToLocal(service, *local);
                    g_object_unref(service);
                    return std::make_shared<HybridSecretStore>(std::move(libsecret),
                                                               std::move(local));
                }
                g_object_unref(service);
                return libsecret;
            }
            LOG_WARNING(Frontend, "harbor: Secret Service failed round-trip check; falling back "
                                  "to host-bound local secret store");
        }
        g_object_unref(service);
    } else {
        LOG_WARNING(Frontend, "harbor: no Secret Service ({}); falling back to host-bound local "
                              "secret store",
                    error ? error->message : "unknown");
        if (error) {
            g_error_free(error);
        }
    }
#else
    LOG_WARNING(Frontend, "harbor: this build has no libsecret; using host-bound local secret store");
#endif

    if (auto local = TryCreateLocalStore(true)) {
        LOG_INFO(Frontend, "harbor: using host-bound encrypted local secret store");
        return local;
    }
    return nullptr;
}

} // namespace FrontendCommon
