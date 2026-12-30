#pragma once

// Public lifecycle facade for the Cap LoRa-1262 device.
//
// Hardware access is deferred until setup()/initialize() so constructing a
// view or test object cannot toggle the hat power rail.

#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

#include "lora/lora_radio_settings.hpp"
#include "lora/lora_duty_cycle.hpp"
#include "pw_result/result.h"
#include "pw_status/status.h"

#include "RadioLib.h"
#include "pw_spi_linux/spi.h"
#include "pw_digital_io/polarity.h"
#include "pw_digital_io_linux/digital_io.h"
#if defined(CAP_LORA_USE_RADIOLIB_PIHAL) && CAP_LORA_USE_RADIOLIB_PIHAL && \
    __has_include("hal/RPi/PiHal.h") && __has_include(<lgpio.h>)
#include "hal/RPi/PiHal.h"
#endif

class Module;
class SX1262;
class MyRadioHal;

namespace cp0_lora_backend {
void gpio_release_all();
}
namespace cp0_lora_hat_power_controller {
void shutdown();
}
namespace cp0_lora_pi4io_controller {
void shutdown();
}

// Board profiles for the Cap LoRa-1262 backend.
//
// CardputerZero wires the Cap on gpiochip0 (RST/BUSY/IRQ = 26/22/23), exposes
// /dev/spidev0.x and the PI4IO expander on /dev/i2c-1. CardputerQ routes the
// same signals through the M5IO-HUB: HAT_EN is the ext_5v_out LED, the Cap
// sits on /dev/spidev2.0 (a bridged virtual controller) and RST/IRQ/BUSY are
// gpiochip2 lines 0/1/2. Keeping the mapping as constexpr policy makes the
// choice unit-testable without touching /dev.
namespace cp0_lora_board_profile {

// Devicetree `compatible` property exposed by the kernel for the running
// board; the first entry identifies the product. These are the same strings
// the CardputerQ launcher uses (board_info_model.cpp): CardputerZero's first
// compatible is "raspberrypi,0-compute-module", CardputerQ's is
// "arduino,imola". CAP_LORA_BOARD_COMPATIBLE overrides the file for tests.
inline constexpr char kCompatiblePath[]          = "/sys/firmware/devicetree/base/compatible";
inline constexpr char kCompatibleEnv[]           = "CAP_LORA_BOARD_COMPATIBLE";
inline constexpr char kCardputerZeroCompatible[] = "raspberrypi,0-compute-module";
inline constexpr char kCardputerQCompatible[]    = "arduino,imola";

enum class Board {
    UNKNOWN,
    CARDPUTER_ZERO,
    CARDPUTER_Q,
};

struct Profile {
    Board board           = Board::CARDPUTER_ZERO;
    const char* gpio_chip = "/dev/gpiochip0";
    // When non-null the SPI probe uses only this device instead of the
    // CardputerZero candidate list.
    const char* spi_device = nullptr;
    int rst_offset         = 26;
    int busy_offset        = 22;
    int irq_offset         = 23;
    // The M5IO-HUB SPI bridge answers 0xAA in the SX1262 status byte slot.
    bool m5io_spi_bridge = false;
    // CardputerZero needs the PI4IO expander on I2C; CardputerQ does not.
    bool uses_pi4io_i2c = true;
    int max_tx_power_dbm = 22;
};

constexpr Profile profile_for(Board board)
{
    if (board == Board::CARDPUTER_Q) {
        Profile profile;
        profile.board           = Board::CARDPUTER_Q;
        profile.gpio_chip       = "/dev/gpiochip2";
        profile.spi_device      = "/dev/spidev2.0";
        profile.rst_offset      = 0;
        profile.busy_offset     = 2;
        profile.irq_offset      = 1;
        profile.m5io_spi_bridge = true;
        profile.uses_pi4io_i2c  = false;
        // The Cap self-reports SX1261 V2D 2D02 (SX1261 PA is rated to 15 dBm);
        // 14 dBm is the value proven against Unit C6L on this module.
        profile.max_tx_power_dbm = 14;
        return profile;
    }
    return Profile{};
}

// The kernel exposes `compatible` as a NUL-separated list. Split it the same
// way the launcher does (NUL/newline/CR), sanitize control characters and trim
// whitespace, and return the first non-empty entry. Empty when unavailable.
inline std::string first_compatible_entry(std::string_view raw)
{
    const auto is_separator = [](char ch) { return ch == '\0' || ch == '\n' || ch == '\r'; };
    const auto is_control   = [](unsigned char byte) { return byte < 0x20 || byte == 0x7f; };
    const auto is_space     = [](unsigned char byte) {
        return byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r' || byte == '\v' || byte == '\f';
    };
    std::size_t begin = 0;
    while (begin < raw.size()) {
        std::size_t end = begin;
        while (end < raw.size() && !is_separator(raw[end])) ++end;
        std::string segment;
        segment.reserve(end - begin);
        for (std::size_t i = begin; i < end; ++i) {
            const unsigned char byte = static_cast<unsigned char>(raw[i]);
            segment.push_back(is_control(byte) ? ' ' : raw[i]);
        }
        std::size_t first = 0;
        std::size_t last  = segment.size();
        while (first < last && is_space(static_cast<unsigned char>(segment[first]))) ++first;
        while (last > first && is_space(static_cast<unsigned char>(segment[last - 1]))) --last;
        if (last > first) return segment.substr(first, last - first);
        if (end >= raw.size()) break;
        begin = end + 1;
    }
    return {};
}

inline Board compatible_board(std::string_view first_compatible)
{
    if (first_compatible == kCardputerQCompatible) return Board::CARDPUTER_Q;
    if (first_compatible == kCardputerZeroCompatible) return Board::CARDPUTER_ZERO;
    return Board::UNKNOWN;
}

// CAP_LORA_BOARD may force "cardputerq" or "cardputerzero"; anything else
// falls back to the devicetree `compatible` list (same first-entry rule as
// the launcher). Only when the property is missing or unrecognised (host
// tests, containers) do we probe the CardputerQ-only devices; both
// /dev/spidev2.0 and /dev/gpiochip2 must exist, so a partially matching host
// keeps the historical CardputerZero wiring.
inline Board resolve_board(const char* override_value, std::string_view first_compatible, bool spidev2_present,
                           bool gpiochip2_present)
{
    if (override_value != nullptr) {
        const std::string_view value(override_value);
        if (value == "cardputerq" || value == "q" || value == "CARDPUTERQ") return Board::CARDPUTER_Q;
        if (value == "cardputerzero" || value == "zero" || value == "CARDPUTERZERO") return Board::CARDPUTER_ZERO;
    }
    const Board from_compatible = compatible_board(first_compatible);
    if (from_compatible != Board::UNKNOWN) return from_compatible;
    return (spidev2_present && gpiochip2_present) ? Board::CARDPUTER_Q : Board::CARDPUTER_ZERO;
}

// Reads the devicetree compatible property (or CAP_LORA_BOARD_COMPATIBLE),
// then /dev and CAP_LORA_BOARD; implemented in the device translation unit.
Profile detect_board_profile();

}  // namespace cp0_lora_board_profile

