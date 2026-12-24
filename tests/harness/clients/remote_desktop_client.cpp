// Interactive private bridge client for testing umbriel_remote_desktop_manager_v1
// and EI sender injection. Cannot approve compositor physical consent.
#include "umbriel-remote-desktop-v1-client-protocol.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <libei.h>
#include <memory>
#include <poll.h>
#include <print>
#include <sstream>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#include <wayland-client.h>

namespace {

  struct OutputInfo {
    uint32_t globalName = 0;
    wl_output* proxy = nullptr;
    std::string name;
  };

  struct State;

  struct SessionCtx {
    State* owner = nullptr;
    std::string name;
    umbriel_remote_desktop_session_v1* proxy = nullptr;
    ei* sender = nullptr;
    ei_device* keyboard = nullptr;
    ei_device* pointerRel = nullptr;
    ei_device* pointerAbs = nullptr;
    uint32_t sequence = 1;
    std::string grantToken;
    bool emulating = false;

    void destroyEi() {
      if (keyboard != nullptr) {
        keyboard = ei_device_unref(keyboard);
      }
      if (pointerRel != nullptr) {
        pointerRel = ei_device_unref(pointerRel);
      }
      if (pointerAbs != nullptr) {
        pointerAbs = ei_device_unref(pointerAbs);
      }
      if (sender != nullptr) {
        sender = ei_unref(sender);
      }
      emulating = false;
    }

    ~SessionCtx() {
      destroyEi();
      if (proxy != nullptr) {
        umbriel_remote_desktop_session_v1_destroy(proxy);
        proxy = nullptr;
      }
    }
  };

  struct State {
    wl_display* display = nullptr;
    umbriel_remote_desktop_manager_v1* manager = nullptr;
    std::vector<std::unique_ptr<OutputInfo>> outputs;
    std::unordered_map<std::string, std::unique_ptr<SessionCtx>> sessions;
    std::string currentSession = "s0";
    uint32_t serial = 1;
    std::string application = "remote desktop test";
    std::string applicationInstance = ":1.100";
    std::string pendingStdin;
    bool done = false;

    SessionCtx* active() {
      const auto it = sessions.find(currentSession);
      return it != sessions.end() ? it->second.get() : nullptr;
    }

    OutputInfo* findOutput(const std::string& name) const {
      for (const auto& out : outputs) {
        if (out->name == name) {
          return out.get();
        }
      }
      return nullptr;
    }
  };

