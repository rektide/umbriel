#include "input/remote_desktop_permissions.h"

#include "check.h"
#include "core/private_state_file.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

using umbriel::PrivateStateFileLock;
using umbriel::RemoteDesktopCommitError;
using umbriel::RemoteDesktopPermissions;

namespace {
  constexpr std::string_view kId = "11111111111111111111111111111111";
  constexpr std::string_view kToken = "2222222222222222222222222222222222222222222222222222222222222222";

  std::string record(std::string_view id = kId, std::string_view token = kToken, unsigned capabilities = 3) {
    return std::format(
        R"({{"id":"{}","token":"{}","application":"org.test.Remote","capabilities":{}}})", id, token, capabilities
    );
  }

  std::string
  document(std::string_view records, std::string_view vendor = "umbriel-remote-desktop", unsigned version = 1) {
    return std::format(R"({{"vendor":"{}","version":{},"grants":[{}]}})", vendor, version, records);
  }

  class Fixture {
  public:
    Fixture() {
      std::array<char, 64> pattern{};
      constexpr std::string_view prefix = "/tmp/umbriel-rd-permissions.XXXXXX";
      std::ranges::copy(prefix, pattern.begin());
      if (mkdtemp(pattern.data()) == nullptr) {
        throw std::runtime_error("could not create a private permission test directory");
      }
      directory = pattern.data();
      path = directory / "state/remote-desktop-permissions.json";
    }
    ~Fixture() {
      std::error_code error;
      chmod(path.parent_path().c_str(), 0700);
      chmod(path.c_str(), 0600);
      std::filesystem::remove_all(directory, error);
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    void write(std::string_view bytes, mode_t permissions = 0600) const {
      std::filesystem::create_directories(path.parent_path());
      std::ofstream output(path, std::ios::binary | std::ios::trunc);
      output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      output.close();
      if (!output || chmod(path.c_str(), permissions) != 0) {
        throw std::runtime_error("could not seed the private permission test store");
      }
    }

    std::string read() const {
      std::ifstream input(path, std::ios::binary);
      return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }

    std::filesystem::path directory;
    std::filesystem::path path;
  };