namespace cap_lora {
inline constexpr std::size_t MAX_TEXT_PAYLOAD = 127;
inline constexpr uint8_t SPREADING_FACTOR     = kChatSpreadingFactor;  // Default; regions may override.
inline constexpr uint8_t CODING_RATE          = 5;
inline constexpr uint8_t SYNC_WORD            = 0x34;
inline constexpr uint16_t PREAMBLE_SYMBOLS    = 20;
inline constexpr float TCXO_VOLTAGE           = 3.0f;
inline constexpr float CURRENT_LIMIT_MA       = 140.0f;
inline constexpr uint32_t SPI_SPEED_HZ        = 1000000;

struct LoraInfo {
    int initialized = 0;
    int hw_ready = 0;
    int tx_mode = 0;
    int tx_in_progress = 0;
    int has_sent_message = 0;
    int rx_event = 0;
    int tx_event = 0;
    char spi_device[64] = {};
    char last_rx[128] = {};
    char last_tx[128] = {};
    char diag[256] = {};
    char probe_summary[256] = {};
    char probe_display[128] = {};
    char pi4io_status[160] = {};
    float rssi = 0.0f;
    float snr = 0.0f;
    float frequency_mhz = 0.0f;
    float bandwidth_khz = 0.0f;
    float tcxo_voltage = TCXO_VOLTAGE;
    float current_limit_ma = CURRENT_LIMIT_MA;
    uint64_t rx_count = 0;
    uint64_t tx_count = 0;
    uint32_t spi_speed_hz = SPI_SPEED_HZ;
    uint16_t preamble_symbols = PREAMBLE_SYMBOLS;
    uint8_t spreading_factor = SPREADING_FACTOR;
    uint8_t coding_rate = CODING_RATE;
    uint8_t sync_word = SYNC_WORD;
    int8_t output_power_dbm = 0;
};
}  // namespace cap_lora

