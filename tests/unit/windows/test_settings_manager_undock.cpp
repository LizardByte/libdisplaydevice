/**
 * @file tests/unit/windows/test_settings_manager_undock.cpp
 * @brief Tests for display recovery across laptop lid and docking changes.
 */
#include "display_device/windows/settings_manager.h"
#include "display_device/windows/settings_utils.h"
#include "fixtures/fixtures.h"
#include "fixtures/mock_audio_context.h"
#include "fixtures/mock_settings_persistence.h"
#include "utils/helpers.h"
#include "utils/mock_win_display_device.h"

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace {
  using namespace display_device;
  using ::testing::_;
  using ::testing::NiceMock;
  using ::testing::Return;

  class UndockRecovery: public BaseTest {
  public:
    ActiveTopology active {{"stream"}};
    EnumeratedDeviceList devices {{.m_device_id = "stream"}};
    SingleDisplayConfigState state {{{{"dock"}}, {"dock"}}, {{{"stream"}}, {}, {}, {}}};
    std::vector<ActiveTopology> writes;
    bool fail_activation {};
    bool lie_about_activation {};
    bool fail_cleanup {};
    bool fail_clear {};
    bool lie_about_cleanup {};
    bool split_clones {};

    struct AudioState {
      bool captured {};
      int releases {};
    };

    struct DatabaseRecoveryOptions {
      bool has_initial_record {true};
      bool fail_dock_switch {};
    };

    struct DisplaySettings {
      DeviceDisplayModeMap modes;
      HdrStateMap hdr_states;
    };

    bool saves_to_database {};
    DatabaseRecoveryOptions db_options;
    AudioState audio_state;
    int clears {};
    std::vector<std::uint8_t> stored_record;
    DisplaySettings current;
    std::shared_ptr<NiceMock<MockWinDisplayDevice>> api = std::make_shared<NiceMock<MockWinDisplayDevice>>();
    std::shared_ptr<NiceMock<MockSettingsPersistence>> persistence = std::make_shared<NiceMock<MockSettingsPersistence>>();
    std::shared_ptr<NiceMock<MockAudioContext>> audio = std::make_shared<NiceMock<MockAudioContext>>();
    std::unique_ptr<SettingsManager> manager;

    /**
     * @brief Simulate topology writes, including unavailable devices and unreliable API results.
     * @param target Requested active display groups.
     * @return Whether the simulated API reports success.
     */
    bool applyTopology(const ActiveTopology &target) {
      writes.push_back(target);
      const auto ids = win_utils::flattenTopology(target);
      if (ids.empty()) {
        ADD_FAILURE() << "Attempted to blank every output";
        return false;
      }
      for (const auto &id : ids) {
        if (std::ranges::none_of(devices, [&id](const auto &d) {
              return d.m_device_id == id;
            })) {
          return false;
        }
      }
      if (fail_activation && ids.contains("panel")) {
        return false;
      }
      if (db_options.fail_dock_switch && ids.contains("dock")) {
        return false;
      }
      if (split_clones && ids.contains("left") && ids.contains("right") && std::ranges::none_of(target, [](const auto &group) {
            return std::ranges::find(group, "left") != group.end() && std::ranges::find(group, "right") != group.end();
          })) {
        return false;  // The adapter cannot drive both members of the clone group from separate sources.
      }
      if (fail_cleanup && !ids.contains("stream")) {
        return false;
      }
      if (!lie_about_activation && !(lie_about_cleanup && !ids.contains("stream"))) {
        active = target;
      }
      return true;
    }

    /** @brief Connect the stateful display and persistence mocks to the manager. */
    void init() {
      ON_CALL(*api, isApiAccessAvailable()).WillByDefault(Return(true));
      ON_CALL(*api, savesToDatabase()).WillByDefault([this] {
        return saves_to_database;
      });
      ON_CALL(*api, enumAvailableDevices()).WillByDefault([this] {
        return devices;
      });
      ON_CALL(*api, getCurrentTopology()).WillByDefault([this] {
        return active;
      });
      ON_CALL(*api, isTopologyValid(_)).WillByDefault([](const auto &t) {
        return !t.empty();
      });
      ON_CALL(*api, isTopologyTheSame(_, _)).WillByDefault([](const auto &a, const auto &b) {
        return win_utils::flattenTopology(a) == win_utils::flattenTopology(b);
      });
      ON_CALL(*api, setTopology(_)).WillByDefault([this](const ActiveTopology &target) {
        return applyTopology(target);
      });
      ON_CALL(*api, getCurrentDisplayModes(_)).WillByDefault([](const StringSet &ids) {
        DeviceDisplayModeMap modes;
        for (const auto &id : ids) {
          modes[id] = DisplayMode {{1280, 720}, {30, 1}};
        }
        return modes;
      });
      ON_CALL(*api, getCurrentHdrStates(_)).WillByDefault([](const StringSet &ids) {
        HdrStateMap states;
        for (const auto &id : ids) {
          states[id] = std::nullopt;
        }
        return states;
      });
      ON_CALL(*audio, capture()).WillByDefault([this] {
        audio_state.captured = true;
        return true;
      });
      ON_CALL(*audio, isCaptured()).WillByDefault([this] {
        return audio_state.captured;
      });
      ON_CALL(*audio, release()).WillByDefault([this] {
        audio_state.captured = false;
        ++audio_state.releases;
      });
      ON_CALL(*persistence, load()).WillByDefault([this]() -> std::optional<std::vector<std::uint8_t>> {
        if (!stored_record.empty()) {
          return stored_record;
        }
        return db_options.has_initial_record ? serializeState(state) : std::nullopt;
      });
      ON_CALL(*persistence, store(_)).WillByDefault([this](const std::vector<std::uint8_t> &data) {
        stored_record = data;
        return true;
      });
      ON_CALL(*persistence, clear()).WillByDefault([this] {
        if (fail_clear) {
          return false;
        }
        stored_record.clear();
        db_options.has_initial_record = false;
        ++clears;
        return true;
      });
      manager = std::make_unique<SettingsManager>(api, audio, std::make_unique<PersistentState>(persistence), WinWorkarounds {});
    }

    /** @brief Make the built-in panel available after opening the lid. */
    void openLid() {
      devices.push_back({.m_device_id = "panel", .m_is_internal = true});
    }

    /** @brief Build an EnsureOnlyDisplay configuration targeting `device_id`. */
    [[nodiscard]] static SingleDisplayConfiguration makeEnsureOnlyConfig(std::string device_id) {
      SingleDisplayConfiguration config;
      config.m_device_id = std::move(device_id);
      config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureOnlyDisplay;
      return config;
    }

    /**
     * @brief Check display modes against the rules Windows has for clone groups.
     * @param modes Display modes about to be set.
     * @return True if every clone group is either left out, or provided as a whole and with a single resolution.
     */
    [[nodiscard]] bool canSetModes(const DeviceDisplayModeMap &modes) const {
      return std::ranges::all_of(active, [&modes](const auto &group) {
        const auto provided {[&modes](const auto &id) {
          return modes.contains(id);
        }};
        if (std::ranges::none_of(group, provided)) {
          return true;
        }
        if (!std::ranges::all_of(group, provided)) {
          return false;
        }
        return std::ranges::all_of(group, [&modes, &group](const auto &id) {
          return modes.at(id).m_resolution == modes.at(group.front()).m_resolution;
        });
      });
    }

    /** @brief Start with the dock away and "other" enabled next to "stream" since the previous session. */
    void initPendingWithUnrelatedOutput() {
      active = {{"stream"}, {"other"}};
      devices = {
        {.m_device_id = "stream", .m_info = EnumeratedDevice::Info {.m_primary = true}},
        {.m_device_id = "other", .m_info = EnumeratedDevice::Info {.m_primary = false}}
      };
      init();
    }

    /**
     * @brief Start with the dock away and "clone" cloned to "stream" after the cached settings of "stream" were saved.
     *
     * The display modes and HDR states are kept between calls. Like Windows, the modes of a clone group are only set together
     * and with a single resolution.
     */
    void initPendingCloneGroup() {
      state.m_modified.m_original_modes = {{"stream", {{2560, 1440}, {60, 1}}}};
      state.m_modified.m_original_hdr_states = {{"stream", HdrState::Disabled}};
      active = {{"stream", "clone"}};
      devices = {
        {.m_device_id = "stream", .m_info = EnumeratedDevice::Info {.m_primary = true}},
        {.m_device_id = "clone", .m_info = EnumeratedDevice::Info {.m_primary = true}}
      };
      // The refresh rate of the previous session is still set on "stream".
      current.modes = {{"stream", {{2560, 1440}, {120, 1}}}, {"clone", {{2560, 1440}, {75, 1}}}};
      current.hdr_states = {{"stream", HdrState::Disabled}, {"clone", HdrState::Disabled}};
      init();

      ON_CALL(*api, getCurrentDisplayModes(_)).WillByDefault([this](const auto &) {
        return current.modes;
      });
      ON_CALL(*api, setDisplayModes(_)).WillByDefault([this](const DeviceDisplayModeMap &new_modes) {
        if (!canSetModes(new_modes)) {
          return false;
        }
        for (const auto &[id, mode] : new_modes) {
          current.modes[id] = mode;
        }
        return true;
      });
      ON_CALL(*api, getCurrentHdrStates(_)).WillByDefault([this](const auto &) {
        return current.hdr_states;
      });
      ON_CALL(*api, setHdrStates(_)).WillByDefault([this](const HdrStateMap &new_states) {
        for (const auto &[id, hdr_state] : new_states) {
          if (hdr_state) {
            current.hdr_states[id] = hdr_state;
          }
        }
        return true;
      });
    }

    /** @brief Start a database-backed stream on a docked closed-lid laptop and recover to the internal panel after undocking. */
    void startClosedLidDockedStreamAndRecoverToPanel(const bool panel_enumerated_while_closed = false) {
      saves_to_database = true;
      db_options.has_initial_record = false;
      active = {{"dock"}};
      devices = {
        {.m_device_id = "dock", .m_info = EnumeratedDevice::Info {.m_primary = true}},
        {.m_device_id = "stream"}
      };
      if (panel_enumerated_while_closed) {
        openLid();
      }
      init();

      ASSERT_EQ(manager->applySettings(makeEnsureOnlyConfig("stream")), SettingsManager::ApplyResult::Ok);
      ASSERT_EQ(active, (ActiveTopology {{"stream"}}));

      // Unplug the dock while the lid is closed and disconnect Moonlight.
      devices = {{.m_device_id = "stream"}};
      if (panel_enumerated_while_closed) {
        openLid();
        fail_activation = true;
      }
      ASSERT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
      ASSERT_EQ(clears, 0);

      // Open the lid: the built-in panel takes over and the virtual display turns off.
      if (panel_enumerated_while_closed) {
        fail_activation = false;
      } else {
        openLid();
      }
      ASSERT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
      ASSERT_EQ(active, (ActiveTopology {{"panel"}}));
      ASSERT_EQ(clears, 0);
    }

    /** @brief Verify that `revertSettings()` leaves `expected_active` untouched and keeps persistence intact. */
    void expectRevertNoOp(const ActiveTopology &expected_active) {
      active = expected_active;
      writes.clear();
      EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
      EXPECT_TRUE(writes.empty());
      EXPECT_EQ(active, expected_active);
      EXPECT_EQ(clears, 0);
    }

    /** @brief Verify that closing the lid on the dock repairs `{dock, stream}` and clears persistence. */
    void expectClosedLidRedockRepairsDock() {
      devices = {{.m_device_id = "stream"}, {.m_device_id = "dock"}};
      active = {{"stream"}};
      EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
      EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
      EXPECT_EQ(clears, 1);
    }

    /** @brief Seed a pending closed-lid dual-dock layout and initialize the manager on `initial_active`. */
    void seedPendingDualDockLayout(const ActiveTopology &initial_active, const bool include_panel) {
      saves_to_database = true;
      state = {};
      state.m_modified.m_pending_database_topologies = {
        PendingDatabaseTopology {{"dock", "second", "stream"}, {{"dock"}, {"second"}}, {"dock"}}
      };
      state.m_modified.m_activated_devices = {"stream"};
      devices = {
        {.m_device_id = "dock", .m_info = EnumeratedDevice::Info {.m_primary = true}},
        {.m_device_id = "second"},
        {.m_device_id = "stream"}
      };
      if (include_panel) {
        devices.push_back({.m_device_id = "panel", .m_info = EnumeratedDevice::Info {.m_primary = false}, .m_is_internal = true});
      }
      active = initial_active;
      init();
    }
  };
}  // namespace

