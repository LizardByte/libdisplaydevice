/**
 * @file src/windows/include/display_device/windows/types.h
 * @brief Declarations for Windows specific types.
 */
#pragma once

// the most stupid and smelly windows include
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#include <Windows.h>

// system includes
#include <chrono>
#include <functional>
#include <map>
#include <set>

// local includes
#include "display_device/types.h"

namespace display_device {
  /**
   * @brief Type of query the OS should perform while searching for display devices.
   */
  enum class QueryType {
    Active,  ///< The device path must be active.
    All  ///< The device path can be active or inactive.
  };

  /**
   * @brief Contains currently available paths and associated modes.
   */
  struct PathAndModeData {
    std::vector<DISPLAYCONFIG_PATH_INFO> m_paths {};  ///< Available display paths.
    std::vector<DISPLAYCONFIG_MODE_INFO> m_modes {};  ///< Display modes for ACTIVE displays.
  };

  /**
   * @brief Specifies additional constraints for the validated device.
   */
  enum class ValidatedPathType {
    Active,  ///< The device path must be active.
    Any  ///< The device path can be active or inactive.
  };

  /**
   * @brief Contains the device path and the id for a VALID device.
   * @see win_utils::getDeviceInfoForValidPath for what is considered a valid device.
   * @see WinApiLayerInterface::getDeviceId for how we make the device id.
   */
  struct ValidatedDeviceInfo {
    std::string m_device_path {};  ///< Unique device path string.
    std::string m_device_id {};  ///< A device id (made up by us) that identifies the device.
  };

  /**
   * @brief Contains information about sources with identical adapter ids from matching paths.
   */
  struct PathSourceIndexData {
    std::map<UINT32, std::size_t> m_source_id_to_path_index {};  ///< Maps source ids to its index in the path list.
    LUID m_adapter_id {};  ///< Adapter id shared by all source ids.
    std::optional<UINT32> m_active_source {};  ///< Currently active source id.

    /**
     * @brief Comparator for strict equality.
     */
    friend bool operator==(const PathSourceIndexData &lhs, const PathSourceIndexData &rhs) {
      return lhs.m_source_id_to_path_index == rhs.m_source_id_to_path_index &&
             lhs.m_adapter_id.HighPart == rhs.m_adapter_id.HighPart &&
             lhs.m_adapter_id.LowPart == rhs.m_adapter_id.LowPart &&
             lhs.m_active_source == rhs.m_active_source;
    }
  };

  /**
   * @brief Ordered map of [DEVICE_ID -> PathSourceIndexData].
   * @see PathSourceIndexData
   */
  using PathSourceIndexDataMap = StringMap<PathSourceIndexData>;

  /**
   * @brief A LIST[LIST[DEVICE_ID]] structure which represents an active topology.
   *
   * Single display:
   *     [[DISPLAY_1]]
   * 2 extended displays:
   *     [[DISPLAY_1], [DISPLAY_2]]
   * 2 duplicated displays:
   *     [[DISPLAY_1, DISPLAY_2]]
   * Mixed displays:
   *     [[EXTENDED_DISPLAY_1], [DUPLICATED_DISPLAY_1, DUPLICATED_DISPLAY_2], [EXTENDED_DISPLAY_2]]
   *
   * @note On Windows the order does not matter of both device ids or the inner lists.
   */
  using ActiveTopology = std::vector<std::vector<std::string>>;

  /**
   * @brief Display's mode (resolution + refresh rate).
   */
  struct DisplayMode {
    Resolution m_resolution {};  ///< Display resolution.
    Rational m_refresh_rate {};  ///< Display refresh rate.

    /**
     * @brief Comparator for strict equality.
     */
    friend bool operator==(const DisplayMode &lhs, const DisplayMode &rhs) {
      return lhs.m_refresh_rate == rhs.m_refresh_rate && lhs.m_resolution == rhs.m_resolution;
    }
  };

