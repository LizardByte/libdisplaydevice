/**
 * @file src/macos/json_serializer.cpp
 * @brief Definitions for private JSON serialization helpers (macOS-only).
 */
// header include
#define DD_JSON_DETAIL
#include "display_device/macos/detail/json_serializer.h"

namespace display_device {
  // Structs
  DD_JSON_DEFINE_SERIALIZE_STRUCT(MacDisplayMode, resolution, refresh_rate)
  DD_JSON_DEFINE_SERIALIZE_STRUCT(MacSingleDisplayConfigState::Initial, topology, primary_devices)
  DD_JSON_DEFINE_SERIALIZE_STRUCT(MacSingleDisplayConfigState::Modified, topology, original_modes, original_hdr_states, original_primary_device)
  DD_JSON_DEFINE_SERIALIZE_STRUCT(MacSingleDisplayConfigState, initial, modified)
}  // namespace display_device