TEST_F(UndockRecovery, ClosedLidRetainsRecoveryUntilPanelAppears) {
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  EXPECT_EQ(clears, 0);
  EXPECT_EQ(active, (ActiveTopology {{"stream"}}));
  openLid();
  writes.clear();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"panel"}}));
  ASSERT_GE(writes.size(), 3u);
  EXPECT_EQ(win_utils::flattenTopology(writes[writes.size() - 2]), (StringSet {"panel", "stream"}));
  EXPECT_EQ(clears, 1);
  writes.clear();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_TRUE(writes.empty());
}

TEST_F(UndockRecovery, RecoverySurvivesControllerRestart) {
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  manager.reset();
  openLid();
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"panel"}}));
}

TEST_F(UndockRecovery, RedockRestoresOriginalOutput) {
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  devices.push_back({.m_device_id = "dock"});
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, PreservesUnrelatedActiveOutput) {
  openLid();
  devices.push_back({.m_device_id = "other"});
  active.push_back({"other"});
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(win_utils::flattenTopology(active), (StringSet {"panel", "other"}));
}

TEST_F(UndockRecovery, RestoresSurvivingOriginalDisplay) {
  state.m_initial.m_topology.push_back({"survivor"});
  devices.push_back({.m_device_id = "survivor"});
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"survivor"}}));
}

