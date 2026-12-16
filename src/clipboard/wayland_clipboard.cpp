#include "wayland_clipboard.hpp"

extern "C" {
#include "ext-data-control-v1.h"
#include "wlr-data-control-unstable-v1.h"
}

#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>
#include <wayland-client.h>

namespace {

using Clock = std::chrono::steady_clock;

int remainingMs(Clock::time_point deadline) {
  const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - Clock::now());
  return left.count() > 0 ? static_cast<int>(left.count()) : 0;
}

// Returns 1 when at least one event was dispatched, 0 on timeout, -1 on error.
int pumpDisplay(wl_display *display, int timeoutMs) {
  if (wl_display_dispatch_pending(display) < 0)
    return -1;
  if (wl_display_flush(display) < 0 && errno != EAGAIN)
    return -1;
  pollfd descriptor{wl_display_get_fd(display), POLLIN, 0};
  int ready;
  do {
    ready = poll(&descriptor, 1, timeoutMs);
  } while (ready < 0 && errno == EINTR);
  if (ready < 0)
    return -1;
  if (ready == 0)
    return 0;
  return wl_display_dispatch(display) < 0 ? -1 : 1;
}

bool roundtrip(wl_display *display, int timeoutMs) {
  struct State {
    bool done = false;
  } state;
  wl_callback *callback = wl_display_sync(display);
  if (!callback)
    return false;
  static const wl_callback_listener listener{
      [](void *data, wl_callback *, uint32_t) {
        static_cast<State *>(data)->done = true;
      }};
  wl_callback_add_listener(callback, &listener, &state);
  wl_display_flush(display);
  const auto deadline =
      Clock::now() + std::chrono::milliseconds(timeoutMs);
  while (!state.done) {
    const int remaining = remainingMs(deadline);
    if (remaining <= 0)
      break;
    if (pumpDisplay(display, remaining) <= 0)
      break;
  }
  wl_callback_destroy(callback);
  return state.done;
}

bool validUtf8(const std::string &text) {
  const auto *bytes = reinterpret_cast<const unsigned char *>(text.data());
  size_t index = 0;
  while (index < text.size()) {
    const unsigned char lead = bytes[index];
    size_t length = 0;
    unsigned int codepoint = 0;
    if (lead < 0x80) {
      ++index;
      continue;
    } else if ((lead & 0xE0) == 0xC0) {
      length = 2;
      codepoint = lead & 0x1F;
    } else if ((lead & 0xF0) == 0xE0) {
      length = 3;
      codepoint = lead & 0x0F;
    } else if ((lead & 0xF8) == 0xF0) {
      length = 4;
      codepoint = lead & 0x07;
    } else {
      return false;
    }
    if (index + length > text.size())
      return false;
    for (size_t offset = 1; offset < length; ++offset) {
      const unsigned char next = bytes[index + offset];
      if ((next & 0xC0) != 0x80)
        return false;
      codepoint = (codepoint << 6) | (next & 0x3F);
    }
    if ((length == 2 && codepoint < 0x80) ||
        (length == 3 && codepoint < 0x800) ||
        (length == 4 && codepoint < 0x10000) || codepoint > 0x10FFFF ||
        (codepoint >= 0xD800 && codepoint <= 0xDFFF))
      return false;
    index += length;
  }
  return true;
}

bool validPng(const std::string &bytes) {
  static const unsigned char signature[8] = {0x89, 0x50, 0x4E, 0x47,
                                             0x0D, 0x0A, 0x1A, 0x0A};
  return bytes.size() >= sizeof(signature) &&
         std::memcmp(bytes.data(), signature, sizeof(signature)) == 0;
}

