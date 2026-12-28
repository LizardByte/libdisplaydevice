/**
 * @file src/windows/settings_manager_apply.cpp
 * @brief Definitions for the methods for applying settings in SettingsManager.
 */
// class header include
#include "display_device/windows/settings_manager.h"

// system includes
#include <algorithm>
#include <boost/scope/scope_exit.hpp>
#include <memory>

// local includes
#include "display_device/logging.h"
#include "display_device/windows/json.h"
#include "display_device/windows/settings_utils.h"

namespace display_device {
  namespace {
    /**
     * @brief Function that does nothing.
     */
    void noopFn() {
      // Intentionally empty guard callback.
    }

    /**
     * @brief Split off the cached entries of devices that are not part of the topology being applied.
     *
     * Such devices, for example an unplugged display, cannot be restored now, so their entries must be carried over untouched.
     * Only an original device is activated again by the revert, so the entries of any other inactive device are dropped.
     * @param entries Cached per-device entries. The entries of inactive devices are removed.
     * @param active Device IDs of the topology being applied.
     * @param initial_topology Topology with the original devices.
     * @return The removed entries of the original devices.
     */
    template<class Entries>
    Entries takeInactive(Entries &entries, const StringSet &active, const ActiveTopology &initial_topology) {
      const auto original {win_utils::flattenTopology(initial_topology)};
      Entries inactive;
      std::erase_if(entries, [&active, &original, &inactive](const auto &entry) {
        if (active.contains(entry.first)) {
          return false;
        }
        if (original.contains(entry.first)) {
          inactive.insert(entry);
        }
        return true;
      });
      return inactive;
    }

    /**
     * @brief Get the inactive primary device to carry over, which only an original device can be.
     * @param device_id Cached primary device that is not part of the topology being applied.
     * @param initial_topology Topology with the original devices.
     * @return The device ID, or an empty string if the revert would not activate the device again.
     */
    std::string takeInactivePrimary(std::string device_id, const ActiveTopology &initial_topology) {
      return win_utils::flattenTopology(initial_topology).contains(device_id) ? device_id : std::string {};
    }

    /**
     * @brief Find the pending database topology recorded for an exact set of available devices.
     * @param entries Pending database topologies to search.
     * @param available_devices Available device IDs to match.
     * @return Pointer to the matching entry, or nullptr if none matches.
     */
    const PendingDatabaseTopology *findPendingDatabaseTopology(const std::vector<PendingDatabaseTopology> &entries, const StringSet &available_devices) {
      const auto it {std::ranges::find_if(entries, [&available_devices](const auto &entry) {
        return entry.m_available_devices == available_devices;
      })};
      return it != entries.end() ? std::to_address(it) : nullptr;
    }

    /**
     * @brief Resolve the prior initial state to use as the base for `applySettings()`.
     *
     * Deferred-only database recovery records represent no active session, so a fresh stream uses the
     * live desktop layout unless the current hardware set matches a pending database entry and Windows
     * has only stream-only outputs active before the background revert timer fires.
     * @param cached_state Persisted state currently loaded, if any.
     * @param topology_before_changes Currently active OS topology.
     * @param available_devices Currently available device IDs.
     * @return Initial state to preserve, or `std::nullopt` to capture the live desktop.
     */
    std::optional<SingleDisplayConfigState::Initial> resolvePreviousInitialState(
      const std::optional<SingleDisplayConfigState> &cached_state,
      const ActiveTopology &topology_before_changes,
      const StringSet &available_devices
    ) {
      if (!cached_state) {
        return std::nullopt;
      }

      if (!cached_state->isDeferredDatabaseRecoveryOnly()) {
        return cached_state->m_initial;
      }

      const auto *pending_db {findPendingDatabaseTopology(cached_state->m_modified.m_pending_database_topologies, available_devices)};
      if (!pending_db || pending_db->m_topology.empty()) {
        return std::nullopt;
      }

      if (const auto current_ids {win_utils::flattenTopology(topology_before_changes)}; current_ids.empty() || !std::ranges::all_of(current_ids, [&activated = cached_state->m_modified.m_activated_devices](const auto &id) {
                                                                                          return activated.contains(id);
                                                                                        })) {
        return std::nullopt;
      }

      auto primary_devices {pending_db->m_primary_devices};
      if (primary_devices.empty()) {
        primary_devices.insert(pending_db->m_topology.front().begin(), pending_db->m_topology.front().end());
      }
      return SingleDisplayConfigState::Initial {pending_db->m_topology, std::move(primary_devices)};
    }