TEST_F(UndockRecovery, DoesNotMistakeUnknownOutputForLaptopPanel) {
  devices.push_back({.m_device_id = "unknown"});
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  EXPECT_EQ(clears, 0);
}

TEST_F(UndockRecovery, ActivationFailureDoesNotRemoveStreamingOutput) {
  openLid();
  fail_activation = true;
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  EXPECT_EQ(clears, 0);
  EXPECT_TRUE(win_utils::flattenTopology(active).contains("stream"));
}

TEST_F(UndockRecovery, ActivationRequiresReadback) {
  openLid();
  lie_about_activation = true;
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  EXPECT_EQ(clears, 0);
  for (const auto &target : writes) {
    if (!win_utils::flattenTopology(target).contains("dock")) {
      EXPECT_TRUE(win_utils::flattenTopology(target).contains("stream"));
    }
  }
}

TEST_F(UndockRecovery, CleanupFailureRetainsPersistence) {
  openLid();
  fail_cleanup = true;
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  EXPECT_EQ(clears, 0);
  EXPECT_TRUE(win_utils::flattenTopology(active).contains("panel"));
}

TEST_F(UndockRecovery, FailedPersistenceCanRetry) {
  openLid();
  fail_clear = true;
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::PersistenceSaveFailed);
  EXPECT_EQ(clears, 0);
  fail_clear = false;
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"panel"}}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, CleanupRequiresReadback) {
  openLid();
  lie_about_cleanup = true;
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  EXPECT_EQ(clears, 0);
  EXPECT_TRUE(win_utils::flattenTopology(active).contains("stream"));
}

