/**
 * @file src/common/include/display_device/detail/json_serializer.h
 * @brief Private JSON serializers for common display types.
 * @details Define DD_JSON_DETAIL before including this header to enable the declarations.
 */
#pragma once

#ifdef DD_JSON_DETAIL
  // local includes
  #include "display_device/types.h"
  #include "json_serializer_details.h"  // IWYU pragma: export

namespace display_device {
  // Enums
  DD_JSON_DECLARE_SERIALIZE_TYPE(HdrState)
  DD_JSON_DECLARE_SERIALIZE_TYPE(SingleDisplayConfiguration::DevicePreparation)

  // Structs
  DD_JSON_DECLARE_SERIALIZE_TYPE(Resolution)
  DD_JSON_DECLARE_SERIALIZE_TYPE(Rational)
  DD_JSON_DECLARE_SERIALIZE_TYPE(Point)
  DD_JSON_DECLARE_SERIALIZE_TYPE(EdidData)
  DD_JSON_DECLARE_SERIALIZE_TYPE(EnumeratedDevice::Info)
  DD_JSON_DECLARE_SERIALIZE_TYPE(EnumeratedDevice)
  DD_JSON_DECLARE_SERIALIZE_TYPE(SingleDisplayConfiguration)
}  // namespace display_device
#endif