    /**
     * @brief Update pending Windows database topology records after applying a topology change.
     * @param entries Pending database topologies to update in place.
     * @param dd_api Display device API queried for database persistence mode.
     * @param available_devices Available device IDs present when the topology was written.
     * @param initial_state Original initial state for `available_devices`.
     * @param matches_initial_topology True when the applied topology restored `initial_state`.
     */
    void updatePendingDatabaseTopologies(
      std::vector<PendingDatabaseTopology> &entries,
      const WinDisplayDeviceInterface &dd_api,
      const StringSet &available_devices,
      const SingleDisplayConfigState::Initial &initial_state,
      const bool matches_initial_topology
    ) {
      if (matches_initial_topology) {
        std::erase_if(entries, [&available_devices, &dd_api, &initial_state](const auto &entry) {
          return entry.m_available_devices == available_devices && dd_api.isTopologyTheSame(entry.m_topology, initial_state.m_topology);
        });
        return;
      }

      if (!dd_api.savesToDatabase() || available_devices.empty() || initial_state.m_topology.empty() || findPendingDatabaseTopology(entries, available_devices) != nullptr) {
        return;
      }

      entries.emplace_back(available_devices, initial_state.m_topology, initial_state.m_primary_devices);
    }

    /**
     * @brief Check whether a previously active session's modified topology must be undone before switching.
     * @param cached_state Persisted state currently loaded, if any.
     * @param dd_api Display device API used to compare topologies.
     * @param new_topology Target topology about to be applied.
     * @return True when an active session holds a different modified topology that must be reverted first.
     */
    bool shouldRevertPreviousModifiedTopology(
      const std::optional<SingleDisplayConfigState> &cached_state,
      const WinDisplayDeviceInterface &dd_api,
      const ActiveTopology &new_topology
    ) {
      return cached_state &&
             !cached_state->isDeferredDatabaseRecoveryOnly() &&
             !dd_api.isTopologyTheSame(cached_state->m_modified.m_topology, new_topology);
    }

    /**
     * @brief Copy carried database-recovery metadata from a prior persisted record into `modified`.
     * @param cached_state Persisted state currently loaded, if any.
     * @param modified Destination modified state to update.
     */
    void carryForwardDatabaseRecoveryState(const std::optional<SingleDisplayConfigState> &cached_state, SingleDisplayConfigState::Modified &modified) {
      if (!cached_state) {
        return;
      }

      modified.m_pending_database_topologies = cached_state->m_modified.m_pending_database_topologies;
      modified.m_activated_devices = cached_state->m_modified.m_activated_devices;
    }

    /**
     * @brief Check whether all the devices of a topology are unavailable.
     * @param topology Topology to check.
     * @param devices Currently enumerated devices.
     * @return True if the topology has devices and none of them are available.
     */
    bool isTopologyUnavailable(const ActiveTopology &topology, const EnumeratedDeviceList &devices) {
      const auto available {win_utils::getDeviceIds(devices)};
      const auto device_ids {win_utils::flattenTopology(topology)};
      return !device_ids.empty() && std::ranges::none_of(device_ids, [&available](const auto &device_id) {
        return available.contains(device_id);
      });
    }

