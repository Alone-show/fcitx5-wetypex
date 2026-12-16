#pragma once

#include <string>

enum class WaylandClipboardStatus {
  Ok,
  Empty,
  Error,
};

// Read the current Wayland clipboard through data-control without creating a
// surface. On Ok, kind is "text" or "image" and payload holds the raw bytes.
WaylandClipboardStatus waylandReadClipboard(std::string &kind,
                                            std::string &payload);

// Publish text or PNG bytes as the Wayland clipboard selection through
// data-control. With notifyReady set, prints "ready" once the selection has
// been accepted and stays alive until replaced or the parent exits.
int waylandCopyClipboard(const std::string &payload, bool image,
                         bool notifyReady);