TEST_F(UndockRecovery, UnpluggedDisplayInModifiedTopologyDoesNotBlockRecovery) {
  const DisplayMode dock_mode {{3840, 2160}, {60, 1}};
  const DisplayMode stream_mode {{1920, 1080}, {60, 1}};
  state.m_modified = {{{"dock"}, {"stream"}}, {{"dock", dock_mode}, {"stream", stream_mode}}, {{"dock", HdrState::Enabled}, {"stream", HdrState::Disabled}}, "dock"};
  std::vector<DeviceDisplayModeMap> mode_writes;
  std::vector<HdrStateMap> hdr_writes;
  init();
  ON_CALL(*api, setDisplayModes(_)).WillByDefault([&mode_writes](const DeviceDisplayModeMap &modes) {
    mode_writes.push_back(modes);
    return true;
  });
  ON_CALL(*api, setHdrStates(_)).WillByDefault([&hdr_writes](const HdrStateMap &states) {
    hdr_writes.push_back(states);
    return true;
  });
  EXPECT_CALL(*api, setAsPrimary(_)).Times(0);

  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  EXPECT_EQ(clears, 0);
  EXPECT_EQ(active, (ActiveTopology {{"stream"}}));
  ASSERT_FALSE(mode_writes.empty());
  EXPECT_EQ(mode_writes.front(), (DeviceDisplayModeMap {{"stream", stream_mode}}));
  ASSERT_FALSE(hdr_writes.empty());
  EXPECT_EQ(hdr_writes.front(), (HdrStateMap {{"stream", HdrState::Disabled}}));

  openLid();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"panel"}}));
  EXPECT_EQ(clears, 0);  // The dock display still has settings to restore.

  // Redocking restores what the unplugged display had before the stream.
  devices.push_back({.m_device_id = "dock"});
  mode_writes.clear();
  hdr_writes.clear();
  ::testing::Mock::VerifyAndClearExpectations(api.get());
  EXPECT_CALL(*api, setAsPrimary("dock")).WillOnce(Return(true));
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  ASSERT_FALSE(mode_writes.empty());
  EXPECT_EQ(mode_writes.front(), (DeviceDisplayModeMap {{"dock", dock_mode}}));
  ASSERT_FALSE(hdr_writes.empty());
  EXPECT_EQ(hdr_writes.front(), (HdrStateMap {{"dock", HdrState::Enabled}}));
  EXPECT_EQ(win_utils::flattenTopology(active), (StringSet {"dock", "panel"}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, DoesNotRetainSettingsOfStreamOnlyDisplay) {
  const DisplayMode stream_mode {{1920, 1080}, {60, 1}};
  state.m_modified = {{{"stream"}}, {{"stream", stream_mode}}, {}, {}};
  openLid();
  init();
  ON_CALL(*api, setDisplayModes(_)).WillByDefault(Return(true));
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"panel"}}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, PendingSettingsSurviveApplyWhileStillUndocked) {
  const DisplayMode dock_mode {{3840, 2160}, {60, 1}};
  state.m_initial = {{{"dock"}, {"panel"}}, {"dock"}};  // As retained after a recovery to the panel.
  state.m_modified = {{{"dock"}}, {{"dock", dock_mode}}, {{"dock", HdrState::Enabled}}, "dock"};
  active = {{"panel"}};
  devices = {{.m_device_id = "panel", .m_info = EnumeratedDevice::Info {.m_primary = true}, .m_is_internal = true}};
  std::vector<DeviceDisplayModeMap> mode_writes;
  init();
  ON_CALL(*api, setDisplayModes(_)).WillByDefault([&mode_writes](const DeviceDisplayModeMap &modes) {
    mode_writes.push_back(modes);
    return true;
  });
  ON_CALL(*api, setHdrStates(_)).WillByDefault(Return(true));
  ON_CALL(*api, setAsPrimary(_)).WillByDefault(Return(true));
  ON_CALL(*api, isPrimary("panel")).WillByDefault(Return(true));
  ON_CALL(*api, getCurrentDisplayModes(_)).WillByDefault(Return(DeviceDisplayModeMap {{"panel", {{1920, 1080}, {60, 1}}}}));
  ON_CALL(*api, getCurrentHdrStates(_)).WillByDefault(Return(HdrStateMap {{"panel", HdrState::Disabled}}));

  SingleDisplayConfiguration config;
  config.m_device_id = "panel";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::VerifyOnly;
  EXPECT_CALL(*api, setAsPrimary("dock")).Times(0);
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);
  EXPECT_TRUE(mode_writes.empty());

  // The dock returns and gets its own settings back.
  devices.push_back({.m_device_id = "dock"});
  ::testing::Mock::VerifyAndClearExpectations(api.get());
  EXPECT_CALL(*api, setAsPrimary("dock")).WillOnce(Return(true));
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  ASSERT_FALSE(mode_writes.empty());
  EXPECT_EQ(mode_writes.front(), (DeviceDisplayModeMap {{"dock", dock_mode}}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, EnsurePrimaryWhileOriginalPrimaryIsAway) {
  // The dock was primary. After it left, "A" took over and the dock's primary status is pending.
  state.m_initial = {{{"dock"}, {"A"}, {"B"}}, {"dock"}};
  state.m_modified = {{{"dock"}}, {}, {}, "dock"};
  active = {{"A"}, {"B"}};
  devices = {
    {.m_device_id = "A", .m_info = EnumeratedDevice::Info {.m_primary = true}},
    {.m_device_id = "B", .m_info = EnumeratedDevice::Info {}},
  };
  std::string primary {"A"};
  init();
  ON_CALL(*api, isPrimary(_)).WillByDefault([&primary](std::string_view id) {
    return id == primary;
  });
  ON_CALL(*api, setAsPrimary(_)).WillByDefault([&primary](std::string_view id) {
    primary = std::string {id};
    return true;
  });

  SingleDisplayConfiguration config;
  config.m_device_id = "B";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsurePrimary;
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(primary, "B");

  // Reverting while the dock is still away brings back the display that was primary before the session.
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(primary, "A");
  EXPECT_EQ(clears, 0);

  // The dock's own primary status is still pending and is restored once it returns.
  devices.push_back({.m_device_id = "dock"});
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(primary, "dock");
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, StagingKeepsCloneGroupWithActiveMember) {
  state.m_initial.m_topology.push_back({"left", "right"});
  devices.push_back({.m_device_id = "left"});
  devices.push_back({.m_device_id = "right"});
  active = {{"left"}, {"stream"}};
  split_clones = true;
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"left", "right"}}));
  ASSERT_GE(writes.size(), 3u);
  EXPECT_EQ(writes[writes.size() - 2], (ActiveTopology {{"left", "right"}, {"stream"}}));
}