    /**
     * @brief Get the initial state to use as a base for the new topology, without the unavailable devices.
     *
     * The cached initial state cannot be used as a base when all of its devices are gone (e.g. the original displays
     * are behind a KVM switch or powered off). It is still kept for the revert once they return, but until then
     * the current topology has to be the base, the same as if there was no cached state.
     * @param initial_state Initial state that will be persisted.
     * @param is_cached Whether the initial state comes from a previous session.
     * @param topology_before_changes Currently active topology.
     * @param devices Currently enumerated devices.
     * @return Stripped initial state to base the new topology on, or empty optional if there is nothing to base it on.
     */
    std::optional<SingleDisplayConfigState::Initial> computeBaseInitialState(const SingleDisplayConfigState::Initial &initial_state, const bool is_cached, const ActiveTopology &topology_before_changes, const EnumeratedDeviceList &devices) {
      if (!is_cached || !isTopologyUnavailable(initial_state.m_topology, devices)) {
        // In case some devices are no longer available in the system, we could try to strip them from the initial state
        // and hope that we are still "safe" to make further changes (to be determined by computeNewTopologyAndMetadata call).
        return win_utils::stripInitialState(initial_state, devices);
      }

      DD_LOG(warning) << "None of the devices from the initial topology are available. Will use the current topology as a base until they return:\n"
                      << "  - initial topology: " << toJson(initial_state.m_topology, JSON_COMPACT) << "\n"
                      << "  - current topology: " << toJson(topology_before_changes, JSON_COMPACT);
      const auto current_state {win_utils::computeInitialState(std::nullopt, topology_before_changes, devices)};
      return current_state ? win_utils::stripInitialState(*current_state, devices) : std::nullopt;
    }

    /**
     * @brief Check whether a topology change has to be refused because the original devices are away.
     *
     * The cached initial state still describes the absent layout, so there would be nothing to restore
     * the currently active topology from once it is changed.
     * @param change_is_needed Whether the new topology differs from the active one.
     * @param is_cached Whether the initial state comes from a previous session.
     * @param initial_topology Topology of the initial state that will be persisted.
     * @param devices Currently enumerated devices.
     * @return True if the topology must not be changed.
     */
    bool isTopologyChangeBlocked(const bool change_is_needed, const bool is_cached, const ActiveTopology &initial_topology, const EnumeratedDeviceList &devices) {
      return change_is_needed && is_cached && isTopologyUnavailable(initial_topology, devices);
    }

    /**
     * @brief Tell the stream-only devices from the other ones, in case the current topology is used as the base.
     *
     * While all the original devices are away, the modified topology is the current one. It can include a display
     * that was enabled outside of a session, which must not be taken for a stream-only display once the recovery runs.
     * It can also lack a stream-only display of the previous modified topology, which must still be taken for one.
     * @param cached_state Persisted state currently loaded, if any.
     * @param topology_before_changes Currently active topology.
     * @param devices Currently enumerated devices.
     * @param new_state State that will be persisted. Nothing is changed if the current topology is not the base.
     */
    void sortOutStreamOnlyDevices(const std::optional<SingleDisplayConfigState> &cached_state, const ActiveTopology &topology_before_changes, const EnumeratedDeviceList &devices, SingleDisplayConfigState &new_state) {
      if (!cached_state || !isTopologyUnavailable(new_state.m_initial.m_topology, devices)) {
        return;
      }

      const auto &previous {cached_state->m_modified};
      const auto previous_ids {win_utils::flattenTopology(previous.m_topology)};
      const auto current_ids {win_utils::flattenTopology(topology_before_changes)};
      for (const auto &id : current_ids) {
        // A device adopted earlier is a part of the previous modified topology by now.
        if (previous.m_adopted_devices.contains(id) || (!previous_ids.contains(id) && !previous.m_activated_devices.contains(id))) {
          new_state.m_modified.m_adopted_devices.insert(id);
        }
      }

      const auto initial_ids {win_utils::flattenTopology(new_state.m_initial.m_topology)};
      for (const auto &id : previous_ids) {
        // Once inactive, a stream-only device is no longer implied by the modified topology.
        if (!current_ids.contains(id) && !initial_ids.contains(id) && !previous.m_adopted_devices.contains(id)) {
          new_state.m_modified.m_activated_devices.insert(id);
        }
      }
    }