  void rejectedStore(const Fixture& fixture) {
    const std::string before = fixture.read();
    RemoteDesktopPermissions permissions(fixture.path);
    CHECK(!permissions.prepareRestore(kToken, "org.test.Remote", 3, 2, 11, ":1.1"));
    CHECK(!permissions.issue("org.test.New", 3, 2, 11, ":1.1"));
    CHECK(!permissions.list().has_value());
    CHECK(fixture.read() == before);
  }
} // namespace

UMBRIEL_TEST(issueValidatesMasksModesScopesAndAppLabels) {
  Fixture fixture;
  RemoteDesktopPermissions permissions(fixture.path);
  CHECK(!permissions.issue("org.test.Remote", 0, 2, 11, ":1.1"));
  CHECK(!permissions.issue("org.test.Remote", 4, 2, 11, ":1.1"));
  CHECK(!permissions.issue("org.test.Remote", 7, 2, 11, ":1.1"));
  CHECK(!permissions.issue("org.test.Remote", 1, 0, 11, ":1.1"));
  CHECK(!permissions.issue("org.test.Remote", 1, 3, 11, ":1.1"));
  CHECK(!permissions.issue("org.test.Remote", 1, 2, 0, ":1.1"));
  CHECK(!permissions.issue("org.test.Remote", 1, 1, 11, ""));
  CHECK(!permissions.issue("org.test.Remote", 1, 1, 11, std::string(256, 'x')));
  CHECK(!permissions.issue(std::string(257, 'a'), 1, 2, 11, ":1.1"));
  // Blank application label is valid and distinct from named applications.
  const auto blank = permissions.issue("", 3, 2, 11, "");
  CHECK(blank.has_value());
  if (blank) {
    CHECK(RemoteDesktopPermissions::validGrantId(blank->id));
    CHECK(RemoteDesktopPermissions::validCredentialFormat(blank->token));
    CHECK(!permissions.prepareRestore(blank->token, "org.test.Remote", 3, 2, 11, ""));
    CHECK(permissions.prepareRestore(blank->token, "", 3, 2, 11, "").has_value());
  }
}

UMBRIEL_TEST(mode1IsMemoryOnlyScopedByPeerAndInstanceAndRotatesOnCommit) {
  Fixture fixture;
  RemoteDesktopPermissions permissions(fixture.path);
  const auto first = permissions.issue("org.test.App", 3, 1, 11, ":1.42");
  const auto second = permissions.issue("org.test.App", 2, 1, 11, ":1.99");
  const auto third = permissions.issue("org.test.App", 1, 1, 22, ":1.42");
  CHECK(first && second && third);
  if (!first || !second || !third) {
    return;
  }
  CHECK(!std::filesystem::exists(fixture.path));

  // Wrong peer or wrong instance cannot restore.
  CHECK(!permissions.prepareRestore(first->token, "org.test.App", 3, 1, 22, ":1.42"));
  CHECK(!permissions.prepareRestore(first->token, "org.test.App", 3, 1, 11, ":1.99"));
  CHECK(!permissions.prepareRestore(first->token, "org.test.App", 3, 2, 11, ":1.42"));

  // Prepare does not consume; commit rotates into weaker device mask.
  const auto resA = permissions.prepareRestore(first->token, "org.test.App", 1, 1, 11, ":1.42");
  const auto resB = permissions.prepareRestore(first->token, "org.test.App", 1, 1, 11, ":1.42");
  CHECK(resA && resB);
  if (!resA || !resB) {
    return;
  }
  const auto committed = permissions.commitRestore(*resA);
  CHECK(committed.has_value());
  if (!committed) {
    return;
  }
  CHECK_EQ(committed->id, first->id);
  CHECK_EQ(committed->capabilities, 1U);
  CHECK_EQ(committed->persistMode, 1U);
  CHECK(committed->token != first->token);

  // Second concurrent reservation must fail.
  const auto loser = permissions.commitRestore(*resB);
  CHECK(!loser.has_value());
  CHECK(loser.error() == RemoteDesktopCommitError::InvalidOrConsumed);

  // Rotated grant now holds weaker scope (keyboard only): asking for pointer fails without consuming.
  CHECK(!permissions.prepareRestore(committed->token, "org.test.App", 3, 1, 11, ":1.42"));
  CHECK(permissions.prepareRestore(committed->token, "org.test.App", 1, 1, 11, ":1.42").has_value());

  // Separate instance on disk sees no mode-1 grants.
  RemoteDesktopPermissions otherInstance(fixture.path);
  CHECK(!otherInstance.prepareRestore(committed->token, "org.test.App", 1, 1, 11, ":1.42"));

  // expireScope affects only matching (peer, instance).
  const auto expiredScope = permissions.expireScope(11, ":1.42");
  CHECK_EQ(expiredScope.size(), 1U);
  CHECK(!permissions.prepareRestore(committed->token, "org.test.App", 1, 1, 11, ":1.42"));
  CHECK(permissions.prepareRestore(second->token, "org.test.App", 2, 1, 11, ":1.99").has_value());
  CHECK(permissions.prepareRestore(third->token, "org.test.App", 1, 1, 22, ":1.42").has_value());

  // expirePeer affects only that peer.
  const auto expiredPeer = permissions.expirePeer(11);
  CHECK_EQ(expiredPeer.size(), 1U);
  CHECK(!permissions.prepareRestore(second->token, "org.test.App", 2, 1, 11, ":1.99"));
  CHECK(permissions.prepareRestore(third->token, "org.test.App", 1, 1, 22, ":1.42").has_value());
}

UMBRIEL_TEST(mode2ConcurrentRestoreRaceAllowsExactlyOneWinnerAndSurvivesRestart) {
  Fixture fixture;
  RemoteDesktopPermissions issuer(fixture.path);
  RemoteDesktopPermissions rival(fixture.path);
  const auto durable = issuer.issue("org.test.Remote", 3, 2, 11, ":1.1");
  CHECK(durable.has_value());
  if (!durable) {
    return;
  }

  // Verify on-disk vendor and private permissions.
  struct stat fileStat{};
  CHECK_EQ(stat(fixture.path.c_str(), &fileStat), 0);
  CHECK_EQ(fileStat.st_mode & 0777, 0600U);
  const auto onDisk = nlohmann::json::parse(fixture.read());
  CHECK_EQ(onDisk["vendor"].get<std::string>(), "umbriel-remote-desktop");
  CHECK_EQ(onDisk["version"].get<int>(), 1);
  CHECK_EQ(onDisk["grants"].size(), 1U);

  // Two sessions prepare against the same credential before either commits.
  const auto res1 = issuer.prepareRestore(durable->token, "org.test.Remote", 3, 2, 11, ":1.1");
  const auto res2 = rival.prepareRestore(durable->token, "org.test.Remote", 2, 2, 22, ":1.2");
  CHECK(res1 && res2);
  if (!res1 || !res2) {
    return;
  }

  // First commit wins and rotates.
  const auto win = rival.commitRestore(*res2);
  CHECK(win.has_value());
  if (!win) {
    return;
  }
  CHECK_EQ(win->id, durable->id);
  CHECK_EQ(win->capabilities, 2U);
  CHECK_EQ(win->persistMode, 2U);
  CHECK(win->token != durable->token);

  // Second commit must fail because durable store was rotated under lock.
  const auto lose = issuer.commitRestore(*res1);
  CHECK(!lose.has_value());
  CHECK(lose.error() == RemoteDesktopCommitError::InvalidOrConsumed);

  // Restart picks up the rotated weaker grant.
  RemoteDesktopPermissions restarted(fixture.path);
  CHECK(!restarted.prepareRestore(durable->token, "org.test.Remote", 2, 2, 33, ":1.3"));
  CHECK(!restarted.prepareRestore(win->token, "org.test.Remote", 3, 2, 33, ":1.3"));
  const auto nextRes = restarted.prepareRestore(win->token, "org.test.Remote", 2, 0, 33, ":1.3");
  CHECK(nextRes.has_value());
  if (nextRes) {
    // Mode 2 -> 0 consumes the durable record and returns no new token.
    const auto once = restarted.commitRestore(*nextRes);
    CHECK(once.has_value());
    if (once) {
      CHECK_EQ(once->id, durable->id);
      CHECK_EQ(once->persistMode, 0U);
      CHECK(once->token.empty());
    }
    const auto listed = restarted.list();
    CHECK(listed && listed->empty());
  }
}

UMBRIEL_TEST(mode2To1DeletesDurableBeforePublishingMemoryAndFailsCleanlyOnWriteError) {
  Fixture fixture;
  RemoteDesktopPermissions permissions(fixture.path);
  const auto durable = permissions.issue("org.test.Remote", 3, 2, 11, ":1.1");
  CHECK(durable.has_value());
  if (!durable) {
    return;
  }

  // First verify write failure on 2 -> 1 fails commit and does NOT publish memory record or lose durable record.
  const auto blockedRes = permissions.prepareRestore(durable->token, "org.test.Remote", 3, 1, 22, ":1.55");
  CHECK(blockedRes.has_value());
  if (!blockedRes) {
    return;
  }
  const auto lockPath = fixture.path.parent_path() / ".remote-desktop-permissions.lock";
  const int lockFd = open(lockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  CHECK(lockFd >= 0);
  if (lockFd >= 0) {
    CHECK_EQ(flock(lockFd, LOCK_EX | LOCK_NB), 0);
    const auto failed = permissions.commitRestore(*blockedRes);
    CHECK(!failed.has_value());
    CHECK(failed.error() == RemoteDesktopCommitError::StoreError);
    CHECK_EQ(close(lockFd), 0);
  }
  // Durable grant is still intact on disk and still restorable.
  RemoteDesktopPermissions checkIntact(fixture.path);
  CHECK(checkIntact.prepareRestore(durable->token, "org.test.Remote", 3, 2, 33, ":1.66").has_value());

  // Now perform real 2 -> 1 downgrade.
  const auto downgraded = permissions.commitRestore(*blockedRes);
  CHECK(downgraded.has_value());
  if (!downgraded) {
    return;
  }
  CHECK_EQ(downgraded->persistMode, 1U);
  CHECK_EQ(downgraded->id, durable->id);
  CHECK(downgraded->token != durable->token);

  // Disk must have zero durable records now.
  RemoteDesktopPermissions reopened(fixture.path);
  const auto diskList = reopened.list();
  CHECK(diskList && diskList->empty());
  CHECK(!reopened.prepareRestore(durable->token, "org.test.Remote", 3, 2, 11, ":1.1"));
  CHECK(!reopened.prepareRestore(downgraded->token, "org.test.Remote", 3, 1, 22, ":1.55"));

  // Memory record works in original instance for (22, ":1.55") and expires cleanly.
  CHECK(permissions.prepareRestore(downgraded->token, "org.test.Remote", 3, 1, 22, ":1.55").has_value());
  permissions.expireScope(22, ":1.55");
  CHECK(!permissions.prepareRestore(downgraded->token, "org.test.Remote", 3, 1, 22, ":1.55"));
}

UMBRIEL_TEST(revokeHandlesSpecificAllConsumedAndDiskFailure) {
  Fixture fixture;
  RemoteDesktopPermissions permissions(fixture.path);
  const auto durable = permissions.issue("org.test.Durable", 3, 2, 11, ":1.1");
  const auto ephemeral = permissions.issue("org.test.Ephemeral", 1, 1, 11, ":1.2");
  CHECK(durable && ephemeral);
  if (!durable || !ephemeral) {
    return;
  }

  // Invalid id rejected without mutating anything.
  const auto bad = permissions.revoke("not-a-grant-id");
  CHECK(!bad.validId && !bad.ok);

  // Revoke ephemeral grant.
  const auto revEph = permissions.revoke(ephemeral->id);
  CHECK(revEph.validId && revEph.ok && !revEph.revokeAll);
  CHECK(!permissions.prepareRestore(ephemeral->token, "org.test.Ephemeral", 1, 1, 11, ":1.2"));

  // Revoking an already-consumed/unknown valid 32-hex ID succeeds (for one-time restored sessions).
  const auto revUnknown = permissions.revoke("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  CHECK(revUnknown.validId && revUnknown.ok && !revUnknown.revokeAll);

  // Lock held simulates disk error: revoke("all") still drops ephemeral grants and returns ok=false.
  const auto ephemeral2 = permissions.issue("org.test.Ephemeral2", 2, 1, 11, ":1.3");
  CHECK(ephemeral2.has_value());
  const auto lockPath = fixture.path.parent_path() / ".remote-desktop-permissions.lock";
  const int lockFd = open(lockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  CHECK(lockFd >= 0);
  if (lockFd >= 0) {
    CHECK_EQ(flock(lockFd, LOCK_EX | LOCK_NB), 0);
    const auto revFail = permissions.revoke("all");
    CHECK(revFail.validId && !revFail.ok && revFail.revokeAll);
    CHECK_EQ(close(lockFd), 0);
  }
  if (ephemeral2) {
    CHECK(!permissions.prepareRestore(ephemeral2->token, "org.test.Ephemeral2", 2, 1, 11, ":1.3"));
  }
  // Durable grant still exists on disk because removal failed; now revoke cleanly.
  const auto revAll = permissions.revoke("all");
  CHECK(revAll.validId && revAll.ok && revAll.revokeAll);
  const auto listed = permissions.list();
  CHECK(listed && listed->empty());
  CHECK(!permissions.prepareRestore(durable->token, "org.test.Durable", 3, 2, 11, ":1.1"));
}

UMBRIEL_TEST(wrongVendorMalformedInsecureAndSymlinkStoresAreRejected) {
  constexpr std::string_view otherToken = "3333333333333333333333333333333333333333333333333333333333333333";
  const std::array documents{
      // InputCapture schema (no vendor field) must be rejected.
      std::format(R"({{"version":1,"grants":[{}]}})", record()),
      // Foreign vendor must be rejected.
      document(record(), "umbriel-input-capture", 1),
      document(record(), "umbriel-remote-desktop", 2),
      std::string{"{"},
      document(record() + "," + record(kId, otherToken)),
      document(record() + "," + record("44444444444444444444444444444444", otherToken, 4)),
      document(record("short-id")),
  };
  for (const auto& bytes : documents) {
    Fixture fixture;
    fixture.write(bytes);
    rejectedStore(fixture);
  }

  // World-readable file rejected.
  {
    Fixture fixture;
    fixture.write(document(record()), 0644);
    rejectedStore(fixture);
  }
  // Symlink store rejected.
  {
    Fixture fixture;
    fixture.write(document(record()));
    const auto target = fixture.path.parent_path() / "target.json";
    std::filesystem::rename(fixture.path, target);
    std::filesystem::create_symlink(target, fixture.path);
    rejectedStore(fixture);
    CHECK(std::filesystem::is_symlink(fixture.path));
  }
}

int main() { return RUN_TESTS(); }
