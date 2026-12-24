#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace umbriel {

  inline constexpr std::string_view kRemoteDesktopRevokeAllWord = "all";
  inline constexpr std::string_view kRemoteDesktopVendor = "umbriel-remote-desktop";
  inline constexpr size_t kRemoteDesktopGrantIdLength = 32;
  inline constexpr size_t kRemoteDesktopCredentialLength = 64;
  inline constexpr size_t kRemoteDesktopMaxApplicationBytes = 256;
  inline constexpr size_t kRemoteDesktopMaxScopeBytes = 255;

  // Volatile-zeroes secret string storage before clearing it.
  void scrubRemoteDesktopSecret(std::string& value);

  struct RemoteDesktopPermission {
    std::string id;
    std::string application;
    uint32_t capabilities = 0;
    uint32_t persistMode = 0;
  };

  struct RemoteDesktopGrant {
    std::string id;
    std::string token;
    uint32_t capabilities = 0;
    uint32_t persistMode = 0;
  };

  // Session-local reservation validated during prepare without consuming the
  // stored credential. Commit re-reads and consumes/rotates it atomically.
  struct RemoteDesktopRestoreReservation {
    std::string grantId;
    std::string token;
    std::string application;
    uint32_t requestedDevices = 0;
    uint32_t requestedPersistMode = 0;
    uint32_t storedPersistMode = 0;
    uint64_t peerId = 0;
    std::string applicationInstance;

    void clear();
  };

  enum class RemoteDesktopCommitError : uint8_t {
    InvalidOrConsumed,
    StoreError,
  };

  struct RemoteDesktopRevokeResult {
    bool validId = false;
    bool ok = false;
    bool revokeAll = false;
    std::vector<std::string> affectedIds;
  };

  // Separate credential store for RemoteDesktop input grants.
  // Mode 1 grants live in memory only, bound to (peerId, applicationInstance).
  // Mode 2 grants live in a private state file with vendor "umbriel-remote-desktop".
  class RemoteDesktopPermissions {
  public:
    explicit RemoteDesktopPermissions(std::filesystem::path path);
    static std::filesystem::path defaultPath();
    static bool validGrantId(std::string_view id);
    static bool validCredentialFormat(std::string_view token);

    // Validates a restore candidate without consuming or mutating any record.
    [[nodiscard]] std::optional<RemoteDesktopRestoreReservation> prepareRestore(
        std::string_view token, std::string_view application, uint32_t requestedDevices, uint32_t requestedPersistMode,
        uint64_t peerId, std::string_view applicationInstance
    );

    // Re-reads under durable lock when needed, revalidates, and consumes/rotates
    // the reserved credential exactly once.
    [[nodiscard]] std::expected<RemoteDesktopGrant, RemoteDesktopCommitError>
    commitRestore(const RemoteDesktopRestoreReservation& reservation);

    // Issues a fresh remembered grant (mode 1 or 2) at commit after explicit user approval.
    [[nodiscard]] std::expected<RemoteDesktopGrant, RemoteDesktopCommitError> issue(
        std::string_view application, uint32_t capabilities, uint32_t persistMode, uint64_t peerId,
        std::string_view applicationInstance
    );

    // Lists active grants without ever exposing secret tokens. Returns std::nullopt
    // when the durable store exists but cannot be safely loaded.
    [[nodiscard]] std::optional<std::vector<RemoteDesktopPermission>> list();

    // Revokes a specific grant ID or "all". Always reports affected IDs so callers
    // can stop live control even if durable removal fails.
    [[nodiscard]] RemoteDesktopRevokeResult revoke(std::string_view id);

    // Expires mode 1 grants bound to (peerId, applicationInstance). Returns affected grant IDs.
    std::vector<std::string> expireScope(uint64_t peerId, std::string_view applicationInstance);

    // Expires all mode 1 grants bound to peerId. Returns affected grant IDs.
    std::vector<std::string> expirePeer(uint64_t peerId);

  private:
    struct Record {
      RemoteDesktopPermission permission;
      std::string token;
      uint64_t peerId = 0;
      std::string applicationInstance;
    };

    bool load();
    bool save(const std::vector<Record>& records) const;

    std::filesystem::path m_path;
    std::vector<Record> m_records;
    bool m_loaded = false;
  };

} // namespace umbriel