    /**
     * @brief Fill missing modes without assigning two resolutions to one clone group.
     * @param topology Active display groups.
     * @param cached Original modes of active displays from the previous session.
     * @param current Live modes of the active displays.
     * @return Original modes with a shared clone resolution and per-display refresh rates.
     */
    DeviceDisplayModeMap mergeOriginalModes(const ActiveTopology &topology, const DeviceDisplayModeMap &cached, const DeviceDisplayModeMap &current) {
      auto modes {cached};
      modes.insert(current.begin(), current.end());
      for (const auto &group : topology) {
        const auto saved {std::ranges::find_if(group, [&cached](const auto &id) {
          return cached.contains(id);
        })};
        if (saved == group.end()) {
          continue;
        }

        for (const auto &id : group) {
          if (const auto mode {modes.find(id)}; mode != modes.end() && !cached.contains(id)) {
            mode->second.m_resolution = cached.at(*saved).m_resolution;
          }
        }
      }
      return modes;
    }
  }  // namespace

  SettingsManager::ApplyResult SettingsManager::applySettings(const SingleDisplayConfiguration &config) {
    const auto api_access {m_dd_api->isApiAccessAvailable()};
    DD_LOG(info) << "Trying to apply display device settings. API is available: " << toJson(api_access);

    if (!api_access) {
      return ApplyResult::ApiTemporarilyUnavailable;
    }
    DD_LOG(info) << "Using the following configuration:\n"
                 << toJson(config);

    const auto topology_before_changes {m_dd_api->getCurrentTopology()};
    if (!m_dd_api->isTopologyValid(topology_before_changes)) {
      DD_LOG(error) << "Retrieved current topology is invalid:\n"
                    << toJson(topology_before_changes);
      return ApplyResult::DevicePrepFailed;
    }
    DD_LOG(info) << "Active topology before any changes:\n"
                 << toJson(topology_before_changes);

    bool system_settings_touched {false};
    boost::scope::scope_exit hdr_blank_always_executed_guard {[this, &system_settings_touched]() {
      if (system_settings_touched) {
        win_utils::blankHdrStates(*m_dd_api, m_workarounds.m_hdr_blank_delay);
      }
    }};

    bool release_context {false};
    boost::scope::scope_exit topology_prep_guard {[this, topology = topology_before_changes, was_captured = m_audio_context_api->isCaptured(), &release_context]() {
      // It is possible that during topology preparation, some settings will be reverted for the modified topology.
      // To keel it simple, these settings will not be restored!
      if (const auto result {m_dd_api->setTopology(topology)}; !result) {
        DD_LOG(error) << "Failed to revert back to topology in the topology guard!";
        if (release_context) {
          // We are currently in the topology for which the context was captured.
          // We have also failed to revert back to some previous one, so we remain in this topology for
          // which we have context. There is no reason to keep it around then...
          m_audio_context_api->release();
        }
      }

      if (!was_captured && m_audio_context_api->isCaptured()) {
        // We only want to release context that was not captured before.
        m_audio_context_api->release();
      }
    }};

    const auto &prepped_topology_data {prepareTopology(config, topology_before_changes, release_context, system_settings_touched)};
    if (!prepped_topology_data) {
      // Error already logged
      return ApplyResult::DevicePrepFailed;
    }
    auto [new_state, device_to_configure, additional_devices_to_configure] = *prepped_topology_data;

    DdGuardFn primary_guard_fn {noopFn};
    boost::scope::scope_exit<DdGuardFn &> primary_guard {primary_guard_fn};
    if (!preparePrimaryDevice(config, device_to_configure, primary_guard_fn, new_state, system_settings_touched)) {
      // Error already logged
      return ApplyResult::PrimaryDevicePrepFailed;
    }

    DdGuardFn mode_guard_fn {noopFn};
    boost::scope::scope_exit<DdGuardFn &> mode_guard {mode_guard_fn};
    if (!prepareDisplayModes(config, device_to_configure, additional_devices_to_configure, mode_guard_fn, new_state, system_settings_touched)) {
      // Error already logged
      return ApplyResult::DisplayModePrepFailed;
    }

    DdGuardFn hdr_state_guard_fn {noopFn};
    boost::scope::scope_exit<DdGuardFn &> hdr_state_guard {hdr_state_guard_fn};
    if (!prepareHdrStates(config, device_to_configure, additional_devices_to_configure, hdr_state_guard_fn, new_state, system_settings_touched)) {
      // Error already logged
      return ApplyResult::HdrStatePrepFailed;
    }

    // We will always keep the new state persistently, even if there are no new meaningful changes, because
    // we want to preserve the initial state for consistency.
    if (!m_persistence_state->persistState(new_state)) {
      DD_LOG(error) << "Failed to save reverted settings! Undoing everything...";
      return ApplyResult::PersistenceSaveFailed;
    }

    // We can only release the context now as nothing else can fail.
    if (release_context) {
      m_audio_context_api->release();
    }

    // Disable all guards before returning
    topology_prep_guard.set_active(false);
    primary_guard.set_active(false);
    mode_guard.set_active(false);
    hdr_state_guard.set_active(false);
    return ApplyResult::Ok;
  }