bool writeAll(int fd, const std::string &payload) {
  size_t offset = 0;
  while (offset < payload.size()) {
    const ssize_t written =
        write(fd, payload.data() + offset, payload.size() - offset);
    if (written > 0) {
      offset += static_cast<size_t>(written);
    } else if (written < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

constexpr size_t MaxTextBytes = 16384;
constexpr size_t MaxImageBytes = 8 * 1024 * 1024;

std::string lowerAscii(std::string value) {
  for (char &character : value)
    character = static_cast<char>(
        std::tolower(static_cast<unsigned char>(character)));
  return value;
}

const std::string *chooseTextMime(const std::vector<std::string> &mimes) {
  static const char *preferred[] = {"text/plain;charset=utf-8", "utf8_string",
                                    "text/plain"};
  for (const char *target : preferred)
    for (const auto &mime : mimes)
      if (lowerAscii(mime) == target)
        return &mime;
  for (const auto &mime : mimes)
    if (lowerAscii(mime).rfind("text/", 0) == 0)
      return &mime;
  return nullptr;
}

bool hasMime(const std::vector<std::string> &mimes,
             const char *target) {
  return std::any_of(mimes.begin(), mimes.end(), [&](const std::string &mime) {
    return lowerAscii(mime) == target;
  });
}

struct WlrTraits {
  using Manager = zwlr_data_control_manager_v1;
  using Device = zwlr_data_control_device_v1;
  using Source = zwlr_data_control_source_v1;
  using Offer = zwlr_data_control_offer_v1;
  using ManagerListener = void;
  using DeviceListener = zwlr_data_control_device_v1_listener;
  using SourceListener = zwlr_data_control_source_v1_listener;
  using OfferListener = zwlr_data_control_offer_v1_listener;

  static const char *managerName() {
    return "zwlr_data_control_manager_v1";
  }
  static const wl_interface *managerInterface() {
    return &zwlr_data_control_manager_v1_interface;
  }
  static Source *createSource(Manager *manager) {
    return zwlr_data_control_manager_v1_create_data_source(manager);
  }
  static Device *getDevice(Manager *manager, wl_seat *seat) {
    return zwlr_data_control_manager_v1_get_data_device(manager, seat);
  }
  static void destroyManager(Manager *manager) {
    zwlr_data_control_manager_v1_destroy(manager);
  }
  static void addDeviceListener(Device *device,
                                const DeviceListener *listener, void *data) {
    zwlr_data_control_device_v1_add_listener(device, listener, data);
  }
  static void setSelection(Device *device, Source *source) {
    zwlr_data_control_device_v1_set_selection(device, source);
  }
  static void destroyDevice(Device *device) {
    zwlr_data_control_device_v1_destroy(device);
  }
  static void addSourceListener(Source *source,
                                const SourceListener *listener, void *data) {
    zwlr_data_control_source_v1_add_listener(source, listener, data);
  }
  static void offer(Source *source, const char *mime) {
    zwlr_data_control_source_v1_offer(source, mime);
  }
  static void destroySource(Source *source) {
    zwlr_data_control_source_v1_destroy(source);
  }
  static void addOfferListener(Offer *offer, const OfferListener *listener,
                               void *data) {
    zwlr_data_control_offer_v1_add_listener(offer, listener, data);
  }
  static void receive(Offer *offer, const char *mime, int fd) {
    zwlr_data_control_offer_v1_receive(offer, mime, fd);
  }
  static void destroyOffer(Offer *offer) {
    zwlr_data_control_offer_v1_destroy(offer);
  }
};

struct ExtTraits {
  using Manager = ext_data_control_manager_v1;
  using Device = ext_data_control_device_v1;
  using Source = ext_data_control_source_v1;
  using Offer = ext_data_control_offer_v1;
  using ManagerListener = void;
  using DeviceListener = ext_data_control_device_v1_listener;
  using SourceListener = ext_data_control_source_v1_listener;
  using OfferListener = ext_data_control_offer_v1_listener;

  static const char *managerName() { return "ext_data_control_manager_v1"; }
  static const wl_interface *managerInterface() {
    return &ext_data_control_manager_v1_interface;
  }
  static Source *createSource(Manager *manager) {
    return ext_data_control_manager_v1_create_data_source(manager);
  }
  static Device *getDevice(Manager *manager, wl_seat *seat) {
    return ext_data_control_manager_v1_get_data_device(manager, seat);
  }
  static void destroyManager(Manager *manager) {
    ext_data_control_manager_v1_destroy(manager);
  }
  static void addDeviceListener(Device *device,
                                const DeviceListener *listener, void *data) {
    ext_data_control_device_v1_add_listener(device, listener, data);
  }
  static void setSelection(Device *device, Source *source) {
    ext_data_control_device_v1_set_selection(device, source);
  }
  static void destroyDevice(Device *device) {
    ext_data_control_device_v1_destroy(device);
  }
  static void addSourceListener(Source *source,
                                const SourceListener *listener, void *data) {
    ext_data_control_source_v1_add_listener(source, listener, data);
  }
  static void offer(Source *source, const char *mime) {
    ext_data_control_source_v1_offer(source, mime);
  }
  static void destroySource(Source *source) {
    ext_data_control_source_v1_destroy(source);
  }
  static void addOfferListener(Offer *offer, const OfferListener *listener,
                               void *data) {
    ext_data_control_offer_v1_add_listener(offer, listener, data);
  }
  static void receive(Offer *offer, const char *mime, int fd) {
    ext_data_control_offer_v1_receive(offer, mime, fd);
  }
  static void destroyOffer(Offer *offer) {
    ext_data_control_offer_v1_destroy(offer);
  }
};

enum class Outcome { Unavailable, Ok, Empty, Error };

template <typename T> class Session {
public:
  enum class Mode { Read, Write };

  Session() {
    registryListener_.global = &Session::registryGlobal;
    registryListener_.global_remove = &Session::registryRemove;
    seatListener_.capabilities = [](void *, wl_seat *, uint32_t) {};
    seatListener_.name = [](void *, wl_seat *, const char *) {};
  }

  ~Session() { cleanup(); }

  Outcome connectAndBind(Mode mode) {
    mode_ = mode;
    display_ = wl_display_connect(nullptr);
    if (!display_)
      return Outcome::Error;
    registry_ = wl_display_get_registry(display_);
    if (!registry_)
      return Outcome::Error;
    wl_registry_add_listener(registry_, &registryListener_, this);
    if (!roundtrip(display_, 2000))
      return Outcome::Error;
    if (seatName_ == 0 || managerName_ == 0)
      return Outcome::Unavailable;
    seat_ = static_cast<wl_seat *>(
        wl_registry_bind(registry_, seatName_, &wl_seat_interface, 1));
    manager_ = static_cast<typename T::Manager *>(
        wl_registry_bind(registry_, managerName_, T::managerInterface(), 1));
    if (!seat_ || !manager_)
      return Outcome::Error;
    wl_seat_add_listener(seat_, &seatListener_, this);
    if (!roundtrip(display_, 2000))
      return Outcome::Error;
    return Outcome::Ok;
  }

  Outcome readSelection(std::string &kind, std::string &payload) {
    switch (connectAndBind(Mode::Read)) {
    case Outcome::Unavailable:
      return Outcome::Unavailable;
    case Outcome::Ok:
      break;
    default:
      return Outcome::Error;
    }
    device_ = T::getDevice(manager_, seat_);
    if (!device_)
      return Outcome::Error;
    deviceListener_.data_offer = [](void *data, typename T::Device *,
                                    typename T::Offer *offer) {
      static_cast<Session *>(data)->onDataOffer(offer);
    };
    deviceListener_.selection = [](void *data, typename T::Device *,
                                   typename T::Offer *offer) {
      static_cast<Session *>(data)->onSelection(offer);
    };
    deviceListener_.finished = [](void *data, typename T::Device *) {
      static_cast<Session *>(data)->finished_ = true;
    };
    deviceListener_.primary_selection = [](void *, typename T::Device *,
                                           typename T::Offer *) {};
    offerListener_.offer = [](void *data, typename T::Offer *,
                              const char *mime) {
      if (mime)
        static_cast<OfferInfo *>(data)->mimes.emplace_back(mime);
    };
    T::addDeviceListener(device_, &deviceListener_, this);

    const auto deadline = Clock::now() + std::chrono::milliseconds(3500);
    while (!selectionEvent_) {
      const int remaining = remainingMs(deadline);
      if (remaining <= 0)
        return Outcome::Error;
      if (pumpDisplay(display_, remaining) <= 0)
        return selectionEvent_ ? Outcome::Ok : Outcome::Error;
    }
    // Offer MIME events precede the selection event on the wire. Synchronize
    // once more so every advertised type is known before choosing one.
    if (!roundtrip(display_, 500))
      return Outcome::Error;
    if (!selected_)
      return Outcome::Empty;
    OfferInfo *info = nullptr;
    for (const auto &candidate : offers_)
      if (candidate->offer == selected_) {
        info = candidate.get();
        break;
      }
    if (!info)
      return Outcome::Error;

    std::string mime;
    bool image = false;
    if (hasMime(info->mimes, "image/png")) {
      mime = "image/png";
      image = true;
    } else if (const std::string *text = chooseTextMime(info->mimes)) {
      mime = *text;
    } else {
      return Outcome::Empty;
    }

    int descriptors[2];
    if (pipe(descriptors) != 0)
      return Outcome::Error;
    fcntl(descriptors[0], F_SETFD, FD_CLOEXEC);
    fcntl(descriptors[1], F_SETFD, FD_CLOEXEC);
    T::receive(selected_, mime.c_str(), descriptors[1]);
    close(descriptors[1]);
    wl_display_flush(display_);

    const size_t limit = image ? MaxImageBytes : MaxTextBytes;
    bool eof = false;
    bool failed = false;
    bool tooLarge = false;
    payload.clear();
    while (!eof && !failed) {
      const int remaining = remainingMs(deadline);
      if (remaining <= 0) {
        failed = true;
        break;
      }
      if (wl_display_dispatch_pending(display_) < 0) {
        failed = true;
        break;
      }
      if (wl_display_flush(display_) < 0 && errno != EAGAIN) {
        failed = true;
        break;
      }
      pollfd watch[2] = {{wl_display_get_fd(display_), POLLIN, 0},
                         {descriptors[0], POLLIN, 0}};
      int ready;
      do {
        ready = poll(watch, 2, remaining);
      } while (ready < 0 && errno == EINTR);
      if (ready < 0) {
        failed = true;
        break;
      }
      if (ready == 0) {
        failed = true;
        break;
      }
      if (watch[0].revents & (POLLIN | POLLHUP | POLLERR)) {
        if (wl_display_dispatch(display_) < 0) {
          failed = true;
          break;
        }
      }
      if (watch[1].revents & (POLLIN | POLLHUP | POLLERR)) {
        char buffer[16384];
        const ssize_t count = read(descriptors[0], buffer, sizeof(buffer));
        if (count > 0) {
          if (static_cast<size_t>(count) > limit ||
              payload.size() > limit - static_cast<size_t>(count)) {
            tooLarge = true;
            break;
          }
          payload.append(buffer, static_cast<size_t>(count));
        } else if (count == 0) {
          eof = true;
        } else if (errno != EINTR) {
          failed = true;
        }
      }
    }
    close(descriptors[0]);
    if (tooLarge)
      return Outcome::Empty;
    if (failed)
      return Outcome::Error;
    if (payload.empty())
      return Outcome::Empty;
    if (image) {
      if (!validPng(payload))
        return Outcome::Empty;
      kind = "image";
    } else {
      if (!validUtf8(payload))
        return Outcome::Empty;
      kind = "text";
    }
    return Outcome::Ok;
  }

  Outcome startWrite(const std::string &payload, bool image,
                     bool notifyReady) {
    payload_ = payload;
    switch (connectAndBind(Mode::Write)) {
    case Outcome::Unavailable:
      return Outcome::Unavailable;
    case Outcome::Ok:
      break;
    default:
      return Outcome::Error;
    }
    device_ = T::getDevice(manager_, seat_);
    source_ = T::createSource(manager_);
    if (!device_ || !source_)
      return Outcome::Error;
    deviceListener_.data_offer = [](void *data, typename T::Device *,
                                    typename T::Offer *offer) {
      auto *self = static_cast<Session *>(data);
      if (self->mode_ == Mode::Write)
        T::destroyOffer(offer);
    };
    deviceListener_.selection = [](void *, typename T::Device *,
                                   typename T::Offer *) {};
    deviceListener_.finished = [](void *data, typename T::Device *) {
      static_cast<Session *>(data)->finished_ = true;
    };
    deviceListener_.primary_selection = [](void *, typename T::Device *,
                                           typename T::Offer *) {};
    sourceListener_.send = [](void *data, typename T::Source *,
                              const char *, int fd) {
      auto *self = static_cast<Session *>(data);
      writeAll(fd, self->payload_);
      close(fd);
    };
    sourceListener_.cancelled = [](void *data, typename T::Source *) {
      static_cast<Session *>(data)->cancelled_ = true;
    };
    T::addSourceListener(source_, &sourceListener_, this);
    T::addDeviceListener(device_, &deviceListener_, this);
    if (image) {
      T::offer(source_, "image/png");
    } else {
      T::offer(source_, "text/plain;charset=utf-8");
      T::offer(source_, "UTF8_STRING");
      T::offer(source_, "text/plain");
    }
    T::setSelection(device_, source_);
    wl_display_flush(display_);
    if (!roundtrip(display_, 3000))
      return Outcome::Error;
    if (cancelled_ || finished_)
      return Outcome::Error;
    if (notifyReady) {
      std::fputs("ready\n", stdout);
      std::fflush(stdout);
    }
    const auto deadline =
        notifyReady ? Clock::time_point::max()
                    : Clock::now() + std::chrono::seconds(60);
    while (!cancelled_ && !finished_) {
      const int remaining = notifyReady ? 1000 : remainingMs(deadline);
      if (remaining <= 0)
        break;
      const int result = pumpDisplay(display_, remaining);
      if (result < 0)
        return Outcome::Error;
    }
    return Outcome::Ok;
  }

private:
  struct OfferInfo {
    typename T::Offer *offer = nullptr;
    std::vector<std::string> mimes;
  };

  static void registryGlobal(void *data, wl_registry *, uint32_t name,
                             const char *interface, uint32_t) {
    auto *self = static_cast<Session *>(data);
    if (std::strcmp(interface, wl_seat_interface.name) == 0) {
      self->seatName_ = name;
    } else if (std::strcmp(interface, T::managerName()) == 0) {
      self->managerName_ = name;
    }
  }
  static void registryRemove(void *, wl_registry *, uint32_t) {}

  void onDataOffer(typename T::Offer *offer) {
    if (mode_ != Mode::Read) {
      T::destroyOffer(offer);
      return;
    }
    auto info = std::make_unique<OfferInfo>();
    info->offer = offer;
    T::addOfferListener(offer, &offerListener_, info.get());
    offers_.push_back(std::move(info));
  }

  void onSelection(typename T::Offer *offer) {
    if (mode_ == Mode::Read) {
      selectionEvent_ = true;
      selected_ = offer;
    }
  }

  void cleanup() {
    for (auto &info : offers_)
      if (info->offer)
        T::destroyOffer(info->offer);
    offers_.clear();
    if (source_) {
      T::destroySource(source_);
      source_ = nullptr;
    }
    if (device_) {
      T::destroyDevice(device_);
      device_ = nullptr;
    }
    if (manager_) {
      T::destroyManager(manager_);
      manager_ = nullptr;
    }
    if (seat_) {
      wl_seat_destroy(seat_);
      seat_ = nullptr;
    }
    if (registry_) {
      wl_registry_destroy(registry_);
      registry_ = nullptr;
    }
    if (display_) {
      wl_display_disconnect(display_);
      display_ = nullptr;
    }
  }

  wl_display *display_ = nullptr;
  wl_registry *registry_ = nullptr;
  wl_seat *seat_ = nullptr;
  typename T::Manager *manager_ = nullptr;
  typename T::Device *device_ = nullptr;
  typename T::Source *source_ = nullptr;
  uint32_t seatName_ = 0;
  uint32_t managerName_ = 0;
  Mode mode_ = Mode::Read;
  bool selectionEvent_ = false;
  bool finished_ = false;
  bool cancelled_ = false;
  typename T::Offer *selected_ = nullptr;
  std::string payload_;
  std::vector<std::unique_ptr<OfferInfo>> offers_;
  wl_registry_listener registryListener_{};
  wl_seat_listener seatListener_{};
  typename T::DeviceListener deviceListener_{};
  typename T::SourceListener sourceListener_{};
  typename T::OfferListener offerListener_{};
};

template <typename T>
Outcome readWith(std::string &kind, std::string &payload) {
  Session<T> session;
  return session.readSelection(kind, payload);
}

template <typename T>
Outcome writeWith(const std::string &payload, bool image, bool notifyReady) {
  Session<T> session;
  return session.startWrite(payload, image, notifyReady);
}

} // namespace

WaylandClipboardStatus waylandReadClipboard(std::string &kind,
                                            std::string &payload) {
  Outcome outcome = readWith<WlrTraits>(kind, payload);
  if (outcome == Outcome::Unavailable) {
    kind.clear();
    payload.clear();
    outcome = readWith<ExtTraits>(kind, payload);
  }
  if (outcome == Outcome::Ok)
    return WaylandClipboardStatus::Ok;
  if (outcome == Outcome::Empty)
    return WaylandClipboardStatus::Empty;
  return WaylandClipboardStatus::Error;
}

int waylandCopyClipboard(const std::string &payload, bool image,
                         bool notifyReady) {
  if (notifyReady) {
    const pid_t parent = getppid();
    if (parent == 1 || prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 ||
        getppid() != parent)
      return 2;
  }
  const Outcome wlr = writeWith<WlrTraits>(payload, image, notifyReady);
  if (wlr == Outcome::Ok)
    return 0;
  if (wlr == Outcome::Unavailable) {
    const Outcome ext = writeWith<ExtTraits>(payload, image, notifyReady);
    return ext == Outcome::Ok ? 0 : 2;
  }
  return 2;
}
