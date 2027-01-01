// SPDX-FileCopyrightText: 2026 tobagin
// SPDX-License-Identifier: AGPL-3.0-only

// OpenPak's credentials (core/openpak/secret_store.h) in the operating system's own password store,
// one backend per platform, chosen in CMake:
//   Linux/BSD  secret_store_libsecret.cpp  Secret Service (libsecret) mirrored with a host-bound
//                                          AES-256-GCM local store (for sessions without a keyring
//                                          daemon, such as SteamOS Game Mode)
//   Android    secret_store_android.cpp    the Android Keystore (AES-256-GCM), through HarborSecrets.kt
//   macOS/iOS  secret_store_apple.cpp      the keychain (Security.framework)
//   Windows    secret_store_windows.cpp    Credential Manager, DPAPI files for oversized secrets
// There is no plaintext file fallback: without a working store OpenPak keeps its secrets in this
// process's memory only, and says so.

#pragma once

#include <filesystem>
#include <memory>
#include <string>

namespace OpenPak {
class SecretStore;
}

namespace FrontendCommon {

/// This platform's store, or null when it cannot be reached here. Not yet checked.
/// Android: call from a JNI method on a Java thread (the Kotlin class is found through the app's
/// class loader); the store itself can then be used from any thread.
std::shared_ptr<OpenPak::SecretStore> CreatePlatformSecretStore();

/// Creates the platform store, checks it with a store/load/erase round trip of a dummy key, and
/// installs it with OpenPak::SetSecretStore. Call before OpenPak::BootConnection::Run. Later calls
/// return the first answer. Returns whether a persistent store is installed.
bool InstallSecretStore();

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
/// Test helpers for the Linux/BSD host-bound local store and Desktop/Game Mode hybrid mirror.
std::shared_ptr<OpenPak::SecretStore> CreateLocalSealedSecretStoreForTest(
    const std::filesystem::path& dir, std::string machine_id, bool primary_unavailable);
std::shared_ptr<OpenPak::SecretStore> CreateHybridSecretStoreForTest(
    std::shared_ptr<OpenPak::SecretStore> primary, std::shared_ptr<OpenPak::SecretStore> local);
#endif

} // namespace FrontendCommon