  void drainEi(SessionCtx& ctx) {
    if (ctx.sender == nullptr) {
      return;
    }
    ei_dispatch(ctx.sender);
    while (ei_event* event = ei_get_event(ctx.sender)) {
      switch (ei_event_get_type(event)) {
      case EI_EVENT_CONNECT:
        std::println("ei-connected session={}", ctx.name);
        break;
      case EI_EVENT_DISCONNECT:
        std::println("ei-disconnected session={}", ctx.name);
        break;
      case EI_EVENT_SEAT_ADDED:
        ei_seat_bind_capabilities(
            ei_event_get_seat(event), EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE,
            EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL, nullptr
        );
        break;
      case EI_EVENT_DEVICE_ADDED: {
        ei_device* dev = ei_event_get_device(event);
        if (ei_device_has_capability(dev, EI_DEVICE_CAP_KEYBOARD)) {
          if (ctx.keyboard != nullptr) {
            ei_device_unref(ctx.keyboard);
          }
          ctx.keyboard = ei_device_ref(dev);
        } else if (ei_device_has_capability(dev, EI_DEVICE_CAP_POINTER_ABSOLUTE)) {
          if (ctx.pointerAbs != nullptr) {
            ei_device_unref(ctx.pointerAbs);
          }
          ctx.pointerAbs = ei_device_ref(dev);
        } else if (ei_device_has_capability(dev, EI_DEVICE_CAP_POINTER)) {
          if (ctx.pointerRel != nullptr) {
            ei_device_unref(ctx.pointerRel);
          }
          ctx.pointerRel = ei_device_ref(dev);
        }
        break;
      }
      case EI_EVENT_DEVICE_REMOVED: {
        ei_device* dev = ei_event_get_device(event);
        if (dev == ctx.keyboard) {
          ctx.keyboard = ei_device_unref(ctx.keyboard);
        } else if (dev == ctx.pointerRel) {
          ctx.pointerRel = ei_device_unref(ctx.pointerRel);
        } else if (dev == ctx.pointerAbs) {
          ctx.pointerAbs = ei_device_unref(ctx.pointerAbs);
        }
        break;
      }
      case EI_EVENT_DEVICE_RESUMED: {
        ei_device* dev = ei_event_get_device(event);
        uint32_t caps = 0;
        if (ei_device_has_capability(dev, EI_DEVICE_CAP_KEYBOARD)) {
          caps |= 1U;
        }
        if (ei_device_has_capability(dev, EI_DEVICE_CAP_POINTER)) {
          caps |= 2U;
        }
        if (ei_device_has_capability(dev, EI_DEVICE_CAP_POINTER_ABSOLUTE)) {
          caps |= 4U;
        }
        if (ei_device_has_capability(dev, EI_DEVICE_CAP_BUTTON)) {
          caps |= 8U;
        }
        if (ei_device_has_capability(dev, EI_DEVICE_CAP_SCROLL)) {
          caps |= 16U;
        }
        std::println("ei-device-resumed session={} caps={}", ctx.name, caps);
        break;
      }
      default:
        break;
      }
      ei_event_unref(event);
    }
  }

  void onPrepared(void* data, umbriel_remote_desktop_session_v1*, uint32_t serial, uint32_t status, uint32_t devices) {
    auto& ctx = *static_cast<SessionCtx*>(data);
    std::println("prepared session={} serial={} status={} devices={}", ctx.name, serial, status, devices);
  }

  void onGrant(
      void* data, umbriel_remote_desktop_session_v1*, uint32_t serial, uint32_t persistMode, const char* credential
  ) {
    auto& ctx = *static_cast<SessionCtx*>(data);
    ctx.grantToken = credential != nullptr ? credential : "";
    std::println(
        "grant session={} serial={} mode={} token={}", ctx.name, serial, persistMode, ctx.grantToken.empty() ? 0 : 1
    );
  }

  void onStarted(void* data, umbriel_remote_desktop_session_v1*, uint32_t serial, uint32_t status, uint32_t devices) {
    auto& ctx = *static_cast<SessionCtx*>(data);
    std::println("started session={} serial={} status={} devices={}", ctx.name, serial, status, devices);
  }

  void onEisFd(void* data, umbriel_remote_desktop_session_v1*, uint32_t serial, int32_t fd) {
    auto& ctx = *static_cast<SessionCtx*>(data);
    ctx.destroyEi();
    ctx.sender = ei_new_sender(nullptr);
    ei_configure_name(ctx.sender, "Umbriel remote desktop test");
    if (ei_setup_backend_fd(ctx.sender, fd) != 0) {
      ::close(fd);
      ctx.destroyEi();
      std::println("eis-fd-error session={} serial={}", ctx.name, serial);
      return;
    }
    std::println("eis-fd session={} serial={}", ctx.name, serial);
  }

  void onFailed(void* data, umbriel_remote_desktop_session_v1*, uint32_t serial, uint32_t reason) {
    auto& ctx = *static_cast<SessionCtx*>(data);
    std::println("failed session={} serial={} reason={}", ctx.name, serial, reason);
  }

  void onClosed(void* data, umbriel_remote_desktop_session_v1*, uint32_t reason) {
    auto& ctx = *static_cast<SessionCtx*>(data);
    std::println("closed session={} reason={}", ctx.name, reason);
  }

  constexpr umbriel_remote_desktop_session_v1_listener kSessionListener{
      .prepared = onPrepared,
      .grant = onGrant,
      .started = onStarted,
      .eis_fd = onEisFd,
      .failed = onFailed,
      .closed = onClosed,
  };

