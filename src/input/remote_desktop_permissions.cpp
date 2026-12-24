#include "input/remote_desktop_permissions.h"

#include "core/private_state_file.h"

#include <algorithm>
#include <cstdlib>
#include <nlohmann/json.hpp>
#include <utility>

namespace umbriel {

  namespace {
    constexpr std::string_view kStoreLockName = ".remote-desktop-permissions.lock";
    constexpr std::string_view kTempPrefix = ".remote-desktop-";
    constexpr size_t kMaxGrants = 128;
    constexpr size_t kMaxStoreBytes = 256 * 1024;
    constexpr uint32_t kSupportedDevices = 3;

    bool hexString(std::string_view value, size_t length) {
      return value.size() == length
          && std::ranges::all_of(value, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    }

    bool validJsonString(std::string_view value) {
      try {
        nlohmann::json(value).dump();
      } catch (const nlohmann::json::exception&) {
        return false;
      }
      return true;
    }

    bool validCommonRequest(
        std::string_view application, uint32_t devices, uint32_t persistMode, uint64_t peerId,
        std::string_view applicationInstance
    ) {
      if (application.size() > kRemoteDesktopMaxApplicationBytes
          || devices == 0
          || (devices & ~kSupportedDevices) != 0
          || persistMode > 2
          || peerId == 0
          || applicationInstance.size() > kRemoteDesktopMaxScopeBytes) {
        return false;
      }
      if (persistMode == 1 && applicationInstance.empty()) {
        return false;
      }
      return validJsonString(application);
    }

    void scrubRecordToken(std::string& token) { scrubRemoteDesktopSecret(token); }
  } // namespace

  void scrubRemoteDesktopSecret(std::string& value) {
    volatile char* ptr = value.data();
    for (size_t i = 0; i < value.size(); ++i) {
      ptr[i] = 0;
    }
    value.clear();
  }

  void RemoteDesktopRestoreReservation::clear() {
    grantId.clear();
    scrubRemoteDesktopSecret(token);
    application.clear();
    requestedDevices = 0;
    requestedPersistMode = 0;
    storedPersistMode = 0;
    peerId = 0;
    applicationInstance.clear();
  }

  RemoteDesktopPermissions::RemoteDesktopPermissions(std::filesystem::path path) : m_path(std::move(path)) {
    m_loaded = load();
  }

  std::filesystem::path RemoteDesktopPermissions::defaultPath() {
    if (const char* state = std::getenv("XDG_STATE_HOME"); state != nullptr && *state != '\0') {
      return std::filesystem::path(state) / "umbriel/remote-desktop-permissions.json";
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
      return std::filesystem::path(home) / ".local/state/umbriel/remote-desktop-permissions.json";
    }
    return {};
  }

  bool RemoteDesktopPermissions::validGrantId(std::string_view id) {
    return hexString(id, kRemoteDesktopGrantIdLength);
  }

  bool RemoteDesktopPermissions::validCredentialFormat(std::string_view token) {
    return hexString(token, kRemoteDesktopCredentialLength);
  }

  bool RemoteDesktopPermissions::load() {
    const auto contents = readPrivateStateFile(m_path, kMaxStoreBytes);
    if (!contents) {
      return false;
    }
    if (contents->missing) {
      for (auto& record : m_records) {
        if (record.permission.persistMode == 2) {
          scrubRecordToken(record.token);
        }
      }
      std::erase_if(m_records, [](const auto& item) { return item.permission.persistMode == 2; });
      return true;
    }
    const auto data = nlohmann::json::parse(contents->bytes, nullptr, false);
    if (!data.is_object()
        || data.size() != 3
        || !data.contains("vendor")
        || !data["vendor"].is_string()
        || data["vendor"].get<std::string_view>() != kRemoteDesktopVendor
        || !data.contains("version")
        || !data["version"].is_number_unsigned()
        || data["version"] != 1
        || !data.contains("grants")
        || !data["grants"].is_array()
        || data["grants"].size() > kMaxGrants) {
      return false;
    }
    std::vector<Record> records;
    records.reserve(data["grants"].size());
    for (const auto& item : data["grants"]) {
      if (!item.is_object()
          || item.size() != 4
          || !item.contains("id")
          || !item["id"].is_string()
          || !item.contains("token")
          || !item["token"].is_string()
          || !item.contains("application")
          || !item["application"].is_string()
          || !item.contains("capabilities")
          || !item["capabilities"].is_number_unsigned()) {
        return false;
      }
      const auto id = item["id"].get<std::string>();
      const auto token = item["token"].get<std::string>();
      const auto application = item["application"].get<std::string>();
      const auto capabilities = item["capabilities"].get<uint64_t>();
      if (!validGrantId(id)
          || !validCredentialFormat(token)
          || application.size() > kRemoteDesktopMaxApplicationBytes
          || capabilities == 0
          || capabilities > kSupportedDevices
          || std::ranges::any_of(records, [&](const auto& record) {
               return record.permission.id == id || record.token == token;
             })) {
        return false;
      }
      records.push_back(
          {.permission = {id, application, static_cast<uint32_t>(capabilities), 2},
           .token = token,
           .peerId = 0,
           .applicationInstance = {}}
      );
    }
    for (auto& record : m_records) {
      if (record.permission.persistMode == 1) {
        records.push_back(std::move(record));
      } else {
        scrubRecordToken(record.token);
      }
    }
    m_records = std::move(records);
    return true;
  }