TEST_F(UndockRecovery, StagingKeepsSurvivingCloneGroup) {
  state.m_initial.m_topology.push_back({"left", "right"});
  devices.push_back({.m_device_id = "left"});
  devices.push_back({.m_device_id = "right"});
  split_clones = true;
  init();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"left", "right"}}));
  ASSERT_GE(writes.size(), 3u);
  EXPECT_EQ(writes[writes.size() - 2], (ActiveTopology {{"stream"}, {"left", "right"}}));
}

TEST_F(UndockRecovery, DatabaseBackedTopologyStaysPendingUntilClosedLidRedock) {
  saves_to_database = true;
  openLid();
  init();

  // Legacy/unapplied record without explicit hardware-set snapshot synthesizes {dock, stream}.
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"panel"}}));
  EXPECT_EQ(clears, 0);
  EXPECT_FALSE(stored_record.empty());

  // Close the lid and redock: Windows loads the saved streaming topology from its database until revert runs.
  devices = {{.m_device_id = "stream"}, {.m_device_id = "dock"}};
  active = {{"stream"}};
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(clears, 1);
  EXPECT_TRUE(stored_record.empty());
}

TEST_F(UndockRecovery, DatabaseBackedOpenLidRedockLeavesLayoutUntouchedUntilLidCloses) {
  startClosedLidDockedStreamAndRecoverToPanel(false);

  // Reconnect the dock with the lid open: Windows restores its untouched open-lid docked layout (external-only).
  devices.push_back({.m_device_id = "dock", .m_info = EnumeratedDevice::Info {.m_primary = true}});
  expectRevertNoOp({{"dock"}});

  // Later closing the lid switches to Windows' lid-closed database key {dock, stream}, which still holds the stream layout.
  expectClosedLidRedockRepairsDock();
}

TEST_F(UndockRecovery, DatabaseBackedSameHardwareSetOpenLidRedockRestoresExactOriginalLayout) {
  // Laptop firmware that keeps the internal panel enumerated while the lid is closed shares {dock, panel, stream}.
  startClosedLidDockedStreamAndRecoverToPanel(true);

  // Reconnecting the dock matches {dock, panel, stream} immediately and restores exact [[dock]] without forcing Extended mode.
  devices.push_back({.m_device_id = "dock"});
  active = {{"stream"}};
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, DatabaseBackedUnexpectedStreamDisplayOnOpenLidRedockIsDeactivated) {
  startClosedLidDockedStreamAndRecoverToPanel(false);

  // Even on a different hardware set {dock, panel, stream}, if Windows unexpectedly activates the stream display, deactivate it.
  devices.push_back({.m_device_id = "dock"});
  active = {{"stream"}};
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(clears, 0);

  // Closing the lid still repairs {dock, stream} and clears persistence.
  expectClosedLidRedockRepairsDock();
}

TEST_F(UndockRecovery, DatabaseBackedFreshStreamWhileOpenLidDockedUsesLiveLayoutAndPreservesClosedLidPending) {
  startClosedLidDockedStreamAndRecoverToPanel(false);

  // Open-lid redock restores the user's open-lid Extended layout; revert leaves it untouched.
  devices = {
    {.m_device_id = "stream"},
    {.m_device_id = "panel", .m_info = EnumeratedDevice::Info {.m_primary = false}, .m_is_internal = true},
    {.m_device_id = "dock", .m_info = EnumeratedDevice::Info {.m_primary = true}}
  };
  active = {{"dock"}, {"panel"}};
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(clears, 0);

  // Start and stop a fresh stream while open-lid docked: must revert to live [[dock], [panel]], not stale [[panel]].
  EXPECT_EQ(manager->applySettings(makeEnsureOnlyConfig("stream")), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"stream"}}));
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(win_utils::flattenTopology(active), (StringSet {"dock", "panel"}));
  EXPECT_EQ(clears, 0);

  // Starting and cleanly reverting a stream on the dock monitor must not mark "dock" as a stream-only output.
  devices = {
    {.m_device_id = "stream"},
    {.m_device_id = "panel", .m_info = EnumeratedDevice::Info {.m_primary = true}, .m_is_internal = true},
    {.m_device_id = "dock"}
  };
  active = {{"panel"}};
  EXPECT_EQ(manager->applySettings(makeEnsureOnlyConfig("dock")), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"panel"}}));
  EXPECT_EQ(clears, 0);

  expectRevertNoOp({{"dock"}});

  // Closing the lid later still repairs the lid-closed {dock, stream} database entry.
  expectClosedLidRedockRepairsDock();
}

