// system includes
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <systemd/sd-bus.h>
#include <thread>
#include <vector>

// local includes
#include "display_device/factory.h"
#include "fixtures/fixtures.h"

namespace {
  using namespace std::chrono_literals;
  constexpr auto SERVICE {"org.freedesktop.ScreenSaver"};

  class LinuxDisplayPowerTest: public BaseTest {
  protected:
    void SetUp() override {
      BaseTest::SetUp();
      const auto *enabled {std::getenv("DD_TEST_SCREENSAVER")};
      if (!enabled || std::string_view {enabled} != "1" || !std::getenv("DBUS_SESSION_BUS_ADDRESS")) {
        GTEST_SKIP() << "Run under dbus-run-session with DD_TEST_SCREENSAVER=1 to use an isolated bus";
      }
      sd_bus *bus {};
      ASSERT_GE(sd_bus_open_user(&bus), 0);
      m_service.reset(bus);
      ASSERT_NE(m_power, nullptr);
    }

    static int handleRequest(sd_bus_message *message, void *data, sd_bus_error *) {
      auto &self {*static_cast<LinuxDisplayPowerTest *>(data)};
      if (self.m_reject) {
        return sd_bus_reply_method_errorf(message, SD_BUS_ERROR_NOT_SUPPORTED, "Unsupported request");
      }
      if (sd_bus_message_is_method_call(message, SERVICE, "SimulateUserActivity") > 0 && sd_bus_message_has_signature(message, "") > 0) {
        ++self.m_wake_count;
        return sd_bus_reply_method_return(message, "");
      }
      if (sd_bus_message_is_method_call(message, SERVICE, "Inhibit") > 0 && sd_bus_message_has_signature(message, "ss") > 0) {
        const char *app {};
        const char *reason {};
        if (sd_bus_message_read(message, "ss", &app, &reason) > 0 && std::string_view {app} == "dev.lizardbyte.libdisplaydevice") {
          self.m_senders.emplace_back(sd_bus_message_get_sender(message));
          self.m_reasons.emplace_back(reason);
          if (self.m_malformed) {
            return sd_bus_reply_method_return(message, "s", "unexpected");
          }
          return sd_bus_reply_method_return(message, "u", static_cast<unsigned>(self.m_senders.size()));
        }
      }
      return 0;
    }

    void registerService() {
      ASSERT_GE(sd_bus_add_object(m_service.get(), nullptr, "/org/freedesktop/ScreenSaver", handleRequest, this), 0);
      ASSERT_GT(sd_bus_request_name(m_service.get(), SERVICE, 0), 0);
    }

    // Read the recorded requests only after joining the service thread.
    std::jthread serve() {
      return std::jthread {[this](const std::stop_token &stop) {
        while (!stop.stop_requested()) {
          const auto result {sd_bus_process(m_service.get(), nullptr)};
          if (result < 0 || (result == 0 && sd_bus_wait(m_service.get(), 10000) < 0)) {
            break;
          }
        }
      }};
    }

    void expectConnected(const std::string &sender, const bool expected) const {
      const auto deadline {std::chrono::steady_clock::now() + 1s};
      do {
        sd_bus_message *reply {};
        ASSERT_GE(sd_bus_call_method(m_service.get(), "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner", nullptr, &reply, "s", sender.c_str()), 0);
        const std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)> message {reply, sd_bus_message_unref};
        int connected {};
        ASSERT_GT(sd_bus_message_read(message.get(), "b", &connected), 0);
        if ((connected != 0) == expected) {
          return;
        }
        std::this_thread::sleep_for(1ms);
      } while (std::chrono::steady_clock::now() < deadline);
      FAIL() << "Unexpected connection state for " << sender;
    }

    std::unique_ptr<sd_bus, decltype(&sd_bus_close_unref)> m_service {nullptr, sd_bus_close_unref};
    std::unique_ptr<display_device::DisplayPowerInterface> m_power {display_device::makeDisplayPower()};
    std::vector<std::string> m_senders;
    std::vector<std::string> m_reasons;
    int m_wake_count {};
    bool m_reject {};
    bool m_malformed {};
  };
}  // namespace

TEST_F(LinuxDisplayPowerTest, IndependentGuardsOutliveManager) {
  ASSERT_NO_FATAL_FAILURE(registerService());
  std::unique_ptr<display_device::DisplayPowerGuardInterface> first;
  std::unique_ptr<display_device::DisplayPowerGuardInterface> second;
  {
    const auto worker {serve()};
    first = m_power->keepDisplayAwake("Streaming");
    second = m_power->keepDisplayAwake("Playback");
  }
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(m_reasons, (std::vector<std::string> {"Streaming", "Playback"}));
  ASSERT_EQ(m_senders.size(), 2u);
  ASSERT_NE(m_senders.front(), m_senders.back());
  m_power.reset();
  expectConnected(m_senders.front(), true);
  first.reset();
  expectConnected(m_senders.front(), false);
  expectConnected(m_senders.back(), true);
  second.reset();
  expectConnected(m_senders.back(), false);
}

TEST_F(LinuxDisplayPowerTest, AcceptedWake) {
  ASSERT_NO_FATAL_FAILURE(registerService());
  {
    const auto worker {serve()};
    EXPECT_FALSE(m_power->wakeDisplay("", 0ms));
    EXPECT_FALSE(m_power->wakeDisplay("", -1ms));
    EXPECT_TRUE(m_power->wakeDisplay("DP-1", 1s));
  }
  EXPECT_EQ(m_wake_count, 1);
}

TEST_F(LinuxDisplayPowerTest, ServiceUnavailable) {
  EXPECT_FALSE(m_power->wakeDisplay("", 1s));
  EXPECT_EQ(m_power->keepDisplayAwake("Streaming"), nullptr);
}

TEST_F(LinuxDisplayPowerTest, UnsupportedRequests) {
  ASSERT_NO_FATAL_FAILURE(registerService());
  m_reject = true;
  const auto worker {serve()};
  EXPECT_FALSE(m_power->wakeDisplay("", 1s));
  EXPECT_EQ(m_power->keepDisplayAwake("Streaming"), nullptr);
}

TEST_F(LinuxDisplayPowerTest, MalformedReplyDropsConnection) {
  ASSERT_NO_FATAL_FAILURE(registerService());
  m_malformed = true;
  {
    const auto worker {serve()};
    EXPECT_EQ(m_power->keepDisplayAwake("Streaming"), nullptr);
  }
  ASSERT_EQ(m_senders.size(), 1u);
  expectConnected(m_senders.front(), false);
}

TEST_F(LinuxDisplayPowerTest, UnresponsiveService) {
  ASSERT_NO_FATAL_FAILURE(registerService());
  const auto start {std::chrono::steady_clock::now()};
  EXPECT_FALSE(m_power->wakeDisplay("", 30ms));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
}