namespace cap_lora {
/*
 使用方式
 CapLoRa1262 lora;
 if(!lora.probe())
    return;
    if(!lora.initialize(settings))
    return;
    lora.set_rx_mode();
    while(true)
    {
        if(!tx_list_is_empty())
        {
            auto msg = lora.poll();
            if(msg.ok())
            {
                std::string msg = msg;
                std::cout << "Received message: " << msg << std::endl;
            }
        }
        else
        {
          lora.set_tx_mode();
          auto msg = tx_list_pop();
          if(!lora.send(msg))
            std::cout << "Send message failed" << std::endl;
          if(!tx_list_is_empty())
            lora.set_rx_mode();
        }
    }
*/
class CapLoRa1262 final {
public:
    CapLoRa1262();
    CapLoRa1262(const CapLoRa1262&) = delete;
    CapLoRa1262& operator=(const CapLoRa1262&) = delete;
    ~CapLoRa1262();

    bool InitHard();
    bool InitModule();
    bool initialize(RadioSettings settings);
    bool probe();
    pw::Result<std::string> poll();
    bool send(const std::string& payload);
    bool set_rx_mode();
    bool set_tx_mode();
    pw::Result<std::string> msg_poll();
    pw::Result<bool> msg_send(const std::string& payload);
    void request_stop() noexcept;
    void clear_stop() noexcept;
    void shutdown();
    bool setup(RadioSettings settings);
    bool StartServer(RadioSettings settings);
    void StopServer();
    void get_info(LoraInfo* info, bool drain_events = false) const;
    bool isReady() const;
    bool exec_send(const char* payload);
    void exec_poll();
    void start_receive();
    void set_tx_mode(bool enabled);

private:
    static constexpr std::size_t kMaxTextPayload = MAX_TEXT_PAYLOAD;
    std::shared_ptr<pw::spi::LinuxInitiator> spi_initiator_;
    std::shared_ptr<pw::digital_io::LinuxDigitalIoChip> gpio_chip_;
    std::shared_ptr<MyRadioHal> RadioHal_;
    std::shared_ptr<Module> MyModule_;
    std::shared_ptr<SX1262> sx1262_;
    cp0_lora_board_profile::Profile profile_{};
    bool hardware_ready_    = false;
    std::string chip_version_;
    RadioSettings radio_settings_;
    LoraDutyCycle duty_cycle_;
    // End of the previous transmission, for the regulatory pause between frames.
    LoraDutyCycle::Clock::time_point last_tx_end_{};
    bool has_tx_end_ = false;
    bool initialized_ = false;
    std::atomic<bool> stop_requested_{false};
    bool tx_in_progress_ = false;
    bool tx_mode_ = false;
    bool has_sent_message_ = false;
    mutable bool rx_pending_ = false;
    mutable bool tx_pending_ = false;
    mutable std::string queued_message_;
    std::string last_tx_;
    std::string spi_device_ = "/dev/spidev0.1";
    float last_rssi_ = 0.0f;
    float last_snr_ = 0.0f;
    uint64_t rx_count_ = 0;
    uint64_t tx_count_ = 0;
    inline static std::atomic<bool> received_flag_{false};
    inline static std::atomic<bool> transmitted_flag_{false};
    static void on_packet_received() noexcept { received_flag_.store(true, std::memory_order_release); }
    static void on_packet_transmitted() noexcept { transmitted_flag_.store(true, std::memory_order_release); }
    bool service_radio();
    pw::Status prepare_regulated_tx(std::size_t payload_size);
    bool channel_clear(const RadioRegion& region);
};

}  // namespace cap_lora













