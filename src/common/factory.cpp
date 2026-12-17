/**
 * @file src/common/factory.cpp
 * @brief Fallback factories for unavailable platform features.
 */
// local includes
#include "display_device/factory.h"

#if !defined(_WIN32) && !defined(__APPLE__)

namespace display_device {
  std::unique_ptr<SettingsManagerInterface> makeSettingsManager(const SettingsManagerFactoryConfig &) {
    return nullptr;
  }

  #ifndef DD_LINUX_DISPLAY_POWER
  std::unique_ptr<DisplayPowerInterface> makeDisplayPower() {
    return nullptr;
  }
  #endif
}  // namespace display_device

#endif
