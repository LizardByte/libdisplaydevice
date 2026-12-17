/**
 * @file src/linux/display_power.cpp
 * @brief Desktop-session display power requests through the freedesktop ScreenSaver service.
 */
// system includes
#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <systemd/sd-bus.h>
#include <utility>

// local includes
#include "display_device/factory.h"

namespace display_device {
  namespace {
    using namespace std::chrono_literals;

    constexpr auto SERVICE {"org.freedesktop.ScreenSaver"};  ///< Session service and interface name.
    constexpr auto PATH {"/org/freedesktop/ScreenSaver"};  ///< Standard idle inhibition object.
    using Bus = std::unique_ptr<sd_bus, decltype(&sd_bus_close_unref)>;  ///< A private connection, never the process default.

    /**
     * @brief Send a bounded ScreenSaver request and check the reply signature.
     * @param bus Private session bus connection.
     * @param method ScreenSaver method to invoke.
     * @param signature Expected reply signature.
     * @param types D-Bus input signature.
     * @param args Method arguments matching the input signature.
     * @return True only when the desktop accepted the request.
     */
    template<class... Args>
    [[nodiscard]] bool request(sd_bus *bus, const char *method, const char *signature, const char *types, Args... args) {
      sd_bus_message *reply {};
      const auto result {sd_bus_call_method(bus, SERVICE, PATH, SERVICE, method, nullptr, &reply, types, args...)};
      const std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)> message {reply, &sd_bus_message_unref};
      return result >= 0 && sd_bus_message_has_signature(message.get(), signature) > 0;
    }

    /**
     * @brief Open an independent user bus connection with a finite method timeout.
     * @param timeout Maximum wait for a reply, clamped to the range of microseconds.
     * @return An owned connection, or an empty handle on failure.
     */
    [[nodiscard]] Bus connectSession(const std::chrono::milliseconds timeout) {
      sd_bus *raw {};
      const auto result {sd_bus_open_user(&raw)};
      Bus bus {raw, &sd_bus_close_unref};
      // Clamp before converting to microseconds to avoid overflowing large timeouts.
      constexpr auto max_timeout {std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::microseconds::max())};
      if (const auto duration {std::chrono::duration_cast<std::chrono::microseconds>(std::min(timeout, max_timeout))}; result < 0 || sd_bus_set_method_call_timeout(bus.get(), duration.count()) < 0) {
        bus.reset();
      }
      return bus;
    }

    /**
     * @brief Own one idle inhibitor for the lifetime of its private connection.
     * @details The idle inhibition specification releases the request on disconnect.
     *          Closing the connection avoids a blocking destructor and prevents a
     *          stale cookie from reaching a replacement service after a restart.
     */
    class Inhibitor final: public DisplayPowerGuardInterface {
    public:
      /**
       * @brief Take ownership of the connection that acquired the inhibitor.
       * @param bus Private connection with one successful Inhibit request.
       */
      explicit Inhibitor(Bus bus):
          m_bus {std::move(bus)} {}

    private:
      Bus m_bus;  ///< Closing this connection releases only this guard's request.
    };

    /**
     * @brief Session-wide power requests for compatible Linux desktops.
     */
    class LinuxDisplayPower final: public DisplayPowerInterface {
    public:
      /**
       * @brief Request activity on desktops supporting the optional wake method.
       * @param timeout Maximum wait for the desktop reply.
       * @return True if accepted. The caller still needs to check the capture target.
       */
      bool wakeDisplay(const std::string &, const std::chrono::milliseconds timeout) override {
        // A zero sd-bus timeout selects its default wait instead of a nonblocking call.
        if (timeout <= 0ms) {
          return false;
        }
        const auto bus {connectSession(timeout)};
        return bus && request(bus.get(), "SimulateUserActivity", "", "");
      }

      /**
       * @brief Prevent the session from becoming idle while the guard exists.
       * @param reason User-visible explanation for inhibiting idle behavior.
       * @return An independent guard, or nullptr if inhibition was unavailable.
       */
      std::unique_ptr<DisplayPowerGuardInterface> keepDisplayAwake(const std::string &reason) override {
        auto bus {connectSession(1s)};
        if (!bus || !request(bus.get(), "Inhibit", "u", "ss", "dev.lizardbyte.libdisplaydevice", reason.c_str())) {
          return nullptr;
        }
        return std::make_unique<Inhibitor>(std::move(bus));
      }
    };
  }  // namespace

  std::unique_ptr<DisplayPowerInterface> makeDisplayPower() {
    return std::make_unique<LinuxDisplayPower>();
  }
}  // namespace display_device