  bool RemoteDesktopPermissions::save(const std::vector<Record>& records) const {
    if (m_path.empty() || !m_path.is_absolute()) {
      return false;
    }
    auto data = nlohmann::json{
        {"vendor", kRemoteDesktopVendor},
        {"version", 1},
        {"grants", nlohmann::json::array()},
    };
    for (const auto& record : records) {
      if (record.permission.persistMode == 2) {
        data["grants"].push_back({
            {"id", record.permission.id},
            {"application", record.permission.application},
            {"capabilities", record.permission.capabilities},
            {"token", record.token},
        });
      }
    }
    std::string bytes;
    try {
      bytes = data.dump() + '\n';
    } catch (const nlohmann::json::exception&) {
      return false;
    }
    if (bytes.size() > kMaxStoreBytes) {
      scrubRemoteDesktopSecret(bytes);
      return false;
    }
    const bool written = writePrivateStateFile(m_path, bytes, kTempPrefix);
    scrubRemoteDesktopSecret(bytes);
    return written;
  }

  std::optional<RemoteDesktopRestoreReservation> RemoteDesktopPermissions::prepareRestore(
      std::string_view token, std::string_view application, uint32_t requestedDevices, uint32_t requestedPersistMode,
      uint64_t peerId, std::string_view applicationInstance
  ) {
    if (!validCommonRequest(application, requestedDevices, requestedPersistMode, peerId, applicationInstance)
        || !validCredentialFormat(token)) {
      return std::nullopt;
    }

    const bool ephemeralMatch = std::ranges::any_of(m_records, [token](const auto& record) {
      return record.permission.persistMode == 1 && record.token == token;
    });
    if (!ephemeralMatch) {
      PrivateStateFileLock lock(m_path, kStoreLockName);
      if (!lock || !(m_loaded = load())) {
        return std::nullopt;
      }
    }

    const auto found = std::ranges::find(m_records, token, &Record::token);
    if (found == m_records.end()
        || found->permission.application != application
        || (requestedDevices & ~found->permission.capabilities) != 0
        || requestedPersistMode > found->permission.persistMode) {
      return std::nullopt;
    }
    if (found->permission.persistMode == 1
        && (found->peerId != peerId || found->applicationInstance != applicationInstance)) {
      return std::nullopt;
    }
    if (requestedPersistMode == 1 && applicationInstance.empty()) {
      return std::nullopt;
    }

    return RemoteDesktopRestoreReservation{
        .grantId = found->permission.id,
        .token = std::string(token),
        .application = std::string(application),
        .requestedDevices = requestedDevices,
        .requestedPersistMode = requestedPersistMode,
        .storedPersistMode = found->permission.persistMode,
        .peerId = peerId,
        .applicationInstance = std::string(applicationInstance),
    };
  }