namespace cp0_lora_gpio_offset_policy {

constexpr int MIN_OFFSET = 0;
constexpr int MAX_OFFSET = 65535;

enum class Source { DEFAULT_VALUE, ENVIRONMENT, INVALID };

struct Resolution {
    Source source = Source::INVALID;
    int offset = 0;
    bool valid() const { return source != Source::INVALID; }
    bool overridden() const { return source == Source::ENVIRONMENT; }
};

inline Resolution resolve(const char* environment_value, int default_offset)
{
    const auto in_range = [](int value) { return value >= MIN_OFFSET && value <= MAX_OFFSET; };
    if (!environment_value) return in_range(default_offset) ? Resolution{Source::DEFAULT_VALUE, default_offset} : Resolution{};
    if (!environment_value[0]) return {};
    const std::string text(environment_value);
    int parsed = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed, 10);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || !in_range(parsed)) return {};
    return {Source::ENVIRONMENT, parsed};
}

}  // namespace cp0_lora_gpio_offset_policy

namespace cp0_lora_device_discovery {
size_t collect_spi_candidates(char out[][64], size_t max_count, const char* preferred);
}  // namespace cp0_lora_device_discovery

namespace cp0_lora_backend {
enum class GpioIrqFdType { NONE, CDEV_EVENT, SYSFS_VALUE };
// Default chip used when a GPIO helper is called without an explicit
// LORA_*_CHIP override. CardputerZero keeps /dev/gpiochip0; CardputerQ maps
// the Cap signals to /dev/gpiochip2.
void set_default_gpio_chip(const char* path);
int gpio_init_output(int gpio, int value);
int gpio_get_value(int gpio);
int gpio_init_output_any(const char* chip_env_name, const char* offset_env_name, int gpio, int value,
                         int* line_fd, const char* line_name);
int gpio_init_input_any(const char* chip_env_name, const char* offset_env_name, int gpio, int* line_fd,
                        const char* line_name);
int gpio_init_input_irq_any(const char* chip_env_name, const char* offset_env_name, int gpio, int* line_fd,
                            const char* line_name, GpioIrqFdType* fd_type = nullptr);
int gpio_get_value_any(int gpio, int line_fd);
int gpio_set_value_any(int gpio, int line_fd, int value);
void gpio_release_all();
bool gpio_open_output_line(const char* chip_path, int offset, int value, int* line_fd);
bool gpio_set_output_line_value(int line_fd, int value);
}  // namespace cp0_lora_backend

namespace cp0_lora_hat_power_controller {
bool enable(int fallback_gpio);
void shutdown();
}  // namespace cp0_lora_hat_power_controller

namespace cp0_lora_ext_power_controller {
bool enable();
void restore() noexcept;
}  // namespace cp0_lora_ext_power_controller

namespace cp0_lora_pi4io_controller {
bool scan_and_initialize();
void request_stop() noexcept;
void clear_stop() noexcept;
void shutdown();
void set_status(const char* text);
const char* status();
}  // namespace cp0_lora_pi4io_controller
