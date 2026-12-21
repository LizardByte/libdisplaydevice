// system includes
#include <boost/scope/scope_exit.hpp>
#include <boost/scope/unique_fd.hpp>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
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
      if (const auto *enabled {std::getenv("DD_TEST_SCREENSAVER")}; !enabled || std::string_view {enabled} != "1" || !std::getenv("DBUS_SESSION_BUS_ADDRESS")) {
        GTEST_SKIP() << "Run under dbus-run-session with DD_TEST_SCREENSAVER=1 to use an isolated bus";
      }
      sd_bus *bus {};
      ASSERT_GE(sd_bus_open_user(&bus), 0);
      m_service.reset(bus);
      ASSERT_NE(m_power, nullptr);
    }

  private:
    static int handleRequest(sd_bus_message *message, void *data, sd_bus_error *) {
      auto &self {*static_cast<LinuxDisplayPowerTest *>(data)};
      if (self.m_response == Response::Reject) {
        return sd_bus_reply_method_errorf(message, SD_BUS_ERROR_NOT_SUPPORTED, "Unsupported request");
      }
      if (sd_bus_message_is_method_call(message, SERVICE, "SimulateUserActivity") > 0 && sd_bus_message_has_signature(message, "") > 0) {
        ++self.m_requests.wake_count;
        return sd_bus_reply_method_return(message, "");
      }
      if (sd_bus_message_is_method_call(message, SERVICE, "Inhibit") > 0 && sd_bus_message_has_signature(message, "ss") > 0) {
        const char *app {};
        const char *reason {};
        if (sd_bus_message_read(message, "ss", &app, &reason) > 0 && std::string_view {app} == "dev.lizardbyte.libdisplaydevice") {
          self.m_requests.senders.emplace_back(sd_bus_message_get_sender(message));
          self.m_requests.reasons.emplace_back(reason);
          if (self.m_response == Response::Malformed) {
            return sd_bus_reply_method_return(message, "s", "unexpected");
          }
          return sd_bus_reply_method_return(message, "u", static_cast<unsigned>(self.m_requests.senders.size()));
        }
      }
      return 0;
    }

  protected:
    enum class Response {
      Accept,
      Reject,
      Malformed
    };

    struct Requests {
      std::vector<std::string> senders;
      std::vector<std::string> reasons;
      int wake_count {};
    };

    const Requests &requests() const {
      return m_requests;
    }

    display_device::DisplayPowerInterface &power() const {
      return *m_power;
    }

    void destroyManager() {
      m_power.reset();
    }

    void registerService(const Response response = Response::Accept) {
      m_response = response;
      ASSERT_GE(sd_bus_add_object(m_service.get(), nullptr, "/org/freedesktop/ScreenSaver", &handleRequest, this), 0);
      ASSERT_GT(sd_bus_request_name(m_service.get(), SERVICE, 0), 0);
    }

    // Read the recorded requests only after joining the service thread.
    std::jthread serve() const {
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
        const std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)> message {reply, &sd_bus_message_unref};
        int connected {};
        ASSERT_GT(sd_bus_message_read(message.get(), "b", &connected), 0);
        if ((connected != 0) == expected) {
          return;
        }
        std::this_thread::sleep_for(1ms);
      } while (std::chrono::steady_clock::now() < deadline);
      FAIL() << "Unexpected connection state for " << sender;
    }

  private:
    std::unique_ptr<sd_bus, decltype(&sd_bus_close_unref)> m_service {nullptr, &sd_bus_close_unref};
    std::unique_ptr<display_device::DisplayPowerInterface> m_power {display_device::makeDisplayPower()};
    Requests m_requests;
    Response m_response {Response::Accept};
  };
}  // namespace