TEST_F(UndockRecovery, DatabaseBackedStreamStartingBeforeClosedLidRevertRestoresOriginalLayout) {
  startClosedLidDockedStreamAndRecoverToPanel(false);

  // Lid closes and Windows loads the poisoned stream layout before the background revert timer runs.
  devices = {
    {.m_device_id = "stream", .m_info = EnumeratedDevice::Info {.m_primary = true}},
    {.m_device_id = "dock"}
  };
  active = {{"stream"}};
  writes.clear();
  EXPECT_EQ(manager->applySettings(makeEnsureOnlyConfig("stream")), SettingsManager::ApplyResult::Ok);
  EXPECT_TRUE(writes.empty());

  // Ending that stream restores the original [[dock]] layout instead of keeping [[stream]].
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, DatabaseBackedManualLayoutAndSwitchBackToInitialClearsPendingEntry) {
  startClosedLidDockedStreamAndRecoverToPanel(false);

  // User closes the lid on the dock and manually switches back to [[dock]] before starting a stream.
  devices = {
    {.m_device_id = "stream"},
    {.m_device_id = "dock", .m_info = EnumeratedDevice::Info {.m_primary = true}}
  };
  active = {{"dock"}};
  EXPECT_EQ(manager->applySettings(makeEnsureOnlyConfig("stream")), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"stream"}}));

  // Switching back to the initial display within the same session clears the pending {dock, stream} database entry.
  EXPECT_EQ(manager->applySettings(makeEnsureOnlyConfig("dock")), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));

  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, DatabaseBackedMultipleHardwareSetsClearIndependently) {
  startClosedLidDockedStreamAndRecoverToPanel(false);

  // Start a second stream with a portable monitor attached, then unplug the portable monitor before disconnecting.
  devices = {
    {.m_device_id = "stream"},
    {.m_device_id = "panel", .m_info = EnumeratedDevice::Info {.m_primary = true}, .m_is_internal = true},
    {.m_device_id = "portable", .m_info = EnumeratedDevice::Info {.m_primary = false}}
  };
  active = {{"panel"}, {"portable"}};
  EXPECT_EQ(manager->applySettings(makeEnsureOnlyConfig("stream")), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"stream"}}));

  // Unplug portable monitor, disconnect -> recovers to [[panel]] with both {dock, stream} and {panel, portable, stream} pending.
  devices = {
    {.m_device_id = "stream"},
    {.m_device_id = "panel", .m_is_internal = true}
  };
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"panel"}}));
  EXPECT_EQ(clears, 0);

  // Reconnecting the portable monitor repairs only {panel, portable, stream} and keeps {dock, stream} pending.
  devices.push_back({.m_device_id = "portable"});
  active = {{"stream"}};
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(win_utils::flattenTopology(active), (StringSet {"panel", "portable"}));
  EXPECT_EQ(clears, 0);

  // Closing the lid on the dock repairs {dock, stream} and clears persistence.
  expectClosedLidRedockRepairsDock();
}

TEST_F(UndockRecovery, DatabaseBackedDeferredRecoveryHandlesErrorsAndFallbacks) {
  saves_to_database = true;
  state = SingleDisplayConfigState {};
  state.m_modified.m_pending_database_topologies = {
    PendingDatabaseTopology {{"dock", "stream"}, {{"dock"}}, {}}
  };
  state.m_modified.m_activated_devices = {"stream"};
  active = {{"stream"}};
  devices = {};
  init();

  // Empty device enumeration fails without clearing persistence.
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  EXPECT_EQ(clears, 0);

  // Defensive fallback fails when neither original displays nor an internal panel are available.
  devices = {{.m_device_id = "stream"}};
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  EXPECT_EQ(clears, 0);

  // Defensive fallback uses the internal panel when original displays are still absent.
  openLid();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"panel"}}));
  EXPECT_EQ(clears, 0);

  // Exact match fails cleanly when setTopology fails, and again when clearing persistence fails.
  devices = {{.m_device_id = "stream"}, {.m_device_id = "dock"}};
  active = {{"stream"}};
  db_options.fail_dock_switch = true;
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  db_options.fail_dock_switch = false;

  fail_clear = true;
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::PersistenceSaveFailed);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(clears, 0);

  fail_clear = false;
  audio_state.captured = true;
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(clears, 1);
  EXPECT_EQ(audio_state.releases, 1);
}

