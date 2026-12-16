/**
 * @file src/macos/json.cpp
 * @brief Definitions for JSON conversion functions (macOS-only).
 */
// header include
#include "display_device/macos/json.h"

// Make the type-specific serializers visible to nlohmann::json through argument-dependent lookup.
#define DD_JSON_DETAIL
#include "display_device/detail/json_converter.h"
#include "display_device/macos/detail/json_serializer.h"  // IWYU pragma: keep

namespace display_device {
  DD_JSON_DEFINE_CONVERTER(MacActiveTopology)
  DD_JSON_DEFINE_CONVERTER(MacDeviceDisplayModeMap)
  DD_JSON_DEFINE_CONVERTER(MacHdrStateMap)
  DD_JSON_DEFINE_CONVERTER(MacSingleDisplayConfigState)
}  // namespace display_device
