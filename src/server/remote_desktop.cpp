#include "server/remote_desktop.h"

#include "config/config.h"
#include "core/log.h"
#include "input/eis.h"
#include "input/eis_geometry.h"
#include "input/emulated_device.h"
#include "input/input_capture.h"
#include "input/keyboard_layout.h"
#include "input/keysym_map.h"
#include "output/output.h"
#include "server/keyboards.h"
#include "server/overlays.h"
#include "server/server.h"
#include "wlr.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <linux/input-event-codes.h>
#include <memory>
#include <string>
#include <string_view>
#include <umbriel-remote-desktop-v1-server-protocol.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace umbriel {

  namespace {
    constexpr Logger kLog("remote-desktop");
    constexpr size_t kMaxSessionsPerPeer = 64;
    constexpr uint32_t kDeviceKeyboard = UMBRIEL_REMOTE_DESKTOP_SESSION_V1_DEVICE_KEYBOARD;
    constexpr uint32_t kDevicePointer = UMBRIEL_REMOTE_DESKTOP_SESSION_V1_DEVICE_POINTER;
    constexpr uint32_t kSupportedDevices = kDeviceKeyboard | kDevicePointer;
  } // namespace

  struct RemoteDesktop::Impl {
    struct Session;

    enum class Phase : uint8_t {
      New,
      Reviewing,
      Prepared,
      Started,
      EisIssued,
      Closed,
    };

    struct SelectedMonitor {
      Session* session = nullptr;
      wlr_output* output = nullptr;
      std::string mappingId;
      int32_t x = 0;
      int32_t y = 0;
      uint32_t width = 0;
      uint32_t height = 0;
      float scale = 1.0F;
      wl_output_transform transform = WL_OUTPUT_TRANSFORM_NORMAL;
      wl_listener destroyListener{};
      bool listening = false;

      ~SelectedMonitor() { detach(); }

      void detach() {
        if (listening) {
          wl_list_remove(&destroyListener.link);
          listening = false;
        }
        output = nullptr;
      }
    };

    struct Peer {
      struct DestroyListener {
        wl_listener listener{};
        Peer* peer = nullptr;
      } destroy;
      Impl* owner = nullptr;
      wl_client* client = nullptr;
      uint64_t id = 0;
      size_t sessionCount = 0;

      ~Peer() {
        if (destroy.listener.link.next != nullptr) {
          wl_list_remove(&destroy.listener.link);
          destroy.listener.link.next = nullptr;
        }
      }
    };

    struct Session {
      Impl& owner;
      wl_resource* resource = nullptr;
      wl_client* client = nullptr;
      uint64_t peerId = 0;
      uint64_t id = 0;
      Phase phase = Phase::New;

      bool persistenceSet = false;
      uint32_t persistMode = 0;
      std::string restoreCredential;
      std::string applicationInstance;

      std::string application;
      uint32_t requestedDevices = 0;
      uint32_t approvedDevices = 0;
      uint32_t pendingSerial = 0;
      bool rememberApproved = false;
      bool restoredInput = false;
      std::optional<RemoteDesktopRestoreReservation> restoreReservation;

      std::string grantId;
      uint32_t activeGrantPersistMode = 0;

      std::vector<std::unique_ptr<SelectedMonitor>> monitors;
      bool monitorsInvalid = false;

      std::unique_ptr<EmulatedKeyboard> legacyKeyboard;
      std::unique_ptr<EmulatedPointer> legacyPointer;
      KeysymMap keysymMap;

      EisInput::PortalEndpoint endpoint;

      explicit Session(Impl& owner) : owner(owner) {}

      ~Session() {
        close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_TRANSPORT, false);
        monitors.clear();
      }

      EmulatedKeyboard* ensureLegacyKeyboard() {
        if (legacyKeyboard != nullptr && legacyKeyboard->initialized()) {
          return legacyKeyboard.get();
        }
        auto keyboard = std::make_unique<EmulatedKeyboard>();
        wlr_keyboard* source = owner.server.keyboards().layoutSource();
        const XkbNames fallback =
            resolveXkbNames(config().input.keyboard, nullptr, owner.server.keyboards().systemKeymap());
        if (!keyboard->initialize(source, fallback, "Umbriel remote desktop keyboard")) {
          kLog.error("failed to initialize legacy remote desktop keyboard");
          return nullptr;
        }
        owner.server.addEmulatedKeyboard(&keyboard->wlr()->base);
        legacyKeyboard = std::move(keyboard);
        return legacyKeyboard.get();
      }

      EmulatedPointer* ensureLegacyPointer() {
        if (legacyPointer != nullptr && legacyPointer->initialized()) {
          return legacyPointer.get();
        }
        auto pointer = std::make_unique<EmulatedPointer>();
        pointer->initialize("Umbriel remote desktop pointer");
        owner.server.addEmulatedPointer(&pointer->wlr()->base);
        legacyPointer = std::move(pointer);
        return legacyPointer.get();
      }

      void releaseLegacyInput(bool silent) {
        if (legacyKeyboard != nullptr && legacyKeyboard->initialized()) {
          if (silent) {
            keysymMap.clear();
          } else {
            for (const KeysymKeyAction& action : keysymMap.releaseAll()) {
              legacyKeyboard->key(action.keycode, action.pressed);
            }
          }
          legacyKeyboard->release(silent);
        } else {
          keysymMap.clear();
        }
        if (legacyPointer != nullptr && legacyPointer->initialized()) {
          legacyPointer->release(silent);
        }
      }

      void destroyLegacyDevices(bool silent) {
        releaseLegacyInput(silent);
        if (legacyKeyboard != nullptr) {
          legacyKeyboard->finish(silent);
          legacyKeyboard.reset();
        }
        if (legacyPointer != nullptr) {
          legacyPointer->finish(silent);
          legacyPointer.reset();
        }
      }

      void rebuildLegacyKeymap() {
        if (legacyKeyboard == nullptr || !legacyKeyboard->initialized()) {
          return;
        }
        for (const KeysymKeyAction& action : keysymMap.releaseAll()) {
          legacyKeyboard->key(action.keycode, action.pressed);
        }
        wlr_keyboard* source = owner.server.keyboards().layoutSource();
        const XkbNames fallback =
            resolveXkbNames(config().input.keyboard, nullptr, owner.server.keyboards().systemKeymap());
        legacyKeyboard->rebuildKeymap(source, fallback);
      }

      void syncLegacyModifiers(const wlr_keyboard_modifiers& modifiers) {
        if (legacyKeyboard != nullptr && legacyKeyboard->initialized()) {
          legacyKeyboard->syncLocks(modifiers.locked, modifiers.group);
        }
      }

      bool isActiveOrPending() const {
        return phase == Phase::Reviewing
            || phase == Phase::Prepared
            || phase == Phase::Started
            || phase == Phase::EisIssued;
      }

      void detachMonitors() {
        for (const auto& mon : monitors) {
          mon->detach();
        }
      }

      void clearSecrets() {
        scrubRemoteDesktopSecret(restoreCredential);
        if (restoreReservation) {
          restoreReservation->clear();
          restoreReservation.reset();
        }
      }

      bool validateMonitors() const {
        if (monitorsInvalid) {
          return false;
        }
        for (const auto& mon : monitors) {
          if (mon->output == nullptr) {
            return false;
          }
          Output* output = owner.server.outputFromWlr(mon->output);
          if (output == nullptr || !mon->output->enabled || !output->desktopEnabled()) {
            return false;
          }
          if (mon->output->name == nullptr || mon->mappingId != mon->output->name) {
            return false;
          }
          wlr_box box{};
          wlr_output_layout_get_box(owner.server.outputLayout(), mon->output, &box);
          if (box.x != mon->x
              || box.y != mon->y
              || box.width != static_cast<int>(mon->width)
              || box.height != static_cast<int>(mon->height)) {
            return false;
          }
          if (wl_fixed_from_double(mon->output->scale) != wl_fixed_from_double(mon->scale)
              || mon->output->transform != mon->transform) {
            return false;
          }
        }
        return true;
      }

      void onSelectedMonitorDestroyed() {
        monitorsInvalid = true;
        if (isActiveOrPending()) {
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LAYOUT_CHANGED, true);
        }
      }

      void close(uint32_t reason, bool sendEvents = true) {
        if (phase == Phase::Closed) {
          return;
        }
        const Phase previous = phase;
        phase = Phase::Closed;
        const uint32_t serial = std::exchange(pendingSerial, 0);
        clearSecrets();
        detachMonitors();
        if (previous == Phase::Reviewing && owner.cancelled) {
          owner.cancelled(id);
        }
        destroyLegacyDevices(owner.server.stopping());
        if (endpoint.active()) {
          endpoint.close();
        }
        if (sendEvents && resource != nullptr) {
          if (previous == Phase::Reviewing && serial != 0) {
            const uint32_t status = reason == UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_DENIED
                ? UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_CANCELLED
                : UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED;
            umbriel_remote_desktop_session_v1_send_prepared(resource, serial, status, 0);
          }
          umbriel_remote_desktop_session_v1_send_closed(resource, reason);
        }
      }

      void setPersistence(uint32_t mode, const char* credential, const char* instance) {
        if (phase == Phase::Closed) {
          return;
        }
        if (phase != Phase::New
            || persistenceSet
            || mode > 2
            || credential == nullptr
            || instance == nullptr
            || std::char_traits<char>::length(credential) > kRemoteDesktopCredentialLength
            || std::char_traits<char>::length(instance) > kRemoteDesktopMaxScopeBytes) {
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_INVALID_STATE, true);
          return;
        }
        persistenceSet = true;
        persistMode = mode;
        restoreCredential = credential;
        applicationInstance = instance;
      }

      void addMonitor(
          wl_resource* outputResource, const char* mappingId, int32_t x, int32_t y, uint32_t width, uint32_t height
      ) {
        if (phase == Phase::Closed) {
          return;
        }
        if (phase != Phase::New
            || outputResource == nullptr
            || mappingId == nullptr
            || *mappingId == '\0'
            || width == 0
            || height == 0
            || width > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())
            || height > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_INVALID_STATE, true);
          return;
        }

        size_t liveOutputCount = 0;
        for (const auto& candidate : owner.server.outputs()) {
          if (candidate->wlr()->enabled && candidate->desktopEnabled()) {
            ++liveOutputCount;
          }
        }
        if (monitors.size() >= liveOutputCount) {
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_INVALID_STATE, true);
          return;
        }

        wlr_output* wlrOutput = wlr_output_from_resource(outputResource);
        Output* output = owner.server.outputFromWlr(wlrOutput);
        if (wlrOutput == nullptr || output == nullptr || !wlrOutput->enabled || !output->desktopEnabled()) {
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LAYOUT_CHANGED, true);
          return;
        }
        if (wlrOutput->name == nullptr || std::string_view(wlrOutput->name) != mappingId) {
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LAYOUT_CHANGED, true);
          return;
        }
        wlr_box box{};
        wlr_output_layout_get_box(owner.server.outputLayout(), wlrOutput, &box);
        if (box.x != x
            || box.y != y
            || box.width != static_cast<int>(width)
            || box.height != static_cast<int>(height)) {
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LAYOUT_CHANGED, true);
          return;
        }
        const bool duplicate = std::ranges::any_of(monitors, [&](const auto& existing) {
          return existing->output == wlrOutput || existing->mappingId == mappingId;
        });
        if (duplicate) {
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_INVALID_STATE, true);
          return;
        }

        auto monitor = std::make_unique<SelectedMonitor>();
        monitor->session = this;
        monitor->output = wlrOutput;
        monitor->mappingId = mappingId;
        monitor->x = x;
        monitor->y = y;
        monitor->width = width;
        monitor->height = height;
        monitor->scale = wlrOutput->scale;
        monitor->transform = wlrOutput->transform;
        monitor->destroyListener.notify = [](wl_listener* listener, void*) {
          SelectedMonitor* mon = nullptr;
          mon = wl_container_of(listener, mon, destroyListener);
          wl_list_remove(&mon->destroyListener.link);
          mon->listening = false;
          mon->output = nullptr;
          if (mon->session != nullptr) {
            mon->session->onSelectedMonitorDestroyed();
          }
        };
        wl_signal_add(&wlrOutput->events.destroy, &monitor->destroyListener);
        monitor->listening = true;
        monitors.push_back(std::move(monitor));
      }

      void prepare(uint32_t serial, const char* app, uint32_t devices) {
        if (phase == Phase::Closed) {
          return;
        }
        if (serial == 0 || phase != Phase::New) {
          umbriel_remote_desktop_session_v1_send_failed(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_INVALID_STATE
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_INVALID_STATE, true);
          return;
        }
        if (app == nullptr
            || std::char_traits<char>::length(app) > kRemoteDesktopMaxApplicationBytes
            || devices == 0
            || (devices & ~kSupportedDevices) != 0) {
          umbriel_remote_desktop_session_v1_send_prepared(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_INVALID_STATE, true);
          return;
        }
        if (owner.blocked()) {
          umbriel_remote_desktop_session_v1_send_prepared(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LOCKED_OR_INACTIVE, true);
          return;
        }
        if (owner.inputCaptureActive() || owner.reviewConflict()) {
          umbriel_remote_desktop_session_v1_send_prepared(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
          return;
        }
        if ((devices & kDevicePointer) != 0 && !owner.hasUsablePointerLayout()) {
          umbriel_remote_desktop_session_v1_send_prepared(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
          return;
        }
        if (!validateMonitors()) {
          umbriel_remote_desktop_session_v1_send_prepared(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LAYOUT_CHANGED, true);
          return;
        }

        application = app;
        requestedDevices = devices;
        pendingSerial = serial;

        std::optional<RemoteDesktopRestoreReservation> reservation;
        if (!restoreCredential.empty()) {
          reservation = owner.permissionStore.prepareRestore(
              restoreCredential, application, requestedDevices, persistMode, peerId, applicationInstance
          );
          scrubRemoteDesktopSecret(restoreCredential);
        }

        if (reservation) {
          restoreReservation = std::move(*reservation);
          restoredInput = true;
          if (monitors.empty()) {
            phase = Phase::Prepared;
            approvedDevices = requestedDevices;
            pendingSerial = 0;
            umbriel_remote_desktop_session_v1_send_prepared(
                resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_SUCCESS, approvedDevices
            );
            return;
          }
          // Combined session with a restored input grant STILL requires physical confirmation of the monitor list.
        }

        if (!owner.authorize) {
          pendingSerial = 0;
          umbriel_remote_desktop_session_v1_send_prepared(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
          return;
        }

        RemoteDesktopPrompt prompt;
        prompt.application = application;
        prompt.devices = requestedDevices;
        prompt.monitors.reserve(monitors.size());
        for (const auto& mon : monitors) {
          prompt.monitors.push_back(mon->mappingId);
        }
        prompt.persistMode = persistMode;
        prompt.restoredInput = restoredInput;
        prompt.canRemember = !restoredInput
            && ((persistMode == 1 && !applicationInstance.empty()) || persistMode == 2);

        phase = Phase::Reviewing;
        owner.authorize(id, std::move(prompt));
      }

      void commit(uint32_t serial) {
        if (phase == Phase::Closed) {
          return;
        }
        if (serial == 0 || phase != Phase::Prepared) {
          umbriel_remote_desktop_session_v1_send_failed(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_INVALID_STATE
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_INVALID_STATE, true);
          return;
        }
        if (owner.blocked()) {
          umbriel_remote_desktop_session_v1_send_started(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LOCKED_OR_INACTIVE, true);
          return;
        }
        if (owner.inputCaptureActive() || owner.server.overlays().confirmationVisible()) {
          umbriel_remote_desktop_session_v1_send_started(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
          return;
        }
        if (!validateMonitors()) {
          umbriel_remote_desktop_session_v1_send_started(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LAYOUT_CHANGED, true);
          return;
        }
        if ((approvedDevices & kDevicePointer) != 0 && !owner.hasUsablePointerLayout()) {
          umbriel_remote_desktop_session_v1_send_started(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
          return;
        }

        if (restoreReservation) {
          const auto result = owner.permissionStore.commitRestore(*restoreReservation);
          restoreReservation->clear();
          restoreReservation.reset();
          if (!result) {
            const uint32_t reason = result.error() == RemoteDesktopCommitError::InvalidOrConsumed
                ? UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_REVOKED
                : UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE;
            umbriel_remote_desktop_session_v1_send_started(
                resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
            );
            close(reason, true);
            return;
          }
          RemoteDesktopGrant grant = *result;
          grantId = grant.id;
          activeGrantPersistMode = grant.persistMode;
          approvedDevices = grant.capabilities;
          phase = Phase::Started;
          if (grant.persistMode != 0 && !grant.token.empty()) {
            umbriel_remote_desktop_session_v1_send_grant(
                resource, serial, grant.persistMode, grant.token.c_str()
            );
            scrubRemoteDesktopSecret(grant.token);
          }
          umbriel_remote_desktop_session_v1_send_started(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_SUCCESS, approvedDevices
          );
          return;
        }

        if (rememberApproved) {
          const auto result = owner.permissionStore.issue(
              application, approvedDevices, persistMode, peerId, applicationInstance
          );
          if (!result) {
            kLog.error("unable to save remote desktop permission; session was not started");
            umbriel_remote_desktop_session_v1_send_started(
                resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_FAILED, 0
            );
            close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
            return;
          }
          RemoteDesktopGrant grant = *result;
          grantId = grant.id;
          activeGrantPersistMode = grant.persistMode;
          phase = Phase::Started;
          umbriel_remote_desktop_session_v1_send_grant(resource, serial, grant.persistMode, grant.token.c_str());
          scrubRemoteDesktopSecret(grant.token);
          umbriel_remote_desktop_session_v1_send_started(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_SUCCESS, approvedDevices
          );
          return;
        }

        // Fresh one-time approval: no store write needed.
        grantId.clear();
        activeGrantPersistMode = 0;
        phase = Phase::Started;
        umbriel_remote_desktop_session_v1_send_started(
            resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_SUCCESS, approvedDevices
        );
      }

      void connectEis(uint32_t serial) {
        if (phase == Phase::Closed) {
          return;
        }
        if (serial == 0 || phase != Phase::Started) {
          umbriel_remote_desktop_session_v1_send_failed(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_INVALID_STATE
          );
          return;
        }
        if (owner.blocked()) {
          umbriel_remote_desktop_session_v1_send_failed(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LOCKED_OR_INACTIVE
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LOCKED_OR_INACTIVE, true);
          return;
        }
        if (!validateMonitors()) {
          umbriel_remote_desktop_session_v1_send_failed(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LAYOUT_CHANGED
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LAYOUT_CHANGED, true);
          return;
        }

        // Atomically drain and release all legacy holds and detach legacy devices
        // BEFORE minting the per-session EIS portal endpoint.
        destroyLegacyDevices(owner.server.stopping());
        if (phase != Phase::Started) {
          return;
        }

        EisInput* eis = owner.server.eisInput();
        if (eis == nullptr) {
          umbriel_remote_desktop_session_v1_send_failed(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
          return;
        }

        const uint64_t sessionId = id;
        auto alive = owner.alive;
        auto connection = eis->openPortal(approvedDevices, [ownerPtr = &owner, alive, sessionId]() {
          if (*alive) {
            ownerPtr->onPortalDisconnected(sessionId);
          }
        });
        if (!connection || connection->clientFd < 0) {
          umbriel_remote_desktop_session_v1_send_failed(
              resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE
          );
          close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
          return;
        }

        // Install endpoint before posting the descriptor and close the local copy immediately after posting.
        endpoint = std::move(connection->endpoint);
        phase = Phase::EisIssued;
        umbriel_remote_desktop_session_v1_send_eis_fd(resource, serial, connection->clientFd);
        ::close(connection->clientFd);
      }

      bool canAcceptNotify(uint32_t requiredDevice) const {
        return phase == Phase::Started
            && !owner.blocked()
            && !owner.server.overlays().confirmationVisible()
            && (approvedDevices & requiredDevice) != 0;
      }

      void notifyMotion(wl_fixed_t dxFixed, wl_fixed_t dyFixed) {
        if (!canAcceptNotify(kDevicePointer)) {
          return;
        }
        const auto delta = mapEiRelativeLogical(wl_fixed_to_double(dxFixed), wl_fixed_to_double(dyFixed));
        if (!delta) {
          return;
        }
        EmulatedPointer* pointer = ensureLegacyPointer();
        if (pointer != nullptr && pointer->motion(delta->dx, delta->dy)) {
          pointer->frame();
        }
      }

      void notifyMotionAbsolute(uint32_t monitorIndex, wl_fixed_t xFixed, wl_fixed_t yFixed) {
        if (!canAcceptNotify(kDevicePointer) || monitorsInvalid || monitorIndex >= monitors.size()) {
          return;
        }
        const SelectedMonitor* mon = monitors[monitorIndex].get();
        if (mon == nullptr || mon->output == nullptr) {
          return;
        }
        const double x = wl_fixed_to_double(xFixed);
        const double y = wl_fixed_to_double(yFixed);
        if (!std::isfinite(x)
            || !std::isfinite(y)
            || x < 0.0
            || y < 0.0
            || x >= static_cast<double>(mon->width)
            || y >= static_cast<double>(mon->height)) {
          return;
        }
        const LogicalPoint logical{
            .x = static_cast<double>(mon->x) + x,
            .y = static_cast<double>(mon->y) + y,
        };
        wlr_box layoutBox{};
        wlr_output_layout_get_box(owner.server.outputLayout(), nullptr, &layoutBox);
        const auto normalized =
            normalizeLogicalPoint(logical, layoutBox.x, layoutBox.y, layoutBox.width, layoutBox.height);
        if (!normalized) {
          return;
        }
        EmulatedPointer* pointer = ensureLegacyPointer();
        if (pointer != nullptr && pointer->motionAbsolute(normalized->x, normalized->y)) {
          pointer->frame();
        }
      }

      void notifyButton(uint32_t code, uint32_t state) {
        if (!canAcceptNotify(kDevicePointer) || state > 1 || code < BTN_MISC || code > KEY_MAX) {
          return;
        }
        EmulatedPointer* pointer = ensureLegacyPointer();
        if (pointer != nullptr && pointer->button(code, state != 0)) {
          pointer->frame();
        }
      }

      void notifyAxis(wl_fixed_t dxFixed, wl_fixed_t dyFixed, uint32_t finish) {
        if (!canAcceptNotify(kDevicePointer)) {
          return;
        }
        const double dx = wl_fixed_to_double(dxFixed);
        const double dy = wl_fixed_to_double(dyFixed);
        if (!std::isfinite(dx) || !std::isfinite(dy)) {
          return;
        }
        const bool hasDelta = dx != 0.0 || dy != 0.0;
        const bool finished = finish != 0;
        if (!hasDelta && !finished) {
          return;
        }
        EmulatedPointer* pointer = ensureLegacyPointer();
        if (pointer == nullptr) {
          return;
        }
        if (hasDelta) {
          pointer->accumulateScrollDelta(dx, dy);
          pointer->frame();
        }
        if (finished) {
          pointer->markScrollStop(true, true);
          pointer->frame();
        }
      }

      void notifyAxisDiscrete(uint32_t axis, int32_t steps) {
        if (!canAcceptNotify(kDevicePointer)
            || (axis != UMBRIEL_REMOTE_DESKTOP_SESSION_V1_AXIS_VERTICAL
                && axis != UMBRIEL_REMOTE_DESKTOP_SESSION_V1_AXIS_HORIZONTAL)
            || steps == 0) {
          return;
        }
        const int64_t scaled = static_cast<int64_t>(steps) * WLR_POINTER_AXIS_DISCRETE_STEP;
        if (scaled < std::numeric_limits<int32_t>::min() || scaled > std::numeric_limits<int32_t>::max()) {
          return;
        }
        EmulatedPointer* pointer = ensureLegacyPointer();
        if (pointer == nullptr) {
          return;
        }
        const auto discrete = static_cast<int32_t>(scaled);
        if (axis == UMBRIEL_REMOTE_DESKTOP_SESSION_V1_AXIS_HORIZONTAL) {
          pointer->accumulateScrollDiscrete(discrete, 0);
        } else {
          pointer->accumulateScrollDiscrete(0, discrete);
        }
        pointer->frame();
      }

      void notifyKeycode(uint32_t code, uint32_t state) {
        if (!canAcceptNotify(kDeviceKeyboard) || state > 1 || code > KEY_MAX) {
          return;
        }
        EmulatedKeyboard* keyboard = ensureLegacyKeyboard();
        if (keyboard != nullptr) {
          keyboard->key(code, state != 0);
        }
      }

      void notifyKeysym(uint32_t symbol, uint32_t state) {
        if (!canAcceptNotify(kDeviceKeyboard) || state > 1 || symbol == XKB_KEY_NoSymbol) {
          return;
        }
        const auto sym = static_cast<xkb_keysym_t>(symbol);
        if (state == 0) {
          if (legacyKeyboard == nullptr || !legacyKeyboard->initialized()) {
            return;
          }
          for (const KeysymKeyAction& action : keysymMap.release(sym)) {
            legacyKeyboard->key(action.keycode, action.pressed);
          }
          return;
        }
        EmulatedKeyboard* keyboard = ensureLegacyKeyboard();
        if (keyboard == nullptr) {
          return;
        }
        wlr_keyboard* wlrKbd = keyboard->wlr();
        if (wlrKbd == nullptr || wlrKbd->keymap == nullptr) {
          return;
        }
        const xkb_layout_index_t group = wlrKbd->xkb_state != nullptr
            ? xkb_state_serialize_layout(wlrKbd->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE)
            : wlrKbd->modifiers.group;
        const auto actions =
            keysymMap.press(wlrKbd->keymap, group, wlrKbd->modifiers.depressed, wlrKbd->modifiers.locked, sym);
        if (!actions || actions->empty()) {
          return;
        }
        std::vector<uint32_t> pressedByCall;
        pressedByCall.reserve(actions->size());
        bool targetPressed = false;
        for (size_t i = 0; i < actions->size(); ++i) {
          const KeysymKeyAction& action = (*actions)[i];
          const bool isTarget = i + 1 == actions->size();
          if (keyboard->key(action.keycode, action.pressed)) {
            if (action.pressed) {
              pressedByCall.push_back(action.keycode);
            }
            if (isTarget) {
              targetPressed = true;
            }
          } else if (isTarget) {
            break;
          }
        }
        if (!targetPressed) {
          (void)keysymMap.release(sym);
          for (auto it = pressedByCall.rbegin(); it != pressedByCall.rend(); ++it) {
            keyboard->key(*it, false);
          }
        }
      }
    };

    Server& server;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    wl_global* global = nullptr;
    AuthorizationRequest authorize;
    AuthorizationCancelled cancelled;
    uint64_t nextSessionId = 0;
    uint64_t nextPeerId = 0;
    std::vector<std::unique_ptr<Session>> sessions;
    std::vector<wl_resource*> managers;
    std::unordered_map<wl_client*, std::unique_ptr<Peer>> peers;
    RemoteDesktopPermissions permissionStore{RemoteDesktopPermissions::defaultPath()};

    explicit Impl(Server& server) : server(server) {}

    ~Impl() {
      *alive = false;
      if (global != nullptr) {
        wl_global_destroy(global);
        global = nullptr;
      }
      while (!sessions.empty()) {
        wl_resource_destroy(sessions.back()->resource);
      }
      while (!managers.empty()) {
        wl_resource_destroy(managers.back());
      }
      peers.clear();
    }

    bool blocked() const {
      return server.stopping()
          || server.sessionLocked()
          || server.sessionLock() != nullptr
          || (server.session() != nullptr && !server.session()->active);
    }

    bool inputCaptureActive() const {
      return server.inputCapture() != nullptr && server.inputCapture()->active();
    }

    bool reviewConflict() const {
      return server.overlays().confirmationVisible()
          || std::ranges::any_of(sessions, [](const auto& s) { return s->phase == Phase::Reviewing; });
    }

    bool hasUsablePointerLayout() const {
      std::vector<LogicalOutputBox> boxes;
      wlr_output_layout_output* lo = nullptr;
      wl_list_for_each(lo, &server.outputLayout()->outputs, link) {
        if (!lo->output->enabled) {
          continue;
        }
        wlr_box box{};
        wlr_output_layout_get_box(server.outputLayout(), lo->output, &box);
        if (box.width <= 0 || box.height <= 0) {
          continue;
        }
        boxes.push_back(LogicalOutputBox{
            .name = lo->output->name != nullptr ? lo->output->name : "",
            .x = box.x,
            .y = box.y,
            .width = box.width,
            .height = box.height,
            .scale = lo->output->scale,
        });
      }
      const auto layout = buildEisLogicalLayout(boxes);
      return layout.has_value() && layout->valid();
    }

    Peer* peerFor(wl_client* client, bool create = true) {
      if (client == nullptr) {
        return nullptr;
      }
      const auto found = peers.find(client);
      if (found != peers.end()) {
        return found->second.get();
      }
      if (!create) {
        return nullptr;
      }
      auto peer = std::make_unique<Peer>();
      peer->owner = this;
      peer->client = client;
      peer->id = ++nextPeerId;
      peer->destroy.peer = peer.get();
      peer->destroy.listener.notify = [](wl_listener* listener, void*) {
        Peer::DestroyListener* hook = nullptr;
        hook = wl_container_of(listener, hook, listener);
        Peer* dying = hook->peer;
        Impl* owner = dying->owner;
        wl_client* dyingClient = dying->client;
        const uint64_t dyingPeerId = dying->id;
        owner->permissionStore.expirePeer(dyingPeerId);
        std::vector<uint64_t> toClose;
        for (const auto& s : owner->sessions) {
          if (s->client == dyingClient) {
            toClose.push_back(s->id);
          }
        }
        for (const uint64_t sid : toClose) {
          if (Session* s = owner->findSession(sid)) {
            s->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_TRANSPORT, false);
          }
        }
        owner->peers.erase(dyingClient);
      };
      wl_client_add_destroy_listener(client, &peer->destroy.listener);
      Peer* ptr = peer.get();
      peers.emplace(client, std::move(peer));
      return ptr;
    }

    Session* findSession(uint64_t id) const {
      const auto found = std::ranges::find_if(sessions, [id](const auto& s) { return s->id == id; });
      return found != sessions.end() ? found->get() : nullptr;
    }

    void onPortalDisconnected(uint64_t sessionId) {
      if (Session* s = findSession(sessionId)) {
        s->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_TRANSPORT, true);
      }
    }

    void expireScope(wl_client* client, std::string_view scope) {
      if (scope.empty() || scope.size() > kRemoteDesktopMaxScopeBytes) {
        return;
      }
      Peer* peer = peerFor(client, false);
      if (peer == nullptr) {
        return;
      }
      const uint64_t pid = peer->id;
      const auto affectedIds = permissionStore.expireScope(pid, scope);

      std::vector<uint64_t> toClose;
      for (const auto& s : sessions) {
        if (s->peerId != pid || s->phase == Phase::Closed) {
          continue;
        }
        const bool activeMode1 = s->activeGrantPersistMode == 1 && s->applicationInstance == scope;
        const bool pendingMode1Restore = s->restoreReservation
            && s->restoreReservation->storedPersistMode == 1
            && s->restoreReservation->applicationInstance == scope;
        const bool matchesGrantId = !s->grantId.empty() && std::ranges::contains(affectedIds, s->grantId);
        if (activeMode1 || pendingMode1Restore || matchesGrantId) {
          toClose.push_back(s->id);
        }
      }
      for (const uint64_t sid : toClose) {
        if (Session* s = findSession(sid)) {
          s->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_REVOKED, true);
        }
      }
    }

    void stopAll(uint32_t reason) {
      std::vector<uint64_t> ids;
      ids.reserve(sessions.size());
      for (const auto& s : sessions) {
        if (s->phase != Phase::Closed) {
          ids.push_back(s->id);
        }
      }
      for (const uint64_t sid : ids) {
        if (Session* s = findSession(sid)) {
          s->close(reason, true);
        }
      }
    }

    void initialize() {
      global = wl_global_create(
          server.display(), &umbriel_remote_desktop_manager_v1_interface, 1, this,
          [](wl_client* client, void* data, uint32_t version, uint32_t id) {
            auto* self = static_cast<Impl*>(data);
            if (!RemoteDesktop::visible(self->server, client)) {
              wl_client_post_implementation_error(client, "remote desktop global is not available to this client");
              return;
            }
            wl_resource* resource =
                wl_resource_create(client, &umbriel_remote_desktop_manager_v1_interface, static_cast<int>(version), id);
            if (resource == nullptr) {
              wl_client_post_no_memory(client);
              return;
            }
            wl_resource_set_implementation(resource, &kManager, self, [](wl_resource* manager) {
              auto* owner = static_cast<Impl*>(wl_resource_get_user_data(manager));
              std::erase(owner->managers, manager);
            });
            self->managers.push_back(resource);
          }
      );
      if (global == nullptr) {
        kLog.error("failed to create the remote desktop global");
      }
    }

    static void destroyResource(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

    static void createSession(wl_client* client, wl_resource* manager, uint32_t id) {
      auto* self = static_cast<Impl*>(wl_resource_get_user_data(manager));
      Peer* peer = self->peerFor(client, true);
      if (peer == nullptr) {
        wl_client_post_no_memory(client);
        return;
      }
      if (peer->sessionCount >= kMaxSessionsPerPeer) {
        wl_resource_post_error(manager, 0, "too many remote desktop sessions");
        return;
      }
      auto session = std::make_unique<Session>(*self);
      session->resource = wl_resource_create(
          client, &umbriel_remote_desktop_session_v1_interface, wl_resource_get_version(manager), id
      );
      if (session->resource == nullptr) {
        wl_client_post_no_memory(client);
        return;
      }
      session->client = client;
      session->peerId = peer->id;
      session->id = ++self->nextSessionId;
      ++peer->sessionCount;
      wl_resource_set_implementation(session->resource, &kSession, session.get(), [](wl_resource* resource) {
        auto* state = static_cast<Session*>(wl_resource_get_user_data(resource));
        Impl& owner = state->owner;
        if (Peer* ownerPeer = owner.peerFor(state->client, false);
            ownerPeer != nullptr && ownerPeer->sessionCount > 0) {
          --ownerPeer->sessionCount;
        }
        state->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_TRANSPORT, false);
        std::erase_if(owner.sessions, [state](const auto& item) { return item.get() == state; });
      });
      self->sessions.push_back(std::move(session));
    }

    static Session& sessionFrom(wl_resource* resource) {
      return *static_cast<Session*>(wl_resource_get_user_data(resource));
    }

    static const struct umbriel_remote_desktop_manager_v1_interface kManager;
    static const struct umbriel_remote_desktop_session_v1_interface kSession;
  };

  const struct umbriel_remote_desktop_manager_v1_interface RemoteDesktop::Impl::kManager{
      .destroy = destroyResource,
      .create_session = createSession,
      .expire_scope =
          [](wl_client* client, wl_resource* resource, const char* instance) {
            auto* owner = static_cast<Impl*>(wl_resource_get_user_data(resource));
            if (instance != nullptr) {
              owner->expireScope(client, instance);
            }
          },
  };

  const struct umbriel_remote_desktop_session_v1_interface RemoteDesktop::Impl::kSession{
      .destroy = destroyResource,
      .set_persistence =
          [](wl_client*, wl_resource* resource, uint32_t mode, const char* credential, const char* instance) {
            sessionFrom(resource).setPersistence(mode, credential, instance);
          },
      .add_monitor =
          [](wl_client*, wl_resource* resource, wl_resource* output, const char* mappingId, int32_t x, int32_t y,
             uint32_t width, uint32_t height) {
            sessionFrom(resource).addMonitor(output, mappingId, x, y, width, height);
          },
      .prepare =
          [](wl_client*, wl_resource* resource, uint32_t serial, const char* application, uint32_t devices) {
            sessionFrom(resource).prepare(serial, application, devices);
          },
      .commit =
          [](wl_client*, wl_resource* resource, uint32_t serial) { sessionFrom(resource).commit(serial); },
      .connect_eis =
          [](wl_client*, wl_resource* resource, uint32_t serial) { sessionFrom(resource).connectEis(serial); },
      .motion =
          [](wl_client*, wl_resource* resource, wl_fixed_t dx, wl_fixed_t dy) {
            sessionFrom(resource).notifyMotion(dx, dy);
          },
      .motion_absolute =
          [](wl_client*, wl_resource* resource, uint32_t monitorIndex, wl_fixed_t x, wl_fixed_t y) {
            sessionFrom(resource).notifyMotionAbsolute(monitorIndex, x, y);
          },
      .button =
          [](wl_client*, wl_resource* resource, uint32_t code, uint32_t state) {
            sessionFrom(resource).notifyButton(code, state);
          },
      .axis =
          [](wl_client*, wl_resource* resource, wl_fixed_t dx, wl_fixed_t dy, uint32_t finish) {
            sessionFrom(resource).notifyAxis(dx, dy, finish);
          },
      .axis_discrete =
          [](wl_client*, wl_resource* resource, uint32_t axis, int32_t steps) {
            sessionFrom(resource).notifyAxisDiscrete(axis, steps);
          },
      .keycode =
          [](wl_client*, wl_resource* resource, uint32_t code, uint32_t state) {
            sessionFrom(resource).notifyKeycode(code, state);
          },
      .keysym =
          [](wl_client*, wl_resource* resource, uint32_t symbol, uint32_t state) {
            sessionFrom(resource).notifyKeysym(symbol, state);
          },
  };

  bool RemoteDesktop::visible(Server& server, const wl_client* client) {
    pid_t pid{};
    uid_t uid{};
    wl_client_get_credentials(client, &pid, &uid, nullptr);
    return pid > 0 && uid == getuid() && server.clientSecurityContext(client) == nullptr;
  }

  RemoteDesktop::RemoteDesktop(Server& server) : m_impl(std::make_unique<Impl>(server)) { m_impl->initialize(); }

  RemoteDesktop::~RemoteDesktop() = default;

  void RemoteDesktop::setAuthorize(AuthorizationRequest request) { m_impl->authorize = std::move(request); }

  void RemoteDesktop::setAuthorizationCancelled(AuthorizationCancelled cancelled) {
    m_impl->cancelled = std::move(cancelled);
  }

  void RemoteDesktop::authorizeSession(uint64_t id, AuthDecision decision) {
    Impl::Session* state = m_impl->findSession(id);
    if (state == nullptr || state->phase != Impl::Phase::Reviewing) {
      return;
    }
    if (decision == AuthDecision::Denied) {
      state->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_DENIED, true);
      return;
    }
    if (decision == AuthDecision::Failed) {
      state->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
      return;
    }
    if (m_impl->blocked()) {
      state->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LOCKED_OR_INACTIVE, true);
      return;
    }
    if (m_impl->inputCaptureActive()) {
      state->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
      return;
    }
    if (!state->validateMonitors()) {
      state->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LAYOUT_CHANGED, true);
      return;
    }
    if ((state->requestedDevices & kDevicePointer) != 0 && !m_impl->hasUsablePointerLayout()) {
      state->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
      return;
    }

    if (decision == AuthDecision::ApprovedRemember) {
      const bool eligible = !state->restoredInput
          && ((state->persistMode == 1 && !state->applicationInstance.empty()) || state->persistMode == 2);
      if (!eligible) {
        state->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE, true);
        return;
      }
      state->rememberApproved = true;
    } else {
      state->rememberApproved = false;
    }

    state->phase = Impl::Phase::Prepared;
    state->approvedDevices = state->requestedDevices;
    const uint32_t serial = std::exchange(state->pendingSerial, 0);
    umbriel_remote_desktop_session_v1_send_prepared(
        state->resource, serial, UMBRIEL_REMOTE_DESKTOP_SESSION_V1_STATUS_SUCCESS, state->approvedDevices
    );
  }

  bool RemoteDesktop::hasActiveOrPending() const {
    return std::ranges::any_of(m_impl->sessions, [](const auto& s) { return s->isActiveOrPending(); });
  }

  void RemoteDesktop::onOutputsChanged() {
    std::vector<uint64_t> toClose;
    for (const auto& s : m_impl->sessions) {
      if (s->isActiveOrPending() && !s->monitors.empty() && !s->validateMonitors()) {
        toClose.push_back(s->id);
      }
    }
    for (const uint64_t sid : toClose) {
      if (Impl::Session* s = m_impl->findSession(sid)) {
        s->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LAYOUT_CHANGED, true);
      }
    }
  }

  void RemoteDesktop::releaseAll() {
    std::vector<uint64_t> ids;
    ids.reserve(m_impl->sessions.size());
    for (const auto& s : m_impl->sessions) {
      if (s->phase == Impl::Phase::Started) {
        ids.push_back(s->id);
      }
    }
    const bool silent = m_impl->server.stopping();
    for (const uint64_t sid : ids) {
      if (Impl::Session* s = m_impl->findSession(sid)) {
        s->releaseLegacyInput(silent);
      }
    }
  }

  void RemoteDesktop::applyConfig() {
    if (m_impl->server.stopping()) {
      return;
    }
    std::vector<uint64_t> ids;
    ids.reserve(m_impl->sessions.size());
    for (const auto& s : m_impl->sessions) {
      if (s->phase == Impl::Phase::Started && s->legacyKeyboard != nullptr) {
        ids.push_back(s->id);
      }
    }
    for (const uint64_t sid : ids) {
      if (Impl::Session* s = m_impl->findSession(sid)) {
        s->rebuildLegacyKeymap();
      }
    }
  }

  void RemoteDesktop::updateModifiers(const wlr_keyboard_modifiers& modifiers) {
    if (m_impl->blocked()) {
      return;
    }
    std::vector<uint64_t> ids;
    ids.reserve(m_impl->sessions.size());
    for (const auto& s : m_impl->sessions) {
      if (s->phase == Impl::Phase::Started && s->legacyKeyboard != nullptr) {
        ids.push_back(s->id);
      }
    }
    for (const uint64_t sid : ids) {
      if (Impl::Session* s = m_impl->findSession(sid)) {
        s->syncLegacyModifiers(modifiers);
      }
    }
  }

  void RemoteDesktop::stopAllEmergency() { m_impl->stopAll(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_EMERGENCY_STOP); }

  void RemoteDesktop::suspendForLockOrInactive() {
    m_impl->stopAll(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_LOCKED_OR_INACTIVE);
  }

  void RemoteDesktop::stopAllUnavailable() { m_impl->stopAll(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_UNAVAILABLE); }

  std::optional<std::vector<RemoteDesktopPermission>> RemoteDesktop::permissions() {
    return m_impl->permissionStore.list();
  }

  bool RemoteDesktop::revokePermission(std::string_view id) {
    const RemoteDesktopRevokeResult result = m_impl->permissionStore.revoke(id);
    if (!result.validId) {
      return false;
    }

    std::vector<uint64_t> toClose;
    for (const auto& s : m_impl->sessions) {
      if (s->phase == Impl::Phase::Closed) {
        continue;
      }
      if (result.revokeAll) {
        toClose.push_back(s->id);
        continue;
      }
      const bool matchesActive = !s->grantId.empty() && s->grantId == id;
      const bool matchesPendingRestore = s->restoreReservation && s->restoreReservation->grantId == id;
      if (matchesActive || matchesPendingRestore) {
        toClose.push_back(s->id);
      }
    }
    for (const uint64_t sid : toClose) {
      if (Impl::Session* s = m_impl->findSession(sid)) {
        s->close(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_REVOKED, true);
      }
    }
    return result.ok;
  }

} // namespace umbriel