  std::expected<RemoteDesktopGrant, RemoteDesktopCommitError>
  RemoteDesktopPermissions::commitRestore(const RemoteDesktopRestoreReservation& reservation) {
    if (!validGrantId(reservation.grantId)
        || !validCredentialFormat(reservation.token)
        || (reservation.storedPersistMode != 1 && reservation.storedPersistMode != 2)
        || !validCommonRequest(
            reservation.application, reservation.requestedDevices, reservation.requestedPersistMode, reservation.peerId,
            reservation.applicationInstance
        )) {
      return std::unexpected(RemoteDesktopCommitError::InvalidOrConsumed);
    }

    std::optional<PrivateStateFileLock> lock;
    if (reservation.storedPersistMode == 2) {
      lock.emplace(m_path, kStoreLockName);
      if (!*lock || !(m_loaded = load())) {
        return std::unexpected(RemoteDesktopCommitError::StoreError);
      }
    }

    const auto found = std::ranges::find_if(m_records, [&](const Record& record) {
      return record.token == reservation.token
          && record.permission.id == reservation.grantId
          && record.permission.persistMode == reservation.storedPersistMode;
    });
    if (found == m_records.end()
        || found->permission.application != reservation.application
        || (reservation.requestedDevices & ~found->permission.capabilities) != 0
        || reservation.requestedPersistMode > found->permission.persistMode
        || (found->permission.persistMode == 1
            && (found->peerId != reservation.peerId
                || found->applicationInstance != reservation.applicationInstance))) {
      return std::unexpected(RemoteDesktopCommitError::InvalidOrConsumed);
    }

    const std::string id = found->permission.id;
    std::optional<std::string> nextToken =
        reservation.requestedPersistMode != 0 ? randomHex(32) : std::optional<std::string>{std::string{}};
    if (!nextToken) {
      return std::unexpected(RemoteDesktopCommitError::StoreError);
    }

    const size_t index = static_cast<size_t>(found - m_records.begin());
    const bool wasDurable = found->permission.persistMode == 2;

    if (wasDurable && reservation.requestedPersistMode == 1) {
      // Mode 2 -> 1 must remove the durable record on disk BEFORE publishing the memory record.
      auto durableRemoved = m_records;
      durableRemoved.erase(durableRemoved.begin() + static_cast<ptrdiff_t>(index));
      if (!save(durableRemoved)) {
        scrubRemoteDesktopSecret(*nextToken);
        return std::unexpected(RemoteDesktopCommitError::StoreError);
      }
      scrubRecordToken(m_records[index].token);
      m_records[index].token = *nextToken;
      m_records[index].permission.capabilities = reservation.requestedDevices;
      m_records[index].permission.persistMode = 1;
      m_records[index].peerId = reservation.peerId;
      m_records[index].applicationInstance = reservation.applicationInstance;
    } else if (reservation.requestedPersistMode == 0) {
      auto nextRecords = m_records;
      nextRecords.erase(nextRecords.begin() + static_cast<ptrdiff_t>(index));
      if (wasDurable && !save(nextRecords)) {
        return std::unexpected(RemoteDesktopCommitError::StoreError);
      }
      scrubRecordToken(m_records[index].token);
      m_records = std::move(nextRecords);
    } else {
      // Same mode (2 -> 2 or 1 -> 1), rotating into the requested (possibly weaker) device mask.
      auto nextRecords = m_records;
      nextRecords[index].token = *nextToken;
      nextRecords[index].permission.capabilities = reservation.requestedDevices;
      nextRecords[index].permission.persistMode = reservation.requestedPersistMode;
      if (reservation.requestedPersistMode == 1) {
        nextRecords[index].peerId = reservation.peerId;
        nextRecords[index].applicationInstance = reservation.applicationInstance;
      } else {
        nextRecords[index].peerId = 0;
        nextRecords[index].applicationInstance.clear();
      }
      if (wasDurable && !save(nextRecords)) {
        scrubRemoteDesktopSecret(*nextToken);
        return std::unexpected(RemoteDesktopCommitError::StoreError);
      }
      scrubRecordToken(m_records[index].token);
      m_records = std::move(nextRecords);
    }

    return RemoteDesktopGrant{
        .id = id,
        .token = std::move(*nextToken),
        .capabilities = reservation.requestedDevices,
        .persistMode = reservation.requestedPersistMode,
    };
  }

  std::expected<RemoteDesktopGrant, RemoteDesktopCommitError> RemoteDesktopPermissions::issue(
      std::string_view application, uint32_t capabilities, uint32_t persistMode, uint64_t peerId,
      std::string_view applicationInstance
  ) {
    if (persistMode == 0
        || !validCommonRequest(application, capabilities, persistMode, peerId, applicationInstance)) {
      return std::unexpected(RemoteDesktopCommitError::InvalidOrConsumed);
    }

    std::optional<PrivateStateFileLock> lock;
    if (persistMode == 2) {
      lock.emplace(m_path, kStoreLockName);
      if (!*lock || !(m_loaded = load())) {
        return std::unexpected(RemoteDesktopCommitError::StoreError);
      }
    }
    if (m_records.size() >= kMaxGrants) {
      return std::unexpected(RemoteDesktopCommitError::StoreError);
    }
    const auto id = randomHex(16);
    auto token = randomHex(32);
    if (!id || !token) {
      return std::unexpected(RemoteDesktopCommitError::StoreError);
    }

    auto records = m_records;
    records.push_back({
        .permission = {*id, std::string(application), capabilities, persistMode},
        .token = *token,
        .peerId = persistMode == 1 ? peerId : 0,
        .applicationInstance = persistMode == 1 ? std::string(applicationInstance) : std::string{},
    });
    if (persistMode == 2 && !save(records)) {
      scrubRemoteDesktopSecret(*token);
      return std::unexpected(RemoteDesktopCommitError::StoreError);
    }
    m_records = std::move(records);
    return RemoteDesktopGrant{
        .id = *id,
        .token = std::move(*token),
        .capabilities = capabilities,
        .persistMode = persistMode,
    };
  }