TEST_F(LinuxDisplayPowerTest, IndependentGuardsOutliveManager) {
  ASSERT_NO_FATAL_FAILURE(registerService());
  std::unique_ptr<display_device::DisplayPowerGuardInterface> first;
  std::unique_ptr<display_device::DisplayPowerGuardInterface> second;
  {
    const auto worker {serve()};
    first = power().keepDisplayAwake("Streaming");
    second = power().keepDisplayAwake("Playback");
  }
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(requests().reasons, (std::vector<std::string> {"Streaming", "Playback"}));
  ASSERT_EQ(requests().senders.size(), 2u);
  ASSERT_NE(requests().senders.front(), requests().senders.back());
  destroyManager();
  expectConnected(requests().senders.front(), true);
  first.reset();
  expectConnected(requests().senders.front(), false);
  expectConnected(requests().senders.back(), true);
  second.reset();
  expectConnected(requests().senders.back(), false);
}

TEST_F(LinuxDisplayPowerTest, AcceptedWake) {
  ASSERT_NO_FATAL_FAILURE(registerService());
  {
    const auto worker {serve()};
    EXPECT_FALSE(power().wakeDisplay("", 0ms));
    EXPECT_FALSE(power().wakeDisplay("", -1ms));
    EXPECT_TRUE(power().wakeDisplay("DP-1", 1s));
  }
  EXPECT_EQ(requests().wake_count, 1);
}

TEST_F(LinuxDisplayPowerTest, ServiceUnavailable) {
  EXPECT_FALSE(power().wakeDisplay("", 1s));
  EXPECT_EQ(power().keepDisplayAwake("Streaming"), nullptr);
}

TEST_F(LinuxDisplayPowerTest, UnsupportedRequests) {
  ASSERT_NO_FATAL_FAILURE(registerService(Response::Reject));
  const auto worker {serve()};
  EXPECT_FALSE(power().wakeDisplay("", 1s));
  EXPECT_EQ(power().keepDisplayAwake("Streaming"), nullptr);
}

TEST_F(LinuxDisplayPowerTest, MalformedReplyDropsConnection) {
  ASSERT_NO_FATAL_FAILURE(registerService(Response::Malformed));
  {
    const auto worker {serve()};
    EXPECT_EQ(power().keepDisplayAwake("Streaming"), nullptr);
  }
  ASSERT_EQ(requests().senders.size(), 1u);
  expectConnected(requests().senders.front(), false);
}

TEST_F(LinuxDisplayPowerTest, UnresponsiveService) {
  ASSERT_NO_FATAL_FAILURE(registerService());
  const auto start {std::chrono::steady_clock::now()};
  EXPECT_FALSE(power().wakeDisplay("", 30ms));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
}

TEST_F(LinuxDisplayPowerTest, UnresponsiveBus) {
  // Let Linux assign a private abstract socket. Queue the connection without answering authentication.
  const boost::scope::unique_fd listener {socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
  ASSERT_GE(listener.get(), 0);
  sockaddr_un address {};
  address.sun_family = AF_UNIX;
  constexpr auto offset {offsetof(sockaddr_un, sun_path)};
  ASSERT_EQ(bind(listener.get(), reinterpret_cast<const sockaddr *>(&address), offset), 0);
  socklen_t length {sizeof(address)};
  ASSERT_EQ(getsockname(listener.get(), reinterpret_cast<sockaddr *>(&address), &length), 0);
  ASSERT_GT(length, offset + 1);
  ASSERT_EQ(listen(listener.get(), 1), 0);

  constexpr auto variable {"DBUS_SESSION_BUS_ADDRESS"};
  const std::string original {std::getenv(variable)};
  const boost::scope::scope_exit restore {[&original] {
    setenv(variable, original.c_str(), 1);
  }};
  const auto endpoint {"unix:abstract=" + std::string(address.sun_path + 1, length - offset - 1)};
  ASSERT_EQ(setenv(variable, endpoint.c_str(), 1), 0);

  const auto start {std::chrono::steady_clock::now()};
  EXPECT_FALSE(power().wakeDisplay("DP-1", 30ms));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
  const boost::scope::unique_fd pending {accept(listener.get(), nullptr, nullptr)};
  EXPECT_GE(pending.get(), 0);
}
