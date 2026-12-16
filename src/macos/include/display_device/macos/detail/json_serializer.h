/**
 * @file src/macos/include/display_device/macos/detail/json_serializer.h
 * @brief Private JSON serializers for macOS display types.
 * @details Define DD_JSON_DETAIL before including this header to enable the declarations.
 */
#pragma once

#ifdef DD_JSON_DETAIL
  // local includes
  #include "display_device/detail/json_serializer.h"
  #include "display_device/macos/types.h"

namespace display_device {
  // Structs
  DD_JSON_DECLARE_SERIALIZE_TYPE(MacDisplayMode)
  DD_JSON_DECLARE_SERIALIZE_TYPE(MacSingleDisplayConfigState::Initial)
  DD_JSON_DECLARE_SERIALIZE_TYPE(MacSingleDisplayConfigState::Modified)
  DD_JSON_DECLARE_SERIALIZE_TYPE(MacSingleDisplayConfigState)
}  // namespace display_device
#endif