  std::optional<std::vector<RemoteDesktopPermission>> RemoteDesktopPermissions::list() {
    PrivateStateFileLock lock(m_path, kStoreLockName);
    if (!lock) {
      return std::nullopt;
    }
    m_loaded = load();
    if (!m_loaded) {
      return std::nullopt;
    }
    std::vector<RemoteDesktopPermission> result;
    result.reserve(m_records.size());
    for (const auto& record : m_records) {
      result.push_back(record.permission);
    }
    return result;
  }

  RemoteDesktopRevokeResult RemoteDesktopPermissions::revoke(std::string_view id) {
    const bool all = id == kRemoteDesktopRevokeAllWord;
    if (!all && !validGrantId(id)) {
      return {};
    }

    RemoteDesktopRevokeResult result{.validId = true, .ok = false, .revokeAll = all, .affectedIds = {}};
    if (!all) {
      result.affectedIds.emplace_back(id);
    }

    const bool ephemeralOnly = !all && std::ranges::any_of(m_records, [id](const auto& record) {
      return record.permission.persistMode == 1 && record.permission.id == id;
    });
    if (ephemeralOnly) {
      for (auto& record : m_records) {
        if (record.permission.persistMode == 1 && record.permission.id == id) {
          scrubRecordToken(record.token);
        }
      }
      std::erase_if(m_records, [id](const auto& record) {
        return record.permission.persistMode == 1 && record.permission.id == id;
      });
      result.ok = true;
      return result;
    }

    auto dropEphemeralAll = [&]() {
      for (auto& record : m_records) {
        if (record.permission.persistMode == 1) {
          if (!std::ranges::contains(result.affectedIds, record.permission.id)) {
            result.affectedIds.push_back(record.permission.id);
          }
          scrubRecordToken(record.token);
        }
      }
      std::erase_if(m_records, [](const auto& record) { return record.permission.persistMode == 1; });
    };

    PrivateStateFileLock lock(m_path, kStoreLockName);
    if (!lock) {
      if (all) {
        dropEphemeralAll();
      }
      return result;
    }
    m_loaded = load();
    if (!m_loaded) {
      if (all) {
        dropEphemeralAll();
      }
      return result;
    }

    for (const auto& record : m_records) {
      if (all || record.permission.id == id) {
        if (!std::ranges::contains(result.affectedIds, record.permission.id)) {
          result.affectedIds.push_back(record.permission.id);
        }
      }
    }

    if (!all && std::ranges::none_of(m_records, [id](const auto& item) { return item.permission.id == id; })) {
      // A restored-once session may still hold this grant ID after consuming the stored record.
      result.ok = true;
      return result;
    }

    const bool durableAffected = std::ranges::any_of(m_records, [id, all](const auto& item) {
      return item.permission.persistMode == 2 && (all || item.permission.id == id);
    });

    auto nextRecords = m_records;
    std::erase_if(nextRecords, [id, all](const auto& item) { return all || item.permission.id == id; });

    if (durableAffected && !save(nextRecords)) {
      // Disk write failed: do not claim durable removal, but still drop ephemeral grants on revoke-all.
      if (all) {
        dropEphemeralAll();
      }
      return result;
    }

    for (auto& record : m_records) {
      if (all || record.permission.id == id) {
        scrubRecordToken(record.token);
      }
    }
    m_records = std::move(nextRecords);
    result.ok = true;
    return result;
  }

  std::vector<std::string>
  RemoteDesktopPermissions::expireScope(uint64_t peerId, std::string_view applicationInstance) {
    std::vector<std::string> affected;
    if (peerId == 0 || applicationInstance.empty()) {
      return affected;
    }
    for (auto& record : m_records) {
      if (record.permission.persistMode == 1
          && record.peerId == peerId
          && record.applicationInstance == applicationInstance) {
        affected.push_back(record.permission.id);
        scrubRecordToken(record.token);
      }
    }
    std::erase_if(m_records, [&](const auto& record) {
      return record.permission.persistMode == 1
          && record.peerId == peerId
          && record.applicationInstance == applicationInstance;
    });
    return affected;
  }

  std::vector<std::string> RemoteDesktopPermissions::expirePeer(uint64_t peerId) {
    std::vector<std::string> affected;
    if (peerId == 0) {
      return affected;
    }
    for (auto& record : m_records) {
      if (record.permission.persistMode == 1 && record.peerId == peerId) {
        affected.push_back(record.permission.id);
        scrubRecordToken(record.token);
      }
    }
    std::erase_if(m_records, [peerId](const auto& record) {
      return record.permission.persistMode == 1 && record.peerId == peerId;
    });
    return affected;
  }

} // namespace umbriel