  std::optional<std::tuple<SingleDisplayConfigState, std::string, StringSet>> SettingsManager::prepareTopology(const SingleDisplayConfiguration &config, const ActiveTopology &topology_before_changes, bool &release_context, bool &system_settings_touched) {
    const EnumeratedDeviceList devices {m_dd_api->enumAvailableDevices()};
    if (devices.empty()) {
      DD_LOG(error) << "Failed to enumerate display devices!";
      return std::nullopt;
    }
    DD_LOG(info) << "Currently available devices:\n"
                 << toJson(devices);

    if (!config.m_device_id.empty()) {
      auto device_it {std::ranges::find_if(devices, [device_id = config.m_device_id](const auto &item) {
        return item.m_device_id == device_id;
      })};
      if (device_it == std::end(devices)) {
        // Do not use toJson in case the user entered some BS string...
        DD_LOG(error) << "Device \"" << config.m_device_id << "\" is not available in the system!";
        return std::nullopt;
      }
    }

    const auto &cached_state {m_persistence_state->getState()};
    const auto available_devices {win_utils::getDeviceIds(devices)};
    const auto previous_initial_state {resolvePreviousInitialState(cached_state, topology_before_changes, available_devices)};
    const auto new_initial_state {win_utils::computeInitialState(previous_initial_state, topology_before_changes, devices)};
    if (!new_initial_state) {
      // Error already logged
      return std::nullopt;
    }
    SingleDisplayConfigState new_state {*new_initial_state};
    carryForwardDatabaseRecoveryState(cached_state, new_state.m_modified);

    // The new topology is based on the initial state, which is the current topology if the cached one is of no use.
    const auto stripped_initial_state {computeBaseInitialState(new_state.m_initial, cached_state.has_value(), topology_before_changes, devices)};
    if (!stripped_initial_state) {
      // Error already logged
      return std::nullopt;
    }

    const auto &[new_topology, device_to_configure, additional_devices_to_configure] = win_utils::computeNewTopologyAndMetadata(config.m_device_prep, config.m_device_id, *stripped_initial_state);
    const auto change_is_needed {!m_dd_api->isTopologyTheSame(topology_before_changes, new_topology)};
    DD_LOG(info) << "Newly computed display device topology data:\n"
                 << "  - topology: " << toJson(new_topology, JSON_COMPACT) << "\n"
                 << "  - change is needed: " << toJson(change_is_needed, JSON_COMPACT) << "\n"
                 << "  - additional devices to configure: " << toJson(additional_devices_to_configure, JSON_COMPACT);

    // This check is mainly to cover the case for "config.device_prep == VerifyOnly" as we at least
    // have to validate that the device exists, but it doesn't hurt to double-check it in all cases.
    if (!win_utils::flattenTopology(new_topology).contains(device_to_configure)) {
      DD_LOG(error) << "Device " << toJson(device_to_configure, JSON_COMPACT) << " is not active!";
      return std::nullopt;
    }

    if (isTopologyChangeBlocked(change_is_needed, cached_state.has_value(), new_state.m_initial.m_topology, devices)) {
      DD_LOG(error) << "Cannot switch display topology while all original devices are unavailable!";
      return std::nullopt;
    }

    if (change_is_needed) {
      if (shouldRevertPreviousModifiedTopology(cached_state, *m_dd_api, new_topology)) {
        DD_LOG(warning) << "To apply new display device settings, previous modifications must be undone! Trying to undo them now.";
        if (revertModifiedSettings(topology_before_changes, system_settings_touched) != RevertResult::Ok) {
          DD_LOG(error) << "Failed to apply new configuration, because the previous settings could not be reverted!";
          return std::nullopt;
        }
      }

      const bool audio_is_captured {m_audio_context_api->isCaptured()};
      if (!audio_is_captured) {
        // Non-stripped initial state MUST be checked here as the missing device could have its context captured!
        const bool switching_from_initial {m_dd_api->isTopologyTheSame(new_state.m_initial.m_topology, topology_before_changes)};
        const bool new_topology_contains_all_current_topology_devices {std::ranges::includes(win_utils::flattenTopology(new_topology), win_utils::flattenTopology(topology_before_changes))};
        // Only capture the context when switching from initial topology. All the other intermediate states, like non-existent
        // capture state after system restart are to be avoided.
        if (switching_from_initial && !new_topology_contains_all_current_topology_devices && !m_audio_context_api->capture()) {
          DD_LOG(error) << "Failed to capture audio context!";
          return std::nullopt;
        }
      }

      system_settings_touched = true;
      if (!m_dd_api->setTopology(new_topology)) {
        DD_LOG(error) << "Failed to apply new configuration, because a new topology could not be set!";
        return std::nullopt;
      }

      // We can release the context later on if everything is successful as we are switching back to the non-stripped initial state.
      const bool matches_initial_topology {m_dd_api->isTopologyTheSame(new_state.m_initial.m_topology, new_topology)};
      release_context = matches_initial_topology && audio_is_captured;
      updatePendingDatabaseTopologies(new_state.m_modified.m_pending_database_topologies, *m_dd_api, available_devices, *stripped_initial_state, matches_initial_topology);
    }

    new_state.m_modified.m_topology = new_topology;
    sortOutStreamOnlyDevices(cached_state, topology_before_changes, devices, new_state);
    return std::make_tuple(new_state, device_to_configure, additional_devices_to_configure);
  }

