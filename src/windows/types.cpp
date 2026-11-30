/**
 * @file src/windows/types.cpp
 * @brief Definitions for Windows specific types.
 */
// header include
#include "display_device/windows/types.h"

namespace display_device {
  bool SingleDisplayConfigState::Modified::hasModifications() const {
    return !m_original_modes.empty() || !m_original_hdr_states.empty() || !m_original_primary_device.empty();
  }

  bool SingleDisplayConfigState::isDeferredDatabaseRecoveryOnly() const {
    return m_initial.m_topology.empty() &&
           m_modified.m_topology.empty() &&
           !m_modified.hasModifications() &&
           !m_modified.m_pending_database_topologies.empty();
  }
}  // namespace display_device