TEST_F(UndockRecovery, DatabaseBackedDeferredRecoveryRejectsInvalidPendingTopologyAndUsesPrimaryFallbackOnApply) {
  saves_to_database = true;
  state = SingleDisplayConfigState {};
  state.m_modified.m_pending_database_topologies = {
    PendingDatabaseTopology {{"dock", "stream"}, {}, {}}
  };
  state.m_modified.m_activated_devices = {"stream"};
  devices = {{.m_device_id = "stream"}, {.m_device_id = "dock"}};
  active = {{"stream"}};
  init();

  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::TopologyIsInvalid);

  // With valid topology and empty primary_devices, applySettings falls back to the first topology group as primary.
  state.m_modified.m_pending_database_topologies = {
    PendingDatabaseTopology {{"dock", "stream"}, {{"dock"}}, {}}
  };
  stored_record.clear();
  devices = {
    {.m_device_id = "stream", .m_info = EnumeratedDevice::Info {.m_primary = true}},
    {.m_device_id = "dock"}
  };
  init();
  EXPECT_EQ(manager->applySettings(makeEnsureOnlyConfig("stream")), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, DatabaseBackedLidClosesDuringAnotherStreamPreservesClosedLidLayout) {
  const ActiveTopology closed_lid_layout {{"dock"}, {"second"}};
  const ActiveTopology open_lid_layout {{"dock"}, {"panel"}};
  seedPendingDualDockLayout(open_lid_layout, true);

  ASSERT_EQ(manager->applySettings(makeEnsureOnlyConfig("stream")), SettingsManager::ApplyResult::Ok);
  ASSERT_EQ(active, (ActiveTopology {{"stream"}}));

  // Closing the lid during the open-lid stream returns Windows to the closed-lid hardware set,
  // so disconnect restores the saved closed-lid layout immediately while keeping the open-lid entry pending.
  devices.pop_back();
  ASSERT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, closed_lid_layout);
  EXPECT_EQ(clears, 0);

  // Reopening the lid restores the open-lid layout and clears persistence.
  openLid();
  active = {{"stream"}};
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, open_lid_layout);
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, DatabaseBackedDifferentManualLayoutPreservesPendingEntryAcrossApplyAndRevert) {
  const ActiveTopology saved_dual_layout {{"dock"}, {"second"}};
  seedPendingDualDockLayout({{"dock"}}, false);

  // Starting from a different single-display layout and switching back or reverting must preserve
  // the pending dual-display entry and restore it on disconnect.
  ASSERT_EQ(manager->applySettings(makeEnsureOnlyConfig("stream")), SettingsManager::ApplyResult::Ok);
  ASSERT_EQ(manager->applySettings(makeEnsureOnlyConfig("dock")), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, saved_dual_layout);
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, StreamCanBeConfiguredWhileRecoveryIsPending) {
  // Neither the original display nor a panel is available, e.g. a desktop with its monitors behind a KVM switch.
  const DeviceDisplayModeMap idle_modes {{"stream", {{2560, 1440}, {60, 1}}}};
  const DeviceDisplayModeMap stream_modes {{"stream", {{1920, 1080}, {60, 1}}}};
  auto modes {idle_modes};
  devices = {{.m_device_id = "stream", .m_info = EnumeratedDevice::Info {.m_primary = true}}};
  init();
  ON_CALL(*api, getCurrentDisplayModes(_)).WillByDefault([&modes](const auto &) {
    return modes;
  });
  ON_CALL(*api, setDisplayModes(_)).WillByDefault([&modes](const DeviceDisplayModeMap &new_modes) {
    modes = new_modes;
    return true;
  });

  SingleDisplayConfiguration config;
  config.m_device_id = "stream";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureOnlyDisplay;
  config.m_resolution = Resolution {1920, 1080};
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(modes, stream_modes);
  EXPECT_EQ(active, (ActiveTopology {{"stream"}}));

  // The stream ends with the dock still away. Its mode is restored and the recovery stays pending.
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::SwitchingTopologyFailed);
  EXPECT_EQ(modes, idle_modes);
  EXPECT_EQ(clears, 0);

  // The dock returns and the original layout comes back.
  devices.push_back({.m_device_id = "dock"});
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, TopologyIsNotSwitchedWhileRecoveryIsPending) {
  // The saved initial state still describes the absent layout, so a split clone group could not be put back together.
  active = {{"stream", "clone"}};
  devices = {
    {.m_device_id = "stream", .m_info = EnumeratedDevice::Info {.m_primary = true}},
    {.m_device_id = "clone", .m_info = EnumeratedDevice::Info {.m_primary = true}},
    {.m_device_id = "inactive"}
  };
  init();

  SingleDisplayConfiguration config;
  config.m_device_id = "stream";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureOnlyDisplay;
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::DevicePrepFailed);
  EXPECT_EQ(active, (ActiveTopology {{"stream", "clone"}}));
  EXPECT_EQ(clears, 0);
}

TEST_F(UndockRecovery, ClonedDisplayIsConfiguredWhileRecoveryIsPending) {
  initPendingCloneGroup();

  SingleDisplayConfiguration config;
  config.m_device_id = "clone";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureActive;
  config.m_resolution = Resolution {1920, 1080};
  config.m_hdr_state = HdrState::Enabled;
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(current.modes, (DeviceDisplayModeMap {{"stream", {{1920, 1080}, {60, 1}}}, {"clone", {{1920, 1080}, {75, 1}}}}));
  EXPECT_EQ(current.hdr_states, (HdrStateMap {{"stream", HdrState::Disabled}, {"clone", HdrState::Enabled}}));

  // The cached settings of "stream" are kept, and the current ones of "clone" are added for the revert.
  const auto saved {PersistentState {persistence}.getState()};
  ASSERT_TRUE(saved);
  EXPECT_EQ(saved->m_modified.m_original_modes, (DeviceDisplayModeMap {{"stream", {{2560, 1440}, {60, 1}}}, {"clone", {{2560, 1440}, {75, 1}}}}));
  EXPECT_EQ(saved->m_modified.m_original_hdr_states, (HdrStateMap {{"stream", HdrState::Disabled}, {"clone", HdrState::Disabled}}));
}

TEST_F(UndockRecovery, ClonedDisplayKeepsItsModeWhenCachedModesAreRestored) {
  initPendingCloneGroup();

  SingleDisplayConfiguration config;
  config.m_device_id = "clone";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureActive;
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(current.modes, (DeviceDisplayModeMap {{"stream", {{2560, 1440}, {60, 1}}}, {"clone", {{2560, 1440}, {75, 1}}}}));
  EXPECT_EQ(current.hdr_states, (HdrStateMap {{"stream", HdrState::Disabled}, {"clone", HdrState::Disabled}}));
}

TEST_F(UndockRecovery, ClonedDisplayIsSavedWithTheResolutionOfItsGroup) {
  initPendingCloneGroup();
  // Both displays were set to another resolution after the settings of "stream" were saved.
  current.modes = {{"stream", {{1920, 1080}, {120, 1}}}, {"clone", {{1920, 1080}, {75, 1}}}};
  const DeviceDisplayModeMap original_modes {{"stream", {{2560, 1440}, {60, 1}}}, {"clone", {{2560, 1440}, {75, 1}}}};

  SingleDisplayConfiguration config;
  config.m_device_id = "clone";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureActive;
  config.m_resolution = Resolution {1280, 720};
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(current.modes, (DeviceDisplayModeMap {{"stream", {{1280, 720}, {60, 1}}}, {"clone", {{1280, 720}, {75, 1}}}}));

  // A clone group has one resolution, so "clone" is saved with the cached one of "stream" and its own refresh rate.
  const auto saved {PersistentState {persistence}.getState()};
  ASSERT_TRUE(saved);
  EXPECT_EQ(saved->m_modified.m_original_modes, original_modes);

  // The dock returns. The saved modes can be set, so the revert gets as far as the original layout.
  devices.push_back({.m_device_id = "dock"});
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(current.modes, original_modes);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, ClonedDisplayFollowsItsGroupWhenCachedModesAreRestored) {
  initPendingCloneGroup();
  current.modes = {{"stream", {{1920, 1080}, {120, 1}}}, {"clone", {{1920, 1080}, {75, 1}}}};

  SingleDisplayConfiguration config;
  config.m_device_id = "clone";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureActive;
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(current.modes, (DeviceDisplayModeMap {{"stream", {{2560, 1440}, {60, 1}}}, {"clone", {{2560, 1440}, {75, 1}}}}));
}