  bool SettingsManager::preparePrimaryDevice(const SingleDisplayConfiguration &config, const std::string &device_to_configure, DdGuardFn &guard_fn, SingleDisplayConfigState &new_state, bool &system_settings_touched) {
    const auto &cached_state {m_persistence_state->getState()};
    auto cached_primary_device {cached_state ? cached_state->m_modified.m_original_primary_device : std::string {}};
    const auto cached_interim_device {cached_state ? cached_state->m_modified.m_interim_primary_device : std::string {}};
    std::string pending_primary_device;
    if (const auto active_devices {win_utils::flattenTopology(new_state.m_modified.m_topology)}; !cached_primary_device.empty() && !active_devices.contains(cached_primary_device)) {
      // The original primary device is inactive (e.g. unplugged), so it can only be restored once it returns.
      // Until then, the device that was primary before this happened is the one to go back to.
      pending_primary_device = takeInactivePrimary(std::move(cached_primary_device), new_state.m_initial.m_topology);
      cached_primary_device = cached_interim_device;
      if (!active_devices.contains(cached_primary_device)) {
        cached_primary_device.clear();
      }
    }
    const bool ensure_primary {config.m_device_prep == SingleDisplayConfiguration::DevicePreparation::EnsurePrimary};
    const bool might_need_to_restore {!cached_primary_device.empty()};

    std::string current_primary_device;
    if (ensure_primary || might_need_to_restore) {
      current_primary_device = win_utils::getPrimaryDevice(*m_dd_api, new_state.m_modified.m_topology);
      if (current_primary_device.empty()) {
        DD_LOG(error) << "Failed to get primary device for the topology! Searched topology:\n"
                      << toJson(new_state.m_modified.m_topology);
        return false;
      }
    }

    auto &dd_api {*m_dd_api};
    const auto try_change {[&current_primary_device, &dd_api, &guard_fn, &system_settings_touched](const std::string &new_device, const auto info_preamble, const auto error_log) {
      if (current_primary_device != new_device) {
        system_settings_touched = true;

        DD_LOG(info) << info_preamble << toJson(new_device);
        if (!dd_api.setAsPrimary(new_device)) {
          DD_LOG(error) << error_log;
          return false;
        }

        guard_fn = win_utils::primaryGuardFn(dd_api, current_primary_device);
      }

      return true;
    }};

    if (ensure_primary) {
      const auto original_primary_device {cached_primary_device.empty() ? current_primary_device : cached_primary_device};

      if (const auto &new_primary_device {device_to_configure}; !try_change(new_primary_device, "Changing primary display to:\n", "Failed to apply new configuration, because a new primary device could not be set!")) {
        // Error already logged
        return false;
      }

      // Here we preserve the data from persistence (unless there's none) as in the end that is what we want to go back to.
      if (pending_primary_device.empty()) {
        new_state.m_modified.m_original_primary_device = original_primary_device;
      } else {
        new_state.m_modified.m_original_primary_device = pending_primary_device;
        new_state.m_modified.m_interim_primary_device = original_primary_device;
      }
      return true;
    }

    if (might_need_to_restore && !try_change(cached_primary_device, "Changing primary display back to:\n", "Failed to restore original primary device!")) {
      // Error already logged
      return false;
    }

    new_state.m_modified.m_original_primary_device = pending_primary_device;
    return true;
  }