  void outputGeometry(void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, int32_t) {}
  void outputMode(void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {}
  void outputDone(void*, wl_output*) {}
  void outputScale(void*, wl_output*, int32_t) {}
  void outputName(void* data, wl_output*, const char* name) {
    static_cast<OutputInfo*>(data)->name = name != nullptr ? name : "";
  }
  void outputDescription(void*, wl_output*, const char*) {}

  constexpr wl_output_listener kOutputListener{
      .geometry = outputGeometry,
      .mode = outputMode,
      .done = outputDone,
      .scale = outputScale,
      .name = outputName,
      .description = outputDescription,
  };

  void onGlobal(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
    auto& state = *static_cast<State*>(data);
    if (std::strcmp(interface, umbriel_remote_desktop_manager_v1_interface.name) == 0) {
      state.manager = static_cast<umbriel_remote_desktop_manager_v1*>(
          wl_registry_bind(registry, name, &umbriel_remote_desktop_manager_v1_interface, 1)
      );
    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
      auto out = std::make_unique<OutputInfo>();
      out->globalName = name;
      out->proxy =
          static_cast<wl_output*>(wl_registry_bind(registry, name, &wl_output_interface, std::min(version, 4U)));
      wl_output_add_listener(out->proxy, &kOutputListener, out.get());
      state.outputs.push_back(std::move(out));
    }
  }

  void onGlobalRemove(void* data, wl_registry*, uint32_t name) {
    auto& state = *static_cast<State*>(data);
    std::erase_if(state.outputs, [name](const auto& out) {
      if (out->globalName == name) {
        if (out->proxy != nullptr) {
          wl_output_destroy(out->proxy);
        }
        return true;
      }
      return false;
    });
  }

  constexpr wl_registry_listener kRegistryListener{.global = onGlobal, .global_remove = onGlobalRemove};

  SessionCtx& ensureSession(State& state, const std::string& name) {
    auto it = state.sessions.find(name);
    if (it != state.sessions.end()) {
      return *it->second;
    }
    auto ctx = std::make_unique<SessionCtx>();
    ctx->owner = &state;
    ctx->name = name;
    ctx->proxy = umbriel_remote_desktop_manager_v1_create_session(state.manager);
    umbriel_remote_desktop_session_v1_add_listener(ctx->proxy, &kSessionListener, ctx.get());
    SessionCtx& ref = *ctx;
    state.sessions.emplace(name, std::move(ctx));
    return ref;
  }

  void handleCommand(State& state, const std::string& line) {
    std::istringstream input(line);
    std::string action;
    input >> action;
    if (action.empty()) {
      return;
    }
    if (action == "use") {
      std::string name;
      input >> name;
      if (name.empty()) {
        name = "s0";
      }
      state.currentSession = name;
      ensureSession(state, name);
      std::println("using session={}", name);
    } else if (action == "new-session") {
      std::string name = state.currentSession;
      input >> name;
      state.currentSession = name;
      state.sessions.erase(name);
      ensureSession(state, name);
      std::println("ready-session session={}", name);
    } else if (action == "application") {
      std::string rest;
      std::getline(input, rest);
      if (!rest.empty() && rest.front() == ' ') {
        rest.erase(0, 1);
      }
      state.application = rest;
      std::println("application length={}", state.application.size());
    } else if (action == "scope") {
      state.applicationInstance.clear();
      input >> state.applicationInstance;
      std::println("scope value={}", state.applicationInstance);
    } else if (action == "persistence") {
      uint32_t mode = 0;
      std::string token;
      input >> mode >> token;
      SessionCtx& ctx = ensureSession(state, state.currentSession);
      umbriel_remote_desktop_session_v1_set_persistence(
          ctx.proxy, mode, token.c_str(), state.applicationInstance.c_str()
      );
      std::println("persistence-sent session={} mode={}", ctx.name, mode);
    } else if (action == "persistence-file") {
      uint32_t mode = 0;
      std::string path;
      input >> mode >> path;
      std::string token;
      std::ifstream file(path);
      std::getline(file, token);
      SessionCtx& ctx = ensureSession(state, state.currentSession);
      umbriel_remote_desktop_session_v1_set_persistence(
          ctx.proxy, mode, token.c_str(), state.applicationInstance.c_str()
      );
      std::println("persistence-sent session={} mode={}", ctx.name, mode);
    } else if (action == "add-monitor") {
      std::string outputName;
      int32_t x = 0;
      int32_t y = 0;
      uint32_t width = 0;
      uint32_t height = 0;
      input >> outputName >> x >> y >> width >> height;
      SessionCtx& ctx = ensureSession(state, state.currentSession);
      OutputInfo* out = state.findOutput(outputName);
      if (out == nullptr && !state.outputs.empty()) {
        out = state.outputs.front().get();
      }
      if (out == nullptr) {
        std::println("add-monitor-error no-output");
        return;
      }
      umbriel_remote_desktop_session_v1_add_monitor(
          ctx.proxy, out->proxy, outputName.c_str(), x, y, width, height
      );
      std::println("monitor-added session={} name={}", ctx.name, outputName);
    } else if (action == "prepare") {
      uint32_t devices = 3;
      input >> devices;
      SessionCtx& ctx = ensureSession(state, state.currentSession);
      const uint32_t serial = state.serial++;
      umbriel_remote_desktop_session_v1_prepare(ctx.proxy, serial, state.application.c_str(), devices);
      std::println("prepare-sent session={} serial={}", ctx.name, serial);
    } else if (action == "commit") {
      SessionCtx& ctx = ensureSession(state, state.currentSession);
      const uint32_t serial = state.serial++;
      umbriel_remote_desktop_session_v1_commit(ctx.proxy, serial);
      std::println("commit-sent session={} serial={}", ctx.name, serial);
    } else if (action == "connect-eis") {
      SessionCtx& ctx = ensureSession(state, state.currentSession);
      const uint32_t serial = state.serial++;
      umbriel_remote_desktop_session_v1_connect_eis(ctx.proxy, serial);
      std::println("connect-sent session={} serial={}", ctx.name, serial);
    } else if (action == "save-grant") {
      std::string path;
      input >> path;
      SessionCtx* ctx = state.active();
      if (ctx == nullptr || path.empty() || ctx->grantToken.empty()) {
        std::println(stderr, "cannot save grant");
        state.done = true;
        return;
      }
      std::ofstream file(path, std::ios::trunc);
      file << ctx->grantToken << '\n';
      file.close();
      std::println("grant-saved session={}", ctx->name);
    } else if (action == "expire-scope") {
      std::string scope = state.applicationInstance;
      input >> scope;
      umbriel_remote_desktop_manager_v1_expire_scope(state.manager, scope.c_str());
      std::println("scope-expired value={}", scope);
    } else if (action == "ei-key") {
      uint32_t code = 0;
      int pressed = 0;
      input >> code >> pressed;
      SessionCtx* ctx = state.active();
      if (ctx != nullptr && ctx->keyboard != nullptr) {
        if (!ctx->emulating) {
          ei_device_start_emulating(ctx->keyboard, ctx->sequence++);
          ctx->emulating = true;
        }
        ei_device_keyboard_key(ctx->keyboard, code, pressed != 0);
        ei_device_frame(ctx->keyboard, ei_now(ctx->sender));
        std::println("ei-key-sent session={} code={} pressed={}", ctx->name, code, pressed);
      } else {
        std::println("ei-key-error no-keyboard");
      }
    } else if (action == "ei-motion") {
      double dx = 0;
      double dy = 0;
      input >> dx >> dy;
      SessionCtx* ctx = state.active();
      if (ctx != nullptr && ctx->pointerRel != nullptr) {
        ei_device_start_emulating(ctx->pointerRel, ctx->sequence++);
        ei_device_pointer_motion(ctx->pointerRel, dx, dy);
        ei_device_frame(ctx->pointerRel, ei_now(ctx->sender));
        ei_device_stop_emulating(ctx->pointerRel);
        std::println("ei-motion-sent session={}", ctx->name);
      } else {
        std::println("ei-motion-error no-pointer");
      }
    } else if (action == "ei-button") {
      uint32_t code = 0;
      int pressed = 0;
      input >> code >> pressed;
      SessionCtx* ctx = state.active();
      if (ctx != nullptr && ctx->pointerRel != nullptr) {
        ei_device_start_emulating(ctx->pointerRel, ctx->sequence++);
        ei_device_button_button(ctx->pointerRel, code, pressed != 0);
        ei_device_frame(ctx->pointerRel, ei_now(ctx->sender));
        std::println("ei-button-sent session={} code={} pressed={}", ctx->name, code, pressed);
      }
    } else if (action == "notify-motion") {
      double dx = 0;
      double dy = 0;
      input >> dx >> dy;
      SessionCtx* ctx = state.active();
      if (ctx != nullptr && ctx->proxy != nullptr) {
        umbriel_remote_desktop_session_v1_motion(ctx->proxy, wl_fixed_from_double(dx), wl_fixed_from_double(dy));
        std::println("notify-motion-sent session={}", ctx->name);
      }
    } else if (action == "notify-motion-abs") {
      uint32_t monitorIndex = 0;
      double x = 0;
      double y = 0;
      input >> monitorIndex >> x >> y;
      SessionCtx* ctx = state.active();
      if (ctx != nullptr && ctx->proxy != nullptr) {
        umbriel_remote_desktop_session_v1_motion_absolute(
            ctx->proxy, monitorIndex, wl_fixed_from_double(x), wl_fixed_from_double(y)
        );
        std::println("notify-motion-abs-sent session={}", ctx->name);
      }
    } else if (action == "notify-button") {
      uint32_t code = 0;
      uint32_t btnState = 0;
      input >> code >> btnState;
      SessionCtx* ctx = state.active();
      if (ctx != nullptr && ctx->proxy != nullptr) {
        umbriel_remote_desktop_session_v1_button(ctx->proxy, code, btnState);
        std::println("notify-button-sent session={} code={} state={}", ctx->name, code, btnState);
      }
    } else if (action == "notify-axis") {
      double dx = 0;
      double dy = 0;
      uint32_t finish = 0;
      input >> dx >> dy >> finish;
      SessionCtx* ctx = state.active();
      if (ctx != nullptr && ctx->proxy != nullptr) {
        umbriel_remote_desktop_session_v1_axis(
            ctx->proxy, wl_fixed_from_double(dx), wl_fixed_from_double(dy), finish
        );
        std::println("notify-axis-sent session={}", ctx->name);
      }
    } else if (action == "notify-axis-discrete") {
      uint32_t axis = 0;
      int32_t steps = 0;
      input >> axis >> steps;
      SessionCtx* ctx = state.active();
      if (ctx != nullptr && ctx->proxy != nullptr) {
        umbriel_remote_desktop_session_v1_axis_discrete(ctx->proxy, axis, steps);
        std::println("notify-axis-discrete-sent session={}", ctx->name);
      }
    } else if (action == "notify-keycode") {
      uint32_t code = 0;
      uint32_t keyState = 0;
      input >> code >> keyState;
      SessionCtx* ctx = state.active();
      if (ctx != nullptr && ctx->proxy != nullptr) {
        umbriel_remote_desktop_session_v1_keycode(ctx->proxy, code, keyState);
        std::println("notify-keycode-sent session={} code={} state={}", ctx->name, code, keyState);
      }
    } else if (action == "notify-keysym") {
      std::string symToken;
      uint32_t keyState = 0;
      input >> symToken >> keyState;
      SessionCtx* ctx = state.active();
      if (ctx != nullptr && ctx->proxy != nullptr && !symToken.empty()) {
        const auto symbol = static_cast<uint32_t>(std::stoul(symToken, nullptr, 0));
        umbriel_remote_desktop_session_v1_keysym(ctx->proxy, symbol, keyState);
        std::println("notify-keysym-sent session={} symbol={} state={}", ctx->name, symbol, keyState);
      }
    } else if (action == "close") {
      state.sessions.erase(state.currentSession);
      std::println("destroyed session={}", state.currentSession);
    } else if (action == "sync") {
      std::string tag;
      input >> tag;
      wl_display_roundtrip(state.display);
      std::println("sync {}", tag);
    } else if (action == "quit") {
      state.done = true;
    } else {
      std::println(stderr, "unknown command: {}", line);
      state.done = true;
    }
    wl_display_flush(state.display);
  }

} // namespace

int main() {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  State state;
  state.display = wl_display_connect(nullptr);
  if (state.display == nullptr) {
    return 1;
  }
  wl_registry* registry = wl_display_get_registry(state.display);
  wl_registry_add_listener(registry, &kRegistryListener, &state);
  if (wl_display_roundtrip(state.display) < 0 || state.manager == nullptr) {
    return 1;
  }
  // Second roundtrip populates wl_output names.
  wl_display_roundtrip(state.display);

  ensureSession(state, state.currentSession);
  wl_display_flush(state.display);
  fcntl(STDIN_FILENO, F_SETFL, fcntl(STDIN_FILENO, F_GETFL, 0) | O_NONBLOCK);

  std::string outputNames;
  for (const auto& out : state.outputs) {
    if (!outputNames.empty()) {
      outputNames += ',';
    }
    outputNames += out->name;
  }
  std::println("ready outputs={}", outputNames);

  while (!state.done) {
    wl_display_dispatch_pending(state.display);
    for (auto& [_, ctx] : state.sessions) {
      drainEi(*ctx);
    }
    wl_display_flush(state.display);

    std::vector<pollfd> fds;
    fds.push_back({.fd = wl_display_get_fd(state.display), .events = POLLIN, .revents = 0});
    fds.push_back({.fd = STDIN_FILENO, .events = POLLIN, .revents = 0});
    std::vector<SessionCtx*> eiSessions;
    for (auto& [_, ctx] : state.sessions) {
      if (ctx->sender != nullptr) {
        fds.push_back({.fd = ei_get_fd(ctx->sender), .events = POLLIN, .revents = 0});
        eiSessions.push_back(ctx.get());
      }
    }

    if (poll(fds.data(), fds.size(), 100) < 0 && errno != EINTR) {
      break;
    }
    if ((fds[0].revents & (POLLERR | POLLHUP)) != 0) {
      break;
    }
    if ((fds[0].revents & POLLIN) != 0 && wl_display_dispatch(state.display) < 0) {
      break;
    }
    if ((fds[1].revents & POLLIN) != 0) {
      char bytes[2048];
      const ssize_t count = read(STDIN_FILENO, bytes, sizeof(bytes));
      if (count > 0) {
        state.pendingStdin.append(bytes, static_cast<size_t>(count));
      } else if (count == 0) {
        state.done = true;
      }
      size_t newline = 0;
      while ((newline = state.pendingStdin.find('\n')) != std::string::npos) {
        const std::string line = state.pendingStdin.substr(0, newline);
        state.pendingStdin.erase(0, newline + 1);
        handleCommand(state, line);
      }
    }
    for (size_t i = 0; i < eiSessions.size(); ++i) {
      if ((fds[2 + i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        drainEi(*eiSessions[i]);
      }
    }
  }

  state.sessions.clear();
  for (auto& out : state.outputs) {
    if (out->proxy != nullptr) {
      wl_output_destroy(out->proxy);
    }
  }
  state.outputs.clear();
  umbriel_remote_desktop_manager_v1_destroy(state.manager);
  wl_registry_destroy(registry);
  wl_display_disconnect(state.display);
  return 0;
}