TEST_F(UndockRecovery, PendingApplyPreservesUnrelatedActiveOutput) {
  initPendingWithUnrelatedOutput();

  SingleDisplayConfiguration config;
  config.m_device_id = "stream";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureActive;
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);

  // The lid opens. Only "stream" is taken for a display of the session.
  openLid();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(win_utils::flattenTopology(active), (StringSet {"panel", "other"}));
}

TEST_F(UndockRecovery, UnrelatedActiveOutputIsRememberedAcrossSessions) {
  initPendingWithUnrelatedOutput();
  ON_CALL(*api, setDisplayModes(_)).WillByDefault(Return(true));

  // The second session finds "other" in the modified topology of the first one.
  SingleDisplayConfiguration config;
  config.m_device_id = "stream";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureActive;
  config.m_resolution = Resolution {1920, 1080};
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);
  const auto saved {PersistentState {persistence}.getState()};
  ASSERT_TRUE(saved);
  EXPECT_EQ(win_utils::flattenTopology(saved->m_modified.m_topology), (StringSet {"stream", "other"}));
  EXPECT_EQ(saved->m_modified.m_adopted_devices, (StringSet {"other"}));

  // The lid opens. The modes are reverted first, and "other" is still known not to belong to the session.
  openLid();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(win_utils::flattenTopology(active), (StringSet {"panel", "other"}));
}

TEST_F(UndockRecovery, SettingsOfDisplayTurnedOffWhileRecoveryIsPendingAreDropped) {
  // The previous session saved the settings of "other". It was turned off since then, with no revert in between.
  const DisplayMode current_mode {{1280, 720}, {30, 1}};
  state.m_modified = {{{"stream"}, {"other"}}, {{"stream", current_mode}, {"other", current_mode}}, {{"other", HdrState::Disabled}}, "other"};
  state.m_modified.m_adopted_devices = {"other"};
  initPendingWithUnrelatedOutput();
  active = {{"stream"}};

  SingleDisplayConfiguration config;
  config.m_device_id = "stream";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureActive;
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);

  // "other" is not an original display, so no revert would turn it on again to restore its settings.
  const auto saved {PersistentState {persistence}.getState()};
  ASSERT_TRUE(saved);
  EXPECT_FALSE(saved->m_modified.hasModifications());

  // The dock returns. Nothing is left that would need the inactive display.
  devices.push_back({.m_device_id = "dock"});
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(active, (ActiveTopology {{"dock"}}));
  EXPECT_EQ(clears, 1);
}

TEST_F(UndockRecovery, StreamDisplayStaysStreamOnlyAfterSessionWithoutIt) {
  // The stream display is still attached, but it is turned off and another display was enabled in its place.
  active = {{"other"}};
  devices = {{.m_device_id = "stream"}, {.m_device_id = "other", .m_info = EnumeratedDevice::Info {.m_primary = true}}};
  init();

  SingleDisplayConfiguration config;
  config.m_device_id = "other";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::VerifyOnly;
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);
  auto saved {PersistentState {persistence}.getState()};
  ASSERT_TRUE(saved);
  EXPECT_EQ(saved->m_modified.m_activated_devices, (StringSet {"stream"}));
  EXPECT_EQ(saved->m_modified.m_adopted_devices, (StringSet {"other"}));

  // The stream display is on again for the next session.
  active = {{"stream"}, {"other"}};
  devices.front().m_info = EnumeratedDevice::Info {.m_primary = false};
  config.m_device_id = "stream";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureActive;
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::Ok);
  saved = PersistentState {persistence}.getState();
  ASSERT_TRUE(saved);
  EXPECT_EQ(saved->m_modified.m_activated_devices, (StringSet {"stream"}));
  EXPECT_EQ(saved->m_modified.m_adopted_devices, (StringSet {"other"}));

  // The lid opens. Only "stream" is taken for a display of the session.
  openLid();
  EXPECT_EQ(manager->revertSettings(), SettingsManager::RevertResult::Ok);
  EXPECT_EQ(win_utils::flattenTopology(active), (StringSet {"panel", "other"}));
}

TEST_F(UndockRecovery, EmptyInitialTopologyIsNotTakenForAbsentDisplays) {
  // E.g. a damaged state file. There are no original displays to wait for.
  state.m_initial = {};
  devices = {{.m_device_id = "stream", .m_info = EnumeratedDevice::Info {.m_primary = true}}};
  init();

  SingleDisplayConfiguration config;
  config.m_device_id = "stream";
  config.m_device_prep = SingleDisplayConfiguration::DevicePreparation::EnsureActive;
  EXPECT_EQ(manager->applySettings(config), SettingsManager::ApplyResult::DevicePrepFailed);
  EXPECT_TRUE(stored_record.empty());
}