  bool SettingsManager::prepareDisplayModes(const SingleDisplayConfiguration &config, const std::string &device_to_configure, const StringSet &additional_devices_to_configure, DdGuardFn &guard_fn, SingleDisplayConfigState &new_state, bool &system_settings_touched) {
    const auto &cached_state {m_persistence_state->getState()};
    auto cached_display_modes {cached_state ? cached_state->m_modified.m_original_modes : DeviceDisplayModeMap {}};
    const auto pending_display_modes {takeInactive(cached_display_modes, win_utils::flattenTopology(new_state.m_modified.m_topology), new_state.m_initial.m_topology)};
    const bool change_required {config.m_resolution || config.m_refresh_rate};
    const bool might_need_to_restore {!cached_display_modes.empty()};

    DeviceDisplayModeMap current_display_modes;
    if (change_required || might_need_to_restore) {
      current_display_modes = m_dd_api->getCurrentDisplayModes(win_utils::flattenTopology(new_state.m_modified.m_topology));
      if (current_display_modes.empty()) {
        DD_LOG(error) << "Failed to get current display modes!";
        return false;
      }
    }

    // A display can be active without a cached entry, e.g. one cloned while the original displays are away.
    // Its current mode is the one to keep, and the modes of a clone group can only be set together and with one resolution.
    const auto original_display_modes {mergeOriginalModes(new_state.m_modified.m_topology, cached_display_modes, current_display_modes)};

    auto &dd_api {*m_dd_api};
    const auto try_change {[&current_display_modes, &dd_api, &guard_fn, &new_state, &system_settings_touched](const DeviceDisplayModeMap &new_modes, const auto info_preamble, const auto error_log) {
      if (current_display_modes != new_modes) {
        DD_LOG(info) << info_preamble << toJson(new_modes);
        if (!dd_api.setDisplayModes(new_modes)) {
          system_settings_touched = true;
          DD_LOG(error) << error_log;
          return false;
        }

        // It is possible that the display modes will not actually change even though the "current != new" condition is true.
        // This is because of some additional internal checks that determine whether the change is actually needed.
        // Therefore we should check the current display modes after the fact!
        if (current_display_modes != dd_api.getCurrentDisplayModes(win_utils::flattenTopology(new_state.m_modified.m_topology))) {
          system_settings_touched = true;
          guard_fn = win_utils::modeGuardFn(dd_api, current_display_modes);
        }
      }

      return true;
    }};

    if (change_required) {
      const bool configuring_primary_devices {config.m_device_id.empty()};

      if (const auto new_display_modes {win_utils::computeNewDisplayModes(config.m_resolution, config.m_refresh_rate, configuring_primary_devices, device_to_configure, additional_devices_to_configure, original_display_modes)}; !try_change(new_display_modes, "Changing display modes to:\n", "Failed to apply new configuration, because new display modes could not be set!")) {
        // Error already logged
        return false;
      }

      // Here we preserve the data from persistence (unless there's none) as in the end that is what we want to go back to.
      new_state.m_modified.m_original_modes = original_display_modes;
      new_state.m_modified.m_original_modes.insert(pending_display_modes.begin(), pending_display_modes.end());
      return true;
    }

    if (might_need_to_restore && !try_change(original_display_modes, "Changing display modes back to:\n", "Failed to restore original display modes!")) {
      // Error already logged
      return false;
    }

    new_state.m_modified.m_original_modes = pending_display_modes;
    return true;
  }