  /**
   * @brief Ordered map of [DEVICE_ID -> DisplayMode].
   */
  using DeviceDisplayModeMap = StringMap<DisplayMode>;

  /**
   * @brief Ordered map of [DEVICE_ID -> std::optional<HdrState>].
   */
  using HdrStateMap = StringMap<std::optional<HdrState>>;

  /**
   * @brief Saved Windows display database layout to restore when its hardware set returns.
   */
  struct PendingDatabaseTopology {
    StringSet m_available_devices {};  ///< Available device IDs present when Windows' display database was updated.
    ActiveTopology m_topology {};  ///< Original active topology to restore for `m_available_devices`.
    StringSet m_primary_devices {};  ///< Original primary device IDs for `m_available_devices`.

    /**
     * @brief Comparator for strict equality.
     */
    friend bool operator==(const PendingDatabaseTopology &lhs, const PendingDatabaseTopology &rhs) = default;
  };

  /**
   * @brief Arbitrary data for making and undoing changes.
   */
  struct SingleDisplayConfigState {
    /**
     * @brief Data that represents the original system state and is used
     *        as a base when trying to re-apply settings without reverting settings.
     */
    struct Initial {
      ActiveTopology m_topology {};  ///< Original active topology.
      StringSet m_primary_devices {};  ///< Original primary device IDs.

      /**
       * @brief Comparator for strict equality.
       */
      friend bool operator==(const Initial &lhs, const Initial &rhs) = default;
    };

    /**
     * @brief Data for tracking the modified changes.
     */
    struct Modified {
      ActiveTopology m_topology {};  ///< Modified active topology.
      DeviceDisplayModeMap m_original_modes {};  ///< Original display modes before modification.
      HdrStateMap m_original_hdr_states {};  ///< Original HDR states before modification.
      std::string m_original_primary_device {};  ///< Original primary device before modification.
      std::string m_interim_primary_device {};  ///< Primary device to restore while the original one is unavailable.
      std::vector<PendingDatabaseTopology> m_pending_database_topologies {};  ///< Original database topologies awaiting restoration for their hardware sets.
      StringSet m_activated_devices {};  ///< Stream-only devices excluded when pending topology recovery runs later.
      StringSet m_adopted_devices {};  ///< Devices found active when the current topology replaced the unavailable initial one as a base. They are not stream-only.

      /**
       * @brief Check if the changed topology has any other modifications.
       * @return True if DisplayMode, HDR or primary device has been changed, false otherwise.
       * @examples
       * SingleDisplayConfigState state;
       * const no_modifications = state.hasModifications();
       *
       * state.modified.original_primary_device = "DeviceId2";
       * const has_modifications = state.hasModifications();
       * @examples_end
       */
      [[nodiscard]] bool hasModifications() const;

      /**
       * @brief Comparator for strict equality.
       */
      friend bool operator==(const Modified &lhs, const Modified &rhs) = default;
    };

    Initial m_initial;  ///< Initial system state.
    Modified m_modified;  ///< Modified system state.

    /**
     * @brief Check whether this state holds only deferred database topology recovery with no active session.
     * @return True when no active session topology or per-device modifications remain and at least one pending database topology is stored.
     */
    [[nodiscard]] bool isDeferredDatabaseRecoveryOnly() const;

    /**
     * @brief Comparator for strict equality.
     */
    friend bool operator==(const SingleDisplayConfigState &lhs, const SingleDisplayConfigState &rhs) = default;
  };

  /**
   * @brief Default function type used for cleanup/guard functions.
   */
  using DdGuardFn = std::function<void()>;

  /**
   * @brief Settings for workarounds/hacks for Windows.
   */
  struct WinWorkarounds {
    std::optional<std::chrono::milliseconds> m_hdr_blank_delay {std::nullopt};  ///< @seealso{win_utils::blankHdrStates for more details.}

    /**
     * @brief Comparator for strict equality.
     */
    friend bool operator==(const WinWorkarounds &lhs, const WinWorkarounds &rhs) = default;
  };
}  // namespace display_device
