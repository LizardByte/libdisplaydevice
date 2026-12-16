/**
 * @file src/common/json.cpp
 * @brief Definitions for JSON conversion functions.
 */
// header include
#include "display_device/json.h"

// Make the type-specific serializers visible to nlohmann::json through argument-dependent lookup.
#define DD_JSON_DETAIL
#include "display_device/detail/json_converter.h"
#include "display_device/detail/json_serializer.h"  // IWYU pragma: keep

namespace display_device {
  const std::optional<unsigned int> JSON_COMPACT {std::nullopt};

  DD_JSON_DEFINE_CONVERTER(EdidData)
  DD_JSON_DEFINE_CONVERTER(EnumeratedDevice)
  DD_JSON_DEFINE_CONVERTER(EnumeratedDeviceList)
  DD_JSON_DEFINE_CONVERTER(SingleDisplayConfiguration)
  DD_JSON_DEFINE_CONVERTER(StringSet)
  DD_JSON_DEFINE_CONVERTER(std::string)
  DD_JSON_DEFINE_CONVERTER(bool)
}  // namespace display_device