  [[nodiscard]] bool SettingsManager::prepareHdrStates(const SingleDisplayConfiguration &config, const std::string &device_to_configure, const StringSet &additional_devices_to_configure, DdGuardFn &guard_fn, SingleDisplayConfigState &new_state, bool &system_settings_touched) {
    const auto &cached_state {m_persistence_state->getState()};
    auto cached_hdr_states {cached_state ? cached_state->m_modified.m_original_hdr_states : HdrStateMap {}};
    const auto pending_hdr_states {takeInactive(cached_hdr_states, win_utils::flattenTopology(new_state.m_modified.m_topology), new_state.m_initial.m_topology)};
    const bool change_required {config.m_hdr_state};
    const bool might_need_to_restore {!cached_hdr_states.empty()};

    HdrStateMap current_hdr_states;
    if (change_required || might_need_to_restore) {
      current_hdr_states = m_dd_api->getCurrentHdrStates(win_utils::flattenTopology(new_state.m_modified.m_topology));
      if (current_hdr_states.empty()) {
        DD_LOG(error) << "Failed to get current HDR states!";
        return false;
      }
    }

    // Same as for the display modes, a display without a cached entry keeps its current state.
    auto original_hdr_states {cached_hdr_states};
    original_hdr_states.insert(current_hdr_states.begin(), current_hdr_states.end());

    auto &dd_api {*m_dd_api};
    const auto try_change {[&current_hdr_states, &dd_api, &guard_fn, &system_settings_touched](const HdrStateMap &new_states, const auto info_preamble, const auto error_log) {
      if (current_hdr_states != new_states) {
        system_settings_touched = true;

        DD_LOG(info) << info_preamble << toJson(new_states);
        if (!dd_api.setHdrStates(new_states)) {
          DD_LOG(error) << error_log;
          return false;
        }

        guard_fn = win_utils::hdrStateGuardFn(dd_api, current_hdr_states);
      }

      return true;
    }};

    if (change_required) {
      const bool configuring_primary_devices {config.m_device_id.empty()};

      if (const auto new_hdr_states {win_utils::computeNewHdrStates(config.m_hdr_state, configuring_primary_devices, device_to_configure, additional_devices_to_configure, original_hdr_states)}; !try_change(new_hdr_states, "Changing HDR states to:\n", "Failed to apply new configuration, because new HDR states could not be set!")) {
        // Error already logged
        return false;
      }

      // Here we preserve the data from persistence (unless there's none) as in the end that is what we want to go back to.
      new_state.m_modified.m_original_hdr_states = original_hdr_states;
      new_state.m_modified.m_original_hdr_states.insert(pending_hdr_states.begin(), pending_hdr_states.end());
      return true;
    }

    if (might_need_to_restore && !try_change(original_hdr_states, "Changing HDR states back to:\n", "Failed to restore original HDR states!")) {
      // Error already logged
      return false;
    }

    new_state.m_modified.m_original_hdr_states = pending_hdr_states;
    return true;
  }
}  // namespace display_device
